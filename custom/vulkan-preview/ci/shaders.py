"""Bind Linux-rendered SPIR-V to the exact commit consumed by the Windows preview."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[3]
SHADERS = ('preview.vert.spv', 'preview.frag.spv')
PIXEL_CASES = {'vulkan-textured-quad', 'vulkan-texture-override', 'vulkan-triangle-strips',
               'vulkan-material-vertex-colors', 'vulkan-dds-base-texture', 'vulkan-s3tc-base-texture'}


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def revision():
    commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    tree = subprocess.check_output(['git', 'rev-parse', 'HEAD^{tree}'], cwd=ROOT, text=True).strip()
    if os.environ.get('GITHUB_SHA', commit) != commit:
        raise ValueError('The checked-out source differs from the workflow commit')
    return commit, tree


def source_hashes():
    paths = ('custom/vulkan-preview/CMakeLists.txt', 'custom/vulkan-preview/renderer.cpp',
             'custom/vulkan-preview/shaders/preview.vert', 'custom/vulkan-preview/shaders/preview.frag',
             'custom/vulkan-preview/tests/smoke.py', 'custom/vulkan-preview/tests/fixtures.py',
             'custom/vulkan-preview/ci/dependency-lock.json')
    return {name: digest(ROOT / name) for name in paths}


def verify(stage):
    stage = Path(stage)
    report = json.loads((stage / 'SHADERS.json').read_text())
    commit, tree = revision()
    if (report.get('result') != 'PASS' or report.get('commit') != commit or report.get('tree') != tree
            or report.get('sources') != source_hashes() or report.get('gpu_cases') != sorted(PIXEL_CASES)
            or report.get('window_frames') != 3 or report.get('validation_errors') != 0):
        raise ValueError('The shader artifact is not validated for this exact source tree')
    if os.environ.get('GITHUB_RUN_ID', report.get('run_id')) != report.get('run_id'):
        raise ValueError('The shader artifact belongs to a different workflow run')
    if set(report.get('spirv', {})) != set(SHADERS):
        raise ValueError('Missing or unexpected precompiled shader')
    for name in SHADERS:
        data = (stage / name).read_bytes()
        if len(data) < 20 or len(data) % 4 or data[:4] != b'\x03\x02\x23\x07':
            raise ValueError('Invalid SPIR-V file: ' + name)
        if report['spirv'][name] != {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}:
            raise ValueError('Shader artifact digest mismatch: ' + name)
    return report


def record(build, output):
    build, output = Path(build), Path(output)
    rows = json.loads((build / 'gpu-fixtures/execution.json').read_text())
    gpu = {row['name']: row for row in rows if row['name'] in PIXEL_CASES}
    if gpu.keys() != PIXEL_CASES:
        raise ValueError('Not all Vulkan pixel regressions ran')
    for name, row in gpu.items():
        if (row['returncode'] != 0 or 'Validation errors: 0; warnings: 0' not in row['stdout']
                or not any(device in row['stdout'].lower() for device in ('llvmpipe', 'lavapipe'))
                or len(row.get('sampled_pixels', [])) != 4
                or row.get('sha256') != digest(build / 'gpu-fixtures' / (name + '.ppm'))):
            raise ValueError('Incomplete lavapipe validation or pixel execution: ' + name)
    window = (build / 'window-smoke.log').read_text()
    if 'Rendered Vulkan window frames: 3' not in window or 'Validation errors: 0; warnings: 0' not in window:
        raise ValueError('The validated window/swapchain smoke did not complete')
    output.mkdir(parents=True, exist_ok=True)
    for name in SHADERS:
        shutil.copy2(build / 'compiled-shaders' / name, output / name)
    commit, tree = revision()
    report = {'result': 'PASS', 'commit': commit, 'tree': tree, 'run_id': os.environ.get('GITHUB_RUN_ID'),
              'sources': source_hashes(), 'gpu_cases': sorted(gpu), 'window_frames': 3, 'validation_errors': 0,
              'compiler': subprocess.check_output(['glslangValidator', '--version'], text=True),
              'gpu_execution_sha256': digest(build / 'gpu-fixtures/execution.json'),
              'window_execution_sha256': digest(build / 'window-smoke.log'),
              'spirv': {name: {'bytes': (output / name).stat().st_size, 'sha256': digest(output / name)}
                        for name in SHADERS}}
    (output / 'SHADERS.json').write_text(json.dumps(report, indent=2) + '\n')
    verify(output)
    print(f'PASS: two shader binaries bound to this source, {len(gpu)} validated Vulkan pixel cases and three window frames')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('record', 'verify'))
    parser.add_argument('--stage', required=True, type=Path)
    parser.add_argument('--build', type=Path)
    args = parser.parse_args()
    if args.mode == 'record':
        if args.build is None:
            parser.error('record requires --build')
        record(args.build, args.stage)
    else:
        verify(args.stage)
        print('PASS: shader source, run evidence and SPIR-V hashes match the current commit')

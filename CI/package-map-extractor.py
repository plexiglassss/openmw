#!/usr/bin/env python3
"""Package the standalone extractor update without replacing any user config."""
import argparse
import hashlib
import json
import os
import shutil
import zipfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--install', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    stage = args.output / 'overlay'
    stage.mkdir()
    for filename in ('openmw.exe', 'defaults.bin', 'gamecontrollerdb.txt', 'LICENSE.txt', 'AUTHORS.txt'):
        shutil.copy2(args.install / filename, stage / filename)
    for path in args.install.glob('*.dll'):
        shutil.copy2(path, stage / path.name)
    shutil.copytree(args.install / 'resources', stage / 'resources')
    for filename in ('global.lua', 'controller.lua'):
        source = Path('files/data/scripts/map_extractor') / filename
        installed = stage / 'resources/vfs/scripts/map_extractor' / filename
        if installed.read_bytes() != source.read_bytes():
            raise RuntimeError(f'Packaged Lua differs from compiled source revision: {filename}')
    (stage / 'INSTALL-AWM-Map-Extractor-Fix.txt').write_text(
        'AWM Map Extractor 0.51.0 build 11 - Windows x64 repair\n'
        '====================================================\n\n'
        'This is an update for the standalone Diject AWM map extractor.\n'
        'Install into the EXISTING extractor directory, for example:\n'
        '  F:\\Modding\\OpenMW-MapExtractor\n'
        'It is not an update for your gameplay OpenMW engine.\n\n'
        '1. Close the map extractor and back up its directory.\n'
        '2. Extract all files in this ZIP into that directory, accepting replacement.\n'
        '   Install the executable AND matching resources together.\n'
        '3. Keep your existing configuration and Start-AWM-Short-Paths launcher.\n'
        '   This archive contains no openmw.cfg, settings.cfg, saves or map outputs.\n'
        '4. Install the separate UNDERTOW replacement ESP before regenerating maps.\n'
        '5. Start the extractor using your existing short-path launcher.\n'
        '   Choose not to clear outputs and not to overwrite existing maps to resume.\n'
        '   Incomplete interior image/metadata pairs are retried automatically.\n'
        '6. Read map-extraction-report.txt or .json in the local-map output folder.\n'
        '   A failed teleport stops with the requested and actual cell; failed map\n'
        '   renders are recorded and the queue continues. Success is reported only\n'
        '   after all tiles and their output files have completed.\n\n'
        'Bounds and resource limits reject malformed/oversized maps explicitly;\n'
        'they do not crop oversized maps and report the crop as complete.\n'
        'Roll back by restoring the backed-up extractor directory.\n\n'
        'Based on Diject/openmw-map-gen commit 479864789ab6289f6b97a1e21762346a164f9ff2.\n'
        'Exact build source and file checksums: BUILD-MANIFEST.json.\n'
        'Source: https://github.com/plexiglassss/openmw/tree/fix/awm-map-extractor-20261129\n'
        'This package retains the upstream GPLv3 license and authors list.\n', encoding='utf-8')
    commit = os.environ.get('GITHUB_SHA', 'local-unpublished')
    manifest = {
        'product': 'Standalone AWM Map Extractor',
        'version': '0.51.0.11',
        'base_commit': '479864789ab6289f6b97a1e21762346a164f9ff2',
        'commit': commit,
        'workflow_run': f"https://github.com/{os.environ.get('GITHUB_REPOSITORY', 'plexiglassss/openmw')}/actions/runs/{os.environ.get('GITHUB_RUN_ID', '')}",
        'kind': 'Existing-extractor overlay; no gameplay engine or user config',
        'files': [
            {'path': path.relative_to(stage).as_posix(), 'bytes': path.stat().st_size,
             'sha256': hashlib.sha256(path.read_bytes()).hexdigest()}
            for path in sorted(stage.rglob('*')) if path.is_file()
        ],
    }
    encoded = json.dumps(manifest, indent=2) + '\n'
    (stage / 'BUILD-MANIFEST.json').write_text(encoded, encoding='utf-8')
    (args.output / 'BUILD-MANIFEST.json').write_text(encoded, encoding='utf-8')
    archive = args.output / 'AWM_Map_Extractor_0.51.0.11_Windows_x64_Fix.zip'
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as output:
        for path in sorted(stage.rglob('*')):
            if path.is_file():
                output.write(path, path.relative_to(stage).as_posix())
    shutil.rmtree(stage)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    (args.output / 'SHA256SUMS.txt').write_text(f'{digest}  {archive.name}\n', encoding='utf-8')
    print(json.dumps({'archive': str(archive), 'bytes': archive.stat().st_size, 'sha256': digest,
                      'files': len(manifest['files']) + 1, 'commit': commit}))


if __name__ == '__main__':
    main()

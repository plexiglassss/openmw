"""Keep the Vulkan preview isolated from the accepted cumulative engine."""
from pathlib import Path
import argparse
import json
import subprocess

ROOT = Path(__file__).resolve().parents[3]
BASELINE = 'dbed81ad832977d202c72ed5f5485341238f39f9'


def git(*args):
    return subprocess.check_output(['git', *args], cwd=ROOT, text=True).strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    subprocess.run(['git', 'merge-base', '--is-ancestor', BASELINE, 'HEAD'], cwd=ROOT, check=True)
    changed = git('diff', '--name-only', BASELINE, 'HEAD').splitlines()
    allowed_files = {'.github/workflows/vulkan-preview.yml', 'custom/rc1/source-plan.json'}
    forbidden = [path for path in changed if not path.startswith('custom/vulkan-preview/') and path not in allowed_files]
    if forbidden:
        raise ValueError('The preview changes normal engine paths: ' + ', '.join(forbidden))
    if git('diff', '--name-only', 'HEAD'):
        raise ValueError('The preview source differs from its committed tree')
    preserved = {}
    for path in ('apps', 'components', 'files', 'CMakeLists.txt', '.github/workflows/push.yml'):
        identity = git('rev-parse', BASELINE + ':' + path)
        if git('rev-parse', 'HEAD:' + path) != identity:
            raise ValueError('The normal engine changed: ' + path)
        preserved[path] = identity
    report = {'result': 'PASS', 'baseline': BASELINE, 'commit': git('rev-parse', 'HEAD'),
              'preview_changed_paths': changed, 'preserved_engine_objects': preserved,
              'scope': 'Standalone preview only; the accepted OpenGL engine renderer and normal CI are unchanged.'}
    args.output.write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: {len(changed)} isolated preview/provenance paths; accepted engine objects unchanged')


if __name__ == '__main__':
    main()

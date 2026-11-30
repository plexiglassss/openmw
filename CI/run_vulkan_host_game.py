#!/usr/bin/env python3
"""Run the preserved Lua host, movement, screenshots and save/load in the real Vulkan engine."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess

import run_vulkan_capture as capture
import vulkan_ci


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--openmw', required=True, type=Path)
    parser.add_argument('--resources', required=True, type=Path)
    parser.add_argument('--example-suite', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--icd', required=True, type=Path)
    parser.add_argument('--layer-path', type=Path, help='Explicit non-system validation-layer directory')
    parser.add_argument('--headless', action='store_true')
    parser.add_argument('--timeout', default=600, type=int)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    suite = args.example_suite.resolve()
    config = capture.write_config(out, suite / 'settings.cfg')
    # --replace=config isolates writes but also removes the stock fallback
    # values required by the preserved host's LOAD scripts.
    fallbacks = [line for line in (root / 'files/openmw.cfg').read_text().splitlines()
                 if line.startswith('fallback=')]
    # The open example game has no Morrowind.ini import. Supply its two
    # Morrowind-specific weather entries from the stock fog fixture so the
    # preserved LOAD script can create all ten records without invalid zeros.
    for weather in ('Ashstorm', 'Blight'):
        fallbacks.extend(line.replace('Weather_Foggy_', f'Weather_{weather}_')
                         for line in tuple(fallbacks) if line.startswith('fallback=Weather_Foggy_'))
    (config / 'openmw.cfg').write_text('\n'.join(fallbacks) + '\n', encoding='utf-8')
    for name in ('user', 'capture'):
        (out / name).mkdir()
    command = capture.hub_command(args.openmw.resolve(), 'vulkan 1.3', config, out / 'user',
                                  args.resources.resolve(), suite, [root / 'CI/vulkan'], ['host.omwscripts'])
    # Bypass the example game's character-generation teleport and start in the
    # requested test room. This still creates a real new game and player.
    command.remove('--new-game')
    command[command.index('--start=TheHub')] = '--start=Chamber of Initiation'
    command += ['--vulkan-validation=core,sync', f'--capture-dir={out / "capture"}',
                '--capture-quality=user', '--snapshot-at-frame=720', '--exit-after-capture']
    if args.headless:
        command.append('--headless')
    env = vulkan_ci.clean_env()
    env.update(VK_DRIVER_FILES=str(args.icd.resolve()), OPENMW_DISABLE_CRASH_CATCHER='1',
               SDL_AUDIODRIVER='dummy', LP_NUM_THREADS='2')
    if args.headless:
        env['SDL_VIDEODRIVER'] = 'dummy'
    if args.layer_path:
        env['VK_LAYER_PATH'] = str(args.layer_path.resolve())
    inputs = [args.openmw.resolve(), config / 'openmw.cfg', config / 'settings.cfg', args.icd.resolve(),
              root / 'CI/vulkan/host.omwscripts', root / 'CI/vulkan/scripts/vulkan_host_player.lua',
              root / 'CI/vulkan/scripts/vulkan_host_menu.lua']
    for directory in ('game_template/data', 'the_hub/data'):
        inputs.extend(sorted(path for path in (suite / directory).rglob('*') if path.is_file()))
    hashes = {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    suite_revision = subprocess.check_output(['git', '-C', str(suite), 'rev-parse', 'HEAD'], text=True).strip()
    (out / 'inputs.json').write_text(json.dumps({'sha256': hashes, 'example_suite_revision': suite_revision},
                                              indent=2) + '\n', encoding='utf-8')
    code, timed_out = capture.run_game(command, out, env, args.timeout)
    stdout = (out / 'stdout.log').read_text(errors='replace')
    stderr = (out / 'stderr.log').read_text(errors='replace')
    errors = []
    if code != 0 or timed_out:
        errors.append(f'Engine did not exit cleanly: {code}, timeout={timed_out}')
    for marker in ('Vulkan host movement passed:', 'Vulkan host moved after save:', 'Vulkan host loading published save',
                   'Vulkan host restored player position', 'Vulkan host save/load passed', 'Quitting peacefully.'):
        if marker not in stdout:
            errors.append('Missing executed gameplay witness: ' + marker)
    for marker in ('Lua error:', 'onContentFilesLoaded failed', 'onUpdate failed', 'onFrame failed'):
        if marker in stdout + stderr:
            errors.append('Host script error: ' + marker)
    for marker in ('using marker_error instead', 'Load failed in COLLADA DOM', 'no readerwriter for'):
        if marker in stdout + stderr:
            errors.append('Required scene model failed to load: ' + marker)
    errors.extend('Validation: ' + issue for issue in capture.scan_text(stdout + '\n' + stderr))
    captures = list((out / 'capture').glob('*.omwcap'))
    if len(captures) != 1:
        errors.append('Expected exactly one native capture')
    else:
        errors.extend(capture.inspect_cap(captures[0], 'vulkan 1.3'))
    errors.extend(capture.check_wireframe(out))
    saves = list((out / 'user/saves').rglob('*.omwsave'))
    if len(saves) != 1 or saves[0].stat().st_size == 0:
        errors.append('Published save is missing or empty')
    result = {'result': 'PASS' if not errors else 'FAIL', 'command': command, 'returncode': code,
              'timed_out': timed_out, 'errors': errors,
              'layer_path': str(args.layer_path.resolve()) if args.layer_path else None,
              'input_sha256': hashes, 'example_suite_revision': suite_revision,
              'output_sha256': {str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                                for p in [config / 'settings.cfg', *saves, *captures]},
              'saves': [str(p) for p in saves], 'captures': [str(p) for p in captures],
              'scope': 'Actual engine with the open example game; not a full user-modlist playthrough or hardware benchmark.'}
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print(json.dumps({'result': result['result'], 'errors': errors}))
    return bool(errors)


if __name__ == '__main__':
    raise SystemExit(main())

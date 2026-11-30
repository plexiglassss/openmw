#!/usr/bin/env python3
import argparse
import configparser
import hashlib
import json
import os
from pathlib import Path
import pty
import queue
import re
import signal
import subprocess
import threading
import time
import zipfile

from run_vulkan_capture import find_resources, scan_text, write_config

CONTROLS = [('Fog', 'distant land fog start', 0, 81920),
            ('Fog', 'distant land fog end', 0, 81920)]


PRESET = [
    ('Fog', 'volumetric fog interior glow', 0.2),
    ('Fog', 'first person carried glow', 0.1),
    ('Shaders', 'light radius multiplier', 1.0),
    ('Shaders', 'indirect light', 0.5),
    ('Shaders', 'ambient occlusion strength', 0.8),
    ('Shaders', 'carried light reach multiplier', 8.0),
    ('Shaders', 'interior fill', 1.35),
    ('Shaders', 'physical falloff cap', 1.53),
    ('Shaders', 'surface relief', 0.15),
    ('Shadows', 'light fixture shadows', True),
    ('Shadows', 'indoor shadow floor margin', 32.0),
    ('Shadows', 'indoor shadow reach multiplier', 2.0),
    ('Shadows', 'carried light shadow source radius', 2.0),
    ('Shadows', 'local shadow strength', 1.0),
    ('Post Processing', 'enabled', True),
    ('Post Processing', 'transparent postpass', True),
    ('Post Processing', 'tone mapping', True),
    ('Post Processing', 'tone mapping exposure', 1.0),
    ('Post Processing', 'tone mapping desaturation threshold', 1.0),
    ('Post Processing', 'tone mapping desaturation rate', 0.05),
    ('Post Processing', 'tone mapping white point', 2.0),
]


def run_case(args, config, restart=False):
    folder = args.output / ('restart' if restart else 'live')
    folder.mkdir(parents=True, exist_ok=True)
    fixture = folder / 'fixture'
    fixture.mkdir(exist_ok=True)
    (fixture / 'settings.omwscripts').write_text('PLAYER: settings.lua\n')
    command = [str(args.openmw), f'--renderer={args.entry}', '--skip-menu', '--new-game', '--start=TheHub',
               '--replace=config', '--replace=data', '--replace=content', f'--config={config}',
               f'--user-data={args.output / "user"}', f'--resources={args.resources}',
               f'--capture-dir={folder / "captures"}',
               f'--data={args.resources / "vfs-mw"}', f'--data={args.example_suite / "game_template/data"}',
               f'--data={args.example_suite / "the_hub/data"}', f'--data={Path(__file__).parent / "input"}',
               f'--data={fixture}', '--content=template.omwgame', '--content=the_hub.omwaddon',
               '--content=settings.omwscripts', '--no-sound', '--no-grab', '--vulkan-validation=core,sync']
    reader, writer = os.pipe()
    os.set_blocking(reader, False)
    master, slave = pty.openpty()
    environment = {**os.environ, 'LD_PRELOAD': str(args.helper), 'OPENMW_INPUT_FD': str(reader),
                   'OPENMW_CAPTURE_KEY': 'F8' if args.trace else 'F11' if args.remapped else 'F7',
                   'OPENMW_STRICT_COMPILES': '1', 'OPENMW_TEST_DISABLE_ALPHA_NOTICE': '1',
                   'OPENMW_DISABLE_CRASH_CATCHER': '1', 'SDL_APP_ID': 'openmw-agent',
                   'XDG_CACHE_HOME': str(args.output / 'cache')}
    if args.unavailable_runtime:
        environment['VK_DRIVER_FILES'] = str(args.output / 'missing-icd.json')
    rows, errors, lines = [], [], []
    quiet_begin = None
    pending = queue.Queue()
    started = time.monotonic()
    response_end = started + 120
    with (folder / 'stdout.log').open('w') as log:
        process = subprocess.Popen(command, env=environment, pass_fds=(reader,), stdin=slave,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                   start_new_session=True, cwd=args.openmw.parent)
        def collect():
            for line in process.stdout:
                log.write(line)
                log.flush()
                lines.append(line)
                pending.put(line.rstrip())
            pending.put(None)
        thread = threading.Thread(target=collect)
        thread.start()
        def wait_for(prefix, timeout=args.timeout):
            deadline = min(time.monotonic() + timeout, response_end)
            while time.monotonic() < deadline:
                try:
                    line = pending.get(timeout=max(0.01, deadline - time.monotonic()))
                except queue.Empty:
                    break
                if line is None:
                    raise RuntimeError('Settings process stopped')
                if line.startswith(prefix) or line.endswith(prefix):
                    return line
            raise RuntimeError('Settings response timed out: ' + prefix)
        def send(command):
            os.write(writer, (command + '\n').encode())
        def wait_frame():
            wait_for('SETTINGS_FRAME')
            wait_for('SETTINGS_FRAME')
        def window():
            send('window')
            wait_for('SETTINGS_WINDOW')
            wait_frame()
        def edit(name, value):
            begin = len(lines)
            send('\t'.join(('Fog', name, str(value))))
            reply = wait_for('SETTINGS_')
            while not reply.startswith(('SETTINGS_APPLIED', 'SETTINGS_MISSING')):
                reply = wait_for('SETTINGS_')
            fields = reply.split('\t')
            if fields[0] == 'SETTINGS_MISSING':
                errors.append('Missing binding: Fog/' + name)
                return None
            wait_frame()
            segment = ''.join(lines[begin:])
            effective = float(fields[4])
            row = {'name': name, 'requested': value, 'effective': effective}
            if value != 'read' and abs(effective - float(value)) > 0.01:
                errors.append('Wrong value: ' + name)
            geometry = re.search(r'SETTINGS_WIDGET\t(\d+)\t(\d+)\t(-?\d+)\t(-?\d+)\t(\d+)\t(\d+)', segment)
            if not geometry or tuple(geometry[i] for i in (1, 2, 5, 6)) != ('1', '0', '1', '1'):
                errors.append('Unusable binding: ' + name)
            fog = re.search(r'SETTINGS_FOG\t([^\n]+)', segment)
            row['distances'] = [float(x) for x in fog[1].split('\t')] if fog else []
            generation = re.search(r'SETTINGS_DEFINES\t(\d+)', segment)
            row['generation'] = int(generation[1]) if generation else None
            row['preparation'] = re.findall(r'(?:Discovery round|Built [0-9]+ pipelines|Prepared [0-9]+ models)[^\n]*', segment)
            if rows and (row['generation'] != rows[-1]['generation'] or row['preparation']):
                errors.append('Fog distance caused preparation: ' + name)
            rows.append(row)
            return effective
        try:
            wait_for('SETTINGS_READY', 120)
            response_end = time.monotonic() + (180 if args.preset else 120)
            if args.renderers:
                window()
                for attempt in range(30):
                    begin = len(lines)
                    send('renderers')
                    wait_for('RENDERER_END')
                    segment = ''.join(lines[begin:])
                    info = re.search(r'RENDERER_LIST\t(\d+)\t(\d+)\t(\d+)\t([^\t]+)\t([^\n]+)', segment)
                    if info and info[1] == '1' and int(info[2]) > 0:
                        break
                    wait_for('SETTINGS_TICK')
                else:
                    raise RuntimeError('Renderer probe did not finish')
                labels = re.findall(r'RENDERER_ITEM\t([^\n]+)', segment)
                notice = re.search(r'RENDERER_TEXT\t([^\n]*)', segment)
                geometry = re.search(r'RENDERER_NOTICE\t(\d+)\t(\d+)\t(\d+)\t(\d+)', segment)
                text = notice[1] if notice else ''
                if info[4] != 'OpenGL' or info[5] != 'opengl' or labels[int(info[3])] != 'OpenGL':
                    errors.append('OpenGL selection changed')
                if args.unavailable_runtime:
                    if labels != ['OpenGL']:
                        errors.append('Unavailable renderer remains selectable')
                    if not all(re.search(re.escape(label) + r': [^|]+', text)
                               for label in ('Vulkan 1.4', 'Vulkan 1.3', 'Vulkan 1.2')):
                        errors.append('Vulkan refusal explanation is missing')
                    if not geometry or geometry[1] != '1' or geometry[4] != '0' or int(geometry[2]) < int(geometry[3]):
                        errors.append('Vulkan refusal explanation is clipped')
                elif not any(label.startswith('Vulkan') for label in labels):
                    errors.append('Supported Vulkan renderer is missing')
                rows.append({'labels': labels, 'notice': text, 'requested': info[4], 'actual': info[5],
                             'geometry': list(geometry.groups()) if geometry else []})
                window()
                window()
                begin = len(lines)
                send('renderers')
                wait_for('RENDERER_END')
                reopened = ''.join(lines[begin:])
                if (re.findall(r'RENDERER_ITEM\t([^\n]+)', reopened) != labels
                        or info[0] not in reopened or 'RENDERER_TEXT\t' + text + '\n' not in reopened):
                    errors.append('Reopened renderer state differs')
            elif args.preset:
                window()
                def read_profile(expected):
                    values = {}
                    generation = None
                    for category, name, value in [*PRESET, ('Camera', 'viewing distance', 12000.0),
                                                   ('Fog', 'distant land fog start', 20000.0)]:
                        send('\t'.join(('value', category, name, 'bool' if isinstance(value, bool) else 'float')))
                        reply = wait_for('SETTINGS_VALUE', 120).split('\t')
                        effective = reply[3] == 'true' if isinstance(value, bool) else float(reply[3])
                        values[category + '/' + name] = effective
                        generation = int(reply[4])
                        if expected and (effective != value if isinstance(value, bool) else abs(effective-value) > 0.0006):
                            errors.append('Preset value differs: ' + category + '/' + name)
                    rows.append({'values': values, 'generation': generation})
                    return generation
                def apply_preset():
                    begin = len(lines)
                    send('click\tResetDefaultsButton')
                    reply = wait_for('SETTINGS_ACTION')
                    wait_frame()
                    if reply.split('\t')[-1] != '1':
                        errors.append('Reset defaults action unavailable')
                    geometry = re.search(r'SETTINGS_WIDGET\t(\d+)\t(\d+)\t(-?\d+)\t(-?\d+)\t(\d+)\t(\d+)', ''.join(lines[begin:]))
                    if not geometry or tuple(geometry[i] for i in (1,2,5,6)) != ('1','0','1','1'):
                        errors.append('Reset defaults action unusable')
                read_profile(restart and args.entry != 'opengl')
                if args.entry == 'opengl':
                    before = rows[-1]
                    send('click\tResetDefaultsButton')
                    reply = wait_for('SETTINGS_ACTION')
                    wait_frame()
                    if reply.split('\t')[-1] != '0':
                        errors.append('OpenGL enabled the Vulkan preset')
                    read_profile(False)
                    if rows[-1] != before:
                        errors.append('Disabled preset changed settings')
                elif not restart:
                    apply_preset()
                    generation = read_profile(True)
                    begin = len(lines)
                    quiet_begin = begin
                    apply_preset()
                    if read_profile(True) != generation:
                        errors.append('Unchanged preset changed shader generation')
                    if re.search(r'Discovery round|Built [0-9]+ pipelines|Prepared [0-9]+ models', ''.join(lines[begin:])):
                        errors.append('Unchanged preset triggered preparation')
                    window()
                    window()
                    read_profile(True)
                window()
            elif args.capture:
                seen = {}
                states = []
                if args.failed_write:
                    directory = folder / 'captures'
                    if directory.is_dir():
                        directory.rmdir()
                    directory.write_text('Unwritable capture directory fixture')
                send('capture')
                send('inspect')
                wait_for('DIAG_END')
                send('release')
                if args.trace:
                    wait_for('SETTINGS_TICK')
                    send('capture')
                    wait_for('SETTINGS_TICK')
                    send('release')
                terminal = None
                for _ in range(90):
                    if args.quiet and terminal is not None:
                        wait_frame()
                    else:
                        wait_for('SETTINGS_TICK')
                    begin = len(lines)
                    send('inspect')
                    wait_for('DIAG_END')
                    segment = ''.join(lines[begin:])
                    status = re.search(r'DIAG_STATUS\t([^\t]+)\t([^\t]+)\t([^\n]*)', segment)
                    if not status:
                        raise RuntimeError('Missing capture status')
                    state, path = status[2], status[3]
                    states.append(state)
                    for name, message in re.findall(r'DIAG_MESSAGE\t([^\t]+)\t([^\n]*)', segment):
                        seen[name] = message
                        if state in ('pending', 'writing'):
                            errors.append('Notice before completion')
                    if state in ('complete', 'partial', 'failed'):
                        terminal = (state, path)
                        if seen or len(states) > 10:
                            break
                if terminal is None:
                    raise RuntimeError('Capture did not finish')
                state, path = terminal
                if args.failed_write:
                    if state != 'failed':
                        errors.append('Failed output did not report failure')
                elif state not in ('complete', 'partial'):
                    errors.append('Capture failed')
                else:
                    with zipfile.ZipFile(path) as archive:
                        if 'manifest.json' not in archive.namelist() or archive.testzip() is not None:
                            errors.append('Unreadable capture archive')
                notices = [message for message in seen.values()
                           if ('Failed to save diagnostics' in message if args.failed_write else Path(path).name in message)]
                if len(notices) != (0 if args.quiet else 1):
                    errors.append('Wrong terminal notice count')
                if args.failed_write and any('Diagnostics saved' in message for message in seen.values()):
                    errors.append('Failed output reported success')
                rows.append({'states': states, 'terminal': terminal, 'messages': seen, 'notices': notices})
            else:
                window()
                baseline = {name: edit(name, 'read') for _, name, _, _ in CONTROLS}
                current = dict(baseline)
                quiet_begin = len(lines)
                def check_distances():
                    if None in current.values():
                        return
                    expected = [0.75 * (current[CONTROLS[0][1]] - 0.1 * current[CONTROLS[1][1]]),
                                0.675 * current[CONTROLS[1][1]], -2048, 4096]
                    if len(rows[-1]['distances']) != 4 or any(abs(a-b) > 0.01 for a,b in zip(expected, rows[-1]['distances'])):
                        errors.append('Fog manager distances differ')
                check_distances()
                if restart:
                    expected = json.loads((args.output / 'expected.json').read_text())
                    if baseline != expected:
                        errors.append('Restart values differ')
                else:
                    for _, name, low, high in CONTROLS:
                        if baseline[name] is None:
                            continue
                        for value in (low, high, baseline[name], baseline[name], 32768):
                            current[name] = edit(name, value)
                            check_distances()
                    window()
                    window()
                    reopened = {name: edit(name, 'read') for _, name, _, _ in CONTROLS}
                    if reopened != current:
                        errors.append('Reopened values differ')
                    (args.output / 'expected.json').write_text(json.dumps(current, indent=2) + '\n')
            send('quit')
            process.wait(timeout=20)
        except (OSError, RuntimeError, subprocess.TimeoutExpired, ValueError, zipfile.BadZipFile) as error:
            errors.append(str(error))
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
            process.wait()
        finally:
            thread.join()
            for fd in (reader, writer, master, slave):
                os.close(fd)
    if quiet_begin is not None and re.search(
            r'Discovery round|Built [0-9]+ pipelines|Prepared [0-9]+ models', ''.join(lines[quiet_begin:])):
        errors.append('Settings caused material preparation')
    errors.extend(scan_text(''.join(lines)))
    if process.returncode:
        errors.append('Settings process failed: ' + str(process.returncode))
    result = {'command': command, 'returncode': process.returncode, 'seconds': time.monotonic() - started,
              'binary_sha256': hashlib.sha256(args.openmw.read_bytes()).hexdigest(),
              'rows': rows, 'errors': sorted(set(errors))}
    (folder / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'case': folder.name, 'rows': len(rows), 'errors': result['errors']}), flush=True)
    return not errors


def main():
    parser = argparse.ArgumentParser()
    for name in ('openmw', 'example-suite', 'output', 'helper'):
        parser.add_argument('--' + name, type=lambda x: Path(x).resolve(), required=True)
    parser.add_argument('--resources', type=lambda x: Path(x).resolve())
    parser.add_argument('--entry', default='vulkan 1.4')
    parser.add_argument('--capture', action='store_true')
    parser.add_argument('--preset', action='store_true')
    parser.add_argument('--renderers', action='store_true')
    parser.add_argument('--unavailable-runtime', action='store_true')
    parser.add_argument('--quiet', action='store_true')
    parser.add_argument('--failed-write', action='store_true')
    parser.add_argument('--remapped', action='store_true')
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--timeout', type=float, default=30)
    args = parser.parse_args()
    if args.resources is None:
        args.resources = find_resources(args.openmw)
    args.output.mkdir(parents=True, exist_ok=True)
    config = write_config(args.output, args.example_suite / 'settings.cfg')
    (config / 'openmw.cfg').write_text('')
    settings = configparser.ConfigParser(interpolation=None, strict=False)
    settings.read(config / 'settings.cfg')
    settings['Video']['renderer'] = args.entry
    settings['Video']['resolution x'] = '960'
    settings['Video']['resolution y'] = '720'
    settings['General'] = {'notify on saved screenshot': 'false' if args.quiet else 'true'}
    settings['Fog'] = {'use distant fog': 'true', 'distant underwater fog start': '-2048',
                       'distant underwater fog end': '4096'}
    if args.preset:
        for category, name, value in PRESET:
            if category not in settings:
                settings[category] = {}
            settings[category][name] = str(not value if isinstance(value, bool) else value * 0.5).lower()
        settings['Camera'] = {'viewing distance': '12000'}
        settings['Fog']['distant land fog start'] = '20000'
    with (config / 'settings.cfg').open('w') as file:
        settings.write(file)
    if args.remapped:
        (config / 'input_v3.xml').write_text(
            '<Controller><Control name="51" autoChangeDirectionOnLimitsAfterStop="false" '
            'autoReverseToInitialValue="true" initialValue="0" stepSize="MAX" stepsPerSeconds="MAX">'
            '<KeyBinder key="68" direction="INCREASE"/>'
            '<Channel number="51" direction="DIRECT" percentage="1"/>'
            '</Control></Controller>\n')
    passed = run_case(args, config)
    if passed and not args.capture and not args.renderers:
        passed = run_case(args, config, True)
    raise SystemExit(0 if passed else 1)


if __name__ == '__main__':
    main()

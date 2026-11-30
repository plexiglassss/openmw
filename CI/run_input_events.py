#!/usr/bin/env python3

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import threading

from run_vulkan_capture import find_resources, hub_command, write_config


def run_case(args, helper, button):
    output = args.output / button
    output.mkdir(parents=True, exist_ok=True)
    config = write_config(output, args.example_suite / 'settings.cfg')
    (config / 'openmw.cfg').write_text('', encoding='utf-8')
    fixture = output / 'fixture'
    fixture.mkdir(exist_ok=True)
    (fixture / 'input.omwscripts').write_text('MENU: menu_events.lua\nPLAYER: input_events.lua\n', encoding='utf-8')
    (fixture / 'input_case.lua').write_text(f'return {{button = "{button}"}}\n', encoding='utf-8')
    binding = '<MouseButtonBinder button="RIGHT"' if button == 'R' else '<KeyBinder key="12"'
    (config / 'input_v3.xml').write_text(
        '<Controller><Control name="3" autoChangeDirectionOnLimitsAfterStop="false" '
        'autoReverseToInitialValue="true" initialValue="0" stepSize="MAX" stepsPerSeconds="MAX">'
        f'{binding} direction="INCREASE"/><Channel number="3" direction="DIRECT" percentage="1"/>'
        '</Control></Controller>\n', encoding='utf-8')
    command = hub_command(args.openmw, args.entry, config, output / 'user', args.resources, args.example_suite,
                          [Path(__file__).parent / 'input', fixture], ['input.omwscripts'])
    if args.entry != 'opengl':
        command += ['--headless', '--vulkan-validation=core,sync']
    reader, writer = os.pipe()
    os.set_blocking(reader, False)
    environment = {**os.environ, 'LD_PRELOAD': str(helper), 'OPENMW_INPUT_FD': str(reader)}
    passed = False
    with (output / 'stdout.log').open('w', encoding='utf-8') as log:
        try:
            with subprocess.Popen(command, env=environment, pass_fds=(reader,), stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True) as process:
                deadline = threading.Timer(args.timeout, process.kill)
                deadline.start()
                try:
                    for line in process.stdout:
                        log.write(line)
                        log.flush()
                        request = re.search(r'\bSDL_INPUT ([RrLlEeIiCc])\s*$', line)
                        if request:
                            os.write(writer, request[1].encode())
                        if 'INPUT_' in line:
                            print(line.rstrip(), flush=True)
                        if re.search(r'\bINPUT_OK\s*$', line):
                            passed = True
                    returncode = process.wait()
                finally:
                    deadline.cancel()
        finally:
            os.close(reader)
            os.close(writer)
    return {'binding': button, 'command': command, 'returncode': returncode,
            'passed': passed and returncode == 0}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--openmw', required=True, type=Path)
    parser.add_argument('--example-suite', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--resources', type=Path)
    parser.add_argument('--helper', required=True, type=Path)
    parser.add_argument('--entry', default='opengl')
    parser.add_argument('--timeout', default=240, type=int)
    args = parser.parse_args()
    for name in ('openmw', 'example_suite', 'output', 'helper'):
        setattr(args, name, getattr(args, name).resolve())
    args.resources = (args.resources or find_resources(args.openmw)).resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    results = [run_case(args, args.helper, button) for button in ('R', 'I')]
    (args.output / 'result.json').write_text(json.dumps(results, indent=2) + '\n', encoding='utf-8')
    return 0 if all(result['passed'] for result in results) else 1


if __name__ == '__main__':
    raise SystemExit(main())

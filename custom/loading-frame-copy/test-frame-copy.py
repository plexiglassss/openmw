"""Exercise the production frame-copy callbacks and loading/screenshot selection.

The portable fixture counts framebuffer copies. With --graphics, the same
fixture uses actual OSG callbacks and textures on a surfaceless Mesa/EGL context.
MyGUI presentation is a counted boundary; full engine appearance is separate.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
SIGNATURES = (
    'class CopyFramebufferToTextureCallback : public osg::Camera::DrawCallback',
    'void LoadingScreen::addFrameCopyCallbacks()',
    'void LoadingScreen::showFrameCopy()',
    'void LoadingScreen::copyNextFrame()',
    'void LoadingScreen::showScene()',
    'bool LoadingScreen::freezeScene()',
)


def definition(source, signature):
    start = source.index(signature)
    begin = source.index('{', start)
    end, depth = begin + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    if signature.startswith('class '):
        assert source[end] == ';'
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--graphics', action='store_true')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    source_path = ROOT / 'apps/openmw/mwgui/loadingscreen.cpp'
    source = source_path.read_text()
    definitions = [definition(source, name) for name in SIGNATURES]
    template = (HERE / 'test-frame-copy.cpp.in').read_text()
    program = template.replace('@CALLBACK@', definitions[0]).replace('@METHODS@', '\n'.join(definitions[1:]))
    if '@CALLBACK@' in program or '@METHODS@' in program:
        raise ValueError('Unexpanded production test fragment')
    if args.graphics and os.name == 'nt':
        raise ValueError('The graphics fixture requires Linux OSG, EGL and Mesa')
    variants = [('production', program, True)]
    # These controls must execute and fail at the actual bad capture. A compile
    # error is not accepted as evidence that a regression was reproduced.
    frame_guard = 'if (renderInfo.getState()->getFrameStamp()->getFrameNumber() != mFrame)'
    reuse_guard = 'if (mCopiedFrame != frame - 1)'
    if program.count(frame_guard) != 1 or program.count(reuse_guard) != 1:
        raise ValueError('The reviewed production frame guards changed')
    variants += [
        ('older-frame-capture', program.replace(frame_guard, 'if (false)'), False),
        ('screenshot-recapture', program.replace(reuse_guard, 'if (true)'), False),
    ]
    results = []
    with tempfile.TemporaryDirectory(prefix='openmw-frame-copy-') as temp:
        temp = Path(temp)
        for name, text, should_pass in variants:
            cpp = temp / (name + '.cpp')
            binary = temp / (name + ('.exe' if os.name == 'nt' else ''))
            cpp.write_text(text)
            if shutil.which('cl') and not args.graphics:
                command = ['cl', '/nologo', '/std:c++20', '/EHsc', '/O2', '/W4', '/WX',
                           str(cpp), '/Fe:' + str(binary)]
            else:
                command = ['g++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread']
                if args.graphics:
                    command += ['-DOPENMW_FRAME_COPY_REAL_GL']
                command += [str(cpp), '-o', str(binary)]
                if args.graphics:
                    command += ['-losg', '-lOpenThreads', '-l:libGL.so.1', '-l:libEGL.so.1']
            subprocess.run(command, cwd=temp, check=True, timeout=120)
            env = dict(os.environ, LIBGL_ALWAYS_SOFTWARE='1')
            run = subprocess.run([str(binary)], capture_output=True, text=True, env=env, timeout=30)
            expected_failure = 'older frame overwrote the requested capture' if name == 'older-frame-capture' else 'saving background recaptured an older swap-buffer image'
            if should_pass:
                if run.returncode:
                    raise RuntimeError(run.stdout + run.stderr)
            elif run.returncode != 1 or expected_failure not in run.stderr:
                raise RuntimeError('Negative control did not reproduce its intended failure: ' + name + '\n' + run.stdout + run.stderr)
            print(name + ': ' + (run.stdout if should_pass else run.stderr).strip())
            results.append({'variant': name, 'exit': run.returncode, 'stdout': run.stdout,
                            'stderr': run.stderr, 'expected_failure_reproduced': not should_pass})
    if args.output:
        args.output.write_text(json.dumps({
            'result': 'PASS', 'graphics': args.graphics,
            'production_source_sha256': hashlib.sha256(source_path.read_bytes()).hexdigest(),
            'fixture_sha256': hashlib.sha256((HERE / 'test-frame-copy.cpp.in').read_bytes()).hexdigest(),
            'production_definitions': list(SIGNATURES), 'results': results,
            'limitations': 'Actual production callbacks and selection methods; MyGUI widgets/viewer are boundaries. '
                          + ('Actual OSG texture copies on Mesa/EGL. ' if args.graphics else 'Counted framebuffer boundary. ')
                          + 'Full engine appearance, installed modlist and optional FG runtime remain separate checks.',
        }, indent=2) + '\n')


if __name__ == '__main__':
    main()

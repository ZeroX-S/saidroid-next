#!/usr/bin/env python3
"""Check late pthread cleanup and automatic JNI detach in the packaged ART."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
INCLUDE = TESTS.parents[2] / 'third_party/art-standalone/libnativehelper/include'


def prepare(root, work, compat):
    lib = root / 'lib'
    exe = work / 'thread-exit'
    subprocess.run(['g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-I', INCLUDE, '-I', INCLUDE / 'nativehelper', TESTS / 'art-thread-exit.cpp',
                    '-L', lib, '-lnativehelper', compat, '-ldl', '-o', exe], check=True)
    config = (root / 'linker-config/runtime.cfg').read_text()
    installed = next(Path(line.split()[1]) for line in config.splitlines()
                     if line.startswith('libjavacore.so '))
    (work / 'config').mkdir()
    (work / 'config/runtime.cfg').write_text(config.replace(str(installed.parents[1]), str(root)))
    boot = json.loads((root / 'runtime.json').read_text())['boot_jars']
    preload = [lib / 'libsdtexture-host.so', compat, lib / 'libpthread_bio.so.0',
               lib / 'libsdstrictmath-fdlibm.so', lib / 'libsdcharacter-icu63.so',
               lib / 'linker/libdl_bio.so.0', 'libresolv.so.2']
    env = dict(os.environ, ANDROID_ROOT=str(root), ANDROID_DATA=str(work), HOME=str(work),
               ICU_DATA=str(root / 'usr/icu'), SD_BUILD_PROP=str(root / 'build.prop'),
               BIONIC_TRANSLATION_CONFIG_DIR=str(work / 'config'), SAILDROID_STRICT_LINK='1',
               LD_PRELOAD=':'.join(map(str, preload)), LD_LIBRARY_PATH=str(lib))
    opts = ['-Xnoimage-dex2oat', '-Xbootclasspath:' + ':'.join(str(root / jar) for jar in boot),
            '-Xbootclasspath-locations:' + ':'.join('/home/art/current/' + jar for jar in boot),
            '-Djava.library.path=' + str(lib)]
    return exe, opts, env


def check(root, work, compat):
    exe, opts, env = prepare(root, work, compat)
    for case in 'ABCD':
        result = subprocess.run([exe, case, *opts], cwd=work, env=env, capture_output=True,
                                text=True, errors='replace', timeout=30)
        status = result.stdout.strip()
        events = [line for line in result.stderr.splitlines() if 'SDTHREAD=' in line]
        expected = ['SDTHREAD=auto_detached|passes=4'] if case == 'C' else []
        if (result.returncode or f'ART_THREAD_EXIT=PASS|case={case}|iterations=4|' not in status or
                events != expected or 'Native thread exit' in result.stderr or
                'Runtime::Abort' in result.stderr):
            raise SystemExit(f'ART thread exit {case} failed ({result.returncode})\n'
                             f'{status}\n{result.stderr[:4096]}')
        print(*events, status, sep='\n', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime-root', type=Path, required=True)
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    root = args.runtime_root.resolve()
    with tempfile.TemporaryDirectory(prefix='sd-art-thread-') as tmp:
        check(root, Path(tmp), root / 'lib/libsdcompat.so')

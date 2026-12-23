#!/usr/bin/env python3
"""Exercise a missing symbol after a dependency is loaded, then retry the load."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--runtime-root', type=Path, required=True)
root = parser.parse_args().runtime_root.resolve()
with tempfile.TemporaryDirectory(prefix='sd-linker-') as tmp:
    work = Path(tmp)
    for name, source, libs in [
        ('dependency', 'int fixture_dependency(void) { return 1; }', []),
        ('broken', 'extern int fixture_missing(void), fixture_dependency(void);'
                   'int fixture(void) { return fixture_dependency() + fixture_missing(); }', ['-ldependency']),
    ]:
        subprocess.run(['gcc', '-shared', '-nostdlib', '-fPIC', '-Wl,--hash-style=both',
                        '-o', f'lib{name}.so', '-x', 'c', '-', '-L.', *libs],
                       input=source, text=True, cwd=work, check=True)
    probe = """
import ctypes, os
linker = ctypes.CDLL('libdl_bio.so.0', mode=ctypes.RTLD_GLOBAL)
linker.bionic_dlopen.restype = ctypes.c_void_p
linker.bionic_dlerror.restype = ctypes.c_char_p
for attempt in range(2):
    assert not linker.bionic_dlopen(os.fsencode(os.path.abspath('libbroken.so')), os.RTLD_NOW)
    error = linker.bionic_dlerror()
    assert b'fixture_missing' in error and b'libbroken.so' in error, error
"""
    env = dict(os.environ, LD_LIBRARY_PATH=str(root / 'lib/linker') + ':' + str(root / 'lib'),
               BIONIC_LD_LIBRARY_PATH=str(work), BIONIC_TRANSLATION_CONFIG_DIR=str(root / 'linker-config'),
               SAILDROID_STRICT_LINK='1')
    result = subprocess.run([sys.executable, '-c', probe], env=env, cwd=work,
                            capture_output=True, text=True, timeout=20)
    failures = [line for line in result.stderr.splitlines() if 'failed to link libbroken.so:' in line]
    if result.returncode or len(failures) != 2 or any('fixture_missing' not in line for line in failures):
        raise SystemExit(result.stdout + result.stderr)
    print('LINKER_DIAGNOSTICS=PASS|attempts=2|rollback=1')

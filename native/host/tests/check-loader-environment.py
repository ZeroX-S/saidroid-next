#!/usr/bin/env python3
"""Check component-local ELF resolution and driverless helper launch paths."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def audit(root, env):
    lib = root / 'lib'
    host = root / 'libexec/saildroid-host'
    by_name = {p.name for p in lib.iterdir() if p.is_file() and '.so' in p.name}
    audited = 0
    for binary in [host, *sorted(lib.rglob('*'))]:
        if binary.is_symlink() or not binary.is_file():
            continue
        with binary.open('rb') as f:
            if f.read(4) != b'\x7fELF':
                continue
        tags = subprocess.check_output(['readelf', '-dW', binary], text=True, env=env)
        runpath = re.findall(r'\((?:RUNPATH|RPATH)\).*?\[(.*?)\]', tags)
        needed = set(re.findall(r'\(NEEDED\).*?\[(.*?)\]', tags)) & by_name
        if binary == host:
            assert runpath == ['$ORIGIN/../lib:/home/art/lib']
        if binary.name in {'libsdcompat.so', 'libsdcamera-host.so', 'libsdtexture-host.so',
                           'libsdmediaplayer-host.so', 'libsdbridge.so', 'libdl_bio.so.0', 'libc_bio.so.0'}:
            assert runpath and runpath[0].split(':')[0] == '$ORIGIN', binary
        # WebView owns its own private environment and a separate OS closure.
        if binary.is_relative_to(lib / 'webview'):
            assert all(str(lib) != p for group in runpath for p in group.split(':'))
            continue
        child = env.copy()
        if binary.name.startswith(('libicu', 'libsdcharacter-')):
            # These OS prebuilts are normally children of libjavacore or
            # libopenjdk (inherited RPATH), or are preloaded by absolute path.
            if binary.name.startswith('libicudata'):
                audited += 1
                continue
            version = '63' if '63' in binary.name else '74'
            refs = [lib / ('libicudata.so.' + version)]
            if not binary.name.startswith('libicuuc'):
                refs.append(lib / ('libicuuc.so.' + version))
            child['LD_PRELOAD'] = ':'.join(map(str, refs))
        closure = subprocess.check_output(['ldd', binary], text=True, env=child)
        assert 'not found' not in closure, (binary, closure)
        for name in needed:
            assert str(lib / name) in child.get('LD_PRELOAD', '').split(':') or any(
                line.strip().startswith(name + ' => ') and
                Path(line.split()[2]).resolve() == (lib / name).resolve() for line in closure.splitlines()
            ), (binary, name, closure)
        audited += 1
    print(f'HOST_ELF=PASS|core={audited}|root={root}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime-root', type=Path, required=True)
    root = parser.parse_args().runtime_root.resolve()
    env = dict(os.environ)
    for key in ('LD_LIBRARY_PATH', 'LD_PRELOAD', 'BIONIC_LD_LIBRARY_PATH', 'BIONIC_TRANSLATION_CONFIG_DIR'):
        env.pop(key, None)
    audit(root, env)
    with tempfile.TemporaryDirectory(prefix='loader-env-') as work:
        exe = Path(work) / 'loader'
        subprocess.run(['gcc', '-O2', HERE / 'loader-environment.c', '-o', exe,
                        '-Wl,-rpath,' + str(root / 'lib'), '-ldl'], check=True)
        result = subprocess.run([exe, root], env=env, timeout=40, capture_output=True, text=True)
        print(result.stderr, end='')
        result.check_returncode()
        assert 'LOADER_ENV=PASS' in result.stdout and 'plugin_probe_failed' not in result.stderr
        print(result.stdout.strip().splitlines()[-1])

        def check(cmd, status, marker='', **extra):
            run = subprocess.run([root / cmd[0], *cmd[1:]], env={**env, **extra},
                                 timeout=10, capture_output=True, text=True)
            out = run.stdout + run.stderr
            assert run.returncode == status and marker in out and 'error while loading' not in out, (cmd, out)

        check(['bin/getprop', 'ro.build.version.sdk'], 0, '28')
        view = dict(uid=os.getuid(), caller='fixture', packages={'fixture': {'system': False}})
        check(['bin/pm', 'list', 'packages'], 0, 'package:fixture', SAILDROID_PM_PARTS='1',
              SAILDROID_PACKAGE='fixture', SAILDROID_PM_VIEW_0=json.dumps(view))
        # Stop at argument, user or driver validation. No real hardware, bus,
        # session or zygote is started by this regression.
        check(['libexec/sdcamera-helper', '--fd', '-1'], 64)
        check(['libexec/saildroid-binder-broker'], 12, 'SDBINDER=device_invalid',
              SAILDROID_BINDER_DEVICE=work + '/absent')
        check(['libexec/sdwebviewd', '-platform', 'offscreen'], 2)
        for role in ('--session', '--zygote'):
            check(['libexec/saildroid-host', role], 0, 'libnativehelper.so', LD_TRACE_LOADED_OBJECTS='1')
        check(['libexec/saildroid-permission-broker'], 0, 'libQt5Core', LD_TRACE_LOADED_OBJECTS='1')
        web = json.loads((root / 'libexec/webview-host-env.json').read_text())['values']
        assert web['LD_LIBRARY_PATH'] == '${SD_COMPONENT}/lib/webview'
        print('HOST_HELPERS=PASS|commands=getprop,pm|entry=camera,binder,webview|loader=session,zygote,permissions')


if __name__ == '__main__':
    main()

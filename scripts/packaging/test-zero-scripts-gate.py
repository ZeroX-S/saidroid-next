#!/usr/bin/env python3
"""Verify zero-runtime-script packaging gate and native RPM -p trigger policies."""
from pathlib import Path
import sys
import tempfile

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'scripts/packaging'))
import rpm_policy


def main():
    # 1. Native RPM -p ELF triggers must not reference /bin/sh or python
    scripts = rpm_policy.rpm_install_scripts('0.5.0-test')
    assert set(scripts.keys()) == {'posttrans', 'preuninstall'}, scripts
    for name, (prog, body) in scripts.items():
        assert prog.startswith('/opt/saildroid/releases/0.5.0-test/bin/'), (name, prog)
        assert body == '', (name, body)
        assert '/bin/sh' not in prog and 'python' not in prog.lower()

    rt_meta = {
        'rpm_activation': {
            'schema': 'saildroid-rpm-activation-v1',
            'mode': 'posttrans',
            'release_id': '0.5.0-test',
        }
    }
    mock_rpm_scripts = (
        'preuninstall program: /opt/saildroid/releases/0.5.0-test/bin/saildroid-rpm-preun --rpm-preun\n'
        'posttrans program: /opt/saildroid/releases/0.5.0-test/bin/saildroid-setup --rpm-posttrans\n'
    )
    rpm_policy.check_rpm_scripts(rt_meta, '0.5.0-test', mock_rpm_scripts)
    try:
        rpm_policy.check_rpm_scripts(
            rt_meta, '0.5.0-test',
            'posttrans scriptlet (using /bin/sh):\necho forbidden\n'
        )
        raise AssertionError('Expected shell scriptlet to be rejected')
    except RuntimeError as err:
        assert 'Forbidden shell/scriptlet' in str(err), err

    # 2. Audit clean ELF staging tree -> PASS
    with tempfile.TemporaryDirectory(prefix='sd-zero-script-') as td:
        root = Path(td)
        for rel in (
            'bin/saildroid-setup',
            'bin/saildroidctl',
            'bin/saildroid-permissions',
            'libexec/saildroid-binder-setup',
            'compiler/bin/dex2oat',
        ):
            p = root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(b'\x7fELF\x02\x01\x01\x00' + b'\x00' * 32)
        (root / 'runtime.json').write_text('{"api": 28}\n', encoding='utf-8')
        files = {
            'bin/saildroid-setup': {},
            'bin/saildroidctl': {},
            'bin/saildroid-permissions': {},
            'libexec/saildroid-binder-setup': {},
            'compiler/bin/dex2oat': {},
            'runtime.json': {},
        }
        assert rpm_policy.audit_zero_scripts(root, files, rpm_requires=['libc.so.6()(64bit)'])

        # 3. Reject shebang script
        bad_sh = root / 'bin/bad-helper'
        bad_sh.write_text('#!/bin/sh\necho nope\n', encoding='utf-8')
        try:
            rpm_policy.audit_zero_scripts(root, {**files, 'bin/bad-helper': {}})
            raise AssertionError('Expected shebang script to fail zero-script gate')
        except ValueError as err:
            assert 'shebang-script:bin/bad-helper' in str(err), err

        # 4. Reject .py and .qml files
        for bad_rel in ('bin/helper.py', 'libexec/webview-engine.qml', 'share/permissions/Prompt.qml'):
            bp = root / bad_rel
            bp.parent.mkdir(parents=True, exist_ok=True)
            bp.write_text('import QtQuick 2.2\n', encoding='utf-8')
            try:
                rpm_policy.audit_zero_scripts(root, {**files, bad_rel: {}})
                raise AssertionError(f'Expected {bad_rel} to fail zero-script gate')
            except ValueError as err:
                assert f'forbidden-suffix:{bad_rel}' in str(err), err

        # 5. Reject /usr/bin/python3 and /bin/sh in RPM Requires
        for bad_req in ('/usr/bin/python3', '/bin/sh', 'python3 >= 3.9'):
            try:
                rpm_policy.audit_zero_scripts(root, files, rpm_requires=['libc.so.6()(64bit)', bad_req])
                raise AssertionError(f'Expected {bad_req} to fail zero-script gate')
            except ValueError as err:
                assert 'forbidden-rpm-require' in str(err), err

    print('ZERO_SCRIPTS_GATE=PASS|native_rpm_p=ok|elf_only=ok|no_python_sh_qml=ok')


if __name__ == '__main__':
    main()

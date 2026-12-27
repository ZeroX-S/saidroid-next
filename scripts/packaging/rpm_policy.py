#!/usr/bin/env python3
"""Build-only RPM activation policy and zero-runtime-script packaging gate.

Never shipped into the device runtime RPM. Enforces that deployed SailDroid
runtime packages contain 100% compiled native ELF binaries (plus Android DEX/APK
and static data/config assets) with zero Python/Shell/QML runtime scripts.
"""
from pathlib import Path
import re

SUPPORTED_APIS = (28, 33, 35)
FORBIDDEN_SUFFIXES = ('.py', '.pyc', '.pyo', '.sh', '.bash', '.zsh', '.pl', '.rb', '.lua', '.qml')
FORBIDDEN_REQUIRES = {'/usr/bin/python3', 'python3', 'python3-base', '/bin/sh', '/usr/bin/sh', '/bin/bash'}
ELF_REQUIRED_PREFIXES = ('bin/', 'libexec/', 'compiler/bin/')


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def native_bootstrap_capability(runtime):
    bootstrap = runtime.get('native_bootstrap')
    if bootstrap is None:
        return 'cap_sys_resource=ep'
    require(isinstance(bootstrap, dict)
            and bootstrap.get('schema') == 'saildroid-native-bootstrap-v1'
            and set(bootstrap) == {'schema', 'capabilities'}
            and bootstrap['capabilities'] in (
                'cap_sys_resource=ep',
                'cap_dac_override,cap_sys_resource=ep',
                'cap_dac_override,cap_sys_admin,cap_sys_resource=ep',
                'cap_chown,cap_dac_override,cap_sys_admin,cap_sys_resource=ep',
            ),
            'Unsupported native bootstrap capability policy')
    return bootstrap['capabilities']


def rpm_activation_enabled(runtime, release_id):
    activation = runtime.get('rpm_activation')
    if activation is None:
        return False
    require(activation == dict(schema='saildroid-rpm-activation-v1', mode='posttrans', release_id=release_id),
            'Unsupported RPM activation policy')
    return True


def rpm_install_scripts(release_id, root_prefix='/opt/saildroid/releases'):
    """Return RPM 4.18/4.19 native `-p "<ELF> <flag>"` hooks (empty bodies, zero /bin/sh)."""
    release = root_prefix.rstrip('/') + '/' + release_id
    return {
        'posttrans': (release + '/bin/saildroid-setup --rpm-posttrans', ''),
        'preuninstall': (release + '/bin/saildroid-rpm-preun --rpm-preun', ''),
    }


def check_rpm_scripts(runtime, release_id, scripts, root_prefix='/opt/saildroid/releases'):
    expected = rpm_install_scripts(release_id, root_prefix) if rpm_activation_enabled(runtime, release_id) else {}
    actual = {}
    for raw_line in scripts.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        m_prog = re.fullmatch(r'([a-z]+) program: (.+)', line)
        if m_prog:
            name, prog = m_prog.group(1), m_prog.group(2).strip()
            require(name not in actual, 'Duplicate RPM program hook: ' + name)
            require('/bin/sh' not in prog and 'python' not in prog.lower(),
                    f'Forbidden script interpreter in RPM program hook {name}: {prog}')
            actual[name] = (prog, '')
            continue
        raise RuntimeError(f'Forbidden shell/scriptlet line in zero-script RPM: {line}')
    require(actual == expected,
            f'RPM native scriptlets differ from policy: actual={actual} expected={expected}')


def audit_zero_scripts(root: Path, expected_files: dict, rpm_requires=None):
    """Hard gate: reject any script file, shebang, QML file, or script interpreter dep."""
    root = Path(root).resolve()
    violations = []
    for relative in sorted(expected_files):
        low = relative.lower()
        if any(low.endswith(sfx) for sfx in FORBIDDEN_SUFFIXES):
            violations.append(f'forbidden-suffix:{relative}')
            continue
        fp = root / relative
        with fp.open('rb') as stream:
            head = stream.read(16)
        if head.startswith(b'#!'):
            violations.append(f'shebang-script:{relative}')
        if relative.startswith(ELF_REQUIRED_PREFIXES) and not relative.endswith('.json'):
            if not head.startswith(b'\x7fELF'):
                violations.append(f'non-elf-executable:{relative}')
    if rpm_requires is not None:
        for req in rpm_requires:
            token = req.strip().split()[0] if req.strip() else ''
            if token in FORBIDDEN_REQUIRES or token.startswith('/usr/bin/python'):
                violations.append(f'forbidden-rpm-require:{req.strip()}')
    if violations:
        raise ValueError('Zero-script runtime gate failed: ' + ', '.join(violations))
    return True

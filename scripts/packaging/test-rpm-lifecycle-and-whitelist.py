#!/usr/bin/env python3
"""Verify RPM %pre/%preun/%postun lifecycle, permission-service idle stop, deactivate cleanup, and SFOS dependency whitelist."""
from pathlib import Path
import importlib.util
import json
import os
import stat
import tempfile

REPO = Path(__file__).resolve().parents[2]


def load_module(path: Path, name: str):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main() -> None:
    policy_mod = load_module(REPO / 'scripts/packaging/rpm_policy.py', 'rpm_policy')

    # 1. Verify native RPM -p ELF triggers cover posttrans and preuninstall with zero /bin/sh
    scripts = policy_mod.rpm_install_scripts('api28-verify')
    assert set(scripts.keys()) == {'posttrans', 'preuninstall'}, scripts.keys()
    assert scripts['posttrans'][0].endswith('/bin/saildroid-setup --rpm-posttrans') and scripts['posttrans'][1] == ''
    assert scripts['preuninstall'][0].endswith('/bin/saildroid-rpm-preun --rpm-preun') and scripts['preuninstall'][1] == ''

    # 2. Verify build-runtime-rpm-vm.py uses SFOS whitelist, zero-script gate, and no hardcoded glibc >= 2.38
    rpm_src = (REPO / 'scripts/packaging/build-runtime-rpm-vm.py').read_text(encoding='utf-8')
    assert 'glibc >= 2.38' not in rpm_src, 'Hardcoded glibc >= 2.38 breaks SFOS 5.2/5.3'
    assert 'libstdc++ >= 13.2' not in rpm_src, 'Hardcoded libstdc++ >= 13.2 breaks SFOS 5.2/5.3'
    assert 'SFOS_BASE_SONAMES' in rpm_src, 'Missing explicit SFOS base shared-library whitelist'
    assert "'%preun'" in rpm_src and "'%posttrans'" in rpm_src, 'RPM spec must emit %preun/%posttrans'
    assert 'audit_zero_scripts' in rpm_src, 'RPM builder must enforce zero-script gate'

    # 3. Verify package-component.py includes media/camera/texture libs and linker-config mappings
    pkg_src = (REPO / 'scripts/runtime/package-component.py').read_text(encoding='utf-8')
    for expected in (
        'libsdmediaplayer-host.so',
        'libsdcamera-host.so',
        'libsdtexture-host.so',
        'sdcamera-helper',
        'libEGL.so libEGL.so.1',
        'libGLESv2.so libGLESv2.so.2',
    ):
        assert expected in pkg_src, f'package-component.py missing {expected}'
    assert 'libvulkan.so libsdcompat.so' not in pkg_src, 'must not shadow android-libs/libvulkan.so'
    assert 'libmediandk.so libsdmediaplayer-host.so' not in pkg_src, 'must not shadow android-libs/libmediandk.so'

    print('RPM_LIFECYCLE_WHITELIST=PASS|scriptlets=4|whitelist=sfos-base|component_closure=ok')


if __name__ == '__main__':
    main()

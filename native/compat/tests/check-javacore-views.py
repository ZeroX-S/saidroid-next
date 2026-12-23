#!/usr/bin/env python3
"""Exercise the release Linux JNI, SdRuntime and Bionic in an isolated API28 ART VM."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
REPO = TESTS.parents[2]


def fixtures(work):
    for parent in ('list-root', 'app-files'):
        for name in ('android', 'init-halium.rc', 'visible'):
            (work / parent / name).mkdir(parents=True)
    (work / 'binderfs').mkdir()
    for name in ('binder', 'hwbinder', 'vndbinder'):
        (work / 'binderfs' / name).touch()
    proc = work / 'proc/self'
    proc.mkdir(parents=True)
    maps = ('1000-2000 r--p 00000000 00:00 0 /memfd:saildroid-host-only (deleted)\n'
            '3000-4000 r--p 00000000 00:00 0 /guest\n'
            '4000-5000 r--p 00000000 00:00 0 /opt/saildroid/releases/fixture/system/fonts/test.ttf\n'
            '5000-6000 r--p 00000000 00:00 0 /opt/saildroid/releases/fixture/usr/icu/test.dat (deleted)\n'
            '6000-7000 r-xp 00000000 00:00 8 /opt/saildroid/releases/fixture/lib/libsdwindow.so\n'
            '7000-8000 rw-p 00001000 00:00 8 /opt/saildroid/releases/fixture/lib/libsdwindow.so\n')
    (proc / 'maps').write_text(maps)
    (proc / 'smaps').write_text(maps.replace('\n', '\nSize: 4 kB\n'))
    (proc / 'cgroup').write_text('0::/user.slice/host-only\n')
    (work / 'proc/misc').write_text('  1 kvm\n  2 fixture\n')
    (work / 'proc/filesystems').write_text('nodev\toverlay\n\text4\nnodev\tproc\n')
    (work / 'proc/cpuinfo').write_text('processor\t: 0\n')
    (work / 'machine').write_text('Fixture Machine\n')
    (work / 'temperature').write_text('240\n')
    (work / 'temperature-link').symlink_to('temperature')
    (proc / 'mounts').write_text('proc /proc proc rw 0 0\nhost-only /proc/sys/kernel/version tmpfs ro 0 0\n')
    (proc / 'mountinfo').write_text('9 1 0:1 / /proc rw - proc proc rw\n'
                                     '10 9 0:2 /host-only /proc/sys/kernel/version ro - tmpfs tmpfs ro\n')
    kernel = work / 'proc/sys/kernel'
    kernel.mkdir(parents=True)
    (kernel / 'osrelease').write_text('4.9.124\n')
    (kernel / 'version').write_text('#7 SMP PREEMPT\n')
    (kernel / 'hostname').write_text('fixture-node\n')
    (work / 'proc/version').write_text('Linux version 4.9.124 (fixture) #7 SMP PREEMPT\n')


def exercise(args, work):
    root = args.runtime_root.resolve()
    lib = root / 'lib'
    out = args.native.resolve()
    core = out / 'libjavacore.so'
    inputs = args.inputs.resolve()
    framework = inputs / 'android-all-9-robolectric-4913185-2.jar'
    include = REPO / 'third_party/art-standalone/libnativehelper/include'
    exe = work / 'vm'
    subprocess.run(['g++', '-std=c++17', '-O2', '-rdynamic', '-I', include,
                    '-I', include / 'nativehelper', TESTS / 'javacore-views.cpp',
                    '-L', lib, f'-Wl,-rpath,{lib}:{out}', '-lnativehelper', out / 'libsdcompat.so', '-ldl', '-o', exe], check=True)
    subprocess.run(['javac', '--release', '8', '-Xlint:-options', '-cp', framework, '-d', work,
                    TESTS / 'JavacoreViews.java'], check=True)
    dex = work / 'test.jar'
    subprocess.run(['java', '-cp', inputs / 'r8-8.3.37.jar', 'com.android.tools.r8.D8',
                    '--release', '--min-api', '28', '--lib', framework, '--output', dex,
                    work / 'JavacoreViews.class'], check=True)
    fixtures(work)
    config = (root / 'linker-config/runtime.cfg').read_text()
    installed = next(Path(row.split()[1]) for row in config.splitlines()
                     if row.startswith('libjavacore.so '))
    # An extracted RPM still has the installation prefix inside its path.
    # Relocate the tree first so the override never gets that prefix twice.
    prefix = installed.parents[1]
    config = config.replace(str(prefix), str(root))
    config = config.replace(str(root / installed.relative_to(prefix)), str(core))
    (work / 'config').mkdir()
    (work / 'config/runtime.cfg').write_text(config)
    boot = json.loads((root / 'runtime.json').read_text())['boot_jars']
    preload = [lib / 'libsdtexture-host.so', out / 'libsdcompat.so',
               lib / 'libpthread_bio.so.0', lib / 'libsdstrictmath-fdlibm.so',
               lib / 'libicudata.so.63', lib / 'libicuuc.so.63', lib / 'libsdcharacter-icu63.so', lib / 'linker/libdl_bio.so.0', 'libresolv.so.2']
    # The clean build of libjavacore runs outside the component directory.
    if out != lib:
        preload.insert(-2, lib / 'libicui18n.so.63')
    cases = [('cold', '6.9.5-port-hadk'), ('late', '4.9.124'),
             ('cold', '4.14.180-port-hadk'), ('late', '7.2.8'),
             ('manager', '7.2.8'), ('disabled', '6.9.5-port-hadk')]
    locales = [
        ('zh_CN.utf8', '', '', [], 'zh_CN'),
        ('ja_JP.UTF-8', '', '', [], 'ja_JP'),
        ('C', '', '', [], 'en_US'),
        ('de_DE', 'fr-FR@variant', 'es_ES.UTF-8', [], 'es_ES'),
        ('de_DE', 'fr-FR@variant', '', ['-Duser.language=it'], 'it_FR'),
        ('en_GB', '', '', ['-Duser.region=CA'], 'en_CA'),
    ]
    for (role, release), (lang, messages, all_locale, options, locale) in zip(cases, locales, strict=True):
        package = 'org.saildroid.manager' if role == 'manager' else 'fixture'
        data = work / (role + release)
        data.mkdir()
        env = dict(os.environ, ANDROID_ROOT=str(root), ANDROID_DATA=str(data), HOME=str(data),
                   ICU_DATA=str(root / 'usr/icu'), SD_BUILD_PROP=str(root / 'build.prop'),
                   BIONIC_TRANSLATION_CONFIG_DIR=str(work / 'config'), SAILDROID_STRICT_LINK='1',
                   SAILDROID_PACKAGE=package, TEST_KERNEL=release, EXTERNAL_STORAGE='/dev/shm',
                   SAILDROID_DISABLE_PATH_SANDBOX=str(int(role == 'disabled')),
                   LD_PRELOAD=':'.join(map(str, preload)),
                   MESA_LOADER_DRIVER_OVERRIDE='fixture', TEST_ROLE=role, TEST_JAVACORE=str(core),
                   LANG=lang, LC_MESSAGES=messages, LC_ALL=all_locale, TEST_LOCALE=locale)
        env.pop('LD_LIBRARY_PATH', None)
        if role == 'late':
            env['LD_LIBRARY_PATH'] = f'{lib}/:/home/art/lib:/home/art/current/lib:{lib}'
        cmd = [exe, *options, '-Xnoimage-dex2oat', '-Xbootclasspath:' + ':'.join(str(root / j) for j in boot),
               '-Xbootclasspath-locations:' + ':'.join('/home/art/current/' + j for j in boot),
               '-Dtest.boot.jar=' + str(root / boot[0]), '-Dsaidroid.package=' + package,
               '-Dsaidroid.bridge.library=' + str(out / 'libsdbridge.so'),
               f'-Djava.library.path={out}:{lib}', '-cp', f'{dex}:{args.runtime_jar.resolve()}']
        result = subprocess.run(cmd, cwd=work, env=env, capture_output=True, timeout=40)
        status = result.stdout.decode(errors='replace').strip()
        expected = '4.9.124' if release == '4.9.124' else '4.14.180'
        if result.returncode or f'JAVACORE_VIEWS=PASS|role={role}|release={expected}' not in status:
            print(result.stderr.decode(errors='replace'))
            raise SystemExit(f'ART test {role} failed ({result.returncode}): {status}')
        print(f'{status}|LANG={lang}|locale={locale}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime-root', type=Path, required=True)
    parser.add_argument('--native', type=Path, required=True)
    parser.add_argument('--runtime-jar', type=Path, required=True)
    parser.add_argument('--inputs', type=Path, default=REPO / 'build/inputs')
    with tempfile.TemporaryDirectory(prefix='sd-javacore-views-') as tmp:
        exercise(parser.parse_args(), Path(tmp))

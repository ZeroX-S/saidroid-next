#!/usr/bin/env python3
"""Build the pinned translator patch and exercise real guest relocations and user notifications."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import shutil
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[3]
TESTS = Path(__file__).resolve().parent
SYMBOLS = (
    'mmap mmap64 mprotect munmap mremap open openat read write close stat fstat '
    'statfs statfs64 statvfs statvfs64 lstat access readlink readlinkat uname syscall dlopen dlsym pthread_create '
    'clock_gettime gettimeofday sysconf prctl ioctl execve posix_spawn posix_spawnp '
    'opendir fdopendir closedir readdir readdir64 readdir_r readdir64_r scandir scandir64'
).split()

FRAMEWORK = {
    'framework.jar': 'framework28-classes.jar',
    'ext.jar': 'framework28-classes2.jar',
    'core-oj.jar': 'core-oj.jar',
    'core-libart.jar': 'core-libart-hostdex.jar',
    'bouncycastle.jar': 'bouncycastle-hostdex.jar',
    'okhttp.jar': 'okhttp-hostdex.jar',
    'apache-xml.jar': 'apache-xml-hostdex.jar',
    'core-junit.jar': 'core-junit-hostdex.jar',
}


def make_framework(root: Path):
    dex = root / 'java/dex/art'
    dex.mkdir(parents=True)
    for name, source in FRAMEWORK.items():
        (dex / source).write_text(name)
    (dex / 'core-oj-hostdex.jar').write_text('lower priority')
    fw = root / 'system/framework'
    fw.mkdir(parents=True)
    (fw / 'framework-res.apk').write_text('framework-res.apk')


def check_modern_views(work, isolate, test):
    tree = work / 'modern'
    for name in ('lib', 'lib64', 'proc', 'runtime', 'dev/block', 'dev/sailfish', 'android',
                 'apex', 'linkerconfig', 'vendor_dlkm', 'system_ext', 'system/apex', 'system/system_ext',
                 'vendor/odm_dlkm', 'vendor/vm-system', 'storage/emulated/0', 'run/fixture/binderfs',
                 'home/art/runtime/binder', 'app-files', 'sys/class/power_supply'):
        (tree / name).mkdir(parents=True)
    for name in ('init-halium.rc', 'qemu.rc', 'tools-debug', 'dev/sda1', 'dev/.magisk',
                 'system/visible', 'vendor/sku_build.prop', 'vendor/visible',
                 'app-files/sku_build.prop', 'app-files/apex', 'app-files/sailfish', 'app-files/sda1'):
        (tree / name).touch()
    (tree / 'system-alias').symlink_to('/system')
    for name in ('binder', 'hwbinder', 'vndbinder'):
        target = 'run/fixture/binderfs/' + name
        os.mknod(tree / target, stat.S_IFCHR | 0o600, os.makedev(1, 3))
        (tree / 'dev' / name).symlink_to('/' + target)
    os.mknod(tree / 'home/art/runtime/binder/binder', stat.S_IFCHR | 0o600, os.makedev(1, 5))
    for name in ('dm-0', 'dm-1', 'dm-2', 'dm-123', 'dm-1x', 'dm-'):
        os.mknod(tree / 'dev' / name, stat.S_IFBLK | 0o600, os.makedev(252, int(name[3:]) if name[3:].isdigit() else 1))
    os.mknod(tree / 'dev/block/dm-1', stat.S_IFBLK | 0o600, os.makedev(254, 9))
    (tree / 'dev/block/dm-2').touch()  # Never replace a real guest entry.
    (tree / 'dev/dm-3').touch()
    (tree / 'misc').write_text(' 11 fixture\n 12 anbox-binder\n 13 anbox-hwbinder\n 14 anbox-vndbinder\n')
    omit = 'overlay btrfs nfs nfs4 rpc_pipefs hugetlbfs mqueue autofs binder cifs smb3 9p virtiofs ceph xfs jfs reiserfs'
    (tree / 'filesystems').write_text('nodev\tproc\n\text4\nnodev\tnfs_extra\n' +
                                     ''.join('nodev\t' + fs + '\n' for fs in omit.split()))
    (tree / 'mounts').write_text('overlay / overlay rw,lowerdir=/host 0 0\nproc /proc proc rw 0 0\n'
                                 'disk /proc/filesystems ext4 ro 0 0\n')
    (tree / 'mountinfo').write_text('11 1 0:7 / / rw - overlay overlay rw,lowerdir=/host\n'
                                    '1 9000 0:18 / /proc rw shared:12 - proc proc rw\n'
                                    '2 9900 0:19 / /dev/pts rw - devpts devpts rw\n'
                                    '3 9999 0:20 / /sys rw - sysfs sysfs rw\n'
                                    '4 9987 0:21 / /sys/child ro - tmpfs tmpfs ro\n'
                                    '5 4 0:22 / /sys/child/nested ro - tmpfs tmpfs ro\n'
                                    '13 12 0:9 / /proc/filesystems ro - ext4 disk ro\n')
    (tree / 'cgroup').write_text('0::/\n')
    (tree / 'status').touch()
    shutil.copyfile(work / 'guest-raw.bin', tree / 'runtime/guest-raw.bin')
    for forced in ('0', '1'):
        env = dict(os.environ, SAILDROID_FORCE_SIGSYS_INLINE_TRAP=forced)
        subprocess.run([*isolate, test, tree, forced, 'modern'], check=True, timeout=20, env=env)


def check_system_views(work: Path, compat: Path):
    # The main contracts also run on CI hosts that disable user namespaces.
    isolate = ['unshare', '--user', '--map-root-user', '--mount']
    if not shutil.which('unshare') or subprocess.call([*isolate, 'true']):
        print('SYSTEM_VIEWS=UNAVAILABLE|reason=userns')
        return
    test = work / 'system-views'
    subprocess.run(['gcc', '-O2', '-Wall', '-Werror', TESTS / 'system-views.c',
                    '-c', '-o', work / 'views.o'], check=True)
    subprocess.run(['g++', '-std=c++17', '-O2', '-Wall', '-Werror',
                    TESTS / 'system-views-policy.cpp', TESTS / 'modern-views.cpp', work / 'views.o',
                    compat.resolve(), f'-Wl,-rpath,{compat.resolve().parent}', '-o', test], check=True)
    # Map the same position-independent syscall stub into the SIGSYS guest arena.
    subprocess.run(['gcc', '-c', TESTS / 'guest-raw.S', '-o', work / 'guest-raw.o'], check=True)
    subprocess.run(['objcopy', '-O', 'binary', '-j', '.text', work / 'guest-raw.o',
                    work / 'guest-raw.bin'], check=True)

    # Give the host executable and the guest two incompatible implementations
    # of the same SONAME. Check real dynamic linkage as well as the environment.
    for variant, result in [('host', 0), ('guest', 1)]:
        dest = work / variant
        dest.mkdir()
        subprocess.run(['gcc', '-shared', '-fPIC', '-x', 'c', '-', '-o', dest / 'libsample.so'],
                       input=f'int sample(void) {{return {result};}}', text=True, check=True)
    tool = work / 'fixture-tool'
    subprocess.run(['gcc', '-x', 'c', '-', '-L', work / 'host', '-lsample',
                    '-Wl,-rpath,/system/lib64', '-o', tool], text=True, check=True, input='''
#include <stdlib.h>
#include <fcntl.h>
extern int sample(void);
int main(void) {
    if (open("/linkerconfig/ld.config.txt", O_RDONLY) < 0) return 2;
    if (open("/apex/runtime/lib64/data", O_RDONLY) < 0) return 3;
    if (open("/system/system_ext/lib64/data", O_RDONLY) < 0) return 4;
    return !getenv("CHECK") || getenv("LD_PRELOAD") || getenv("LD_LIBRARY_PATH") ||
           getenv("BIONIC_LD_LIBRARY_PATH") || sample();
}
''')
    keep = ' 11 sample\n 12 ashmem_extra\n'
    for layout, node, registered in [('partial', False, ''), ('minimal', True, ''),
                                     ('complete', True, ' 47 ashmem\n'), ('absent', False, ' 47 ashmem\n')]:
        tree = work / layout
        runtime = tree / 'runtime'
        make_framework(runtime)
        for name in ('runtime/mntroot', 'runtime/bin', 'bin', 'lib', 'lib64', 'proc', 'dev'):
            (tree / name).mkdir(parents=True)
        (tree / 'misc').write_text(keep + ('' if layout == 'partial' else ' 50 kvm\n 60 anbox-binder\n') + registered)
        (tree / 'filesystems').write_text('nodev\toverlay\n\text4\nnodev\tproc\n')
        if node:
            (tree / 'dev/ashmem').touch()
        (tree / 'bin/sh').write_text('shell')
        (tree / 'bin/sh').chmod(0o755)
        for name in ('pm', 'touch', 'getprop'):
            cmd = runtime / 'bin' / name
            cmd.write_text('private')
            cmd.chmod(0o755)
        if layout != 'absent':
            system = tree / 'android/system'
            (system / 'bin').mkdir(parents=True)
            (tree / 'system').symlink_to('/android/system')
            (tree / 'apex/runtime/lib64').mkdir(parents=True)
            (tree / 'apex/runtime/lib64/data').touch()
            (system / 'system_ext/lib64').mkdir(parents=True)
            (system / 'system_ext/lib64/data').touch()
            (tree / 'linkerconfig').mkdir()
            (tree / 'linkerconfig/ld.config.txt').touch()
            for name in ('pm', 'touch', 'getprop', 'sh'):
                (system / 'bin' / name).write_text('host')
            shutil.copy2(tool, system / 'bin/fixture-tool')
            shutil.copytree(work / 'host', system / 'lib64')
            shutil.copytree(work / 'guest', runtime / 'android-libs')
            (tree / 'alias').symlink_to('/runtime/android-libs')
            if layout == 'minimal':
                (runtime / 'bin/pm').chmod(0o777)
                (runtime / 'bin/touch').unlink()
                (runtime / 'bin/touch').symlink_to('getprop')
            else:
                fw = system / 'framework'
                (fw / 'sub').mkdir(parents=True)
                (fw / 'sub/kept').write_text('host')
                (fw / 'extra.jar').write_text('host')
                (fw / 'ext.jar').write_text('host')
                if layout == 'complete':
                    (fw / 'framework.jar').write_text('host')
                    (system / 'app').mkdir()
                    (system / 'app/kept').write_text('host')
        expected = keep + ((registered or ' 59 ashmem\n') if node or int(os.uname().release.split('.')[0]) >= 5 else '')
        subprocess.run([*isolate, test, tree, layout, expected], check=True, timeout=15)

    for layout, linked_system, linked_vendor in [('direct', False, False), ('linked-system', True, False),
                                                 ('linked-both', True, True), ('linked-vendor', False, True)]:
        tree = work / layout
        runtime = tree / 'runtime'
        for name in ('runtime/mntroot', 'runtime/bin', 'bin', 'lib', 'lib64', 'proc',
                     'dev', 'system', 'vendor-ro', 'mnt', 'firmware',
                     'home/art/data/shared'):
            (tree / name).mkdir(parents=True)
        (tree / 'misc').write_text(' 11 sample\n')
        os.mknod(tree / 'dev/binder', stat.S_IFCHR | 0o600, os.makedev(1, 3))
        (tree / 'home/art/runtime/binder').mkdir(parents=True)
        os.mknod(tree / 'home/art/runtime/binder/hwbinder', stat.S_IFCHR | 0o600, os.makedev(1, 5))
        (tree / 'dev/hwbinder').symlink_to('binder')
        if linked_system:
            (tree / 'android/system/bin').mkdir(parents=True)
            (tree / 'android/system/bin/tool').write_text('host')
            (tree / 'system').rmdir()
            (tree / 'system').symlink_to('/android/system')
        else:
            (tree / 'sdcard').symlink_to('/storage/self/primary')
        system = tree / ('android/system' if linked_system else 'system')
        (system / 'vendor').symlink_to('/vendor')
        (system / 'build.prop').write_text('host')
        vendor = tree / ('android/vendor' if linked_vendor else 'vendor')
        vendor.mkdir(parents=True)
        if linked_vendor:
            (tree / 'vendor').symlink_to('/android/vendor')
        (vendor / 'build.prop').write_text('host')
        (vendor / 'build.prop').chmod(0o600)
        for name in ('sku_build.prop', 'sku.build.prop', 'sku_build.prop.bak', 'sku-build.prop'):
            (vendor / name).write_text('host')
        (vendor / 'dir_build.prop').mkdir()
        (vendor / 'dir_build.prop/sku_build.prop').write_text('retained')
        for partition in (system / 'system_ext', system / 'product', vendor / 'odm'):
            (partition / 'etc').mkdir(parents=True)
            (partition / 'etc/build.prop').write_text('host')
        (tree / 'system_ext').symlink_to('/system/system_ext')
        (tree / 'product').symlink_to('/system/product')
        (tree / 'odm').symlink_to('/vendor/odm')
        for subdir in ('lib64', 'system_ext/lib64', 'apex/runtime/lib64'):
            (system / subdir).mkdir(parents=True)
            (system / subdir / 'fixture').write_text('driver')
        (tree / 'apex').symlink_to('/system/apex')
        (vendor / 'config').write_text('retained')
        (vendor / 'alias').symlink_to('config')
        for subdir in ('lib64', 'egl'):
            (vendor / subdir).mkdir()
            (vendor / subdir / 'fixture').write_text('driver')
        (runtime / 'build.prop').write_text('guest')
        prepared = tree / 'opt/saildroid/device-props'
        prepared.mkdir(parents=True)
        (prepared / 'vendor-build.prop').write_text('guest-vendor')
        (prepared / 'vendor-build.prop').chmod(0o644)
        if linked_system:
            (prepared / 'system-build.prop').write_text('guest-system')
        if layout == 'direct':
            for d in ('data/vendor', 'data/vendor_de', 'data/host-private',
                      'home/art/apps/fixture.own/data', 'home/art/apps/fixture.peer/data',
                      'home/art/apps/.invalid/data', 'home/art/apps/fixture.empty'):
                (tree / d).mkdir(parents=True)
            (tree / 'home/art/apps/fixture.link').symlink_to('fixture.own')
            (tree / 'home/art/apps/fixture.empty/data').symlink_to('../fixture.peer/data')
            key = tree / 'home/art/apps/fixture.own/data/key'
            key.write_text('original')
            original = key.stat()
            shutil.copyfile(work / 'guest-raw.bin', runtime / 'guest-raw.bin')
            for role in ('--package', '--session', '--zygote', '--manager'):
                for forced in (('0', '1') if role in ('--package', '--session') else ('0',)):
                    env = dict(os.environ, SAILDROID_FORCE_SIGSYS_INLINE_TRAP=forced)
                    subprocess.run([*isolate, test, tree, role, 'data'], check=True, timeout=15, env=env)
                    assert not (key.parent / 'files').exists()
                assert key.stat().st_ino == original.st_ino and key.read_text() == 'original'
                assert key.stat().st_ctime_ns == original.st_ctime_ns
                assert (tree / 'data/host-private').is_dir() and not (tree / 'data/user').exists()
        subprocess.run([*isolate, test, tree, layout, 'storage'], check=True, timeout=15)
        assert (system / 'build.prop').read_text() == (vendor / 'build.prop').read_text() == 'host'
        assert (vendor / 'sku_build.prop').read_text() == (vendor / 'sku.build.prop').read_text() == 'host'
        assert stat.S_IMODE((vendor / 'build.prop').stat().st_mode) == 0o600
    check_modern_views(work, isolate, test)


def clean_build(work: Path) -> Path:
    sources = json.loads((REPO / 'third-party-sources.json').read_text())
    dep = next(d for d in sources['dependencies'] if d['path'] == 'third_party/bionic_translation')
    patch = REPO / dep['patch']
    assert hashlib.sha256(patch.read_bytes()).hexdigest() == dep['patch_sha256']
    source = work / dep['path']
    source.mkdir(parents=True)
    checkout = REPO / dep['path']
    archive = subprocess.check_output(['git', '-C', checkout, 'archive', dep['revision']])
    subprocess.run(['tar', '-xf', '-'], input=archive, cwd=source, check=True)
    for flags in (['--check'], []):
        subprocess.run(['git', 'apply', *flags, patch], cwd=source, check=True)
    for path in source.rglob('*'):
        if path.is_file():
            rel = path.relative_to(source)
            assert path.read_bytes() == (checkout / rel).read_bytes(), rel
    builder = work / 'scripts/runtime/build-bionic-translation.py'
    builder.parent.mkdir(parents=True)
    shutil.copyfile(REPO / builder.relative_to(work), builder)
    out = work / 'bionic'
    subprocess.run([sys.executable, builder, out], check=True)
    print('BIONIC_CLEAN_PATCH=PASS', flush=True)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdcompat-so', required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='sd-platform-') as tmp:
        work = Path(tmp)
        (work / 'mntroot').mkdir()
        bootstrap = work / 'bootstrap'
        hooks = ['uname', 'unshare', 'sethostname', 'setdomainname', 'mount', 'umount2', 'lstat']
        subprocess.run(['gcc', '-O2', TESTS / 'bootstrap-views.c',
                        *['-Wl,--wrap=' + name for name in hooks], '-o', bootstrap], check=True)
        for release in ('4.9.124', '4.14.180-port-hadk', '6.9.5-port-hadk', '7.2.8'):
            subprocess.run([bootstrap, work, release], check=True)
        check_system_views(work, args.sdcompat_so)
        make_framework(work)
        libs = clean_build(work)
        config = work / 'config'
        config.mkdir()
        (config / 'runtime.cfg').write_text('libc.so libc_bio.so.0\n')
        (work / 'build.prop').write_text('ro.product.model=template\nro.build.version.sdk=28\nro.build.version.release=9\n')
        (work / 'temp').write_text('240\n')
        payload = work / 'android-libs'
        payload.mkdir()
        (payload / 'libpayload.so').write_text('payload')
        (payload / 'libalias.so').symlink_to('libpayload.so')
        (work / 'nested/child').mkdir(parents=True)
        (work / 'alias').symlink_to('nested/child')

        # Taking the address forces GLOB_DAT. Direct calls also exercise PLT.
        guest = work / 'guest.c'
        guest.write_text('''
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <unistd.h>
void *guest_map(size_t len) {
    return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
}
void *guest_symbol(unsigned i) {
    switch (i) {
''' + ''.join(f'    case {i}: return (void *)&{s};\n' for i, s in enumerate(SYMBOLS)) +
                         '    default: return NULL;\n    }\n}\n')
        fixture = work / 'libguest.so'
        subprocess.run(['gcc', '-O2', '-Wno-deprecated-declarations', '-shared', '-fPIC', '-nostdlib', '-fno-builtin',
                        '-Wl,--hash-style=both,-z,relro,-z,separate-code', guest, TESTS / 'guest-raw.S', '-o', fixture], check=True)
        relocs = subprocess.check_output(['readelf', '-Wr', fixture], text=True)
        for name in ('mmap', 'mmap64'):
            assert any('GLOB_DAT' in row and name in row.split() for row in relocs.splitlines()), relocs
        exe = work / 'contracts'
        subprocess.run(['g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror', '-rdynamic',
                        TESTS / 'platform-contracts.cpp', args.sdcompat_so.resolve(),
                        '-pthread', '-ldl', '-o', exe], check=True)
        os.link(exe, work / 'host-tool')
        env = dict(os.environ, ANDROID_ROOT=str(work), BIONIC_TRANSLATION_CONFIG_DIR=str(config),
                   BIONIC_LD_LIBRARY_PATH=str(work),
                   SAILDROID_STRICT_LINK='1', LD_LIBRARY_PATH=f'{libs}:{args.sdcompat_so.resolve().parent}:/usr/local/lib')
        env['EXTERNAL_STORAGE'] = '/dev/shm'
        for name in ('android-libs/libfixture.so', 'lib/libart.so', 'java/dex/sample.jar',
                     'lib/libsdcompat.so', 'lib/libskiko.so', 'lib/linker/loader', 'libexec/saildroid-host',
                     'system/fonts/test.ttf', 'system/framework/boot.art', 'system/usr/hyphen.dat',
                     'usr/icu/test.dat', 'usr/share/zoneinfo/UTC', 'lib/libsdbridge.so',
                     'lib/libsdwindow.so', 'lib/libsdkeystore.so', 'lib/libicudata.so.74'):
            path = work / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(bytes(4096))
        for role, release in [('thread', '6.9.5-port-hadk'), ('process', '7.2.8'),
                              ('forced', '6.0.0'), ('legacy', '5.6.0'),
                              ('legacy', '4.9.0'), ('EINVAL', '6.0.0'), ('ENOSYS', '6.0.0')]:
            env['SAILDROID_FORCE_SIGSYS_INLINE_TRAP'] = '1' if role == 'forced' else '0'
            env['TEST_KERNEL'] = release
            subprocess.run([exe, role, fixture, *SYMBOLS], cwd=work, env=env, check=True, timeout=30)
    print('PLATFORM_CONTRACTS=PASS', flush=True)


if __name__ == '__main__':
    main()

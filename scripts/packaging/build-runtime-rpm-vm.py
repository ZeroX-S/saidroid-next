#!/usr/bin/env python3
"""Build a version-isolated development RPM and verify every extracted byte.

This packages an explicitly supplied, hash-pinned snapshot. It neither certifies
runtime closure nor installs the result. Activation policy comes from the sealed
runtime configuration. Run only in the build VM.
"""
from pathlib import Path, PurePosixPath
import argparse, hashlib, json, os, re, runpy, shutil, stat, subprocess, sys


def digest(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def inventory(root):
    result = {'files': {}, 'symlinks': {}, 'directories': []}
    for path in sorted(root.rglob('*')):
        relative = path.relative_to(root).as_posix()
        if not re.fullmatch(r'[A-Za-z0-9_./+@=-]+', relative):
            raise ValueError('Unsafe RPM pathname: ' + relative)
        if path.is_symlink():
            target = os.readlink(path)
            if Path(target).is_absolute() or not path.resolve().is_relative_to(root.resolve()):
                raise ValueError('Symlink outside release: ' + relative)
            result['symlinks'][relative] = target
        elif path.is_file():
            mode = stat.S_IMODE(path.stat().st_mode)
            if mode & 0o7022:
                raise ValueError('Writable or privileged payload: ' + relative)
            result['files'][relative] = dict(sha256=digest(path), size=path.stat().st_size, mode=mode)
        elif path.is_dir():
            result['directories'].append(relative)
        else:
            raise ValueError('Unsupported payload node: ' + relative)
    return result


p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--root', type=Path, required=True)
p.add_argument('--manifest', type=Path, required=True)
p.add_argument('--manifest-sha256', required=True)
p.add_argument('--release-id', required=True)
p.add_argument('--version', required=True)
p.add_argument('--rpm-release', default='1')
p.add_argument('--output', type=Path, required=True)
p.add_argument('--extract-timeout', type=int, default=600)
a = p.parse_args()
assert 30 <= a.extract_timeout <= 1800, 'Extraction timeout must be bounded'
for value in (a.release_id, a.version, a.rpm_release):
    if not re.fullmatch(r'[a-z0-9][a-z0-9.]*(?:-[a-z0-9.]+)*', value):
        raise ValueError('Unsafe package identity')
if '-' in a.version or '-' in a.rpm_release:
    raise ValueError('RPM version/release cannot contain a hyphen')
if a.output.exists():
    raise ValueError('Output already exists')
root = a.root.resolve()
runtime = json.loads((root / 'runtime.json').read_text())
api = runtime['api']
assert api == 28, 'Only Android API 28 is supported'
assert digest(a.manifest) == a.manifest_sha256, 'Snapshot manifest hash mismatch'
expected = json.loads(a.manifest.read_text())
assert inventory(root) == expected, 'Payload differs from exact manifest'
subprocess.run([sys.executable, str(Path(__file__).resolve().parents[1] / 'api28/prepare-core-linker.py'),
                '--root', str(root), '--release-id', a.release_id, '--check'], check=True)
allowed_apks = {'share/manager.apk', 'system/framework/framework-res.apk'}
assert {s for s in expected['files'] if s.endswith('.apk')} == allowed_apks
assert not any(s.startswith(('data/', 'apps/', 'home/')) for s in expected['files'])
assert not any(s.endswith(('.service', '.desktop')) for s in expected['files'])
assert 'libexec/saildroid-app' in expected['files']

texture_host = root / 'lib/libsdtexture-host.so'
if texture_host.is_file():
    # The API 28 libui lock methods omit bytes-per-pixel/stride outputs.
    # An API 29-only host falls back to an uninitialized Gralloc2 mapper.
    required = {
        'bionic__ZN7android19GraphicBufferMapper4lockEPK13native_handlejRKNS_4RectEPPv',
        'bionic__ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlejRKNS_4RectEPPvi',
        'bionic__ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlemmRKNS_4RectEPPvi',
    }
    texture_symbols = subprocess.check_output(['nm', '-D', '--defined-only', str(texture_host)], text=True)
    exports = {line.split()[-1] for line in texture_symbols.splitlines() if line.strip()}
    missing = required - exports
    if missing:
        raise ValueError('API 28 texture lock hooks missing: ' + ', '.join(sorted(missing)))

# Android/Bionic DSOs must never generate host RPM requirements. Derive host
# ABI requirements from glibc ELF version tables only, including the isolated
# compiler, and suppress providers for all privately shipped libraries.
def private_names(prefix, recursive=False):
    names = set()
    for s in (*expected['files'], *expected['symlinks']):
        if not s.startswith(prefix):
            continue
        rest = s[len(prefix):]
        if recursive or '/' not in rest:
            names.add(Path(s).name)
    return names
provided_runtime = private_names('lib/')
provided_compiler = private_names('compiler/lib/')
provided_webview = provided_runtime | private_names('lib/webview/', recursive=True)
# Derive exact ABI requirements from ELF GLIBC/GLIBCXX/CXXABI symbol tables rather
# than hardcoding distro-specific package version floors (P0-12).
requirements = set()
if 'bin/saildroid-setup' in expected['files']:
    # Python's actual file provider is portable across python3/python3-base
    # package naming. The helper independently checks its supported version.
    requirements.add('/usr/bin/python3')
webview = runtime.get('host_webview_runtime')
webview_bundled = False
if webview is not None:
    if webview.get('mode') == 'bundled':
        webview_bundled = True
        for req_rel in (
            'lib/webview/libWPEWebKit-2.0.so.1',
            'lib/webview/libWPEBackend-fdo-1.0.so.1',
            'lib/webview/libwpe-1.0.so.1',
            'lib/webview/libepoxy.so.0',
            'lib/webview/libqtwpe.so',
            'lib/webview/libsdwebview-bundle-preload.so',
            'libexec/webview/WPEWebProcess',
            'libexec/webview/WPENetworkProcess',
        ):
            assert req_rel in expected['files'] or req_rel in expected['symlinks'], (
                'Bundled WebView runtime missing required payload: ' + req_rel
            )
    else:
        manifest_relative = PurePosixPath(webview['manifest'])
        manifest_path = (root / manifest_relative).resolve()
        assert (not manifest_relative.is_absolute()
                and manifest_path.is_relative_to(root)), 'WebView manifest outside release'
        assert digest(manifest_path) == webview['manifest_sha256'], 'WebView manifest hash mismatch'
        engine = json.loads(manifest_path.read_text())
        packages = {package['name']: package for package in engine['engine_rpms']}
        assert len(packages) == len(engine['engine_rpms']), 'Duplicate WebView engine package'
        # Recorded engine inputs define minimum versions for the rolling repository.
        for package_name in webview['dependency_packages']:
            assert re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._+-]*', package_name), 'Unsafe WebView package name'
            package = packages[package_name]
            assert package['arch'] in ('aarch64', 'noarch'), 'Unsupported WebView package architecture'
            version = package['version']
            epoch = str(version.get('epoch') or '0')
            evr = version['ver'] + '-' + version['rel']
            if epoch != '0':
                evr = epoch + ':' + evr
            assert re.fullmatch(
                r'(?:[0-9]+:)?[A-Za-z0-9][A-Za-z0-9._+~^]*-[A-Za-z0-9][A-Za-z0-9._+~^]*',
                evr), 'Unsafe WebView package version'
            requirements.add(package_name + ' >= ' + evr)
host_elf = []
for relative in expected['files']:
    file = root / relative
    with file.open('rb') as stream:
        if stream.read(4) != b'\x7fELF':
            continue
    version = subprocess.check_output(['readelf', '-VW', str(file)], text=True)
    if 'GLIBC_' not in version:
        continue
    host_elf.append(relative)
    if relative.startswith('compiler/'):
        provided = provided_compiler
    elif relative.startswith(('lib/webview/', 'libexec/webview/', 'libexec/sdwebview')):
        provided = provided_webview
    else:
        provided = provided_runtime
    dynamic = subprocess.check_output(['readelf', '-dW', str(file)], text=True)
    for soname in re.findall(r'\(NEEDED\).*\[([^]]+)\]', dynamic):
        if soname not in provided:
            requirements.add(soname + '()(64bit)')
    current = None
    for line in version.splitlines():
        match = re.search(r'File: (\S+)', line)
        if match:
            current = match.group(1)
        match = re.search(r'Name: ((?:GLIBC|GLIBCXX|CXXABI)_[\w.]+)', line)
        if match and current and current not in provided:
            requirements.add(current + '(' + match.group(1) + ')(64bit)')

# Explicit Sailfish OS 5.2/5.3 base system shared-library whitelist (P0-12).
# Any bundled self-contained RPM dependency outside this whitelist must be
# shipped privately under lib/ or lib/webview/ rather than leaking host deps.
SFOS_BASE_SONAMES = {
    'ld-linux-aarch64.so.1',
    'libc.so.6', 'libm.so.6', 'libdl.so.2', 'libpthread.so.0', 'librt.so.1',
    'libresolv.so.2', 'libutil.so.1', 'libcrypt.so.1', 'libcrypt.so.2',
    'libgcc_s.so.1', 'libstdc++.so.6', 'libatomic.so.1',
    'libz.so.1', 'libbz2.so.1', 'liblzma.so.5', 'libexpat.so.1', 'libffi.so.6',
    'libffi.so.7', 'libffi.so.8', 'libpcre.so.1', 'libpcre2-8.so.0',
    'libglib-2.0.so.0', 'libgobject-2.0.so.0', 'libgio-2.0.so.0',
    'libgmodule-2.0.so.0', 'libgthread-2.0.so.0', 'libdbus-1.so.3',
    'libsystemd.so.0', 'libudev.so.1', 'libselinux.so.1', 'libcap.so.2',
    'libmount.so.1', 'libblkid.so.1', 'libuuid.so.1',
    'libwayland-client.so.0', 'libwayland-server.so.0', 'libwayland-egl.so.1',
    'libEGL.so.1', 'libGLESv2.so.2', 'libGL.so.1', 'libdrm.so.2', 'libgbm.so.1',
    'libhybris-common.so.1', 'libandroid-properties.so.1', 'libhardware.so.1',
    'libpulse.so.0', 'libpulse-simple.so.0', 'libpulse-mainloop-glib.so.0',
    'libpng16.so.16', 'libjpeg.so.62', 'libjpeg.so.8', 'libfreetype.so.6',
    'libfontconfig.so.1', 'libharfbuzz.so.0', 'libsqlite3.so.0', 'libxml2.so.2',
    'libssl.so.1.1', 'libcrypto.so.1.1', 'libssl.so.3', 'libcrypto.so.3',
    'libgstreamer-1.0.so.0', 'libgstbase-1.0.so.0', 'libgstapp-1.0.so.0',
    'libgstvideo-1.0.so.0', 'libgstaudio-1.0.so.0', 'libgstpbutils-1.0.so.0',
    'libgsttag-1.0.so.0', 'libgstgl-1.0.so.0', 'libgstallocators-1.0.so.0',
    'libgstfft-1.0.so.0', 'libgstrtp-1.0.so.0', 'libgstsdp-1.0.so.0', 'libgstwebrtc-1.0.so.0',
    'libQt5Core.so.5', 'libQt5Gui.so.5', 'libQt5Qml.so.5', 'libQt5Quick.so.5',
    'libQt5DBus.so.5', 'libQt5Network.so.5', 'libQt5WaylandClient.so.5',
    'libQt5Positioning.so.5', 'libQt5Sensors.so.5',
    'libxkbcommon.so.0',
    'libicuuc.so.70', 'libicui18n.so.70', 'libicudata.so.70',
    'libicuuc.so.73', 'libicui18n.so.73', 'libicudata.so.73',
    'libelf.so.1', 'libgcrypt.so.20', 'libgpg-error.so.0', 'liblz4.so.1',
    'libnghttp2.so.14', 'libpsl.so.5', 'libseccomp.so.2', 'libtasn1.so.6',
    'libsharpyuv.so.0', 'libwebp.so.7', 'libwebpdemux.so.2', 'libwebpmux.so.3',
}

if webview_bundled:
    leaked = []
    for req in sorted(requirements):
        if req.startswith('/'):
            continue
        soname = req.split('(', 1)[0]
        if soname.endswith('.so') or '.so.' in soname:
            if soname not in SFOS_BASE_SONAMES:
                leaked.append(req)
    assert not leaked, (
        'Self-contained RPM leaked non-SFOS-base external dependencies (bundle privately under lib/webview/): '
        + ', '.join(leaked)
    )

a.output.mkdir(parents=True)
top = a.output.resolve() / 'rpmbuild'
for name in ('SPECS', 'SOURCES', 'BUILD', 'BUILDROOT', 'RPMS', 'SRPMS'):
    (top / name).mkdir(parents=True)
installed = '/opt/saildroid/releases/' + a.release_id
name = 'saildroid-runtime-' + a.release_id
setup = runpy.run_path(str(root / 'bin/saildroid-setup')) if 'bin/saildroid-setup' in expected['files'] else None
bootstrap_capability = 'cap_sys_resource=ep'
if runtime.get('native_bootstrap') is not None:
    assert setup and 'native_bootstrap_capability' in setup, 'Bootstrap policy requires an updated setup helper'
    bootstrap_capability = setup['native_bootstrap_capability'](runtime)
auto_activate = False
if runtime.get('rpm_activation') is not None:
    assert setup and 'rpm_activation_enabled' in setup, 'Activation policy requires an updated setup helper'
    auto_activate = setup['rpm_activation_enabled'](runtime, a.release_id)
scripts_expected = setup['rpm_install_scripts'](a.release_id) if auto_activate else {}
lines = [
    '%global __os_install_post %{nil}', '%global debug_package %{nil}',
    '%global _build_id_links none', '%global _binary_payload w9.gzdio',
    'Name: ' + name, 'Version: ' + a.version, 'Release: ' + a.rpm_release,
    'Summary: Isolated SailDroid API' + str(api) + ' development runtime',
    'License: Multiple; see bundled source provenance',
    'BuildArch: aarch64', 'AutoReqProv: no',
    *['Requires: ' + r for r in sorted(requirements)],
    '', '%description',
    'Explicit development snapshot in a private versioned runtime directory.',
    'The packaged activation policy determines installation-time activation.',
    '', '%prep', '%build', '%install',
    'mkdir -p "%{buildroot}' + installed + '"',
    "cp -a '" + str(root) + "/.' \"%{buildroot}" + installed + '/"',
    '', '%files', '%defattr(-,root,root,-)',
    '%dir %attr(0755,root,root) /opt/saildroid',
    '%dir %attr(0755,root,root) /opt/saildroid/releases',
    '%dir %attr(0755,root,root) ' + installed,
]
for directory in expected['directories']:
    lines.append('%dir %attr(0755,root,root) ' + installed + '/' + directory)
for relative, value in expected['files'].items():
    capability = '%caps(' + bootstrap_capability + ') ' if relative == 'libexec/saildroid-app' else ''
    lines.append(capability + '%%attr(%04o,root,root) ' % value['mode'] + installed + '/' + relative)
for relative in expected['symlinks']:
    lines.append(installed + '/' + relative)
SCRIPT_SECTION_MAP = {
    'preinstall': '%pre',
    'posttrans': '%posttrans',
    'preuninstall': '%preun',
    'postuninstall': '%postun',
}
for script_name, body in scripts_expected.items():
    section = SCRIPT_SECTION_MAP.get(script_name)
    assert section, 'Unsupported RPM scriptlet: ' + script_name
    lines.extend(['', section, body])
spec = top / 'SPECS' / (name + '.spec')
spec.write_text('\n'.join(lines) + '\n')
command = ['rpmbuild', '-bb', '--define', '_topdir ' + str(top), str(spec)]
with (a.output / 'build.log').open('wb') as log:
    subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=600)
rpms = list((top / 'RPMS').rglob('*.rpm'))
assert len(rpms) == 1
rpm = rpms[0]
query = lambda *args: subprocess.check_output(['rpm', '-qp', *args, str(rpm)], text=True)
identity = query('--qf', '%{NAME}-%{VERSION}-%{RELEASE}.%{ARCH}')
assert identity == name + '-' + a.version + '-' + a.rpm_release + '.aarch64'
assert requirements <= set(query('--requires').splitlines()), 'RPM omitted declared host requirements'
scripts = query('--scripts')
if setup and 'check_rpm_scripts' in setup:
    setup['check_rpm_scripts'](runtime, a.release_id, scripts)
else:
    assert not scripts.strip(), 'Unexpected installation scriptlets'
capabilities = query('--qf', '[%{FILENAMES} %{FILECAPS}\n]')
cap_lines = [line for line in capabilities.splitlines() if 'cap_' in line]
assert cap_lines == [installed + '/libexec/saildroid-app ' + bootstrap_capability]
def extract_newc_cpio(stream, dest):
    def read_exact(n):
        chunks = []
        rem = n
        while rem > 0:
            buf = stream.read(rem)
            if not buf:
                raise EOFError('Truncated CPIO stream')
            chunks.append(buf)
            rem -= len(buf)
        return b''.join(chunks)

    dest = Path(dest).resolve()
    while True:
        hdr = read_exact(110)
        magic = hdr[:6]
        if magic not in (b'070701', b'070702'):
            raise ValueError('Unsupported CPIO magic: ' + repr(magic))
        mode = int(hdr[14:22], 16)
        filesize = int(hdr[54:62], 16)
        namesize = int(hdr[94:102], 16)
        name_raw = read_exact(namesize)
        pad_name = (4 - ((110 + namesize) % 4)) % 4
        if pad_name:
            read_exact(pad_name)
        name = name_raw.rstrip(b'\x00').decode('utf-8')
        if name == 'TRAILER!!!':
            break
        rel = name.lstrip('./')
        target = (dest / rel).resolve() if rel else dest
        if rel and not (target == dest or target.is_relative_to(dest)):
            raise ValueError('CPIO path escapes destination: ' + name)
        if stat.S_ISDIR(mode):
            target.mkdir(parents=True, exist_ok=True)
            os.chmod(target, stat.S_IMODE(mode))
        elif stat.S_ISLNK(mode):
            link_target = read_exact(filesize).decode('utf-8')
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.exists() or target.is_symlink():
                target.unlink()
            os.symlink(link_target, target)
        elif stat.S_ISREG(mode):
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open('wb') as out:
                rem = filesize
                while rem > 0:
                    chunk = read_exact(min(rem, 1024 * 1024))
                    out.write(chunk)
                    rem -= len(chunk)
            os.chmod(target, stat.S_IMODE(mode))
        else:
            if filesize:
                read_exact(filesize)
        pad_data = (4 - (filesize % 4)) % 4
        if pad_data:
            read_exact(pad_data)


extract = a.output.resolve() / 'extracted'
extract.mkdir()
with (a.output / 'extract.log').open('wb') as log:
    producer = subprocess.Popen(['rpm2cpio', str(rpm)], stdout=subprocess.PIPE, stderr=log)
    try:
        if shutil.which('cpio'):
            consumer = subprocess.run(['cpio', '-idm', '--quiet'], stdin=producer.stdout,
                                      stdout=log, stderr=log, cwd=extract, timeout=a.extract_timeout)
            producer.stdout.close()
            assert consumer.returncode == 0 and producer.wait(timeout=30) == 0
        else:
            extract_newc_cpio(producer.stdout, extract)
            producer.stdout.close()
            assert producer.wait(timeout=30) == 0
    finally:
        producer.stdout.close()
        if producer.poll() is None:
            producer.terminate()
            try:
                producer.wait(timeout=5)
            except subprocess.TimeoutExpired:
                producer.kill()
                producer.wait(timeout=5)
assert inventory(extract / installed.lstrip('/')) == expected, 'RPM changed payload bytes/modes/links'
result = dict(passed=True, rpm=str(rpm), nevra=identity, sha256=digest(rpm), size=rpm.stat().st_size,
              installed_root=installed, manifest_sha256=a.manifest_sha256,
              files=len(expected['files']), symlinks=len(expected['symlinks']),
              requirements=sorted(requirements), host_elf_count=len(host_elf),
              capabilities=cap_lines, scriptlets=scripts, extracted_manifest_matches=True,
              target_installed=False, target_tested=False, closure_certified=False,
              automatic_activation=auto_activate, app_caches_included=False,
              system_apks=sorted(allowed_apks))
(a.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
print(json.dumps(result, indent=2))

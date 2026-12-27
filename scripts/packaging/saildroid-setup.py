#!/usr/bin/env python3
"""Sailfish runtime activation and private Binder setup.

Production CLI has no prefix/test override. Tests inject a separate Platform
implementation and are refused on Sailfish. Every production mutation is local.
"""
import argparse
import base64
import fcntl
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import pwd
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import time

RELEASES = '/opt/saildroid/releases'
LEGACY_RELEASES = '/home/art/releases'
STATE = '/var/lib/saildroid'
MANIFEST = 'share/packaging/activation-manifest.json'
REGISTRY_JAR = 'share/packaging/setup-registry.jar'
MANAGER = 'org.saildroid.manager'
MANAGER_ID = 'org.saildroid.app.p' + hashlib.sha256(MANAGER.encode()).hexdigest()[:20]
STABLE_ROOT = '/home/art/current'
LEGACY_LINK_NAME = 'api' + '29-root'
LEGACY_ROOT = '/home/art/' + LEGACY_LINK_NAME
STABLE_LAUNCHER = STABLE_ROOT + '/libexec/saildroid-app'
ID = re.compile(r'[a-z0-9][a-z0-9.-]{0,100}\Z')
PACKAGE = re.compile(r'[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)+\Z')


def rpm_install_scripts(release_id):
    require(ID.fullmatch(release_id), 'Unsafe release id')
    release = RELEASES + '/' + release_id
    preflight = '''import os, shutil, subprocess
from pathlib import Path
release = %r
roots = (str(Path(release).parent) + '/', %r + '/')
if shutil.which('systemctl'):
    prompt_active = False
    self_pid = str(os.getpid())
    for proc in Path('/proc').iterdir():
        if not proc.name.isdigit() or proc.name == self_pid:
            continue
        try:
            parts = (proc / 'cmdline').read_bytes().split(bytes([0]))
            if parts and parts[0].endswith(b'/saildroid-permission-broker') and b'--prompt' in parts[1:]:
                prompt_active = True
                break
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            pass
    if not prompt_active:
        subprocess.run(['systemctl', 'stop', 'saildroid-permissions.service'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
managed_names = (
    'saildroid-host', 'saildroid-app', 'saildroid-binder-broker',
    'dalvikvm', 'dalvikvm-real', 'sdwebviewd', 'sdwebview-host',
    'sdcamera-helper', 'saildroid-permission-broker',
    'WPEWebProcess', 'WPENetworkProcess',
)
busy = []
for process in Path('/proc').iterdir():
    if not process.name.isdigit():
        continue
    try:
        st = (process / 'stat').read_text()
        if st[st.rfind(') ') + 2:].split()[0] in ('Z', 'X'):
            continue
        executable = os.readlink(process / 'exe').removesuffix(' (deleted)')
        if executable.startswith(release + '/') or (
                executable.startswith(roots)
                and Path(executable).name in managed_names):
            busy.append(process.name)
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        pass
if busy:
    raise SystemExit('Close SailDroid before updating this runtime. Processes: ' + ', '.join(busy))
''' % (release, LEGACY_RELEASES)
    setup_bin = shlex.quote(release + '/bin/saildroid-setup')
    rel_arg = shlex.quote(release_id)
    preun = (
        'if [ "$1" -eq 0 ] && [ -x ' + setup_bin + ' ]; then\n'
        '  ' + setup_bin + ' deactivate ' + rel_arg + ' || true\n'
        'fi'
    )
    postun = (
        'if [ "$1" -eq 0 ]; then\n'
        '  if command -v systemctl >/dev/null 2>&1; then systemctl daemon-reload || true; fi\n'
        '  if command -v gdbus >/dev/null 2>&1; then gdbus call --system --dest org.freedesktop.DBus '
        '--object-path /org/freedesktop/DBus --method org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || true; fi\n'
        'fi'
    )
    return {'preinstall': '/usr/bin/python3 -c ' + shlex.quote(preflight),
            'posttrans': setup_bin + ' activate ' + rel_arg,
            'preuninstall': preun,
            'postuninstall': postun}


def rpm_activation_enabled(runtime, release_id):
    activation = runtime.get('rpm_activation')
    if activation is None:
        return False
    require(activation == dict(schema='saildroid-rpm-activation-v1', mode='posttrans', release_id=release_id),
            'Unsupported RPM activation policy')
    return True


def check_rpm_scripts(runtime, release_id, scripts):
    expected = rpm_install_scripts(release_id) if rpm_activation_enabled(runtime, release_id) else {}
    sections = re.split(r'^([a-z]+) scriptlet \(using /bin/sh\):\n', scripts, flags=re.MULTILINE)
    require(sections[0] == '', 'Unexpected RPM installation scriptlet header')
    actual = {}
    for index in range(1, len(sections), 2):
        name, body = sections[index:index + 2]
        require(name not in actual, 'Duplicate RPM installation scriptlet')
        actual[name] = body.rstrip()
    require(actual == {name: body.rstrip() for name, body in expected.items()},
            'Runtime RPM installation scriptlets differ from the activation policy')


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


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def document(path):
    return json.loads(path.read_text())


def fsync_directory(path):
    fd = os.open(str(path), os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def atomic_file(path, data, mode=0o600):
    fd, name = tempfile.mkstemp(prefix='.saildroid-', dir=str(path.parent))
    try:
        os.fchmod(fd, mode)
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
        fsync_directory(path.parent)
    finally:
        if os.path.exists(name):
            os.unlink(name)


def atomic_json(path, value):
    atomic_file(path, (json.dumps(value, indent=2, sort_keys=True) + '\n').encode())


def no_links(path, floor=Path('/')):
    require(path.is_absolute(), 'Path must be absolute')
    current = floor
    for part in path.relative_to(floor).parts:
        current = current / part
        if current.exists() or current.is_symlink():
            require(not current.is_symlink(), 'Unexpected symlink: ' + str(current))


def trusted(path, floor=Path('/'), directory=False):
    no_links(path, floor)
    current = path
    while True:
        s = current.lstat()
        require(s.st_uid == 0 and not stat.S_IMODE(s.st_mode) & 0o022,
                'Path is not root-owned and immutable: ' + str(current))
        if current == floor:
            break
        current = current.parent
    s = path.lstat()
    require(stat.S_ISDIR(s.st_mode) if directory else stat.S_ISREG(s.st_mode),
            'Wrong trusted path type: ' + str(path))


def valid_product_value(value, token=False):
    pattern = r'[A-Za-z0-9._-]{1,91}' if token else r'[ -~]{1,91}'
    return value == value.strip(' ') and re.fullmatch(pattern, value) is not None


def api28_guest_identity(device):
    model = device[:1].upper() + device[1:]
    return 'Google', 'google', model, device, device


def hardware_release_identity(hw, device):
    # Some ports append a parenthesized annotation to the display name.
    def display_name(key):
        value = re.sub(r' +\([^()]*\)\Z', '', hw.get(key, ''))
        return value if valid_product_value(value) else ''

    name, pretty = display_name('NAME'), display_name('PRETTY_NAME')
    if not name:
        return None
    if pretty and name.endswith(' ' + pretty):
        manufacturer = name[:-len(pretty) - 1]
    else:
        manufacturer = name.split(' ', 1)[0]
    if not valid_product_value(manufacturer):
        return None
    return manufacturer, manufacturer, pretty or name, device, device


def safe_relative(name):
    p = PurePosixPath(name)
    require(name and not p.is_absolute() and '..' not in p.parts and '.' not in p.parts
            and re.fullmatch(r'[A-Za-z0-9_./+@=-]+', name), 'Unsafe manifest path')
    return p


def desktop_id(package):
    return 'org.saildroid.app.p' + hashlib.sha256(package.encode()).hexdigest()[:20]


def user_files(home, operation, values):
    """Executed after dropping to defaultuser; never write a user path as root."""
    home = Path(home)
    no_links(home)
    require(home.is_dir(), 'User home missing')
    def path_for(relative):
        p = PurePosixPath(relative)
        require(p.parent.as_posix() in ('.local/share/applications', '.local/share/dbus-1/services')
                and ((p.parent.as_posix() == '.local/share/dbus-1/services'
                      and p.name == 'org.saildroid.HostManager1.service')
                     or p.name.startswith(('org.saildroid.app.p', 'saildroid-')))
                and p.suffix in ('.desktop', '.service') and '/' not in p.name,
                'User file is outside the SailDroid launcher namespace')
        path = home / relative
        no_links(path)
        return path
    if operation == 'snapshot':
        result = {}
        for relative in values:
            path = path_for(relative)
            if not path.exists():
                result[relative] = None
                continue
            require(path.is_file() and path.stat().st_size <= 1024 * 1024,
                    'Invalid launcher file: ' + relative)
            result[relative] = dict(data=base64.b64encode(path.read_bytes()).decode(),
                                    mode=stat.S_IMODE(path.stat().st_mode))
        return result
    if operation == 'migrate':
        apps_dir = home / '.local/share/applications'
        if not apps_dir.exists():
            return {'rewritten': []}
        no_links(apps_dir)
        require(apps_dir.is_dir(), 'Invalid user applications directory')
        rewritten = []
        for path in sorted(apps_dir.iterdir()):
            if not (path.name.startswith(('org.saildroid.app.p', 'saildroid-')) and path.suffix == '.desktop'):
                continue
            no_links(path)
            require(path.is_file() and path.stat().st_size <= 1024 * 1024,
                    'Invalid launcher file: ' + path.name)
            text = path.read_text(encoding='utf-8')
            updated = text.replace(LEGACY_ROOT + '/', STABLE_ROOT + '/').replace(LEGACY_ROOT, STABLE_ROOT)
            if updated != text:
                mode = stat.S_IMODE(path.stat().st_mode)
                require(mode in (0o600, 0o644, 0o700, 0o755), 'Unexpected launcher mode')
                atomic_file(path, updated.encode('utf-8'), mode)
                rewritten.append(path.name)
        return {'rewritten': rewritten}
    require(operation == 'restore', 'Unknown user operation')
    for relative, value in values.items():
        path = path_for(relative)
        if value is None:
            if path.exists():
                require(path.is_file(), 'Cannot remove non-file launcher')
                path.unlink()
                fsync_directory(path.parent)
            continue
        path.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
        no_links(path)
        require(value['mode'] in (0o600, 0o644, 0o700, 0o755), 'Unexpected launcher mode')
        atomic_file(path, base64.b64decode(value['data'], validate=True), value['mode'])
    return {'ready': True}


class Platform:
    prefix = Path('/')
    fixture = False

    def path(self, absolute):
        p = PurePosixPath(absolute)
        require(p.is_absolute() and '..' not in p.parts, 'Invalid absolute path')
        return self.prefix.joinpath(*p.parts[1:])

    def account(self):
        account = pwd.getpwnam('defaultuser')
        require(account.pw_uid > 0 and account.pw_gid > 0, 'defaultuser must be an ordinary account')
        return dict(name=account.pw_name, uid=account.pw_uid, gid=account.pw_gid,
                    home=account.pw_dir, groups=os.getgrouplist(account.pw_name, account.pw_gid))

    def check_system(self):
        require(os.geteuid() == 0 and os.getuid() == 0, 'Run this command explicitly as root')
        require(sys.version_info >= (3, 9), 'Setup requires Python 3.9 or newer for explicit UID/group dropping')
        values = {}
        for line in self.path('/etc/os-release').read_text().splitlines():
            if '=' in line:
                key, value = line.split('=', 1)
                parsed = shlex.split(value)
                if parsed:
                    values[key] = parsed[0]
        require(values.get('ID') == 'sailfishos' and re.fullmatch(r'5\.[23](?:\.[0-9]+)*', values.get('VERSION_ID', '')),
                'This setup supports Sailfish OS 5.2 and 5.3')
        require(platform.machine() == 'aarch64', 'This release requires aarch64')
        for tool in ('rpm', 'getcap'):
            require(shutil.which(tool), 'Required platform tool missing: ' + tool)
        return values

    def run(self, command, **kwargs):
        return subprocess.run(command, capture_output=True, text=True, timeout=120,
                              env={'PATH': '/usr/sbin:/usr/bin:/sbin:/bin', 'LC_ALL': 'C'}, **kwargs)

    def prepare_binder(self, account, release):
        helper = release / 'bin/saildroid-binder-setup.py'
        if not helper.exists():
            # Older releases can still use an already provisioned private device.
            require(self.path('/home/art/runtime/binder/binder').exists(),
                    'This release lacks private Binder provisioning; install an updated release')
            return
        trusted(helper, self.prefix)
        result = self.run([sys.executable, str(helper), '--install-service'])
        require(result.returncode == 0 and 'SAILDROID_BINDER_READY' in result.stdout,
                'Private Binder provisioning failed: ' + result.stdout + result.stderr)

    def prepare_permissions(self, account, release):
        broker = release / 'libexec/saildroid-permission-broker'
        conf = release / 'share/permissions/org.saildroid.Permissions.conf'
        unit = release / 'share/permissions/saildroid-permissions.unit'
        if not (broker.is_file() and conf.is_file() and unit.is_file()):
            return False
        trusted(broker, self.prefix)
        trusted(conf, self.prefix)
        trusted(unit, self.prefix)
        dbus_dir = self.path('/etc/dbus-1/system.d')
        sysd_dir = self.path('/etc/systemd/system')
        if not (dbus_dir.is_dir() and sysd_dir.is_dir()):
            return False
        atomic_file(dbus_dir / 'org.saildroid.Permissions.conf', conf.read_bytes(), 0o644)
        atomic_file(sysd_dir / 'saildroid-permissions.service', unit.read_bytes(), 0o644)
        if shutil.which('gdbus'):
            self.run(['gdbus', 'call', '--system', '--dest', 'org.freedesktop.DBus',
                      '--object-path', '/org/freedesktop/DBus',
                      '--method', 'org.freedesktop.DBus.ReloadConfig'])
        if shutil.which('systemctl'):
            self.run(['systemctl', 'daemon-reload'])
            self.run(['systemctl', 'enable', 'saildroid-permissions.service'])
            result = self.run(['systemctl', 'restart', 'saildroid-permissions.service'])
            return result.returncode == 0
        return False

    def configured_product_identity(self):
        """Read an optional root-owned guest product identity override."""
        override = self.path('/opt/saildroid/device-props/identity.prop')
        try:
            if not override.exists() and not override.is_symlink():
                return None
            trusted(override, self.prefix)
            st = override.stat()
            if st.st_size <= 0 or st.st_size > 4096:
                return None
            raw = override.read_bytes()
            if b'\x00' in raw:
                return None
            text = raw.decode('ascii', 'strict')
        except (OSError, RuntimeError, UnicodeDecodeError):
            return None
        fields = ('manufacturer', 'brand', 'model', 'name', 'device')
        parsed = {}
        for raw_line in text.split('\n'):
            line = raw_line.removesuffix('\r')
            if '\r' in line:
                return None
            if not line or line.startswith('#'):
                continue
            if '=' not in line:
                return None
            key, val = line.split('=', 1)
            if key.startswith('ro.product.'):
                key = key[len('ro.product.'):]
            if key not in fields:
                continue
            if not valid_product_value(val, token=(key in ('name', 'device'))):
                return None
            parsed[key] = val
        if len(parsed) != len(fields):
            return None
        return tuple(parsed[f] for f in fields)

    def host_product_identity(self, hw_device):
        """Read a single complete Android group confirmed by hw-release."""
        cli = self.path('/usr/bin/getprop')
        try:
            trusted(cli.parent, self.prefix, directory=True)
            target = cli.resolve(strict=True)
            if not target.is_relative_to(self.prefix.resolve()):
                return None
            trusted(target, self.prefix.resolve())
            if not os.access(cli, os.X_OK):
                return None
            for group in ('ro.product.vendor.', 'ro.product.odm.', 'ro.product.'):
                values = []
                for field in ('manufacturer', 'brand', 'model', 'name', 'device'):
                    result = subprocess.run(
                        [str(cli), group + field], timeout=1, stdout=subprocess.PIPE,
                        stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                        env={'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'})
                    # Remove only the CLI's line terminator. Additional bytes
                    # (including CR, LF and padding) must survive validation.
                    value = result.stdout.removesuffix(b'\n').decode('ascii', 'replace')
                    if result.returncode or not valid_product_value(value, field in ('name', 'device')):
                        break
                    values.append(value)
                else:
                    if values[-1] == hw_device:
                        for level_key in ('ro.product.first_api_level',
                                          'ro.board.first_api_level',
                                          'ro.vendor.build.version.sdk'):
                            probe = subprocess.run(
                                [str(cli), level_key], timeout=1, stdout=subprocess.PIPE,
                                stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                env={'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'})
                            raw = probe.stdout.removesuffix(b'\n').decode('ascii', 'replace')
                            if not probe.returncode and re.fullmatch(r'[0-9]{1,4}', raw):
                                level = int(raw)
                                if 28 < level <= 1000:
                                    return api28_guest_identity(hw_device)
                        return tuple(values)
        except (OSError, RuntimeError, subprocess.TimeoutExpired):
            pass
        return None

    def prepare_device_props(self, release):
        """Prepare guest overlays independently of the host partition layout."""
        base_prop = release / 'build.prop'
        if not base_prop.is_file():
            return False
        trusted(base_prop, self.prefix)
        hw_path = self.path('/etc/hw-release')
        try:
            hw_path = hw_path.resolve(strict=True)
            if not hw_path.is_relative_to(self.prefix.resolve()):
                return False
            hw_stat = hw_path.stat()
        except (OSError, RuntimeError):
            return False
        if (not stat.S_ISREG(hw_stat.st_mode) or hw_stat.st_uid != 0
                or hw_stat.st_mode & 0o022 or hw_stat.st_size > 16384):
            return False
        hw = {}
        for line in hw_path.read_text(encoding='utf-8', errors='replace').splitlines():
            if '=' not in line:
                continue
            k, v = line.split('=', 1)
            v = v.strip()
            if len(v) >= 2 and ((v[0] == '"' and v[-1] == '"') or (v[0] == "'" and v[-1] == "'")):
                v = v[1:-1]
            hw[k.strip()] = v
        hw_device = hw.get('MER_HA_DEVICE') or hw.get('ID') or ''
        if not valid_product_value(hw_device, token=True):
            return False
        identity = (self.configured_product_identity()
                    or self.host_product_identity(hw_device)
                    or hardware_release_identity(hw, hw_device))
        if not identity:
            return False
        mfg, brand, mdl, name, device = identity
        plat = device
        soc_path = self.path('/sys/devices/soc0/machine')
        if soc_path.is_file():
            tok = soc_path.read_text(encoding='utf-8', errors='replace').strip().lower()
            if tok and re.fullmatch(r'[A-Za-z0-9._,-]{1,91}', tok):
                plat = tok
            elif tok:
                tail = tok.split()[-1]
                if re.fullmatch(r'[a-z][a-z0-9._-]{0,90}', tail) and any(c.isdigit() for c in tail):
                    plat = tail
        if plat == device:
            dt_path = self.path('/proc/device-tree/compatible')
            if dt_path.is_file():
                best = ''
                for entry in dt_path.read_bytes().split(b'\x00'):
                    s = entry.decode('ascii', errors='ignore')
                    if ',' not in s:
                        continue
                    tok = s.split(',', 1)[1]
                    if tok and tok not in ('mtp', 'cdp', 'qrd', 'idp') and re.fullmatch(r'[A-Za-z0-9._,-]{1,91}', tok):
                        if not best or ('-' in best and '-' not in tok):
                            best = tok.lower()
                if best:
                    plat = best
        flavor = name + '-user'
        if len(flavor) > 91:
            flavor = device
        base_lines = base_prop.read_text(encoding='utf-8', errors='replace').splitlines()
        base_kv = {}
        for ln in base_lines:
            if '=' in ln and not ln.startswith('#'):
                k, v = ln.split('=', 1)
                base_kv[k] = v
        # The prepared files describe the API 28 guest. Host/vendor release
        # metadata must not leak a newer Android generation into this view.
        rel = '9'
        bid = base_kv.get('ro.build.id', 'PQ3A.190801.002')
        inc = base_kv.get('ro.build.version.incremental', '5670241')
        btype = 'user'
        btags = 'release-keys'
        fp_brand = re.sub(r'[^A-Za-z0-9._,-]', '-', brand) or device
        fingerprint = f'{fp_brand}/{name}/{device}:{rel}/{bid}/{inc}:{btype}/{btags}'
        if len(fingerprint) > 91:
            # The native property table keeps its base fingerprint on overflow.
            fingerprint = base_kv.get('ro.build.fingerprint', '')
        guest_locale = 'en-US'
        for loc_rel in ('/var/lib/environment/nemo/70-lang.conf',
                        '/var/lib/environment/nemo/locale.conf',
                        '/etc/locale.conf'):
            lp = self.path(loc_rel)
            try:
                if lp.is_file() and not lp.is_symlink() and lp.stat().st_size <= 4096:
                    for lln in lp.read_text(encoding='utf-8', errors='ignore').splitlines():
                        if lln.startswith('LANG=zh_CN'):
                            guest_locale = 'zh-CN'
                            break
                    if guest_locale != 'en-US':
                        break
            except OSError:
                pass
        lcd_dpi = base_kv.get('ro.sf.lcd_density', '420')
        for vprop_rel in ('/android/vendor/build.prop', '/vendor/build.prop'):
            vp_src = self.path(vprop_rel)
            try:
                if vp_src.is_file() and not vp_src.is_symlink() and vp_src.stat().st_size <= 524288:
                    for vln in vp_src.read_text(encoding='utf-8', errors='ignore').splitlines():
                        if vln.startswith('ro.sf.lcd_density='):
                            cand = vln.split('=', 1)[1].strip()
                            if re.fullmatch(r'[0-9]{3}', cand) and 120 <= int(cand) <= 640:
                                lcd_dpi = cand
                                break
                    if lcd_dpi != base_kv.get('ro.sf.lcd_density', '420'):
                        break
            except OSError:
                pass
        vb_seed = fingerprint or f'{brand}/{device}'
        vb_h = [0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1]
        mask64 = (1 << 64) - 1
        for ch_b in vb_seed.encode('utf-8'):
            for k in range(4):
                x = (vb_h[k] ^ ((ch_b + 0x9e3779b97f4a7c15 + k * 0x517cc1b727220a95) & mask64)) & mask64
                x = (((x << 13) & mask64) | (x >> 51)) & mask64
                x = (x * 0xff51afd7ed558ccd) & mask64
                vb_h[k] = (x ^ (x >> 33)) & mask64
        vbmeta_digest = ''.join(f'{w:016x}' for w in vb_h)
        overrides = {
            'ro.product.manufacturer': mfg,
            'ro.product.brand': brand,
            'ro.product.model': mdl,
            'ro.product.name': name,
            'ro.product.device': device,
            'ro.build.product': device,
            'ro.product.board': device,
            'ro.board.platform': plat,
            'ro.build.flavor': flavor,
            'ro.boot.hardware': plat,
            'ro.hardware': plat,
            'ro.build.version.sdk': '28',
            'ro.build.version.release': rel,
            'ro.product.first_api_level': '28',
            'ro.build.type': btype,
            'ro.build.user': 'android-build',
            'ro.build.host': 'abfarm-0001',
            'ro.build.tags': btags,
            'ro.sf.lcd_density': lcd_dpi,
            'ro.opengles.version': '196610',
            'ro.build.date.utc': '1567641600',
            'ro.build.characteristics': 'default',
            'ro.product.locale': guest_locale,
            'ro.adb.secure': '1',
            'ro.secure': '1',
            'ro.debuggable': '0',
            'ro.allow.mock.location': '0',
            'dalvik.vm.isa.arm64.variant': 'generic',
            'dalvik.vm.isa.arm64.features': 'default',
            'dalvik.vm.isa.arm.variant': 'cortex-a15',
            'dalvik.vm.isa.arm.features': 'default',
            'ro.config.ringtone': 'Ring_Synth_04.ogg',
            'ro.config.notification_sound': 'pixie_dust.ogg',
            'ro.config.alarm_alert': 'Alarm_Classic.ogg',
            'debug.atrace.tags.enableflags': '0',
            'ro.boot.verifiedbootstate': 'green',
            'ro.boot.flash.locked': '1',
            'ro.boot.vbmeta.device_state': 'locked',
            'ro.boot.vbmeta.hash_alg': 'sha256',
            'ro.boot.vbmeta.digest': vbmeta_digest,
            'ro.boot.veritymode': 'enforcing',
            'ro.crypto.state': 'encrypted',
            'init.svc.adbd': 'stopped',
            'ro.build.display.id': bid,
            'ro.build.description': f'{name}-{btype} {rel} {bid} {inc} {btags}',
            'ro.build.fingerprint': fingerprint,
        }
        seen = set()
        sys_out = []
        for ln in base_lines:
            if '=' in ln and not ln.startswith('#'):
                k = ln.split('=', 1)[0]
                if k in overrides:
                    sys_out.append(k + '=' + overrides[k])
                    seen.add(k)
                    continue
            sys_out.append(ln)
        for k, v in overrides.items():
            if k not in seen:
                sys_out.append(k + '=' + v)
        sys_bytes = ('\n'.join(sys_out) + '\n').encode('utf-8')
        ven_lines = [
            f'ro.product.vendor.manufacturer={mfg}',
            f'ro.product.vendor.brand={brand}',
            f'ro.product.vendor.model={mdl}',
            f'ro.product.vendor.name={name}',
            f'ro.product.vendor.device={device}',
            f'ro.vendor.build.fingerprint={overrides["ro.build.fingerprint"]}',
            f'ro.vendor.build.date.utc=1567641600',
            f'ro.vendor.build.version.release={rel}',
            'ro.vendor.build.version.sdk=28',
            'ro.product.first_api_level=28',
            f'ro.vendor.build.version.incremental={inc}',
            f'ro.vendor.build.id={bid}',
            f'ro.vendor.build.type={btype}',
            f'ro.vendor.build.tags={btags}',
            'ro.vendor.build.user=android-build',
            'ro.vendor.build.host=abfarm-0001',
            f'ro.board.platform={plat}',
            f'ro.hardware={plat}',
        ]
        ven_bytes = ('\n'.join(ven_lines) + '\n').encode('utf-8')
        out_dir = self.path('/opt/saildroid/device-props')
        no_links(out_dir, self.prefix)
        out_dir.mkdir(mode=0o755, parents=True, exist_ok=True)
        os.chown(out_dir, 0, 0)
        os.chmod(out_dir, 0o755)
        for fname, payload, mode in (
            ('system-build.prop', sys_bytes, 0o644),
            ('vendor-build.prop', ven_bytes, 0o644),
            ('cmdline.restricted', b'', 0o400),
        ):
            dst = out_dir / fname
            no_links(dst, self.prefix)
            if (dst.is_file() and dst.stat().st_uid == 0
                    and stat.S_IMODE(dst.stat().st_mode) == mode
                    and dst.read_bytes() == payload):
                continue
            atomic_file(dst, payload, mode)
            os.chown(dst, 0, 0)
            os.chmod(dst, mode)
            os.utime(dst, (1567641600, 1567641600))
        return True

    def check_package(self, release, release_id):
        name = 'saildroid-runtime-' + release_id
        q = self.run(['rpm', '-qf', '--qf', '%{NAME}\n%{ARCH}\n', str(release / 'runtime.json')])
        require(q.returncode == 0 and q.stdout.splitlines() == [name, 'aarch64'],
                'Release is not owned by its expected aarch64 RPM')
        q = self.run(['rpm', '-V', '--noscripts', name])
        require(q.returncode == 0 and not q.stdout.strip(), 'RPM verification failed: ' + q.stdout + q.stderr)
        q = self.run(['rpm', '-q', '--scripts', name])
        require(q.returncode == 0, 'Cannot inspect RPM installation scriptlets')
        check_rpm_scripts(document(release / 'runtime.json'), release_id, q.stdout)
        q = self.run(['rpm', '-q', '--requires', name])
        require(q.returncode == 0, 'Cannot read RPM dependencies')
        requirements = q.stdout.splitlines()
        # RPM verifies installed dependency expressions with its own solver.
        # `rpm -q --whatprovides 'name >= version'` is a name lookup on some
        # target RPM versions and incorrectly rejects satisfied dependencies.
        dependencies = self.run(['rpm', '-V', '--nofiles', '--noscripts', name])
        require(dependencies.returncode == 0 and not dependencies.stdout.strip(),
                'Unsatisfied RPM dependency: ' + dependencies.stdout + dependencies.stderr)
        return dict(package=name, dependencies=len(requirements))

    def check_capabilities(self, release, legacy=False):
        q = self.run(['getcap', '-r', str(release)])
        require(q.returncode == 0, 'Cannot inspect file capabilities')
        capability = native_bootstrap_capability(document(release / 'runtime.json'))
        ordinary = [str(release / 'libexec/saildroid-app') + ' ' + capability]
        lines = q.stdout.splitlines()
        if lines == ordinary:
            return
        # The accepted pre-RPM native release carried two distinct historical
        # capability bootstrap ELFs. Preserve that immutable recovery target;
        # never infer an exception from its self-declared manifest alone.
        known_legacy = {
            'libexec/saildroid-app': '2ff709408f21d8f2b514e76ebb63a489652eba41c073341cb28db2f54630fe98',
            'libexec/saildroid-launch': 'a56df520408a7856f0ae63463c3a13ed4b212001c955332a3c0105be7f72bfbb',
        }
        expected = {str(release / relative) + ' cap_sys_resource=ep' for relative in known_legacy}
        require(capability == 'cap_sys_resource=ep'
                and legacy and release.parent == self.path(LEGACY_RELEASES)
                and len(lines) == len(expected) and set(lines) == expected,
                'Only the native bootstrap may carry its declared capabilities')
        for relative, expected_hash in known_legacy.items():
            path = release / relative
            trusted(path, self.prefix)
            require(path.is_file() and stat.S_IMODE(path.stat().st_mode) == 0o755
                    and digest(path) == expected_hash,
                    'Unrecognized legacy capability bootstrap: ' + relative)

    def stop_permissions_if_idle(self):
        if self.fixture or not shutil.which('systemctl'):
            return
        for p in Path('/proc').iterdir():
            if not p.name.isdigit():
                continue
            try:
                cmd = (p / 'cmdline').read_bytes()
                if b'saildroid-permission-broker' in cmd and b'--prompt' in cmd:
                    return
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                continue
        self.run(['systemctl', 'stop', 'saildroid-permissions.service'])

    def remove_permissions_service(self):
        if not self.fixture and shutil.which('systemctl'):
            self.run(['systemctl', 'stop', 'saildroid-permissions.service'])
            self.run(['systemctl', 'disable', 'saildroid-permissions.service'])
        for target in (
            self.path('/etc/systemd/system/saildroid-permissions.service'),
            self.path('/etc/dbus-1/system.d/org.saildroid.Permissions.conf'),
        ):
            if target.exists() or target.is_symlink():
                target.unlink()
        if not self.fixture and shutil.which('systemctl'):
            self.run(['systemctl', 'daemon-reload'])
        if not self.fixture and shutil.which('gdbus'):
            self.run(['gdbus', 'call', '--system', '--dest', 'org.freedesktop.DBus',
                      '--object-path', '/org/freedesktop/DBus',
                      '--method', 'org.freedesktop.DBus.ReloadConfig'])

    def busy(self):
        result = []
        managed_names = (
            'saildroid-host', 'saildroid-app', 'saildroid-binder-broker',
            'dalvikvm', 'dalvikvm-real', 'sdwebviewd', 'sdwebview-host',
            'sdcamera-helper', 'saildroid-permission-broker',
            'WPEWebProcess', 'WPENetworkProcess',
        )
        for p in Path('/proc').iterdir():
            if not p.name.isdigit() or int(p.name) == os.getpid():
                continue
            try:
                raw = (p / 'stat').read_text()
                if raw[raw.rfind(') ') + 2:].split()[0] in ('Z', 'X'):
                    continue
                exe = os.readlink(p / 'exe')
                if exe.endswith(' (deleted)'):
                    exe = exe[:-10]
                command = (p / 'cmdline').read_bytes()
                scoped = any(exe.startswith(root + '/') for root in (RELEASES, LEGACY_RELEASES))
                if ((scoped and Path(exe).name in managed_names)
                    or exe == '/home/art/bin/dalvikvm'
                    or b'current/lib/runtime.jar' in command
                    or (LEGACY_LINK_NAME + '/lib/runtime.jar').encode() in command
                    or command.startswith((b'org.saildroid.manager\0', b'saildroid-supervisor:'))):
                    result.append(dict(pid=int(p.name), executable=exe))
            except (FileNotFoundError, ProcessLookupError):
                continue
        return result

    def user_environment(self, account):
        runtime = '/run/user/' + str(account['uid'])
        return dict(PATH='/usr/sbin:/usr/bin:/sbin:/bin', LC_ALL='C.UTF-8', HOME=account['home'],
                    USER=account['name'], LOGNAME=account['name'], XDG_RUNTIME_DIR=runtime,
                    DBUS_SESSION_BUS_ADDRESS='unix:path=' + runtime + '/dbus/user_bus_socket',
                    WAYLAND_DISPLAY='../../display/wayland-0', ANDROID_DATA='/home/art/data')

    def as_user(self, account, command, data=None):
        child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, text=True, start_new_session=True,
                                 env=self.user_environment(account), user=account['uid'],
                                 group=account['gid'], extra_groups=account['groups'])
        try:
            stdout, stderr = child.communicate(data, timeout=120)
        except subprocess.TimeoutExpired:
            import signal
            os.killpg(child.pid, signal.SIGKILL)  # Only this setup-owned child group.
            child.communicate()
            raise RuntimeError('Bounded setup subprocess timed out')
        require(child.returncode == 0, 'User setup failed: ' + stderr[-6000:])
        return stdout

    def user_files(self, account, operation, values):
        output = self.as_user(account, [sys.executable, str(Path(__file__).resolve()), '_user-files'],
                              json.dumps(dict(home=account['home'], operation=operation, values=values)))
        return json.loads(output)

    def refresh(self, account, release, helper_release, count):
        classpath = str(helper_release / REGISTRY_JAR) + ':' + str(release / 'share/manager.apk')
        output = self.as_user(account, [str(release / 'bin/dalvikvm'), '-cp', classpath,
                                      'org.saildroid.setup.RefreshLaunchers', str(release)])
        require('SAILDROID_SETUP_REGISTRY=ready|apps=' + str(count) + '|root=' + str(release) in output,
                'Real installed registry did not confirm refresh')
        return output

    def check_session(self, account):
        runtime = self.path('/run/user/' + str(account['uid']))
        no_links(runtime, self.prefix)
        require(runtime.is_dir() and runtime.stat().st_uid == account['uid'], 'defaultuser session is not active')
        for path in (runtime / 'dbus/user_bus_socket', self.path('/run/display/wayland-0')):
            require(path.exists() and stat.S_ISSOCK(path.stat().st_mode), 'Session socket missing: ' + str(path))


class Setup:
    def __init__(self, host):
        self.host = host
        self.account = host.account()
        self.state = host.path(STATE)
        self.link = host.path(STABLE_ROOT)
        self.legacy_link = host.path(LEGACY_ROOT)
        self.handles = []

    def make_directory(self, absolute, owner, mode):
        path = self.host.path(absolute)
        no_links(path, self.host.prefix)
        if path.exists():
            require(path.is_dir(), 'Expected a directory: ' + str(path))
            s = path.stat()
            legacy_container = (absolute in ('/home/art/data', '/home/art/runtime')
                                and owner == self.account['uid'] and s.st_uid == 0
                                and s.st_mode & 0o005 == 0o005)
            kernel_binder = False
            if absolute == '/home/art/runtime/binder' and owner == self.account['uid'] and s.st_uid == 0:
                # Existing kernel-binder provisioning belongs to root. Inspect it
                # without opening, replacing or changing the device or metadata.
                trusted(path, self.host.prefix, True)
                require(s.st_gid == 0 and stat.S_IMODE(s.st_mode) == 0o755,
                        'Untrusted kernel-binder directory: ' + str(path))
                node, provision = path / 'binder', path / 'provision.json'
                require(node.exists() and not node.is_symlink() and provision.exists() and not provision.is_symlink(),
                        'Kernel-binder provisioning is missing or linked')
                ns, ps = node.lstat(), provision.lstat()
                require(stat.S_ISCHR(ns.st_mode) and ns.st_uid == owner and stat.S_IMODE(ns.st_mode) == 0o600,
                        'Untrusted kernel-binder device')
                require(stat.S_ISREG(ps.st_mode) and ps.st_uid == 0 and stat.S_IMODE(ps.st_mode) == 0o644,
                        'Untrusted kernel-binder provision metadata')
                kernel_binder = True
            require(s.st_uid == owner or legacy_container or kernel_binder,
                    'Existing storage ownership differs: ' + str(path))
            return path
        path.mkdir(mode=mode)
        descriptor = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
        try:
            require(os.fstat(descriptor).st_uid == 0, 'Untrusted new storage directory: ' + str(path))
            os.fchown(descriptor, owner, self.account['gid'] if owner else 0)
            os.fchmod(descriptor, mode)
        finally:
            os.close(descriptor)
        return path

    def prepare(self, binder=True):
        for path in ('/home/art', '/home/art/bin', STATE):
            self.make_directory(path, 0, 0o755 if path != STATE else 0o700)
            trusted(self.host.path(path), self.host.prefix, True)
        trusted(self.state, self.host.prefix, True)
        for path in ('/home/art/apps', '/home/art/data', '/home/art/data/shared', '/home/art/data/logs',
                     '/home/art/data/manager', '/home/art/data/binder', '/home/art/data/settings',
                     '/home/art/data/accounts', '/home/art/runtime'):
            self.make_directory(path, self.account['uid'],
                                0o755 if path in ('/home/art/data/settings', '/home/art/data/accounts') else 0o700)
        if binder:
            self.make_directory('/home/art/runtime/binder', self.account['uid'], 0o700)
        runtime = '/run/user/' + str(self.account['uid']) + '/saildroid'
        self.make_directory(runtime, self.account['uid'], 0o700)
        self.lock(self.state / 'setup.lock', 0)
        self.lock(self.host.path(runtime) / 'host-manager.lock', self.account['uid'])

    def lock(self, path, owner):
        fd = os.open(str(path), os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
        s = os.fstat(fd)
        require(stat.S_ISREG(s.st_mode) and s.st_uid in (0, owner), 'Untrusted setup lock')
        if s.st_uid != owner:
            os.fchown(fd, owner, self.account['gid'])
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            raise RuntimeError('Another setup or native manager startup holds the lock')
        self.handles.append((fd, path))

    def quiet(self):
        busy = self.host.busy()
        require(not busy, 'Close SailDroid-owned apps and native session manager first: ' + json.dumps(busy))
        for fd, path in self.handles:
            s, actual = os.fstat(fd), path.lstat()
            require(s.st_ino == actual.st_ino and s.st_dev == actual.st_dev, 'Setup lock identity changed')

    def read_link(self):
        if not self.link.exists() and not self.link.is_symlink():
            return None
        require(self.link.is_symlink(), 'current must be a symlink; directories are never replaced')
        return os.readlink(self.link)

    def switch(self, value):
        if value is None:
            if self.link.is_symlink():
                self.link.unlink()
                fsync_directory(self.link.parent)
            return
        temporary = self.link.with_name('.current-' + str(os.getpid()))
        require(not temporary.exists() and not temporary.is_symlink(), 'Temporary activation link already exists')
        temporary.symlink_to(value)
        try:
            os.replace(temporary, self.link)
            fsync_directory(self.link.parent)
        finally:
            if temporary.is_symlink():
                temporary.unlink()

    def verify(self, release, legacy=False, expected_manifest=None):
        require(release.parent == self.host.path(LEGACY_RELEASES if legacy else RELEASES), 'Release outside trusted root')
        require(ID.fullmatch(release.name), 'Unsafe release id')
        trusted(release, self.host.prefix, True)
        manifest_path = release / ('install-manifest.json' if legacy else MANIFEST)
        trusted(manifest_path, self.host.prefix)
        manifest_hash = digest(manifest_path)
        if expected_manifest:
            require(manifest_hash == expected_manifest, 'Previous release manifest changed')
        manifest = document(manifest_path)
        if not legacy:
            require(manifest.get('schema') == 'saildroid-activation-manifest-v1' and manifest.get('release_id') == release.name,
                    'Activation manifest identity mismatch')
        files, links = manifest['files'], manifest.get('symlinks', {})
        allowed = set(files) | set(links) | {str(manifest_path.relative_to(release))}
        actual = set()
        actual_directories = set()
        for path in release.rglob('*'):
            relative = str(path.relative_to(release))
            if path.is_symlink():
                actual.add(relative)
            elif path.is_dir():
                actual_directories.add(relative)
                trusted(path, self.host.prefix, True)
            else:
                actual.add(relative)
        require(actual == allowed, 'Release contains missing or unexpected payload files')
        if 'directories' in manifest:
            require(actual_directories == set(manifest['directories']), 'Release directory inventory differs')
        for relative, value in files.items():
            safe_relative(relative)
            path = release / relative
            trusted(path, self.host.prefix)
            s = path.stat()
            require(not value['mode'] & 0o7022 and stat.S_IMODE(s.st_mode) == value['mode'], 'Payload mode mismatch: ' + relative)
            require(s.st_size == value.get('size', value.get('bytes')) and digest(path) == value['sha256'], 'Payload hash mismatch: ' + relative)
        for relative, target in links.items():
            safe_relative(relative)
            path = release / relative
            require(path.is_symlink() and path.exists() and os.readlink(path) == target and not Path(target).is_absolute()
                    and release in path.resolve().parents, 'Payload symlink escapes release: ' + relative)
            require(path.lstat().st_uid == 0, 'Untrusted payload symlink')
        runtime = document(release / 'runtime.json')
        require(runtime.get('api') == 28 and runtime.get('native_host') is True, 'Only the native API28 bootstrap is supported')
        for required in ('libexec/saildroid-app', 'libexec/saildroid-host', 'bin/dalvikvm', 'share/manager.apk'):
            require(required in files, 'Required native installation entry is absent: ' + required)
        if not legacy:
            require(REGISTRY_JAR in files, 'Packaged registry setup payload missing')
        self.host.check_capabilities(release, legacy=legacy)
        package = None if legacy else self.host.check_package(release, release.name)
        return dict(path=str(release), manifest_sha256=manifest_hash, legacy=legacy, package=package)

    def previous(self, link):
        if link is None:
            return None
        resolved = (self.link.parent / link).resolve() if not Path(link).is_absolute() else self.host.path(link)
        # Fixture absolute targets use their own prefix; never resolve real /home.
        if self.host.fixture and str(link).startswith(str(self.host.prefix)):
            resolved = Path(link)
        if (resolved.parent in (self.host.path(RELEASES), self.host.path(LEGACY_RELEASES))
                and ID.fullmatch(resolved.name) and not resolved.exists() and not resolved.is_symlink()):
            return None
        return self.verify(resolved, resolved.parent == self.host.path(LEGACY_RELEASES))

    def installed(self):
        result = []
        store = self.host.path('/home/art/apps')
        if not store.exists():
            return result
        for directory in sorted(store.iterdir()):
            package = directory.name
            if not PACKAGE.fullmatch(package) or package == 'android' or package.startswith('org.saildroid.'):
                continue
            require(directory.is_dir() and not directory.is_symlink(), 'Invalid installed app directory')
            record_path = directory / 'record.json'
            require(record_path.is_file() and not record_path.is_symlink(), 'Installed app record missing')
            record = document(record_path)
            require(record.get('package') == package, 'App record package mismatch')
            result.append(record)
        return result

    def launcher_paths(self, records):
        paths = {'.local/share/dbus-1/services/org.saildroid.HostManager1.service'}
        for package in [MANAGER] + [r['package'] for r in records]:
            name = desktop_id(package)
            paths.update(('.local/share/applications/' + name + '.desktop',
                          '.local/share/applications/saildroid-' + package + '.desktop',
                          '.local/share/dbus-1/services/' + name + '.service'))
        return sorted(paths)

    def session_service_file(self):
        text = ('[D-BUS Service]\n'
                'Name=org.saildroid.HostManager1\n'
                'Exec=' + STABLE_ROOT + '/libexec/saildroid-app --session\n')
        return dict(data=base64.b64encode(text.encode()).decode(), mode=0o644)

    def manager_file(self):
        text = ('[Desktop Entry]\nType=Application\nName=SailDroid\n'
                'Exec=' + STABLE_ROOT + '/libexec/saildroid-app --manager --desktop-token org.saildroid.manager %u\n'
                'Icon=' + STABLE_ROOT + '/share/icons/saildroid.png\nMimeType=application/vnd.android.package-archive;\n'
                'StartupNotify=true\nX-Sailfish-ApplicationType=generic\n\n[X-Sailjail]\nSandboxing=Disabled\n'
                'OrganizationName=org.saildroid.app\nApplicationName=' + MANAGER_ID.rsplit('.', 1)[1] + '\n')
        return dict(data=base64.b64encode(text.encode()).decode(), mode=0o644)

    def refresh(self, release, helper_release, records):
        self.host.refresh(self.account, release, helper_release, len(records))
        updates = {'.local/share/applications/' + MANAGER_ID + '.desktop': self.manager_file(),
                   '.local/share/applications/saildroid-' + MANAGER + '.desktop': None,
                   '.local/share/dbus-1/services/' + MANAGER_ID + '.service': None,
                   '.local/share/dbus-1/services/org.saildroid.HostManager1.service': self.session_service_file()}
        self.host.user_files(self.account, 'restore', updates)
        snapshot = self.host.user_files(self.account, 'snapshot', self.launcher_paths(records))
        for record in records:
            if record.get('launchActivity') is None:
                continue
            value = snapshot['.local/share/applications/' + desktop_id(record['package']) + '.desktop']
            require(value is not None, 'Registry did not create app launcher')
            # Launchers use the stable active-runtime link, never a versioned
            # release path that breaks after the next runtime switch.
            expected = 'Exec=' + STABLE_LAUNCHER + ' --package ' + record['package'] + ' --desktop-token ' + record['package']
            require(expected in base64.b64decode(value['data']).decode().splitlines(), 'Registry launcher targets wrong runtime')
        return snapshot

    def wrapper(self, create=True):
        path = self.host.path('/home/art/bin/saildroid-open')
        require(not path.exists() or path.is_symlink(), 'Existing saildroid-open must be the supported native symlink')
        expected = '../current/libexec/saildroid-app'
        legacy_expected = '../' + LEGACY_LINK_NAME + '/libexec/saildroid-app'
        if path.is_symlink():
            target = os.readlink(path)
            require(target in (expected, legacy_expected), 'Existing launcher wrapper is not the native bootstrap')
            if create and target != expected:
                temporary = path.with_name('.saildroid-open-' + str(os.getpid()))
                require(not temporary.exists() and not temporary.is_symlink(), 'Temporary wrapper link already exists')
                temporary.symlink_to(expected)
                try:
                    os.replace(temporary, path)
                    fsync_directory(path.parent)
                finally:
                    if temporary.is_symlink():
                        temporary.unlink()
            return True
        if create:
            path.symlink_to(expected)
            fsync_directory(path.parent)
        return False

    def ctl_wrapper(self, release=None):
        """Maintain /home/art/bin/saildroidctl -> ../current/bin/saildroidctl when shipped."""
        path = self.host.path('/home/art/bin/saildroidctl')
        expected = '../current/bin/saildroidctl'
        has_ctl = release is not None and (Path(release) / 'bin/saildroidctl').is_file()
        if not has_ctl:
            if path.is_symlink() and os.readlink(path) == expected:
                path.unlink()
                fsync_directory(path.parent)
            return False
        if path.is_symlink():
            if os.readlink(path) == expected:
                return True
            temporary = path.with_name('.saildroidctl-' + str(os.getpid()))
            require(not temporary.exists() and not temporary.is_symlink(), 'Temporary saildroidctl link already exists')
            temporary.symlink_to(expected)
            try:
                os.replace(temporary, path)
                fsync_directory(path.parent)
            finally:
                if temporary.is_symlink():
                    temporary.unlink()
            return True
        if not path.exists():
            path.symlink_to(expected)
            fsync_directory(path.parent)
            return True
        return False

    def _migrate_paths(self):
        user_result = self.host.user_files(self.account, 'migrate', {})
        system_desktops = []
        sys_apps = self.host.path('/usr/share/applications')
        if sys_apps.exists():
            trusted(sys_apps, self.host.prefix, True)
            for entry in sorted(sys_apps.iterdir()):
                if not (entry.name.startswith(('org.saildroid.', 'saildroid-')) and entry.suffix == '.desktop'):
                    continue
                if entry.is_symlink() or not entry.is_file():
                    continue
                trusted(entry, self.host.prefix)
                raw = entry.read_text(encoding='utf-8')
                updated = raw.replace(LEGACY_ROOT + '/', STABLE_ROOT + '/').replace(LEGACY_ROOT, STABLE_ROOT)
                if updated != raw:
                    atomic_file(entry, updated.encode('utf-8'), stat.S_IMODE(entry.stat().st_mode))
                    system_desktops.append(entry.name)
        bin_links = []
        sdtool_updated = False
        bin_dir = self.host.path('/home/art/bin')
        if bin_dir.exists():
            trusted(bin_dir, self.host.prefix, True)
            for entry in sorted(bin_dir.iterdir()):
                if entry.is_symlink():
                    target = os.readlink(entry)
                    new_target = (target
                                  .replace('/' + LEGACY_LINK_NAME + '/', '/current/')
                                  .replace('../' + LEGACY_LINK_NAME + '/', '../current/'))
                    if target == LEGACY_ROOT:
                        new_target = STABLE_ROOT
                    elif target == '../' + LEGACY_LINK_NAME:
                        new_target = '../current'
                    if new_target != target:
                        tmp = bin_dir / ('.saildroid-link-' + entry.name + '-' + str(os.getpid()))
                        require(not tmp.exists() and not tmp.is_symlink(), 'Temporary bin link already exists')
                        tmp.symlink_to(new_target)
                        try:
                            os.replace(tmp, entry)
                            fsync_directory(bin_dir)
                        finally:
                            if tmp.is_symlink():
                                tmp.unlink()
                        bin_links.append(entry.name)
            sdtool = bin_dir / 'sdtool.py'
            if sdtool.exists() or sdtool.is_symlink():
                trusted(sdtool, self.host.prefix)
                raw = sdtool.read_text(encoding='utf-8')
                updated = raw.replace(LEGACY_ROOT, STABLE_ROOT)
                if updated != raw:
                    atomic_file(sdtool, updated.encode('utf-8'), stat.S_IMODE(sdtool.stat().st_mode))
                    sdtool_updated = True
        systemd_units = []
        unit = self.host.path('/etc/systemd/system/saildroid-permissions.service')
        if unit.exists() or unit.is_symlink():
            trusted(unit, self.host.prefix)
            lines = unit.read_text(encoding='utf-8').splitlines(keepends=True)
            changed = False
            out_lines = []
            for line in lines:
                if line.lstrip().startswith('ExecStart=') and LEGACY_ROOT in line:
                    line = line.replace(LEGACY_ROOT, STABLE_ROOT)
                    changed = True
                out_lines.append(line)
            if changed:
                atomic_file(unit, ''.join(out_lines).encode('utf-8'), stat.S_IMODE(unit.stat().st_mode))
                systemd_units.append('/etc/systemd/system/saildroid-permissions.service')
        legacy_removed = False
        if self.legacy_link.exists() or self.legacy_link.is_symlink():
            require(self.legacy_link.is_symlink(), LEGACY_LINK_NAME + ' must be a symlink; directories are never replaced')
            require(self.link.is_symlink(), 'Cannot remove legacy link before /home/art/current exists')
            self.legacy_link.unlink()
            fsync_directory(self.legacy_link.parent)
            legacy_removed = True
        return dict(user_desktops=user_result['rewritten'], system_desktops=system_desktops,
                    bin_links=bin_links, sdtool_updated=sdtool_updated,
                    systemd_units=systemd_units, legacy_link_removed=legacy_removed)

    def migrate(self):
        self.host.check_session(self.account)
        self.prepare(binder=False)
        self.check_pending()
        self.quiet()
        if self.legacy_link.exists() or self.legacy_link.is_symlink():
            require(self.legacy_link.is_symlink(), LEGACY_LINK_NAME + ' must be a symlink; directories are never replaced')
            if self.read_link() is None:
                self.switch(os.readlink(self.legacy_link))
        require(self.read_link() is not None, 'No active runtime link to migrate')
        migrated = self._migrate_paths()
        self.quiet()
        return dict(status='migrated', active_link=self.read_link(), **migrated)

    def history(self):
        path = self.state / 'history.json'
        if not path.exists():
            return []
        trusted(path, self.host.prefix)
        return document(path)

    def check_pending(self):
        require(not (self.state / 'pending.json').exists(), 'Interrupted transaction found; run recover before another switch')

    def change(self, release_id):
        self.host.check_session(self.account)
        release = self.host.path(RELEASES + '/' + release_id)
        target = self.verify(release)
        # Provisioning must also be able to finish a previous partial attempt.
        self.prepare(binder=False)
        self.check_pending()
        if hasattr(self.host, 'stop_permissions_if_idle'):
            self.host.stop_permissions_if_idle()
        self.quiet()
        self.host.prepare_binder(self.account, release)
        self.make_directory('/home/art/runtime/binder', self.account['uid'], 0o700)
        old_link = self.read_link()
        if old_link is None and (self.legacy_link.exists() or self.legacy_link.is_symlink()):
            require(self.legacy_link.is_symlink(), LEGACY_LINK_NAME + ' must be a symlink; directories are never replaced')
            old_link = os.readlink(self.legacy_link)
        old = self.previous(old_link)
        same = bool(old and old['path'] == target['path'])
        records = self.installed()
        backup = self.host.user_files(self.account, 'snapshot', self.launcher_paths(records))
        for relative, value in backup.items():
            if value:
                text = base64.b64decode(value['data']).decode()
                lines = text.splitlines()
                commands = [line[5:] for line in lines if line.startswith('Exec=')]
                require(len(commands) == 1 and commands[0].startswith(('/home/art/', RELEASES + '/', str(self.host.path('/home/art')) + '/', str(self.host.path(RELEASES)) + '/')),
                        'Launcher namespace collision: ' + relative)
                if relative.endswith('.service'):
                    require('Name=' + Path(relative).stem in lines, 'D-Bus launcher identity differs: ' + relative)
        wrapper_existed = self.wrapper(create=False)
        history = self.history()
        transaction = dict(schema='saildroid-activation-transaction-v1', before_link=old_link, before=old,
                           after=target, launchers_before=backup, wrapper_existed=wrapper_existed,
                           created_epoch=time.time(), account=self.account['name'])
        atomic_json(self.state / 'pending.json', dict(transaction, history_before=history))
        try:
            self.quiet()
            self.wrapper()
            self.switch(str(release))
            self.ctl_wrapper(release)
            self.refresh(release, release, records)
            self._migrate_paths()
            self.quiet()
            committed = history if same else history + [transaction]
            if same and history and history[-1]['after']['path'] == target['path']:
                committed = history[:-1] + [dict(history[-1], after=target)]
            atomic_json(self.state / 'history.json', committed)
            (self.state / 'pending.json').unlink()
            fsync_directory(self.state)
        except BaseException:
            self.switch(old_link)
            self.host.user_files(self.account, 'restore', backup)
            if not wrapper_existed:
                wrapper = self.host.path('/home/art/bin/saildroid-open')
                if wrapper.is_symlink():
                    wrapper.unlink()
            atomic_json(self.state / 'history.json', history)
            (self.state / 'pending.json').unlink()
            fsync_directory(self.state)
            raise
        permissions_ready = False
        if hasattr(self.host, 'prepare_permissions'):
            permissions_ready = bool(self.host.prepare_permissions(self.account, release))
        if hasattr(self.host, 'prepare_device_props'):
            self.host.prepare_device_props(release)
        return dict(status='already-active' if same else 'activated', release=target, previous=old,
                    refreshed_apps=len(records), permissions_service=permissions_ready)

    def rollback(self):
        self.host.check_session(self.account)
        self.prepare()
        self.check_pending()
        if hasattr(self.host, 'stop_permissions_if_idle'):
            self.host.stop_permissions_if_idle()
        self.quiet()
        history = self.history()
        require(history, 'No activation to roll back')
        saved = history[-1]
        require(self.read_link() == saved['after']['path'], 'Active symlink changed outside setup; refusing rollback')
        current = self.verify(Path(saved['after']['path']), expected_manifest=saved['after']['manifest_sha256'])
        previous = saved['before']
        if previous:
            self.verify(Path(previous['path']), previous['legacy'], previous['manifest_sha256'])
        records = self.installed()
        backup = self.host.user_files(self.account, 'snapshot', self.launcher_paths(records))
        pending = dict(saved, rollback=True, rollback_launchers=backup, history_before=history)
        atomic_json(self.state / 'pending.json', pending)
        try:
            self.switch(saved['before_link'] if previous else None)
            if previous and not previous['legacy']:
                self.refresh(Path(previous['path']), Path(current['path']), records)
            elif previous:
                # A pre-helper immutable root has no trusted setup boot class.
                # Restore its exact prior launchers instead of bypassing ART's
                # hidden-API policy or editing that old release in place.
                self.host.user_files(self.account, 'restore', saved['launchers_before'])
                extra = {p: None for p in self.launcher_paths(records) if p not in saved['launchers_before']}
                self.host.user_files(self.account, 'restore', extra)
            else:
                self.host.user_files(self.account, 'restore', saved['launchers_before'])
                # Newly installed apps are preserved but cannot have a working
                # launcher without an active runtime. Remove only their entries.
                extra = {p: None for p in self.launcher_paths(records) if p not in saved['launchers_before']}
                self.host.user_files(self.account, 'restore', extra)
                if not saved['wrapper_existed']:
                    self.host.path('/home/art/bin/saildroid-open').unlink()
                self.ctl_wrapper(None)
            self.quiet()
            atomic_json(self.state / 'history.json', history[:-1])
            (self.state / 'pending.json').unlink()
            fsync_directory(self.state)
        except BaseException:
            self.switch(saved['after']['path'])
            self.wrapper()
            self.host.user_files(self.account, 'restore', backup)
            atomic_json(self.state / 'history.json', history)
            (self.state / 'pending.json').unlink()
            fsync_directory(self.state)
            raise
        if previous and hasattr(self.host, 'prepare_permissions'):
            self.host.prepare_permissions(self.account, Path(previous['path']))
        elif not previous and hasattr(self.host, 'remove_permissions_service'):
            self.host.remove_permissions_service()
        return dict(status='rolled-back', release=previous, app_data_preserved=True, launcher_refresh='restored-legacy-snapshot-open-manager-for-new-apps' if previous and previous['legacy'] else 'registry' if previous else 'unconfigured')

    def deactivate(self, release_id):
        require(ID.fullmatch(release_id), 'Unsafe release id')
        target_path = str(self.host.path(RELEASES + '/' + release_id))
        self.prepare(binder=False)
        if hasattr(self.host, 'stop_permissions_if_idle'):
            self.host.stop_permissions_if_idle()
        link = self.read_link()
        matches_active = False
        if link is not None:
            resolved = (self.link.parent / link).resolve() if not Path(link).is_absolute() else self.host.path(link)
            if self.host.fixture and str(link).startswith(str(self.host.prefix)):
                resolved = Path(link)
            matches_active = (str(resolved) == target_path)
        if matches_active:
            self.switch(None)
            wrapper = self.host.path('/home/art/bin/saildroid-open')
            if wrapper.is_symlink():
                wrapper.unlink()
            self.ctl_wrapper(None)
            if hasattr(self.host, 'remove_permissions_service'):
                self.host.remove_permissions_service()
            try:
                self.host.user_files(self.account, 'restore', {
                    '.local/share/applications/' + MANAGER_ID + '.desktop': None,
                    '.local/share/applications/saildroid-' + MANAGER + '.desktop': None,
                    '.local/share/dbus-1/services/' + MANAGER_ID + '.service': None,
                })
            except Exception:
                pass
        return dict(status='deactivated' if matches_active else 'inactive',
                    release_id=release_id, app_data_preserved=True)

    def recover(self):
        self.host.check_session(self.account)
        self.prepare()
        self.quiet()
        path = self.state / 'pending.json'
        require(path.exists(), 'No interrupted transaction')
        trusted(path, self.host.prefix)
        saved = document(path)
        require(self.read_link() in (saved['before_link'], saved['after']['path']),
                'Active symlink changed outside the interrupted transaction')
        # Recovery always restores the pre-operation pointer and desktop files.
        if saved.get('rollback'):
            target = saved['after']
            self.verify(Path(target['path']), expected_manifest=target['manifest_sha256'])
            self.switch(target['path'])
            self.wrapper()
            self.host.user_files(self.account, 'restore', saved['rollback_launchers'])
        else:
            old = saved['before']
            if old:
                self.verify(Path(old['path']), old['legacy'], old['manifest_sha256'])
            self.switch(saved['before_link'])
            self.host.user_files(self.account, 'restore', saved['launchers_before'])
            if not saved['wrapper_existed']:
                wrapper = self.host.path('/home/art/bin/saildroid-open')
                if wrapper.is_symlink():
                    wrapper.unlink()
        atomic_json(self.state / 'history.json', saved['history_before'])
        path.unlink()
        fsync_directory(self.state)
        return dict(status='recovered', active_link=self.read_link())

    def status(self):
        link = self.read_link()
        active = None
        if link is not None:
            resolved = (self.link.parent / link).resolve() if not Path(link).is_absolute() else self.host.path(link)
            if self.host.fixture and str(link).startswith(str(self.host.prefix)):
                resolved = Path(link)
            available = (resolved.parent in (self.host.path(RELEASES), self.host.path(LEGACY_RELEASES))
                         and resolved.is_dir() and (resolved / 'runtime.json').is_file())
            active = dict(path=str(resolved), available=available,
                          api=document(resolved / 'runtime.json').get('api') if available else None)
        history = self.history()
        previous = history[-1]['before'] if history and active and active['path'] == history[-1]['after']['path'] else None
        previous_available = bool(previous and Path(previous['path']).is_dir()
                                  and (Path(previous['path']) / ('install-manifest.json' if previous['legacy'] else MANIFEST)).is_file())
        status = 'ready' if active and active['available'] else 'missing-runtime' if active else 'unconfigured'
        return dict(status=status, active_link=link, active=active, previous=previous, previous_available=previous_available,
                    interrupted=(self.state / 'pending.json').exists(), busy=self.host.busy(),
                    user=self.account['name'], uid=self.account['uid'])

    def close(self):
        for fd, _ in reversed(self.handles):
            os.close(fd)
        self.handles.clear()


def main():
    if sys.argv[1:] == ['_user-files']:
        require(os.geteuid() != 0 and os.getuid() == os.geteuid(), 'User file step must be unprivileged')
        data = json.load(sys.stdin)
        print(json.dumps(user_files(data['home'], data['operation'], data['values'])))
        return
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('status')
    activate = sub.add_parser('activate')
    activate.add_argument('release')
    deactivate = sub.add_parser('deactivate')
    deactivate.add_argument('release')
    sub.add_parser('rollback')
    sub.add_parser('recover')
    sub.add_parser('migrate')
    args = parser.parse_args()
    os.environ['PATH'] = '/usr/sbin:/usr/bin:/sbin:/bin'
    host = Platform()
    host.check_system()
    setup = Setup(host)
    try:
        if args.command == 'activate':
            require(ID.fullmatch(args.release), 'Unsafe release id')
            result = setup.change(args.release)
        elif args.command == 'deactivate':
            require(ID.fullmatch(args.release), 'Unsafe release id')
            result = setup.deactivate(args.release)
        else:
            result = getattr(setup, args.command)()
        print(json.dumps(result, indent=2, sort_keys=True))
    finally:
        setup.close()


if __name__ == '__main__':
    try:
        main()
    except (RuntimeError, OSError, ValueError, KeyError) as error:
        print('SAILDROID_SETUP=failed|' + str(error), file=sys.stderr)
        sys.exit(1)

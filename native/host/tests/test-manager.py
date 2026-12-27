#!/usr/bin/env python3
"""Real-process native manager gates on a disposable VM session bus."""
from pathlib import Path
import ast, subprocess, json, sys, time, fcntl, os, select, signal, socket, struct

root = Path(sys.argv[1])
exe = root / 'libexec/saildroid-host'
children = []
def line(p):
    assert select.select([p.stdout], [], [], 6)[0], 'fixture response deadline'
    raw = p.stdout.readline()
    assert raw, 'fixture EOF'
    return json.loads(raw)


def start(key, role='activity', owner='', package='', headless=False):
    args = [str(exe), key, role, owner]
    if package or headless:
        args.append(package)
    if headless:
        args.append('headless')
    p = subprocess.Popen(
        args, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    children.append(p)
    return p, line(p)


def request(p, text):
    p.stdin.write(text + '\n')
    p.stdin.flush()
    return line(p)


def stop(p):
    if p.poll() is None:
        try:
            os.killpg(p.pid, signal.SIGCONT)
        except OSError:
            pass
        try:
            p.stdin.write('exit\n')
            p.stdin.flush()
            p.wait(timeout=4)
        except Exception:
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=3)


def proc_state(pid):
    try:
        text = Path(f'/proc/{pid}/status').read_text()
        for ln in text.splitlines():
            if ln.startswith('State:'):
                return ln.split()[1]
    except FileNotFoundError:
        return 'X'
    return '?'


def proc_cgroup_frozen(pid):
    try:
        for ln in Path(f'/proc/{pid}/cgroup').read_text().splitlines():
            if ln.startswith('0::'):
                rel = ln[3:]
                if not rel.startswith('/'):
                    rel = '/' + rel
                ev = Path('/sys/fs/cgroup' + rel) / 'cgroup.events'
                if ev.is_file():
                    for eln in ev.read_text().splitlines():
                        if eln.strip() == 'frozen 1':
                            return True
    except OSError:
        pass
    return False


def is_frozen(pid):
    return proc_state(pid) == 'T' or proc_cgroup_frozen(pid)


def wait_frozen(pid, expected_frozen, timeout=4.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if is_frozen(pid) == expected_frozen:
            return
        time.sleep(0.02)
    raise AssertionError(
        f'pid {pid} frozen={is_frozen(pid)} (state={proc_state(pid)}, cg={proc_cgroup_frozen(pid)}), '
        f'expected {expected_frozen}'
    )


def wait_state(pid, expected, timeout=4.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        st = proc_state(pid)
        if st in expected:
            return st
        time.sleep(0.02)
    raise AssertionError(f'pid {pid} did not reach state {expected}, stuck at {proc_state(pid)}')


def gdbus_call(method, *args):
    cmd = [
        'gdbus', 'call', '--session',
        '--dest', 'org.saildroid.HostManager',
        '--object-path', '/org/saildroid/HostManager',
        '--method', f'org.saildroid.HostManager1.{method}',
        *args,
    ]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=4)


def start_daemon(extra_env=None):
    env = dict(os.environ)
    env['SAILDROID_FREEZE_COOLDOWN_MS'] = '250'
    env['SAILDROID_FREEZE_COVER_FALLBACK_MS'] = '700'
    env['SAILDROID_THAW_COOLDOWN_MS'] = '200'
    if extra_env:
        env.update(extra_env)
    d = subprocess.Popen([str(exe), '--session'], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
    for _ in range(60):
        r = gdbus_call('GetState', 'org.example.probe')
        if r.returncode == 0:
            return d
        time.sleep(0.05)
    raise AssertionError('manager readiness')


def get_state_json(key):
    r = gdbus_call('GetState', key)
    assert r.returncode == 0, r.stderr
    # Output is "('...',)\n"
    inner = r.stdout.strip()
    assert inner.startswith("('") and inner.endswith("',)")
    raw = bytes(inner[2:-3], 'utf-8').decode('unicode_escape')
    return json.loads(raw)


daemon = start_daemon()
try:
    a, ra = start('org.example.a')
    assert ra['accepted'] and ra['pid'] == a.pid
    dup, rd = start('org.example.a')
    assert not rd['accepted'] and rd['pid'] == a.pid
    dup.wait(timeout=3)
    b, rb = start('org.example.b')
    assert rb['accepted'] and rb['pid'] == b.pid and b.pid != a.pid
    assert request(a, 'TryAcquireHeavy')['reply'] == '(true,)'
    assert request(b, 'TryAcquireHeavy')['reply'] == '(false,)'
    c, rc = start('org.example.c')
    assert request(c, 'TryAcquireHeavy')['reply'] == '(false,)'
    assert request(a, 'ReleaseHeavy')['reply'] == '()'
    assert request(c, 'TryAcquireHeavy')['reply'] == '(false,)'
    assert request(b, 'TryAcquireHeavy')['reply'] == '(true,)'
    assert 'error' in request(b, 'SetState org.example.a closing')
    assert 'error' in request(a, 'Close org.example.a stale-generation')
    assert a.poll() is None, 'stale close reached the live generation'

    rt_base = Path(f'/run/user/{os.getuid()}')
    if not rt_base.exists():
        rt_base = Path(os.environ['XDG_RUNTIME_DIR'])
    lock = open(rt_base / 'saildroid/org.example.a.lock', 'r+')
    try:
        fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        raise AssertionError('live host update lock missing')
    except BlockingIOError:
        pass

    wrong, rw = start('org.example.a.service.bad', 'service', 'wrong-generation')
    assert 'error' in rw
    wrong.wait(timeout=3)
    service, rs = start('org.example.a.service.123', 'service', ra['launch_id'])
    assert rs['accepted']
    helper = request(a, 'SpawnHelper')['helper_pid']
    stop(a)
    immediate, ri = start('org.example.a')
    assert ri['accepted'] and ri['launch_id'] != ra['launch_id']
    stop(immediate)
    for _ in range(60):
        if service.poll() is not None:
            break
        time.sleep(0.05)
    assert service.poll() is not None, 'service survived its owner'
    for _ in range(60):
        try:
            stat = Path('/proc/' + str(helper) + '/stat').read_text()
            state = stat[stat.rfind(') ') + 2:].split()[0]
            if state in ('Z', 'X'):
                break
        except FileNotFoundError:
            break
        time.sleep(0.05)
    else:
        raise AssertionError('helper outlived retired application family')
    assert b.poll() is None and c.poll() is None, 'unrelated app ended'
    for _ in range(60):
        try:
            fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            break
        except BlockingIOError:
            time.sleep(0.05)
    else:
        raise AssertionError('Retired relaunch retained installation lock')
    blocked, rblocked = start('org.example.a')
    assert 'error' in rblocked
    blocked.wait(timeout=3)
    fcntl.lockf(lock, fcntl.LOCK_UN)
    lock.close()
    again, rnew = start('org.example.a')
    assert rnew['accepted'] and rnew['launch_id'] != ra['launch_id']
    stop(b)
    for _ in range(60):
        value = request(c, 'TryAcquireHeavy')['reply']
        if value == '(true,)':
            break
        time.sleep(0.05)
    assert value == '(true,)', 'dead heavy owner retained admission'

    # Forged persistent metadata must not be re-adopted or signalled on restart.
    unrelated = subprocess.Popen(['/bin/sleep', '30'])
    children.append(unrelated)
    raw = Path('/proc/' + str(unrelated.pid) + '/stat').read_text()
    fields = raw[raw.rfind(') ') + 2:].split()
    forged = rt_base / 'saildroid/org.example.forged.json'
    forged.write_text(json.dumps(dict(
        schema=3, pid=unrelated.pid, start_ticks=int(fields[19]),
        boot=Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
        component=str(root), package='org.example.forged', role='activity', launch_id='forged'
    )))
    daemon.terminate()
    daemon.wait(timeout=3)
    daemon = start_daemon()
    for _ in range(60):
        st = get_state_json('org.example.c')
        if st.get('launch_id') == rc['launch_id']:
            break
        time.sleep(0.05)
    else:
        raise AssertionError('manager did not re-adopt live host')
    assert request(c, 'GetState org.example.forged')['reply'] == "('{\"running\":false}',)"
    assert unrelated.poll() is None, 'unrelated executable was signalled'
    forged.unlink()
    unrelated.terminate()
    unrelated.wait(timeout=3)

    base_sig = request(c, 'SignalCount')['signals']
    assert request(c, 'SetState org.example.c art-running')['reply'] == '()'
    woke1 = request(c, f'WaitSignal {base_sig}')
    assert woke1['woke'] and woke1['signals'] > base_sig, 'StateChanged signal did not wake client on SetState'
    base_sig2 = woke1['signals']
    assert request(c, 'TryAcquireHeavy')['reply'] == '(true,)'
    assert request(c, 'ReleaseHeavy')['reply'] == '()'
    woke2 = request(c, f'WaitSignal {base_sig2}')
    assert woke2['woke'] and woke2['signals'] > base_sig2, 'StateChanged signal did not wake client on ReleaseHeavy'

    assert request(c, 'ClipboardGet') == {'seq': 0, 'text': '', 'html': ''}
    assert request(c, 'ClipboardPut {"seq":1,"origin":"org.example.c","text":"héllo 世界 😀","html":"<b>héllo</b>"}') == {'reply': '()'}
    clip1 = request(again, 'ClipboardGet')
    assert clip1 == {'seq': 1, 'text': 'héllo 世界 😀', 'html': '<b>héllo</b>'}, clip1
    assert 'error' in request(c, 'ClipboardPut {"seq":2,"origin":"bad/pkg","text":"x","html":""}')
    assert 'error' in request(c, 'ClipboardPut {"seq":2,"origin":"org.example.c","repeat_bytes":1048577,"html":""}')
    assert request(again, 'ClipboardGet') == clip1, 'rejected ClipboardPut clobbered session cache'
    assert request(again, 'ClipboardPut {"seq":0,"origin":"org.example.a","text":"","html":""}') == {'reply': '()'}
    assert request(c, 'ClipboardGet') == {'seq': 0, 'text': '', 'html': ''}
    assert request(c, 'ClipboardPut {"seq":1,"origin":"org.example.c","text":"after-clear","html":""}') == {'reply': '()'}
    clip2 = request(again, 'ClipboardGet')
    assert clip2['seq'] > clip1['seq'] and clip2['text'] == 'after-clear' and clip2['html'] == '', clip2

    # W1: Unix-FD media clipboard round-trip, MIME allowlist, 16 MiB cap, and clear-on-text-clear.
    assert request(c, 'ClipboardGetMedia') == {'seq': 0, 'mime': '', 'size': 0, 'data': ''}
    assert request(c, 'ClipboardPutMedia {"seq":1,"origin":"org.example.c","mime":"image/png","data":"PNGDATA1234"}') == {'reply': '()'}
    m1 = request(again, 'ClipboardGetMedia')
    assert m1['seq'] > 0 and m1['mime'] == 'image/png' and m1['size'] == 11 and m1['data'] == 'PNGDATA1234', m1
    assert 'error' in request(c, 'ClipboardPutMedia {"seq":2,"origin":"org.example.c","mime":"image/svg+xml","data":"<svg/>"}')
    assert 'error' in request(c, 'ClipboardPutMedia {"seq":2,"origin":"org.example.c","mime":"image/png","repeat_bytes":16777217}')
    assert request(again, 'ClipboardGetMedia') == m1, 'rejected ClipboardPutMedia clobbered session media'
    assert request(again, 'ClipboardPut {"seq":0,"origin":"org.example.a","text":"","html":""}') == {'reply': '()'}
    assert request(c, 'ClipboardGetMedia')['seq'] == 0, 'ClipboardPut(seq=0) must also clear session media'

    props_path = rt_base / 'saildroid/host-props.bin'
    props_st = props_path.lstat()
    assert (props_st.st_mode & 0o777) == 0o600 and props_st.st_size == 616, props_st
    raw_props = props_path.read_bytes()
    magic, version, serial1, flags = struct.unpack_from('<IIII', raw_props, 0)
    tz1 = raw_props[616 - 92:616].split(b'\0', 1)[0].decode()
    assert magic == 0x53445052 and version == 1 and serial1 >= 2 and (serial1 & 1) == 0, (magic, version, serial1)
    assert (flags & 4) != 0 and tz1 == 'Asia/Shanghai', (flags, tz1)
    tz_base = request(c, 'TzSignalCount')['signals']
    lt_link = root / 'etc/localtime'
    lt_tmp = root / 'etc/localtime.next'
    lt_tmp.unlink(missing_ok=True)
    lt_tmp.symlink_to('/usr/share/zoneinfo/America/New_York')
    tz_t0 = time.monotonic()
    os.replace(lt_tmp, lt_link)
    woke_tz = request(c, f'WaitTzSignal {tz_base}')
    tz_elapsed_ms = (time.monotonic() - tz_t0) * 1000.0
    assert woke_tz['woke'] and woke_tz['zone'] == 'America/New_York' and tz_elapsed_ms < 500, (woke_tz, tz_elapsed_ms)
    raw_props2 = props_path.read_bytes()
    _, _, serial2, flags2 = struct.unpack_from('<IIII', raw_props2, 0)
    tz2 = raw_props2[616 - 92:616].split(b'\0', 1)[0].decode()
    assert serial2 > serial1 and (serial2 & 1) == 0 and (flags2 & 4) != 0 and tz2 == 'America/New_York', (
        serial1, serial2, flags2, tz2
    )

    # --- S1.3: Zero-poll exit (pidfd_open), freeze/thaw family, Wayland wake, guards ---

    # 1. Mapped window without WatchWaylandFd must NEVER freeze
    nowl, rnowl = start('org.example.nowl')
    assert request(nowl, 'SetState org.example.nowl art-running')['reply'] == '()'
    assert request(nowl, 'WindowEvent org.example.nowl mapped 1')['reply'] == '()'
    assert request(nowl, 'WindowEvent org.example.nowl first-frame 1')['reply'] == '()'
    assert request(nowl, 'WindowEvent org.example.nowl focus 0')['reply'] == '()'
    assert request(nowl, 'WindowEvent org.example.nowl visibility 3')['reply'] == '()'
    assert request(nowl, 'WindowEvent org.example.nowl cover-ready 1')['reply'] == '()'
    time.sleep(0.5)
    assert proc_state(nowl.pid) != 'T', 'mapped window without wayland_fd was frozen!'
    stop(nowl)

    # 2. Broker and manager must NEVER freeze
    wl_sock_path = root / 'wl-broker.sock'
    wl_srv_b = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    wl_srv_b.bind(str(wl_sock_path))
    wl_srv_b.listen(4)
    mgr_app, _ = start('org.saildroid.manager')
    assert request(mgr_app, 'SetState org.saildroid.manager art-running')['reply'] == '()'
    assert request(mgr_app, f'WatchWaylandPath {wl_sock_path}')['reply'] == '()'
    wl_conn_m, _ = wl_srv_b.accept()
    assert request(mgr_app, 'WindowEvent org.saildroid.manager mapped 1')['reply'] == '()'
    assert request(mgr_app, 'WindowEvent org.saildroid.manager first-frame 1')['reply'] == '()'
    assert request(mgr_app, 'WindowEvent org.saildroid.manager focus 0')['reply'] == '()'
    assert request(mgr_app, 'WindowEvent org.saildroid.manager visibility 3')['reply'] == '()'
    assert request(mgr_app, 'WindowEvent org.saildroid.manager cover-ready 1')['reply'] == '()'
    time.sleep(0.5)
    assert proc_state(mgr_app.pid) != 'T', 'org.saildroid.manager was frozen!'
    wl_conn_m.close()
    wl_srv_b.close()
    wl_sock_path.unlink(missing_ok=True)
    stop(mgr_app)

    # 3. Full package family freeze (activity + forked helper + service) + Wayland wake without reading byte
    wl_path = root / 'wl-freeze.sock'
    wl_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    wl_srv.bind(str(wl_path))
    wl_srv.listen(4)

    fz, rfz = start('org.example.freeze')
    assert rfz['accepted']
    fz_helper = request(fz, 'SpawnHelper')['helper_pid']
    fz_svc, rfz_svc = start('org.example.freeze.service.1', 'service', rfz['launch_id'], 'org.example.freeze')
    assert rfz_svc['accepted']

    assert request(fz, f'WatchWaylandPath {wl_path}')['reply'] == '()'
    wl_conn, _ = wl_srv.accept()
    assert request(fz, 'SetState org.example.freeze art-running')['reply'] == '()'
    assert request(fz_svc, 'SetState org.example.freeze.service.1 art-running')['reply'] == '()'
    assert request(fz, 'WindowEvent org.example.freeze mapped 1')['reply'] == '()'
    assert request(fz, 'WindowEvent org.example.freeze focus 0')['reply'] == '()'
    assert request(fz, 'WindowEvent org.example.freeze visibility 3')['reply'] == '()'
    assert request(fz, 'WindowEvent org.example.freeze cover-ready 1')['reply'] == '()'

    # The native startup icon is already mapped, but Android has not drawn.
    time.sleep(0.8)
    assert all(not is_frozen(pid) for pid in (fz.pid, fz_helper, fz_svc.pid)), (
        'background startup was frozen before its first Android frame'
    )
    first_frame = time.monotonic()
    assert request(fz, 'WindowEvent org.example.freeze first-frame 1')['reply'] == '()'

    # Wait for atomic freeze (cgroup-v2 or SIGSTOP) across activity + helper + service
    wait_frozen(fz.pid, True)
    assert time.monotonic() - first_frame >= 0.2, 'freeze cooldown did not restart at the first frame'
    wait_frozen(fz_helper, True)
    wait_frozen(fz_svc.pid, True)
    assert get_state_json('org.example.freeze').get('frozen') is True

    # Write 4-byte sentinel on compositor side -> instant wake WITHOUT consuming bytes
    t_wake0 = time.monotonic()
    wl_conn.sendall(b'WL01')
    wait_frozen(fz.pid, False, timeout=1.5)
    wait_frozen(fz_helper, False, timeout=1.5)
    wait_frozen(fz_svc.pid, False, timeout=1.5)
    assert (time.monotonic() - t_wake0) < 1.0, 'Wayland wake took too long'
    got = request(fz, 'ReadWayland 4')
    assert got == {'bytes': 'WL01'}, f'Host manager corrupted or consumed Wayland bytes: {got}'

    # 4. Freeze guards: wake-lock, audio-active, foreground-service, gpu-busy
    for guard_kind, cmd_on, cmd_off in [
        ('wake-lock', 'SetProcessFlag org.example.freeze wake-lock 1', 'SetProcessFlag org.example.freeze wake-lock 0'),
        ('audio-active', 'SetProcessFlag org.example.freeze.service.1 audio-active 1', 'SetProcessFlag org.example.freeze.service.1 audio-active 0'),
        ('foreground-service', 'SetProcessFlag org.example.freeze.service.1 foreground-service 1', 'SetProcessFlag org.example.freeze.service.1 foreground-service 0'),
        ('gpu-busy', 'WindowEvent org.example.freeze gpu-busy 1', 'WindowEvent org.example.freeze gpu-busy 0'),
    ]:
        target_proc = fz_svc if 'service.1' in cmd_on else fz
        assert request(target_proc, cmd_on)['reply'] == '()'
        time.sleep(0.45)
        assert not is_frozen(fz.pid), f'guard {guard_kind} failed to block freeze'
        assert request(target_proc, cmd_off)['reply'] == '()'
        wait_frozen(fz.pid, True)
        wait_frozen(fz_svc.pid, True)
        # Wake via Wayland for next iteration
        wl_conn.sendall(b'OK')
        wait_frozen(fz.pid, False, timeout=1.5)
        assert request(fz, 'ReadWayland 2') == {'bytes': 'OK'}

    # 5. Pre-thaw on Activate
    wait_frozen(fz.pid, True)
    r_act = gdbus_call('Activate', 'org.example.freeze', rfz['launch_id'])
    assert r_act.returncode == 0, r_act.stderr
    wait_frozen(fz.pid, False, timeout=1.5)
    assert 'activate' in request(fz, 'ControlLog')['commands']
    deadline_hr = time.monotonic() + 1.5
    while time.monotonic() < deadline_hr:
        if any(c.startswith('event host_resume:') for c in request(fz_svc, 'ControlLog')['commands']):
            break
        time.sleep(0.02)
    assert any(c.startswith('event host_resume:') for c in request(fz_svc, 'ControlLog')['commands']), (
        f"Expected host_resume event on sibling service after foreground thaw, got {request(fz_svc, 'ControlLog')}"
    )

    # 6. Pre-thaw on StartService (from package member or verify StartService pre-thaws)
    wait_frozen(fz.pid, True)
    # Thaw via StartService called by fz_svc? fz_svc is frozen too, so test Thaw + Close below,
    # and test StartService pre-thaw when a second un-frozen peer or same-package process calls it:
    # Let's test ActivateApplication pre-thaw + Close pre-thaw!
    r_act_app = gdbus_call('ActivateApplication', 'org.example.freeze', rfz['launch_id'])
    assert r_act_app.returncode == 0, r_act_app.stderr
    wait_frozen(fz.pid, False, timeout=1.5)
    assert request(fz, 'StartService org.example.freeze com.example.Svc org.example.freeze:svc')['reply'] == '()'

    # 7. Pre-thaw on Close
    wait_frozen(fz.pid, True)
    wait_frozen(fz_svc.pid, True)
    r_cls = gdbus_call('Close', 'org.example.freeze', rfz['launch_id'])
    assert r_cls.returncode == 0, r_cls.stderr
    wait_frozen(fz.pid, False, timeout=1.5)
    wait_frozen(fz_svc.pid, False, timeout=1.5)
    assert 'close' in request(fz, 'ControlLog')['commands']
    wl_conn.close()
    wl_srv.close()
    wl_path.unlink(missing_ok=True)
    stop(fz)
    for _ in range(60):
        if fz_svc.poll() is not None:
            break
        time.sleep(0.05)
    assert fz_svc.poll() is not None, 'frozen/thawed service survived owner exit'

    # 8. Zero-poll exit under Linux 4.9 fallback (SAILDROID_DISABLE_PIDFD=1 + SAILDROID_DISABLE_CGROUP_FREEZE=1)
    stop(c)
    stop(again)
    daemon.terminate()
    daemon.wait(timeout=3)
    daemon = start_daemon({
        'SAILDROID_DISABLE_PIDFD': '1',
        'SAILDROID_DISABLE_CGROUP_FREEZE': '1',
        'SAILDROID_ORPHAN_POLL_MS': '100',
    })
    caps_r = gdbus_call('KernelCaps')
    assert caps_r.returncode == 0, caps_r.stderr
    caps_json = json.loads(ast.literal_eval(caps_r.stdout.strip())[0])
    assert caps_json['schema'] == 'saildroid-kernel-caps-v1', caps_json
    assert caps_json['pidfd_open'] is False and caps_json['freeze_backend'] == 'sigstop', caps_json
    fb, rfb = start('org.example.fallback')
    assert rfb['accepted']
    t_exit = time.monotonic()
    stop(fb)
    for _ in range(40):
        st = get_state_json('org.example.fallback')
        if st.get('state') == 'exited':
            break
        time.sleep(0.02)
    else:
        raise AssertionError('NameOwnerChanged fallback did not retire dead host')
    assert (time.monotonic() - t_exit) < 0.8, 'NameOwnerChanged fallback retirement too slow'

    # 9. Linux 4.9 fallback when forked child inherits D-Bus + Wayland FDs and outlives parent:
    #    NameOwnerChanged never fires, yet orphan_monitor must retire the dead parent, reap the
    #    forked child, and close the Wayland socket (EOF) without any external GetState trigger.
    wl_fb_path = root / 'wl-fallback-orphan.sock'
    wl_srv_fb = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    wl_srv_fb.bind(str(wl_fb_path))
    wl_srv_fb.listen(4)
    fb2, rfb2 = start('org.example.fallback2')
    assert rfb2['accepted']
    assert request(fb2, f'WatchWaylandPath {wl_fb_path}')['reply'] == '()'
    wl_conn_fb, _ = wl_srv_fb.accept()
    fb2_helper = request(fb2, 'SpawnHelper')['helper_pid']
    stop(fb2)
    # Wait for EOF on compositor Wayland peer socket WITHOUT calling GetState first!
    deadline_fb = time.monotonic() + 3.0
    eof_seen = False
    while time.monotonic() < deadline_fb:
        rdy, _, _ = select.select([wl_conn_fb], [], [], 0.05)
        if rdy:
            data = wl_conn_fb.recv(16)
            if data == b'':
                eof_seen = True
                break
    assert eof_seen, 'Wayland socket stayed open after dead parent with forked helper under pidfd fallback'
    wait_state(fb2_helper, ('X', 'Z'), timeout=2.0)
    st_fb2 = get_state_json('org.example.fallback2')
    assert st_fb2.get('state') == 'exited' and st_fb2.get('running') is False, st_fb2
    wl_conn_fb.close()
    wl_srv_fb.close()
    wl_fb_path.unlink(missing_ok=True)

    # 10. Escaped setsid() helper daemon must be reaped via launch-id / cgroup even
    #     under Linux 4.9 fallback where PGID has changed and cgroup-v2 is disabled.
    ss_app, rss = start('org.example.setsid')
    assert rss['accepted']
    ss_helper = request(ss_app, 'SpawnSetsidHelper')['helper_pid']
    assert os.getpgid(ss_helper) != ss_app.pid, 'SpawnSetsidHelper did not escape PGID'
    stop(ss_app)
    wait_state(ss_helper, ('X', 'Z'), timeout=3.0)

    # 11. WindowEvent(closing, 1) prevents re-freeze and force-kills a wedged closing
    #     app after SAILDROID_CLOSE_GRACE_MS, while unmap cancels the kill timer;
    #     and standalone non-GMS --headless entries auto-retire on idle while GMS stays alive.
    daemon.terminate()
    daemon.wait(timeout=3)
    apps_tmp = root / 'tmp-apps-test'
    for pkg_name in ('org.example.headless', 'com.google.android.gms', 'org.example.cascade'):
        pdir = apps_tmp / pkg_name
        pdir.mkdir(parents=True, exist_ok=True)
        (pdir / 'record.json').write_text(json.dumps({'package': pkg_name}), encoding='utf-8')
    daemon = start_daemon({
        'SAILDROID_CLOSE_GRACE_MS': '500',
        'SAILDROID_HEADLESS_IDLE_MS': '400',
        'SAILDROID_LOWMEM_POLL_MS': '1000',
        'SAILDROID_APPS_DIR': str(apps_tmp),
    })
    # 11a. Wedged closing app gets killed even if it never exits on its own.
    wedged, rwedged = start('org.example.wedged')
    assert rwedged['accepted']
    assert request(wedged, 'SetState org.example.wedged art-running')['reply'] == '()'
    assert request(wedged, 'WindowEvent org.example.wedged mapped 1')['reply'] == '()'
    assert request(wedged, 'WindowEvent org.example.wedged closing 1')['reply'] == '()'
    for _ in range(60):
        if wedged.poll() is not None:
            break
        time.sleep(0.05)
    assert wedged.poll() is not None, 'wedged closing app survived close grace deadline'

    # 11b. Retained app that transitions closing -> unmapped must NOT be killed.
    ret_app, rret = start('org.example.retained')
    assert rret['accepted']
    assert request(ret_app, 'SetState org.example.retained art-running')['reply'] == '()'
    assert request(ret_app, 'WindowEvent org.example.retained mapped 1')['reply'] == '()'
    assert request(ret_app, 'WindowEvent org.example.retained closing 1')['reply'] == '()'
    assert request(ret_app, 'WindowEvent org.example.retained unmapped 1')['reply'] == '()'
    time.sleep(0.9)
    assert ret_app.poll() is None, 'unmapped retained app was erroneously killed'
    stop(ret_app)

    # 11c. Standalone non-GMS --headless entry auto-retires on idle; GMS stays alive.
    hl_app, rhl = start('org.example.headless', 'service', '', 'org.example.headless', headless=True)
    assert rhl['accepted']
    gms_app, rgms = start('com.google.android.gms', 'service', '', 'com.google.android.gms', headless=True)
    assert rgms['accepted']
    deadline_hl = time.monotonic() + 5.0
    hl_closed = False
    while time.monotonic() < deadline_hl:
        if hl_app.poll() is not None:
            hl_closed = True
            break
        try:
            cmds = request(hl_app, 'ControlLog')['commands']
            if 'close' in cmds:
                hl_closed = True
                break
        except Exception:
            if hl_app.poll() is not None:
                hl_closed = True
                break
        time.sleep(0.05)
    assert hl_closed, 'non-GMS standalone headless app did not idle-retire'
    assert gms_app.poll() is None, 'persistent GMS headless app was erroneously retired'
    assert 'close' not in request(gms_app, 'ControlLog')['commands'], 'GMS received idle close'
    stop(gms_app)

    # 11d. Closing a non-GMS activity cascades to leftover standalone headless service of same package.
    cas_svc, rcas_svc = start('org.example.cascade.service.1', 'service', '', 'org.example.cascade', headless=True)
    assert rcas_svc['accepted']
    cas_act, rcas_act = start('org.example.cascade', 'activity', '', 'org.example.cascade')
    assert rcas_act['accepted']
    stop(cas_act)
    for _ in range(60):
        if cas_svc.poll() is not None:
            break
        time.sleep(0.05)
    assert cas_svc.poll() is not None, 'leftover same-package headless service survived activity exit'

    print(
        'NATIVE_MANAGER=PASS|cases=dedup,concurrent-apps,fair-admission,lease-auth,'
        'stale-close,install-lock,service-generation,owner-cleanup,immediate-relaunch-cleanup,'
        'helper-group-cleanup,unrelated-survival,relaunch,dead-admission-release,'
        'manager-readoption,forged-executable-rejected,state-changed-signal,session-clipboard,'
        'host-props-mmap,timezone-changed-signal,'
        'no-wl-guard,manager-unfreezable,startup-first-frame-guard,family-sigstop-freeze,wayland-instant-wake-no-read,'
        'freeze-guards-4,activate-prethaw,close-prethaw,pidfd-fallback-zero-poll,'
        'pidfd-fallback-orphan-helper-reap,setsid-helper-reap,closing-grace-kill,'
        'unmap-cancels-close-kill,headless-idle-retire-gms-exempt,same-pkg-headless-cascade'
    )
finally:
    for p in children:
        try:
            stop(p)
        except Exception:
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=3)
    daemon.terminate()
    daemon.wait(timeout=3)
    try:
        rt_cleanup = Path(f'/run/user/{os.getuid()}')
        if not rt_cleanup.exists():
            rt_cleanup = Path(os.environ['XDG_RUNTIME_DIR'])
        (rt_cleanup / 'saildroid/host-props.bin').unlink(missing_ok=True)
    except Exception:
        pass

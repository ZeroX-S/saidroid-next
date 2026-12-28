#!/usr/bin/env python3
"""Automated end-to-end verification for saildroidctl unified CLI (W6)."""
import json
import os
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
CTL = REPO / 'scripts/cli/saildroidctl'


def start_mock_control_server(sock_path: Path):
    received = []
    stop = threading.Event()
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_path))
    os.chmod(sock_path, 0o600)
    srv.listen(4)
    srv.settimeout(0.2)

    def run():
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with conn:
                data = conn.recv(4096).decode('utf-8', 'replace').strip()
                received.append(data)
                if data == 'timing on':
                    reply = 'enabled\n'
                elif data == 'timing off':
                    reply = 'disabled\n'
                elif data == 'timing dump':
                    reply = 'dumped\n'
                elif data.startswith('trim '):
                    reply = 'trimmed\n'
                else:
                    reply = 'invalid\n'
                conn.sendall(reply.encode('utf-8'))
        srv.close()

    t = threading.Thread(target=run, daemon=True)
    t.start()
    return received, stop, t


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='sd-ctl-test-') as td:
        work = Path(td)
        rt = work / 'runtime'
        rt.mkdir()
        (rt / 'runtime.json').write_text(json.dumps({'release_id': '0.5.0-test', 'api': 28}), encoding='utf-8')
        (rt / 'framework/arm64').mkdir(parents=True)
        boot_art = rt / 'framework/arm64/boot.art'
        boot_art.write_bytes(b'boot')

        sdir = work / 'state'
        sdir.mkdir()
        ctrl_sock = sdir / 'window-com.example.demo.sock'
        received, stop_ev, srv_thread = start_mock_control_server(ctrl_sock)

        # Fake app log with sensitive secrets & GPU markers to test redaction + GPU detection.
        app_log = sdir / 'demo.log'
        app_log.write_text(
            'SDWEBHOST=transport|pref=auto|dmabuf_ext=1|dmabuf_host=1|wlproxy=1\n'
            'SDSYNCOBJ=probe|compositor=1|kernel_timeline=0|active=0|node=none\n'
            'SDWV_DMABUF=ready|socket=/tmp/wv.sock|dmabuf=1|syncobj=0|viewporter=1\n'
            'GET https://api.example.com/login?token=supersecret123&user=alice\n'
            'Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NSJ9.signaturexyz\n'
            'contact=alice@example.com password=hunter2\n',
            encoding='utf-8',
        )
        # Non-session metadata JSON (e.g. cpu-topology.json) must be ignored by status.
        (sdir / 'cpu-topology.json').write_text(json.dumps({'cpus': 8, 'uniform': False}), encoding='utf-8')
        (sdir / 'sessions').mkdir()
        (sdir / 'sessions' / 'com.example.demo.json').write_text(json.dumps({
            'package': 'com.example.demo',
            'app_id': 'org.saildroid.app.pdeadbeef',
            'role': 'app',
            'state': 'art-running',
            'pid': os.getpid(),
            'frozen': False,
            'control': str(ctrl_sock),
            'log': str(app_log),
        }), encoding='utf-8')

        # Sample W1/W3 timing JSONL file using real sdtiming.c short keys (t/sid/f/meta)
        tfile = sdir / 'timing-org.saildroid.app.pdeadbeef.jsonl'
        lines = []
        base = 1_000_000_000
        for fid in range(1, 11):
            t1 = base + fid * 20_000_000
            extra = 25_000_000 if fid in (3, 8) else 0
            lines.append(json.dumps({'f': fid, 'sid': 1, 't': t1, 's': 'T1_VSYNC_GRANT'}))
            lines.append(json.dumps({'f': fid, 'sid': 2, 't': t1 + 1_500_000 + extra, 's': 'T2_UI_DISPATCH'}))
            lines.append(json.dumps({'f': fid, 'sid': 3, 't': t1 + 4_500_000 + extra, 's': 'T3_DRAW_END'}))
            lines.append(json.dumps({'f': fid, 'sid': 4, 't': t1 + 5_000_000 + extra, 's': 'T4_SWAP_BEGIN'}))
            lines.append(json.dumps({'f': fid, 'sid': 5, 't': t1 + 6_200_000 + extra, 's': 'T5_SWAP_END'}))
            lines.append(json.dumps({'f': fid, 'sid': 6, 't': t1 + 7_000_000 + extra, 's': 'T6_WL_COMMIT'}))
        lines.append(json.dumps({'meta': 'summary', 'recorded': 60, 'written': 60, 'dropped': 0}))
        tfile.write_text('\n'.join(lines) + '\n', encoding='utf-8')

        # Fake installed apps for AOT staleness check
        adir = work / 'apps'
        (adir / 'com.example.fresh/oat/arm64').mkdir(parents=True)
        (adir / 'com.example.fresh/base.apk').write_bytes(b'apk')
        time.sleep(0.02)
        (adir / 'com.example.fresh/oat/arm64/base.odex').write_bytes(b'odex')
        (adir / 'com.example.missing').mkdir(parents=True)
        (adir / 'com.example.missing/base.apk').write_bytes(b'apk')

        settings_dir = work / 'settings'
        accounts_dir = work / 'accounts'
        env = dict(os.environ)
        env.update({
            'SAILDROID_RUNTIME_ROOT': str(rt),
            'SAILDROID_STATE_DIR': str(sdir),
            'SAILDROID_APPS_DIR': str(adir),
            'SAILDROID_SETTINGS_DIR': str(settings_dir),
            'SAILDROID_ACCOUNTS_DIR': str(accounts_dir),
            'SAILDROID_OPEN_BIN': '/bin/true',
        })

        ctl_override = os.environ.get('SAILDROID_TEST_CTL_BIN')
        if not ctl_override and os.environ.get('SAILDROID_TEST_RUNTIME_ROOT'):
            cand = Path(os.environ['SAILDROID_TEST_RUNTIME_ROOT']) / 'bin/saildroidctl'
            if cand.is_file() and cand.open('rb').read(4) == b'\x7fELF':
                ctl_override = str(cand)

        def run_ctl(*args, expect_rc=0):
            argv = [ctl_override, *args] if ctl_override else [sys.executable, str(CTL), *args]
            res = subprocess.run(argv, env=env, capture_output=True, text=True, timeout=10)
            assert res.returncode == expect_rc, f'{args} rc={res.returncode} stdout={res.stdout} stderr={res.stderr}'
            return res.stdout

        try:
            # 1. status --json
            st = json.loads(run_ctl('status', '--json'))
            assert st['release_id'] == '0.5.0-test', st
            assert st['live_count'] == 1, st
            assert st['instances'][0]['package'] == 'com.example.demo', st
            assert 'kernel_caps' in st and st['kernel_caps']['schema'] == 'saildroid-kernel-caps-v1', st

            # 2. gpu --json
            gpu = json.loads(run_ctl('gpu', '--json'))
            assert 'dmabuf_host=1' in gpu['observed_markers']['webview_transport'], gpu
            assert 'dmabuf=1' in gpu['observed_markers']['webview_dmabuf'], gpu

            # 3. launch --dry-run with --resolution, --dpi, --timing, --webview-mode, --opt-in-ns-sandbox
            launch = json.loads(run_ctl(
                'launch', 'com.example.demo',
                '--resolution', '1280x720', '--dpi', '320', '--timing',
                '--webview-mode', 'dmabuf', '--opt-in-ns-sandbox', '--dry-run',
            ))
            assert '--resolution' in launch['cmd'] and '1280x720' in launch['cmd'], launch
            assert '--dpi' in launch['cmd'] and '320' in launch['cmd'], launch
            assert '--timing' in launch['cmd'] and '--opt-in-ns-sandbox' in launch['cmd'], launch
            assert launch['env_overrides']['SAILDROID_DISPLAY_WIDTH'] == '1280', launch
            assert launch['env_overrides']['SAILDROID_DISPLAY_HEIGHT'] == '720', launch
            assert launch['env_overrides']['SAILDROID_DISPLAY_DENSITY'] == '320', launch
            assert launch['env_overrides']['SAILDROID_FRAME_TIMING'] == '1', launch
            assert launch['env_overrides']['SAILDROID_WEBVIEW_MODE'] == 'dmabuf', launch
            assert launch['env_overrides']['SAILDROID_OPT_IN_NS_SANDBOX'] == '1', launch

            # Invalid resolution must fail with rc=2
            run_ctl('launch', 'com.example.demo', '--resolution', '99999x100', '--dry-run', expect_rc=2)

            # 4. timing on / dump --analyze / off over live control Unix socket
            r_on = json.loads(run_ctl('timing', 'com.example.demo', 'on', '--json'))
            assert r_on['reply'] == 'enabled', r_on
            r_dump = json.loads(run_ctl('timing', 'com.example.demo', 'dump', '--analyze', '--json'))
            assert r_dump['control_reply'] == 'dumped', r_dump
            assert r_dump['frames'] == 10 and r_dump['jank_over_16_7ms_pct'] == 20.0, r_dump
            assert r_dump['stages']['T1_to_T2_ui_queue_ms']['p50'] == 1.5, r_dump
            r_off = json.loads(run_ctl('timing', 'com.example.demo', 'off', '--json'))
            assert r_off['reply'] == 'disabled', r_off

            # 5. trim over live control socket
            trim_out = run_ctl('trim', 'com.example.demo', '--level', '60')
            assert 'trimmed' in trim_out, trim_out
            assert received == ['timing on', 'timing dump', 'timing off', 'trim 60'], received

            # 6. aot --all --check-stale (1 fresh, 1 missing -> rc=1)
            aot = json.loads(run_ctl('aot', '--all', '--check-stale', '--json', expect_rc=1))
            statuses = {a['package']: a['status'] for a in aot['apps']}
            assert statuses == {'com.example.fresh': 'fresh', 'com.example.missing': 'missing_aot'}, statuses

            # 7. proxy set / status / clear + invalid proxy rejection
            p0 = json.loads(run_ctl('proxy', 'status', '--json'))
            assert p0['configured'] is False, p0
            p1 = json.loads(run_ctl('proxy', 'set', 'http://192.168.3.114:7890',
                                    '--excludes', 'localhost,127.0.0.1,10.0.0.0/8', '--json'))
            assert p1['configured'] is True and p1['host'] == '192.168.3.114' and p1['port'] == 7890, p1
            assert p1['excludes'] == 'localhost,127.0.0.1,10.0.0.0/8', p1
            p2 = json.loads(run_ctl('proxy', 'status', '--json'))
            assert p2['configured'] is True and p2['url'] == 'http://192.168.3.114:7890', p2
            assert ((settings_dir / 'http-proxy').stat().st_mode & 0o777) == 0o644
            run_ctl('proxy', 'set', 'socks5://127.0.0.1:1080', expect_rc=2)
            p3 = json.loads(run_ctl('proxy', 'clear', '--json'))
            assert p3['cleared'] is True and p3['existed'] is True, p3
            assert not (settings_dir / 'http-proxy').exists()

            # 8. microg status --json (both flat and versioned versions/<hash>/base.apk layout)
            (adir / 'com.google.android.gms').mkdir(parents=True)
            (adir / 'com.google.android.gms/base.apk').write_bytes(b'apk')
            (adir / 'com.google.android.gms/record.json').write_text(
                json.dumps({'versionName': '0.3.18.252432', 'versionCode': 252432036, 'label': 'microG Services'}),
                encoding='utf-8',
            )
            vdir = adir / 'com.android.vending/versions/abc123'
            vdir.mkdir(parents=True)
            (vdir / 'base.apk').write_bytes(b'apk')
            (adir / 'com.android.vending/record.json').write_text(
                json.dumps({
                    'versionName': '0.3.18.40226', 'versionCode': 84022636, 'label': 'microG Companion',
                    'apk': str(vdir / 'base.apk'), 'installAot': {'status': 'ready'},
                }),
                encoding='utf-8',
            )
            mg = json.loads(run_ctl('microg', 'status', '--json'))
            assert mg['gms_installed'] is True and mg['vending_installed'] is True, mg
            assert mg['packages']['com.google.android.gms']['version_name'] == '0.3.18.252432', mg
            assert mg['packages']['com.android.vending']['aot_ready'] is True, mg

            # 9. diag-bundle + strict privacy redaction check
            bundle = work / 'diag.tar.gz'
            diag_out = run_ctl('diag-bundle', '-o', str(bundle))
            assert 'redacted=true' in diag_out and bundle.is_file(), diag_out
            assert (bundle.stat().st_mode & 0o777) == 0o600
            with tarfile.open(bundle, 'r:gz') as tf:
                names = set(tf.getnames())
                assert 'saildroid-diag/status.json' in names
                assert 'saildroid-diag/gpu.json' in names
                assert 'saildroid-diag/logs/com.example.demo.log' in names
                assert 'saildroid-diag/timing/com.example.demo-summary.json' in names
                redacted_log = tf.extractfile('saildroid-diag/logs/com.example.demo.log').read().decode('utf-8')
                for secret in ('supersecret123', 'eyJhbGciOiJIUzI1NiJ9', 'alice@example.com', 'hunter2'):
                    assert secret not in redacted_log, f'Secret leaked into diag-bundle: {secret}'
                assert '[redacted]' in redacted_log and '[email-redacted]' in redacted_log

            # 10. Multi-API policy CLI (when testing native C++ saildroidctl ELF)
            if ctl_override:
                ap0 = json.loads(run_ctl('api', 'status', '--json'))
                assert ap0['schema'] == 'saildroid-api-policy-v1' and len(ap0['slots']) == 3, ap0
                assert ap0.get('single_slot_only') is True, ap0
                ap1 = json.loads(run_ctl('api', 'set', '28', '--json'))
                assert ap1['global_mode'] == 'manual' and ap1['manual_api'] == 28, ap1
                ap2 = json.loads(run_ctl('api', 'app', 'com.example.demo', '28', '--json'))
                assert ap2['per_app'] == {} and ap2['effective_global_api'] == 28, ap2
                ap3 = json.loads(run_ctl('api', 'set', 'auto', '--json'))
                assert ap3['global_mode'] == 'auto', ap3
                sl = json.loads(run_ctl('slot', 'list', '--json'))
                assert [s['slot_id'] for s in sl] == ['api28', 'api33', 'api35'], sl
        finally:
            stop_ev.set()
            srv_thread.join(timeout=2)

    print('SAILDROIDCTL_CLI=PASS|status=ok|gpu=ok|launch=ok|timing=ok|trim=ok|aot=ok|proxy=ok|microg=ok|diag_redacted=ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())

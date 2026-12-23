#!/usr/bin/env python3
"""Verify W2 Sailfish OS sailfish-fpd (org.sailfishos.fingerprint1) bridge:
1. Java state-machine contracts (permission gate, hardware absent fallback, retry,
   cancel, background auto-abort, honest authenticatorId == 0).
2. Live D-Bus round-trip against an isolated mock org.sailfishos.fingerprint1 daemon
   when --hostapi-so is provided (real libsdhostapi.so JNI -> GDBus -> mock fpd).
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


MOCK_FPD_C = r'''
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *kXml =
    "<node>"
    " <interface name='org.sailfishos.fingerprint1'>"
    "  <method name='GetState'><arg type='s' direction='out'/></method>"
    "  <method name='GetAll'><arg type='as' direction='out'/></method>"
    "  <method name='Identify'><arg type='b' direction='out'/></method>"
    "  <method name='Abort'><arg type='b' direction='out'/></method>"
    "  <method name='MockTrigger'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>"
    "  <method name='MockStats'><arg type='i' direction='out'/><arg type='i' direction='out'/></method>"
    "  <signal name='Identified'><arg type='s'/></signal>"
    "  <signal name='VerificationFailed'/>"
    "  <signal name='AcquisitionInfo'><arg type='s'/></signal>"
    "  <signal name='ErrorInfo'><arg type='s'/></signal>"
    "  <signal name='StateChanged'><arg type='s'/></signal>"
    " </interface>"
    "</node>";

static int g_identify_calls = 0;
static int g_abort_calls = 0;
static int g_identifying = 0;
static GDBusConnection *g_conn = NULL;

static void handle_call(GDBusConnection *conn, const gchar *sender,
                        const gchar *path, const gchar *iface,
                        const gchar *method, GVariant *params,
                        GDBusMethodInvocation *inv, gpointer user_data) {
    (void)sender; (void)path; (void)iface; (void)user_data;
    if (strcmp(method, "GetState") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", g_identifying ? "FPSTATE_IDENTIFYING" : "FPSTATE_IDLE"));
    } else if (strcmp(method, "GetAll") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        g_variant_builder_add(&b, "s", "Right Thumb");
        g_variant_builder_add(&b, "s", "Left Index");
        g_dbus_method_invocation_return_value(inv, g_variant_new("(as)", &b));
    } else if (strcmp(method, "Identify") == 0) {
        g_identify_calls++;
        g_identifying = 1;
        g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", TRUE));
    } else if (strcmp(method, "Abort") == 0) {
        g_abort_calls++;
        g_identifying = 0;
        g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", TRUE));
    } else if (strcmp(method, "MockStats") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(ii)", g_identify_calls, g_abort_calls));
    } else if (strcmp(method, "MockTrigger") == 0) {
        const char *sig = "", *arg = "";
        g_variant_get(params, "(&s&s)", &sig, &arg);
        if (strcmp(sig, "Identified") == 0) {
            g_identifying = 0;
            g_dbus_connection_emit_signal(conn, NULL, "/org/sailfishos/fingerprint1",
                "org.sailfishos.fingerprint1", "Identified", g_variant_new("(s)", arg), NULL);
        } else if (strcmp(sig, "VerificationFailed") == 0) {
            g_dbus_connection_emit_signal(conn, NULL, "/org/sailfishos/fingerprint1",
                "org.sailfishos.fingerprint1", "VerificationFailed", NULL, NULL);
        } else if (strcmp(sig, "AcquisitionInfo") == 0) {
            g_dbus_connection_emit_signal(conn, NULL, "/org/sailfishos/fingerprint1",
                "org.sailfishos.fingerprint1", "AcquisitionInfo", g_variant_new("(s)", arg), NULL);
        } else if (strcmp(sig, "ErrorInfo") == 0) {
            g_identifying = 0;
            g_dbus_connection_emit_signal(conn, NULL, "/org/sailfishos/fingerprint1",
                "org.sailfishos.fingerprint1", "ErrorInfo", g_variant_new("(s)", arg), NULL);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
    }
}

static const GDBusInterfaceVTable kVTable = { handle_call, NULL, NULL, {0} };

int main(void) {
    GError *err = NULL;
    g_conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!g_conn) {
        fprintf(stderr, "mock-fpd bus failed: %s\n", err ? err->message : "unknown");
        return 2;
    }
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(kXml, &err);
    if (!info) return 3;
    guint reg = g_dbus_connection_register_object(g_conn, "/org/sailfishos/fingerprint1",
        info->interfaces[0], &kVTable, NULL, NULL, &err);
    if (!reg) return 4;
    GVariant *r = g_dbus_connection_call_sync(g_conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", "org.sailfishos.fingerprint1", 4u),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (!r) return 5;
    g_variant_unref(r);
    fprintf(stdout, "MOCK_FPD_READY\n");
    fflush(stdout);
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    return 0;
}
'''


BINDER_SHIM = r'''
package android.os;
import java.io.FileDescriptor;
public class Binder implements IBinder {
    private IInterface owner;
    private String descriptor;
    public Binder() {}
    public static int getCallingUid() { return 10000; }
    public static int getCallingPid() { return 1234; }
    public static long clearCallingIdentity() { return 0L; }
    public static void restoreCallingIdentity(long token) {}
    public void attachInterface(IInterface owner, String descriptor) {
        this.owner = owner;
        this.descriptor = descriptor;
    }
    public String getInterfaceDescriptor() { return descriptor; }
    public IInterface queryLocalInterface(String d) {
        return this.descriptor != null && this.descriptor.equals(d) ? owner : null;
    }
    public boolean pingBinder() { return true; }
    public boolean isBinderAlive() { return true; }
    public void dump(FileDescriptor fd, String[] args) {}
    public void dumpAsync(FileDescriptor fd, String[] args) {}
    public void shellCommand(FileDescriptor in, FileDescriptor out, FileDescriptor err,
                             String[] args, ShellCallback cb, ResultReceiver rr) {}
    public boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return onTransact(code, data, reply, flags);
    }
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return false;
    }
    public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException {}
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) { return true; }
}
'''


PROBE_JAVA = r'''
import android.Manifest;
import android.hardware.fingerprint.Fingerprint;
import android.hardware.fingerprint.FingerprintManager;
import android.hardware.fingerprint.IFingerprintService;
import android.hardware.fingerprint.IFingerprintServiceReceiver;
import android.os.Binder;
import android.os.IBinder;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

public final class FingerprintBridgeProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        String mode = args.length > 0 ? args[0] : "unit";
        if ("live-dbus".equals(mode)) {
            testLiveDbus(args[1]);
            System.out.println("FINGERPRINT_LIVE_DBUS=PASS");
            return;
        }
        testUnitContracts();
        System.out.println("FINGERPRINT_UNIT=PASS");
    }

    private static void testUnitContracts() throws Exception {
        IFingerprintService svc = IFingerprintService.Stub.asInterface(SdFingerprintService.binder());
        final AtomicInteger authCalls = new AtomicInteger(0);
        final AtomicInteger cancelCalls = new AtomicInteger(0);
        final AtomicReference<Long> lastSession = new AtomicReference<Long>(0L);
        final boolean[] hwPresent = { false };
        final String[][] enrolled = { new String[0] };

        SdFingerprintService.setBackendForTesting(new SdFingerprintService.FingerprintBackend() {
            @Override public boolean isHardwareDetected() { return hwPresent[0]; }
            @Override public String[] getEnrolledNames() { return enrolled[0]; }
            @Override public boolean authenticate(long sessionId) {
                authCalls.incrementAndGet();
                lastSession.set(sessionId);
                return true;
            }
            @Override public void cancel(long sessionId) {
                cancelCalls.incrementAndGet();
            }
        });
        try {
            // 1. Permission gate enforced.
            SdFingerprintService.setPermissionCheckerForTesting(new SdFingerprintService.PermissionChecker() {
                @Override public boolean hasPermission(String p) { return false; }
            });
            try {
                svc.isHardwareDetected(0L, "com.example.vault");
                throw new AssertionError("Expected SecurityException without USE_FINGERPRINT");
            } catch (SecurityException expected) {}

            // 2. Grant USE_BIOMETRIC -> no hardware fallback cleanly returns false.
            SdFingerprintService.setPermissionCheckerForTesting(new SdFingerprintService.PermissionChecker() {
                @Override public boolean hasPermission(String p) {
                    return Manifest.permission.USE_BIOMETRIC.equals(p);
                }
            });
            require(!svc.isHardwareDetected(0L, "com.example.vault"), "Expected false without hardware");
            require(!svc.hasEnrolledFingerprints(0, "com.example.vault"), "Expected no prints without hardware");
            require(svc.getAuthenticatorId("com.example.vault") == 0L, "Must not fabricate TEE authenticatorId");

            // 3. Hardware present with 2 enrolled prints.
            hwPresent[0] = true;
            enrolled[0] = new String[] { "Right Thumb", "Left Index" };
            require(svc.isHardwareDetected(0L, "com.example.vault"), "Expected hardware detected");
            require(svc.hasEnrolledFingerprints(0, "com.example.vault"), "Expected enrolled prints");
            List<Fingerprint> fps = svc.getEnrolledFingerprints(0, "com.example.vault");
            require(fps.size() == 2 && "Right Thumb".contentEquals(fps.get(0).getName()), "Enrolled list mismatch");

            // 4. Authenticate -> acquired -> verification failed (retry stays active) -> identified!
            final List<String> events = new ArrayList<String>();
            final AtomicReference<Fingerprint> succeededFp = new AtomicReference<Fingerprint>();
            IFingerprintServiceReceiver recv = new IFingerprintServiceReceiver.Stub() {
                @Override public void onEnrollResult(long devId, int fingerId, int groupId, int rem) {}
                @Override public void onAcquired(long devId, int info, int vendor) { events.add("acq:" + info); }
                @Override public void onAuthenticationSucceeded(long devId, Fingerprint fp, int userId) {
                    succeededFp.set(fp);
                    events.add("ok:" + (fp != null ? fp.getName() : "null"));
                }
                @Override public void onAuthenticationFailed(long devId) { events.add("fail"); }
                @Override public void onError(long devId, int err, int vendor) { events.add("err:" + err); }
                @Override public void onRemoved(long devId, int fid, int gid, int rem) {}
                @Override public void onEnumerated(long devId, int fid, int gid, int rem) {}
            };
            IBinder tok = new Binder();
            svc.authenticate(tok, 0L, 0, recv, 0, "com.example.vault", null, null);
            require(svc.isClientActive(), "Expected active fingerprint session");
            long sid = lastSession.get();
            SdFingerprintService.onNativeEvent(sid, SdFingerprintService.EVT_ACQUIRED, 1, "FPACQUIRE_PARTIAL");
            SdFingerprintService.onNativeEvent(sid, SdFingerprintService.EVT_VERIFICATION_FAILED, 0, "");
            require(svc.isClientActive(), "Session should stay active after VerificationFailed for retry");
            SdFingerprintService.onNativeEvent(sid, SdFingerprintService.EVT_IDENTIFIED, 0, "Right Thumb");
            require(!svc.isClientActive(), "Session should finish after Identified");
            require(succeededFp.get() != null && "Right Thumb".contentEquals(succeededFp.get().getName()), "Matched finger mismatch");
            require(events.size() == 3 && "acq:1".equals(events.get(0)) && "fail".equals(events.get(1)) && "ok:Right Thumb".equals(events.get(2)),
                    "Unexpected event sequence: " + events);

            // 5. Explicit cancel calls backend.cancel and notifies CANCELED.
            events.clear();
            svc.authenticate(tok, 0L, 0, recv, 0, "com.example.vault", null, null);
            svc.cancelAuthentication(tok, "com.example.vault");
            require(!svc.isClientActive(), "Session should end after cancel");
            require(cancelCalls.get() == 1, "Expected 1 cancel call, got " + cancelCalls.get());
            require(events.contains("err:" + FingerprintManager.FINGERPRINT_ERROR_CANCELED), "Missing canceled error: " + events);

            // 6. Backgrounding host automatically aborts active authentication.
            events.clear();
            svc.authenticate(tok, 0L, 0, recv, 0, "com.example.vault", null, null);
            require(svc.isClientActive(), "Session should be active before background");
            SdFingerprintService.setHostForeground(false);
            require(!svc.isClientActive(), "Session must abort on background");
            require(cancelCalls.get() == 2, "Expected backend cancel on background, got " + cancelCalls.get());
            require(events.contains("err:" + FingerprintManager.FINGERPRINT_ERROR_CANCELED), "Missing background cancel error");

            // 7. Authenticating while backgrounded immediately rejects without touching backend.
            events.clear();
            int beforeBgAuth = authCalls.get();
            svc.authenticate(tok, 0L, 0, recv, 0, "com.example.vault", null, null);
            require(authCalls.get() == beforeBgAuth, "Background authenticate must not call backend");
            require(events.contains("err:" + FingerprintManager.FINGERPRINT_ERROR_CANCELED), "Background authenticate must report canceled");
        } finally {
            SdFingerprintService.setHostForeground(true);
            SdFingerprintService.setPermissionCheckerForTesting(null);
            SdFingerprintService.setBackendForTesting(null);
        }
    }

    private static void triggerMock(String sig, String arg) throws Exception {
        Process p = new ProcessBuilder(
                "gdbus", "call", "--system",
                "--dest", "org.sailfishos.fingerprint1",
                "--object-path", "/org/sailfishos/fingerprint1",
                "--method", "org.sailfishos.fingerprint1.MockTrigger",
                sig, arg).redirectErrorStream(true).start();
        require(p.waitFor(3, TimeUnit.SECONDS) && p.exitValue() == 0, "gdbus MockTrigger failed");
    }

    private static String mockStats() throws Exception {
        Process p = new ProcessBuilder(
                "gdbus", "call", "--system",
                "--dest", "org.sailfishos.fingerprint1",
                "--object-path", "/org/sailfishos/fingerprint1",
                "--method", "org.sailfishos.fingerprint1.MockStats").redirectErrorStream(true).start();
        byte[] out = p.getInputStream().readAllBytes();
        require(p.waitFor(3, TimeUnit.SECONDS) && p.exitValue() == 0, "gdbus MockStats failed");
        return new String(out, "UTF-8").trim();
    }

    private static void testLiveDbus(String hostApiSo) throws Exception {
        System.load(hostApiSo);
        SdFingerprintService.setPermissionCheckerForTesting(new SdFingerprintService.PermissionChecker() {
            @Override public boolean hasPermission(String p) {
                return Manifest.permission.USE_FINGERPRINT.equals(p);
            }
        });
        IFingerprintService svc = IFingerprintService.Stub.asInterface(SdFingerprintService.binder());
        require(svc.isHardwareDetected(0L, "com.example.live"), "Live D-Bus hardware detection failed");
        require(svc.hasEnrolledFingerprints(0, "com.example.live"), "Live D-Bus enrolled check failed");
        List<Fingerprint> fps = svc.getEnrolledFingerprints(0, "com.example.live");
        require(fps.size() == 2 && "Right Thumb".contentEquals(fps.get(0).getName()), "Live enrolled names mismatch");

        final CountDownLatch acquiredLatch = new CountDownLatch(1);
        final CountDownLatch failedLatch = new CountDownLatch(1);
        final CountDownLatch okLatch = new CountDownLatch(1);
        final CountDownLatch errLatch = new CountDownLatch(1);
        final AtomicReference<String> matched = new AtomicReference<String>();
        final AtomicInteger lastAcq = new AtomicInteger(-1);
        final AtomicInteger lastErr = new AtomicInteger(-1);

        IFingerprintServiceReceiver recv = new IFingerprintServiceReceiver.Stub() {
            @Override public void onEnrollResult(long d, int f, int g, int r) {}
            @Override public void onAcquired(long d, int info, int v) { lastAcq.set(info); acquiredLatch.countDown(); }
            @Override public void onAuthenticationSucceeded(long d, Fingerprint fp, int u) {
                matched.set(fp != null ? String.valueOf(fp.getName()) : "");
                okLatch.countDown();
            }
            @Override public void onAuthenticationFailed(long d) { failedLatch.countDown(); }
            @Override public void onError(long d, int err, int v) { lastErr.set(err); errLatch.countDown(); }
            @Override public void onRemoved(long d, int f, int g, int r) {}
            @Override public void onEnumerated(long d, int f, int g, int r) {}
        };

        IBinder tok = new Binder();
        svc.authenticate(tok, 0L, 0, recv, 0, "com.example.live", null, null);
        triggerMock("AcquisitionInfo", "FPACQUIRE_TOO_FAST");
        require(acquiredLatch.await(3, TimeUnit.SECONDS), "Timed out waiting for AcquisitionInfo");
        require(lastAcq.get() == 5, "Expected FPACQUIRE_TOO_FAST -> 5, got " + lastAcq.get());

        triggerMock("VerificationFailed", "");
        require(failedLatch.await(3, TimeUnit.SECONDS), "Timed out waiting for VerificationFailed");

        triggerMock("Identified", "Left Index");
        require(okLatch.await(3, TimeUnit.SECONDS), "Timed out waiting for Identified");
        require("Left Index".equals(matched.get()), "Expected Left Index, got " + matched.get());

        // Start a second session and verify background Abort() reaches mock sailfish-fpd.
        svc.authenticate(tok, 0L, 0, recv, 0, "com.example.live", null, null);
        SdFingerprintService.setHostForeground(false);
        require(errLatch.await(3, TimeUnit.SECONDS), "Timed out waiting for background cancel");
        require(lastErr.get() == FingerprintManager.FINGERPRINT_ERROR_CANCELED, "Expected CANCELED");
        String stats = mockStats();
        require(stats.contains("(2, 1)"), "Expected 2 Identify calls and 1 Abort call, got: " + stats);
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True)
    parser.add_argument('--hostapi-so', type=Path, default=None)
    args = parser.parse_args()

    java_home = Path(os.environ.get('JAVA_HOME', '/usr/lib/jvm/saildroid-jdk21'))
    javac = str(java_home / 'bin/javac')
    java = str(java_home / 'bin/java')

    with tempfile.TemporaryDirectory(prefix='sd-fp-bridge-') as tmp:
        tmp_dir = Path(tmp)
        probe_src = tmp_dir / 'FingerprintBridgeProbe.java'
        probe_src.write_text(PROBE_JAVA, encoding='utf-8')
        binder_src = tmp_dir / 'android/os/Binder.java'
        binder_src.parent.mkdir(parents=True, exist_ok=True)
        binder_src.write_text(BINDER_SHIM.lstrip('\n'), encoding='utf-8')
        probe_classes = tmp_dir / 'classes'
        probe_classes.mkdir()

        cp = f'{args.classes}:{args.framework}'
        subprocess.run([javac, '-cp', cp, '-d', str(probe_classes), str(binder_src), str(probe_src)], check=True)

        # 1. Unit contract verification
        out = subprocess.check_output(
            [java, '-cp', f'{probe_classes}:{args.classes}:{args.framework}', 'FingerprintBridgeProbe', 'unit'],
            text=True,
        )
        assert 'FINGERPRINT_UNIT=PASS' in out, out
        print(out.strip())

        # 2. Live D-Bus verification against isolated mock org.sailfishos.fingerprint1 daemon
        if args.hostapi_so and args.hostapi_so.is_file() and shutil.which('dbus-daemon') and shutil.which('gdbus'):
            mock_c = tmp_dir / 'mock-fpd.c'
            mock_c.write_text(MOCK_FPD_C, encoding='utf-8')
            mock_bin = tmp_dir / 'mock-fpd'
            gio_cflags = subprocess.check_output(['pkg-config', '--cflags', 'gio-2.0'], text=True).split()
            gio_libs = subprocess.check_output(['pkg-config', '--libs', 'gio-2.0'], text=True).split()
            subprocess.run(['gcc', '-O2', '-Wall', str(mock_c), *gio_cflags, '-o', str(mock_bin), *gio_libs], check=True)

            sock_path = tmp_dir / 'sysbus.sock'
            bus_addr = f'unix:path={sock_path}'
            dbus_proc = subprocess.Popen(
                ['dbus-daemon', '--session', '--nofork', '--address', bus_addr],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            mock_proc = None
            try:
                for _ in range(100):
                    if sock_path.exists():
                        break
                    time.sleep(0.02)
                assert sock_path.exists(), 'Isolated dbus-daemon socket did not appear'

                env = dict(os.environ)
                env['DBUS_SYSTEM_BUS_ADDRESS'] = bus_addr
                # Provide HostApi.java's static initializer with libsdhostapi.so location
                fake_root = tmp_dir / 'root'
                (fake_root / 'lib').mkdir(parents=True)
                os.symlink(args.hostapi_so.resolve(), fake_root / 'lib/libsdhostapi.so')
                env['ANDROID_ROOT'] = str(fake_root)

                mock_proc = subprocess.Popen(
                    [str(mock_bin)],
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                ready_line = mock_proc.stdout.readline().strip()
                assert ready_line == 'MOCK_FPD_READY', f'mock-fpd failed to start: {ready_line}'

                live_out = subprocess.check_output(
                    [
                        java, '-cp', f'{probe_classes}:{args.classes}:{args.framework}',
                        'FingerprintBridgeProbe', 'live-dbus', str(args.hostapi_so.resolve()),
                    ],
                    env=env,
                    text=True,
                )
                assert 'FINGERPRINT_LIVE_DBUS=PASS' in live_out, live_out
                print(live_out.strip())
            finally:
                if mock_proc is not None:
                    mock_proc.terminate()
                    try:
                        mock_proc.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        mock_proc.kill()
                dbus_proc.terminate()
                try:
                    dbus_proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    dbus_proc.kill()


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Verify API 28 SdClipboard service contract, listener notifications, 1 MiB cap, security bounds, and session fallback."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[3]

BINDER_SHIM = r'''
package android.os;
import java.io.FileDescriptor;
public class Binder implements IBinder {
    public static int testCallingUid = 10000;
    private IInterface owner;
    private String descriptor;
    public Binder() {}
    public static int getCallingUid() { return testCallingUid; }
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

PROCESS_SHIM = r'''
package android.os;
public class Process {
    public static int myUid() { return 10000; }
    public static int myPid() { return 1234; }
}
'''

SERVICE_MANAGER_SHIM = r'''
package android.os;
import java.util.HashMap;
public final class ServiceManager {
    private static final HashMap<String, IBinder> services = new HashMap<String, IBinder>();
    public static IBinder getService(String name) { return services.get(name); }
    public static IBinder getServiceOrThrow(String name) throws ServiceNotFoundException {
        IBinder s = services.get(name);
        if (s == null) throw new ServiceNotFoundException(name);
        return s;
    }
    public static void addService(String name, IBinder service) { services.put(name, service); }
    public static final class ServiceNotFoundException extends Exception {
        public ServiceNotFoundException(String name) { super("No service published for: " + name); }
    }
}
'''

VMRUNTIME_SHIM = r'''
package dalvik.system;
public class VMRuntime {
    private static final VMRuntime INSTANCE = new VMRuntime();
    public static VMRuntime getRuntime() { return INSTANCE; }
    public Object newUnpaddedArray(Class<?> c, int len) {
        return java.lang.reflect.Array.newInstance(c, len);
    }
    public int getTargetSdkVersion() { return 28; }
}
'''

HANDLER_SHIM = r'''
package android.os;
public class Handler {
    public interface Callback { boolean handleMessage(Message msg); }
    public Handler() {}
    public Handler(Looper looper) {}
    public void handleMessage(Message msg) {}
    public boolean sendEmptyMessage(int what) {
        Message m = new Message();
        m.what = what;
        handleMessage(m);
        return true;
    }
    public boolean sendMessage(Message msg) {
        if (msg != null && msg.callback != null) msg.callback.run();
        else handleMessage(msg);
        return true;
    }
    public boolean post(Runnable r) {
        if (r != null) r.run();
        return true;
    }
}
'''

MESSAGE_SHIM = r'''
package android.os;
public final class Message {
    public int what;
    Runnable callback;
    public static Message obtain(Handler h, Runnable r) {
        Message m = new Message();
        m.callback = r;
        return m;
    }
    public void setAsynchronous(boolean async) {}
}
'''

PROBE_JAVA = r'''
import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ClipboardManager;
import android.content.IClipboard;
import android.content.IOnPrimaryClipChangedListener;
import android.net.Uri;
import android.os.Binder;
import android.os.Handler;
import android.os.IBinder;
import android.os.ServiceManager;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.HashSet;
import java.util.concurrent.atomic.AtomicInteger;

public final class ClipboardContractProbe {
    static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    static final class FakeBackend implements SdClipboard.Backend {
        boolean windowUp = true;
        int callingUser = 0;
        int clipSetCalls = 0;
        int clipClearCalls = 0;
        long lastNativeSeq = 0;
        String lastNativeText = null;
        String lastNativeHtml = null;

        long sessionSeqCounter = 0;
        long sessionSeq = 0;
        String sessionText = "";
        String sessionHtml = "";

        @Override public boolean clipSet(long seq, String text, String html) {
            if (!windowUp) return false;
            clipSetCalls++;
            lastNativeSeq = seq;
            lastNativeText = text;
            lastNativeHtml = html;
            return true;
        }

        @Override public boolean clipClear() {
            if (!windowUp) return false;
            clipClearCalls++;
            lastNativeSeq = 0;
            lastNativeText = null;
            lastNativeHtml = null;
            return true;
        }

        @Override public void sessionPut(long seq, String originPackage, String text, String html) {
            long next = ++sessionSeqCounter;
            if (seq == 0L) {
                sessionSeq = 0L;
                sessionText = "";
                sessionHtml = "";
            } else {
                sessionSeq = next;
                sessionText = text != null ? text : "";
                sessionHtml = html != null ? html : "";
            }
        }

        @Override public String[] sessionGet() {
            if (sessionSeq == 0L) return null;
            return new String[]{
                Long.toUnsignedString(sessionSeq),
                sessionText,
                sessionHtml.isEmpty() ? null : sessionHtml
            };
        }

        @Override public boolean windowStarted() {
            return windowUp;
        }

        @Override public int callingUserId() {
            return callingUser;
        }
    }

    public static void main(String[] args) throws Exception {
        final String pkg = SdApkPackage.NAME;
        IBinder rawBinder = SdClipboard.binder();
        IClipboard service = IClipboard.Stub.asInterface(rawBinder);
        require(service != null && service.asBinder() == rawBinder, "Local IClipboard binder identity mismatch");

        // Confirm exact API 28 8-method interface coverage.
        HashSet<String> methods = new HashSet<String>();
        for (java.lang.reflect.Method m : IClipboard.class.getDeclaredMethods()) {
            methods.add(m.getName());
        }
        require(methods.equals(new HashSet<String>(Arrays.asList(
                "setPrimaryClip", "clearPrimaryClip", "getPrimaryClip",
                "getPrimaryClipDescription", "hasPrimaryClip",
                "addPrimaryClipChangedListener", "removePrimaryClipChangedListener",
                "hasClipboardText"))), "Unexpected API 28 IClipboard methods: " + methods);

        ServiceManager.addService("clipboard", rawBinder);
        FakeBackend fake = new FakeBackend();
        SdClipboard.Backend prev = SdClipboard.setBackendForTest(fake);
        try {
            // 1. Initial empty state
            require(!service.hasPrimaryClip(pkg), "Initially hasPrimaryClip must be false");
            require(service.getPrimaryClip(pkg) == null, "Initially getPrimaryClip must be null");
            require(service.getPrimaryClipDescription(pkg) == null, "Initially description must be null");
            require(!service.hasClipboardText(pkg), "Initially hasClipboardText must be false");

            // 2. Register listener and test set -> get, defensive copy, description, has, clear
            final AtomicInteger changes = new AtomicInteger();
            IOnPrimaryClipChangedListener listener = new IOnPrimaryClipChangedListener.Stub() {
                @Override public void dispatchPrimaryClipChanged() {
                    changes.incrementAndGet();
                }
            };
            service.addPrimaryClipChangedListener(listener, pkg);

            ClipData input = ClipData.newPlainText("note", "héllo 世界 😀");
            service.setPrimaryClip(input, pkg);
            input.addItem(new ClipData.Item("mutated-after-set"));

            require(changes.get() == 1, "Listener must fire once on setPrimaryClip, got " + changes.get());
            require(fake.clipSetCalls == 1 && "héllo 世界 😀".equals(fake.lastNativeText) && fake.lastNativeHtml == null,
                    "Native clipSet export mismatch");
            require(service.hasPrimaryClip(pkg), "hasPrimaryClip after set");
            require(service.hasClipboardText(pkg), "hasClipboardText after plain text set");

            ClipData got = service.getPrimaryClip(pkg);
            require(got != null && got.getItemCount() == 1, "Defensive copy failed on setPrimaryClip");
            require("héllo 世界 😀".equals(got.getItemAt(0).getText().toString()), "Clip text mismatch");
            got.addItem(new ClipData.Item("mutated-after-get"));
            require(service.getPrimaryClip(pkg).getItemCount() == 1, "Defensive copy failed on getPrimaryClip");

            ClipDescription desc = service.getPrimaryClipDescription(pkg);
            require(desc != null && "note".equals(desc.getLabel().toString())
                    && desc.hasMimeType(ClipDescription.MIMETYPE_TEXT_PLAIN), "ClipDescription mismatch");

            // 3. HTML + multi-item + URI extraction without ContentResolver stream opening
            ClipData htmlClip = ClipData.newHtmlText("rich", "Plain fallback", "<b>Bold &amp; text</b>");
            htmlClip.addItem(new ClipData.Item(Uri.parse("content://com.example.provider/doc/42")));
            service.setPrimaryClip(htmlClip, pkg);
            require(changes.get() == 2, "Listener must fire on second setPrimaryClip");
            require("Plain fallback\ncontent://com.example.provider/doc/42".equals(fake.lastNativeText),
                    "Multi-item + content:// URI plain export mismatch: " + fake.lastNativeText);
            require("<b>Bold &amp; text</b>".equals(fake.lastNativeHtml),
                    "HTML export mismatch: " + fake.lastNativeHtml);

            // URI-only clip: hasPrimaryClip=true, hasClipboardText=false (item 0 getText() is null)
            ClipData uriOnly = ClipData.newRawUri("link", Uri.parse("https://sailfishos.org/test"));
            service.setPrimaryClip(uriOnly, pkg);
            require(service.hasPrimaryClip(pkg) && !service.hasClipboardText(pkg),
                    "URI-only clip must report hasPrimaryClip=true and hasClipboardText=false");
            require("https://sailfishos.org/test".equals(fake.lastNativeText), "URI plain export mismatch");

            // 4. clearPrimaryClip
            int beforeClear = changes.get();
            service.clearPrimaryClip(pkg);
            require(changes.get() == beforeClear + 1, "clearPrimaryClip must notify listener once");
            require(fake.clipClearCalls == 1 && fake.sessionSeq == 0L, "clearPrimaryClip must clear native & session");
            require(!service.hasPrimaryClip(pkg) && service.getPrimaryClip(pkg) == null, "Clip must be null after clear");
            service.clearPrimaryClip(pkg);
            require(changes.get() == beforeClear + 1, "Redundant clearPrimaryClip must not re-fire listener");

            // 5. Validation & Security checks (null/empty clip, foreign package, cross-user)
            try {
                service.setPrimaryClip(null, pkg);
                throw new AssertionError("Null clip accepted");
            } catch (IllegalArgumentException expected) {}

            ClipData emptyItems = new ClipData(new ClipDescription("empty", new String[]{"text/plain"}),
                    new java.util.ArrayList<ClipData.Item>());
            try {
                service.setPrimaryClip(emptyItems, pkg);
                throw new AssertionError("Zero-item clip accepted");
            } catch (IllegalArgumentException expected) {}

            try {
                service.getPrimaryClip("com.other.foreign");
                throw new AssertionError("Foreign package accepted");
            } catch (SecurityException expected) {}

            try {
                service.setPrimaryClip(ClipData.newPlainText("", "x"), null);
                throw new AssertionError("Null callingPackage accepted");
            } catch (SecurityException expected) {}

            fake.callingUser = 1;
            try {
                service.hasPrimaryClip(pkg);
                throw new AssertionError("Cross-user call accepted");
            } catch (SecurityException expected) {
            } finally {
                fake.callingUser = 0;
            }

            // 6. Host clip delivery, empty non-null label, identical host clip dedup, HTML host clip, host clear
            int baseCount = changes.get();
            SdClipboard.onHostClip(10L, "From Sailfish Notes 🌍", null);
            require(changes.get() == baseCount + 1, "Host clip must notify listener");
            ClipData fromHost = service.getPrimaryClip(pkg);
            require(fromHost != null && "".equals(fromHost.getDescription().getLabel().toString()),
                    "Host clip label must be non-null empty string");
            require("From Sailfish Notes 🌍".equals(fromHost.getItemAt(0).getText().toString()),
                    "Host clip text mismatch");
            require("From Sailfish Notes 🌍".equals(fake.sessionText) && fake.sessionSeq > 0L,
                    "Host clip must update session cache");

            // Identical host clip must NOT fire listener again
            SdClipboard.onHostClip(11L, "From Sailfish Notes 🌍", null);
            SdClipboard.onHostClip(12L, "From Sailfish Notes 🌍", "");
            require(changes.get() == baseCount + 1, "Identical host clip must not notify listener");

            // Host HTML clip + HTML-only host clip fallback
            SdClipboard.onHostClip(13L, null, "<p>Sailfish <b>HTML</b></p>");
            require(changes.get() == baseCount + 2, "Distinct HTML host clip must notify listener");
            ClipData hostHtml = service.getPrimaryClip(pkg);
            require(hostHtml.getDescription().hasMimeType(ClipDescription.MIMETYPE_TEXT_HTML), "Expected HTML mime");
            require("<p>Sailfish <b>HTML</b></p>".equals(hostHtml.getItemAt(0).getHtmlText()), "Host HTML mismatch");
            require(hostHtml.getItemAt(0).getText().toString().contains("Sailfish HTML"),
                    "HTML-to-plain fallback mismatch: " + hostHtml.getItemAt(0).getText());

            // Host clear
            SdClipboard.onHostClip(0L, null, null);
            require(changes.get() == baseCount + 3 && !service.hasPrimaryClip(pkg) && fake.sessionSeq == 0L,
                    "Host clear must clear local clip and session cache");

            // 7. 1 MiB UTF-8 size limit (test multi-byte UTF-8 > 1 MiB even when char count < 1M)
            service.setPrimaryClip(ClipData.newPlainText("keep", "preserved"), pkg);
            int afterKeep = changes.get();
            char[] cjk = new char[400000]; // 400,000 * 3 UTF-8 bytes = 1,200,000 bytes > 1 MiB
            Arrays.fill(cjk, '中');
            String over1MiB = new String(cjk);
            require(over1MiB.getBytes(StandardCharsets.UTF_8).length > 1024 * 1024, "Expected >1 MiB UTF-8");
            try {
                service.setPrimaryClip(ClipData.newPlainText("big", over1MiB), pkg);
                throw new AssertionError("1 MiB+ clip was not rejected by setPrimaryClip");
            } catch (IllegalArgumentException expected) {}
            require("preserved".equals(service.getPrimaryClip(pkg).getItemAt(0).getText().toString()),
                    "Oversized setPrimaryClip clobbered existing clip");
            require(changes.get() == afterKeep, "Oversized setPrimaryClip must not notify listeners");

            SdClipboard.onHostClip(99L, over1MiB, null);
            require("preserved".equals(service.getPrimaryClip(pkg).getItemAt(0).getText().toString()),
                    "Oversized onHostClip clobbered existing clip");
            require(changes.get() == afterKeep, "Oversized onHostClip must not notify listeners");

            // 8. removePrimaryClipChangedListener stops callbacks
            service.removePrimaryClipChangedListener(listener);
            service.setPrimaryClip(ClipData.newPlainText("after-remove", "quiet"), pkg);
            require(changes.get() == afterKeep, "Removed listener must not receive callbacks");

            // 9. Windowless process session cache fallback & rich local clip preservation
            FakeBackend windowless = new FakeBackend();
            windowless.windowUp = false;
            windowless.sessionPut(1L, "org.other.saildroid", "From Session Cache", "<i>Cached</i>");
            SdClipboard.setBackendForTest(windowless);

            require(service.hasPrimaryClip(pkg), "Windowless process must read session cache");
            ClipData cachedClip = service.getPrimaryClip(pkg);
            require("From Session Cache".equals(cachedClip.getItemAt(0).getText().toString())
                    && "<i>Cached</i>".equals(cachedClip.getItemAt(0).getHtmlText()),
                    "Windowless session clip mismatch");

            // Setting a rich URI clip in windowless process preserves its Uri locally while exporting text to session
            ClipData richUri = ClipData.newRawUri("custom-label", Uri.parse("https://example.org/item"));
            service.setPrimaryClip(richUri, pkg);
            ClipData localBack = service.getPrimaryClip(pkg);
            require("custom-label".equals(localBack.getDescription().getLabel().toString())
                    && Uri.parse("https://example.org/item").equals(localBack.getItemAt(0).getUri()),
                    "Windowless process lost rich local ClipData after session roundtrip");

            // External session update supersedes local clip in windowless process
            windowless.sessionPut(2L, "org.other.saildroid", "Updated Session Clip", "");
            require("Updated Session Clip".equals(service.getPrimaryClip(pkg).getItemAt(0).getText().toString()),
                    "Windowless process did not observe newer session clip");

            // External session clear clears windowless process clip
            windowless.sessionPut(0L, "org.other.saildroid", "", "");
            require(!service.hasPrimaryClip(pkg) && service.getPrimaryClip(pkg) == null,
                    "Windowless process did not observe session clear");
        } finally {
            SdClipboard.setBackendForTest(prev);
        }

        System.out.println("CLIPBOARD_CONTRACT=PASS|api=28|methods=8|security=true|size_cap=1MiB|session_fallback=true");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    services_text = (REPO / 'scripts/device/SdServices.java').read_text(encoding='utf-8')
    assert 'register("clipboard", SdClipboard.binder());' in services_text, (
        'SdServices.java must register "clipboard" -> SdClipboard.binder()'
    )

    with tempfile.TemporaryDirectory(prefix='saildroid-clipboard-contract-') as tmp:
        root = Path(tmp)
        src_dir = root / 'src'
        out_dir = root / 'out'
        src_dir.mkdir()
        out_dir.mkdir()

        sources = []
        for rel, code in (
            ('android/os/Binder.java', BINDER_SHIM),
            ('android/os/Process.java', PROCESS_SHIM),
            ('android/os/ServiceManager.java', SERVICE_MANAGER_SHIM),
            ('dalvik/system/VMRuntime.java', VMRUNTIME_SHIM),
            ('android/os/Handler.java', HANDLER_SHIM),
            ('android/os/Message.java', MESSAGE_SHIM),
            ('ClipboardContractProbe.java', PROBE_JAVA),
        ):
            target = src_dir / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(code.lstrip('\n'), encoding='utf-8')
            sources.append(target)

        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8',
            '-classpath', cp,
            '-d', str(out_dir),
            *map(str, sources),
        ], check=True)

        run = subprocess.run(
            [
                'java',
                '-Dsaidroid.package=org.example.clipboardtest',
                '-classpath', os.pathsep.join([str(out_dir), cp]),
                'ClipboardContractProbe',
            ],
            capture_output=True,
            text=True,
            check=True,
            timeout=20,
        )
        assert 'CLIPBOARD_CONTRACT=PASS|' in run.stdout, run.stdout
        assert 'SDCLIPBOARD=too_large|' in run.stderr, run.stderr
        assert 'From Sailfish Notes' not in run.stderr and 'héllo 世界' not in run.stderr, (
            'SDCLIPBOARD logs must never include clipboard text content'
        )
        print(run.stdout.strip())


if __name__ == '__main__':
    main()

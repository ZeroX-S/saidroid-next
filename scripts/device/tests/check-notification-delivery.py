#!/usr/bin/env python3
"""Verify M1 Sailfish Lipstick notification bridge, click-to-PendingIntent, and policy toggle."""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile


CONTEXT = r'''
package android.content;
public class Context {
    public String getPackageName() { return "com.example.im"; }
    public String getOpPackageName() { return "com.example.im"; }
    public int getUserId() { return 1; }
}
'''

SERVICES = r'''
package android.os;
public class ServiceManager {
    public static IBinder notification;
    public static IBinder getService(String name) { return notification; }
}
'''

PACKAGE = r'''
import android.content.pm.ApplicationInfo;
public class SdApkPackage {
    public static final String NAME = "com.example.im";
    public static ApplicationInfo applicationInfo() {
        ApplicationInfo info = new ApplicationInfo();
        info.dataDir = System.getProperty("saildroid.test.data");
        info.nonLocalizedLabel = "Example IM";
        return info;
    }
}
'''

DIAGNOSTICS = r'''
public class SdRuntimeDiagnostics {
    public static UnsupportedOperationException unsupported(String owner, java.lang.reflect.Method method) {
        return new UnsupportedOperationException(owner + " " + method);
    }
}
'''

VM_RUNTIME = r'''
package dalvik.system;
public class VMRuntime {
    private static final VMRuntime runtime = new VMRuntime();
    public static VMRuntime getRuntime() { return runtime; }
    public Object newUnpaddedArray(Class<?> type, int count) {
        return java.lang.reflect.Array.newInstance(type, count);
    }
}
'''

PENDING_INTENT = r'''
package android.app;
public final class PendingIntent {
    public final String tag;
    public int sendCount = 0;
    public PendingIntent(String tag) { this.tag = tag; }
    public void send() { sendCount++; }
}
'''

PROBE = r'''
import android.app.INotificationManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.pm.ParceledListSlice;
import android.os.Bundle;
import android.os.Handler;
import android.os.ServiceManager;
import android.service.notification.StatusBarNotification;
import java.lang.reflect.Constructor;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public class NotificationDeliveryProbe {
    static final class Record {
        String pkg, key, tag, appName, title, body, iconPath, channelId;
        int id, priority, progress, progressMax;
        boolean ongoing;
    }

    static final class FakeHostNotifier implements SdNotificationPolicy.HostNotifier {
        boolean isAvailable = true;
        final List<Record> posted = new ArrayList<Record>();
        final List<String> cancelled = new ArrayList<String>();
        int cancelAllCount = 0;
        int nextHostId = 100;

        @Override public boolean available() { return isAvailable; }
        @Override public int post(String pkg, String key, String tag, int id, String appName,
                                  String title, String body, String iconPath, String channelId,
                                  int priority, int progress, int progressMax, boolean ongoing) {
            Record r = new Record();
            r.pkg = pkg; r.key = key; r.tag = tag; r.id = id; r.appName = appName;
            r.title = title; r.body = body; r.iconPath = iconPath; r.channelId = channelId;
            r.priority = priority; r.progress = progress; r.progressMax = progressMax;
            r.ongoing = ongoing;
            posted.add(r);
            return ++nextHostId;
        }
        @Override public void cancel(String pkg, String key) { cancelled.add(pkg + "|" + key); }
        @Override public void cancelAll(String pkg) { cancelAllCount++; }
    }

    static void require(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    static Notification makeNotification(String title, String text, String bigText,
                                         String channelId, int flags,
                                         int progress, int progressMax, PendingIntent pi) {
        Notification n = new Notification();
        Bundle extras = new Bundle();
        if (title != null) extras.putCharSequence(Notification.EXTRA_TITLE, title);
        if (text != null) extras.putCharSequence(Notification.EXTRA_TEXT, text);
        if (bigText != null) extras.putCharSequence(Notification.EXTRA_BIG_TEXT, bigText);
        if (progressMax > 0) {
            extras.putInt(Notification.EXTRA_PROGRESS, progress);
            extras.putInt(Notification.EXTRA_PROGRESS_MAX, progressMax);
        }
        n.extras = extras;
        n.flags = flags;
        n.contentIntent = pi;
        if (channelId != null) {
            try {
                java.lang.reflect.Field f = Notification.class.getDeclaredField("mChannelId");
                f.setAccessible(true);
                f.set(n, channelId);
            } catch (Throwable ignored) {}
        }
        return n;
    }

    public static void main(String[] args) throws Throwable {
        ServiceManager.notification = SdNotificationPolicy.binder();
        INotificationManager service = INotificationManager.Stub.asInterface(ServiceManager.notification);
        Constructor<NotificationManager> ctor = NotificationManager.class.getDeclaredConstructor(Context.class, Handler.class);
        ctor.setAccessible(true);
        NotificationManager manager = ctor.newInstance(new Context(), null);

        // 1. Default without HostApi -> disabled.
        require(!manager.areNotificationsEnabled(), "Default without host notifier must remain disabled");
        require(service.getPackageImportance("com.example.im") == NotificationManager.IMPORTANCE_NONE,
                "Default importance without host notifier must be IMPORTANCE_NONE");

        // 2. Attach mock Sailfish Lipstick host notifier.
        FakeHostNotifier fake = new FakeHostNotifier();
        SdNotificationPolicy.setHostNotifierForTesting(fake);
        require(manager.areNotificationsEnabled(), "Should be enabled with host notifier");
        require(service.getPackageImportance("com.example.im") == NotificationManager.IMPORTANCE_DEFAULT,
                "Importance should be DEFAULT when enabled");
        require(service.areNotificationsEnabledForPackage("com.example.im", 100000),
                "areNotificationsEnabledForPackage should be true when enabled");

        // 3. Post auto-cancel chat notification with BigText + PendingIntent + high priority.
        PendingIntent chatPi = new PendingIntent("chat-room-42");
        Notification chatNotif = makeNotification("Alice", "short", "Hello from Sailfish Lipstick!",
                "im_chat", Notification.FLAG_AUTO_CANCEL, 0, 0, chatPi);
        chatNotif.priority = Notification.PRIORITY_HIGH;
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "chat", 42, chatNotif, 1);
        require(fake.posted.size() == 1, "Expected 1 posted notification");
        Record r1 = fake.posted.get(0);
        require("Example IM".equals(r1.appName), "Expected app label Example IM, got " + r1.appName);
        require("Alice".equals(r1.title), "Title mismatch");
        require("Hello from Sailfish Lipstick!".equals(r1.body), "BigText should take precedence");
        require("chat:42".equals(r1.key), "Key mismatch: " + r1.key);
        require("im_chat".equals(r1.channelId), "Channel ID mismatch: " + r1.channelId);
        require(r1.priority == 1, "High priority should map to 1, got " + r1.priority);
        require(!r1.ongoing, "Chat notification should not be ongoing");

        // 4. Update in-place and verify active notifications don't duplicate.
        Notification chatUpdate = makeNotification("Alice", "Updated message", null,
                "im_chat", Notification.FLAG_AUTO_CANCEL, 0, 0, chatPi);
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "chat", 42, chatUpdate, 1);
        StatusBarNotification[] activeArr = service.getActiveNotifications("com.example.im");
        require(activeArr.length == 1, "Update must not duplicate active notification");
        require(fake.posted.size() == 2, "Update must re-post to host with same key");

        // 5. Low priority notification + cancelNotificationWithTag.
        Notification lowNotif = makeNotification("Sync", "Background sync", null, "sync", 0, 0, 0, null);
        lowNotif.priority = Notification.PRIORITY_LOW;
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "sync", 99, lowNotif, 1);
        require(fake.posted.size() == 3, "Low priority notification should post");
        require(fake.posted.get(2).priority == -1, "Low priority mismatch");
        service.cancelNotificationWithTag("com.example.im", "sync", 99, 1);
        require(fake.cancelled.contains("com.example.im|sync:99"), "Cancel should notify host");
        require(service.getActiveNotifications("com.example.im").length == 1, "Cancel should remove active entry");

        // 6. Ongoing progress notification (foreground download).
        PendingIntent dlPi = new PendingIntent("download-1");
        Notification dlNotif = makeNotification("Downloading update", "65%", null,
                null, Notification.FLAG_ONGOING_EVENT, 65, 100, dlPi);
        SdNotificationPolicy.postForegroundServiceNotification("DownloadSvc", 7, dlNotif);
        require(fake.posted.size() == 4, "Foreground service notification must post");
        Record r4 = fake.posted.get(3);
        require(r4.ongoing && r4.progress == 65 && r4.progressMax == 100, "Progress/ongoing mismatch");
        require(service.getActiveNotifications("com.example.im").length == 2, "Expected 2 active notifications");

        // 7. Simulate Lipstick ActionInvoked click on auto-cancel notification.
        SdNotificationPolicy.onHostNotificationClicked("chat:42");
        require(chatPi.sendCount == 1, "PendingIntent should have fired on click");
        require(service.getActiveNotifications("com.example.im").length == 1, "Auto-cancel should remove active notification");
        require(fake.cancelled.contains("com.example.im|chat:42"), "Auto-cancel should notify host");

        // 8. Simulate click on ongoing notification (no FLAG_AUTO_CANCEL): fires PI without removing.
        SdNotificationPolicy.onHostNotificationClicked("DownloadSvc:7");
        require(dlPi.sendCount == 1, "Ongoing PendingIntent should fire on click");
        require(service.getActiveNotifications("com.example.im").length == 1, "Ongoing notification should remain active");

        // 9. Cancel foreground notification & verify active empty.
        SdNotificationPolicy.cancelForegroundServiceNotification("DownloadSvc", 7);
        require(service.getActiveNotifications("com.example.im").length == 0, "Foreground cancel should clear active");

        // 10. Per-app policy toggle disables delivery & persists, while host backend stays available
        // so foreground services do not crash when notifications are muted.
        SdNotificationPolicy.setPolicyEnabled(false);
        require(!manager.areNotificationsEnabled(), "Disabling policy must disable notifications");
        require(!SdNotificationPolicy.isHostAvailable(), "Disabling policy must report host unavailable for delivery");
        require(SdNotificationPolicy.isHostBackendAvailable(), "Host backend must remain available when muted");
        require(fake.cancelAllCount == 1, "Disabling policy must cancelAll on host");
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "chat", 43, chatNotif, 1);
        require(fake.posted.size() == 4, "Disabled policy must block new notifications");
        SdNotificationPolicy.setPolicyEnabled(true);
        require(manager.areNotificationsEnabled(), "Re-enabling policy must restore delivery");

        // 11. Indeterminate progress maps to progressMax=100 (so host suppresses banner popup)
        // and rapid minor progress ticks are throttled while 100% completion delivers immediately.
        Notification indet = makeNotification("Installing", "Working...", null, "dl",
                Notification.FLAG_ONGOING_EVENT, 0, 0, null);
        indet.extras.putBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE, true);
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "dl", 77, indet, 1);
        require(fake.posted.size() == 5, "Indeterminate progress notification should post");
        require(fake.posted.get(4).progressMax == 100, "Indeterminate progress must map to progressMax=100");
        Notification p1 = makeNotification("DL", "50%", null, "dl", Notification.FLAG_ONGOING_EVENT, 50, 100, null);
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "dl", 78, p1, 1);
        Notification p2 = makeNotification("DL", "51%", null, "dl", Notification.FLAG_ONGOING_EVENT, 51, 100, null);
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "dl", 78, p2, 1);
        require(fake.posted.size() == 6, "Minor <5% rapid progress tick should be throttled");
        Notification pDone = makeNotification("DL", "100%", null, "dl", Notification.FLAG_ONGOING_EVENT, 100, 100, null);
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "dl", 78, pDone, 1);
        require(fake.posted.size() == 7, "100% progress completion must deliver immediately");

        // 12. Host user-dismissal removes active entry and fires deleteIntent.
        PendingIntent delPi = new PendingIntent("dismiss-88");
        Notification dismissNotif = makeNotification("Player", "Paused track", null, "media", 0, 0, 0, null);
        dismissNotif.deleteIntent = delPi;
        service.enqueueNotificationWithTag("com.example.im", "com.example.im", "media", 88, dismissNotif, 1);
        int activeBeforeDismiss = service.getActiveNotifications("com.example.im").length;
        SdNotificationPolicy.onHostNotificationDismissed("media:88");
        require(delPi.sendCount == 1, "Dismiss should fire deleteIntent");
        require(service.getActiveNotifications("com.example.im").length == activeBeforeDismiss - 1,
                "Dismiss should remove active entry");

        SdNotificationPolicy.resetForTesting();
        System.out.println("NOTIFICATION_DELIVERY=PASS|posted=8|clicks=2|dismiss=1|policy_toggle=ok|throttle=ok");
    }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    parser.add_argument('--source', type=Path)
    arguments = parser.parse_args()
    repository = Path(__file__).resolve().parents[3]
    source = arguments.source or repository / 'scripts/device/SdNotificationPolicy.java'
    spec = importlib.util.spec_from_file_location('text_fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    with tempfile.TemporaryDirectory(prefix='saildroid-notification-delivery-') as temporary:
        root = Path(temporary)
        sources = []
        for name, code in [
            ('android/os/Binder.java', fixture.BINDER),
            ('android/os/ServiceManager.java', SERVICES),
            ('dalvik/system/VMRuntime.java', VM_RUNTIME),
            ('android/os/Process.java', 'package android.os; public class Process { public static int myUid() { return 100000; } }'),
            ('android/content/Context.java', CONTEXT),
            ('android/app/PendingIntent.java', PENDING_INTENT),
            ('SdApkPackage.java', PACKAGE),
            ('SdToastQueue.java', 'import android.app.ITransientNotification; public final class SdToastQueue { public static void enqueue(ITransientNotification c, int d) throws Exception {} public static void cancel(ITransientNotification c) {} }'),
            ('SdRuntimeDiagnostics.java', DIAGNOSTICS),
            ('NotificationDeliveryProbe.java', PROBE),
        ]:
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding='utf-8', newline='\n')
            sources.append(path)
        policy = root / 'SdNotificationPolicy.java'
        policy.write_bytes(source.read_bytes())
        classes = root / 'classes'
        classes.mkdir()
        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8', '-cp', str(arguments.framework),
            '-d', str(classes), *map(str, sources), str(policy),
        ], check=True)
        command = [
            'java', '-Dsaildroid.test.data=' + str(root / 'data'), '-cp',
            os.pathsep.join(map(str, [classes, arguments.framework])),
            'NotificationDeliveryProbe',
        ]
        subprocess.run(command, check=True)


if __name__ == '__main__':
    main()

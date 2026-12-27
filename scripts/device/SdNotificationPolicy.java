import android.app.*;
import android.content.pm.ApplicationInfo;
import android.content.pm.ParceledListSlice;
import android.graphics.Bitmap;
import android.graphics.drawable.Icon;
import android.os.*;
import android.service.notification.StatusBarNotification;
import java.io.*;
import java.lang.reflect.*;
import java.nio.channels.FileLock;
import java.util.*;

/** Private channel metadata and Sailfish Lipstick notification bridge via HostApi. */
public final class SdNotificationPolicy implements InvocationHandler {
    public interface HostNotifier {
        boolean available();
        int post(String pkg, String key, String tag, int id, String appName,
                 String title, String body, String iconPath, String channelId,
                 int priority, int progress, int progressMax, boolean ongoing);
        void cancel(String pkg, String key);
        void cancelAll(String pkg);
    }

    private static final class ReflectionHostNotifier implements HostNotifier {
        private volatile boolean resolved;
        private Method mAvailable;
        private Method mPost;
        private Method mCancel;
        private Method mCancelAll;

        private void resolve() {
            if (resolved) return;
            synchronized (this) {
                if (resolved) return;
                try {
                    Class<?> api = Class.forName("org.saildroid.host.HostApi");
                    mAvailable = api.getMethod("notificationsAvailable");
                    mPost = api.getMethod("postNotification",
                            String.class, String.class, String.class, int.class,
                            String.class, String.class, String.class, String.class,
                            String.class, int.class, int.class, int.class, boolean.class);
                    mCancel = api.getMethod("cancelNotification", String.class, String.class);
                    mCancelAll = api.getMethod("cancelAllNotifications", String.class);
                } catch (Throwable ignored) {
                    mAvailable = null;
                } finally {
                    resolved = true;
                }
            }
        }

        @Override public boolean available() {
            resolve();
            if (mAvailable == null) return false;
            try {
                Object res = mAvailable.invoke(null);
                return Boolean.TRUE.equals(res);
            } catch (Throwable ignored) {
                return false;
            }
        }

        @Override public int post(String pkg, String key, String tag, int id, String appName,
                                  String title, String body, String iconPath, String channelId,
                                  int priority, int progress, int progressMax, boolean ongoing) {
            resolve();
            if (mPost == null) return 0;
            try {
                Object res = mPost.invoke(null, pkg, key, tag, id, appName, title, body,
                        iconPath, channelId, priority, progress, progressMax, ongoing);
                return (res instanceof Integer) ? ((Integer) res).intValue() : 0;
            } catch (Throwable ignored) {
                return 0;
            }
        }

        @Override public void cancel(String pkg, String key) {
            resolve();
            if (mCancel == null) return;
            try {
                mCancel.invoke(null, pkg, key);
            } catch (Throwable ignored) {
            }
        }

        @Override public void cancelAll(String pkg) {
            resolve();
            if (mCancelAll == null) return;
            try {
                mCancelAll.invoke(null, pkg);
            } catch (Throwable ignored) {
            }
        }
    }

    private static final class Posted {
        final String key;
        final String tag;
        final int id;
        final StatusBarNotification sbn;
        final PendingIntent contentIntent;
        final PendingIntent deleteIntent;
        final boolean autoCancel;
        final boolean ongoing;
        final String lastTitle;
        final String lastBody;
        final int lastProgress;
        final int lastProgressMax;
        final long lastPostedMs;

        Posted(String key, String tag, int id, StatusBarNotification sbn,
               PendingIntent contentIntent, PendingIntent deleteIntent,
               boolean autoCancel, boolean ongoing,
               String lastTitle, String lastBody, int lastProgress, int lastProgressMax,
               long lastPostedMs) {
            this.key = key;
            this.tag = tag;
            this.id = id;
            this.sbn = sbn;
            this.contentIntent = contentIntent;
            this.deleteIntent = deleteIntent;
            this.autoCancel = autoCancel;
            this.ongoing = ongoing;
            this.lastTitle = lastTitle;
            this.lastBody = lastBody;
            this.lastProgress = lastProgress;
            this.lastProgressMax = lastProgressMax;
            this.lastPostedMs = lastPostedMs;
        }
    }

    private static final HostNotifier DEFAULT_NOTIFIER = new ReflectionHostNotifier();
    private static volatile HostNotifier hostNotifier = DEFAULT_NOTIFIER;
    private static final SdNotificationPolicy instance = new SdNotificationPolicy();

    private final Binder binder = new Binder();
    private final INotificationManager service;
    private final LinkedHashMap<String, Posted> active = new LinkedHashMap<String, Posted>();

    private SdNotificationPolicy() {
        service = (INotificationManager) Proxy.newProxyInstance(
                INotificationManager.class.getClassLoader(),
                new Class<?>[]{INotificationManager.class}, this);
        binder.attachInterface(service, "android.app.INotificationManager");
    }

    public static IBinder binder() { return instance.binder; }

    public static void setHostNotifierForTesting(HostNotifier notifier) {
        hostNotifier = (notifier != null) ? notifier : DEFAULT_NOTIFIER;
    }

    public static void resetForTesting() {
        synchronized (instance) {
            instance.active.clear();
        }
        hostNotifier = DEFAULT_NOTIFIER;
    }

    public static boolean isHostBackendAvailable() {
        return hostNotifier.available();
    }

    public static boolean isHostAvailable() {
        return hostNotifier.available() && isPolicyEnabled();
    }

    private static void own(Object name) {
        if (!SdApkPackage.NAME.equals(name)) throw new SecurityException("Notification package differs");
    }

    private static void user(Object user) {
        if ((Integer) user != android.os.Process.myUid() / 100000) throw new SecurityException("Notification user differs");
    }

    private static void uid(Object uid) {
        if ((Integer) uid != android.os.Process.myUid()) throw new SecurityException("Notification UID differs");
    }

    private static File root() {
        String dataDir = SdApkPackage.applicationInfo().dataDir;
        File legacy = new File(dataDir, "files/saildroid-notification-policy");
        if (legacy.isDirectory()) return legacy;
        File root = new File(dataDir, "device-protected/notification-policy");
        if (!root.isDirectory() && !root.mkdirs()) throw new IllegalStateException("Notification policy storage unavailable");
        return root;
    }

    private static File policyFile() {
        return new File(root(), "policy.properties");
    }

    public static boolean isPolicyEnabled() {
        try {
            File file = policyFile();
            if (!file.isFile()) return true;
            Properties props = new Properties();
            try (FileInputStream in = new FileInputStream(file)) {
                props.load(in);
            }
            return !"false".equalsIgnoreCase(props.getProperty("notifications.enabled", "true").trim());
        } catch (Throwable ignored) {
            return true;
        }
    }

    public static void setPolicyEnabled(boolean enabled) {
        try {
            File file = policyFile();
            Properties props = new Properties();
            props.setProperty("notifications.enabled", enabled ? "true" : "false");
            File temp = File.createTempFile("policy-", ".properties", file.getParentFile());
            try (FileOutputStream out = new FileOutputStream(temp)) {
                props.store(out, "SailDroid notification policy");
                out.getFD().sync();
            }
            if (!temp.renameTo(file)) temp.delete();
        } catch (Throwable ignored) {
        }
        if (!enabled) {
            synchronized (instance) {
                instance.active.clear();
            }
            hostNotifier.cancelAll(SdApkPackage.NAME);
        }
    }

    private static File entry(String kind, String id) throws Exception {
        if (id == null || id.isEmpty()) throw new IllegalArgumentException("Notification channel ID required");
        byte[] hash = java.security.MessageDigest.getInstance("SHA-256").digest(id.getBytes("UTF-8"));
        StringBuilder key = new StringBuilder();
        for (byte b : hash) key.append(String.format(java.util.Locale.US, "%02x", b & 255));
        File directory = new File(root(), kind);
        if (!directory.isDirectory() && !directory.mkdirs()) throw new IOException("Notification metadata directory unavailable");
        return new File(directory, key + ".parcel");
    }

    private static <T> T read(File file, Parcelable.Creator<T> creator) throws Exception {
        if (!file.isFile()) return null;
        byte[] bytes = java.nio.file.Files.readAllBytes(file.toPath());
        Parcel parcel = Parcel.obtain();
        try {
            parcel.unmarshall(bytes, 0, bytes.length);
            parcel.setDataPosition(0);
            return creator.createFromParcel(parcel);
        } finally {
            parcel.recycle();
        }
    }

    private static void write(File file, Parcelable value) throws Exception {
        Parcel parcel = Parcel.obtain();
        File temporary = File.createTempFile("pending-", ".parcel", file.getParentFile());
        try {
            value.writeToParcel(parcel, 0);
            try (FileOutputStream output = new FileOutputStream(temporary)) {
                output.write(parcel.marshall());
                output.getFD().sync();
            }
            if (!temporary.renameTo(file)) throw new IOException("Cannot commit notification metadata");
        } finally {
            parcel.recycle();
            temporary.delete();
        }
    }

    private static <T> List<T> list(String kind, Parcelable.Creator<T> creator) throws Exception {
        ArrayList<T> result = new ArrayList<T>();
        File[] files = new File(root(), kind).listFiles();
        if (files != null) {
            for (File file : files) {
                if (file.getName().matches("[0-9a-f]{64}\\.parcel")) result.add(read(file, creator));
            }
        }
        return result;
    }

    private static String makeKey(String tag, int id) {
        String safeTag = (tag == null) ? "" : tag.replace('\n', '_').replace('\r', '_');
        if (safeTag.length() > 160) {
            safeTag = safeTag.substring(0, 140) + "_" + Integer.toHexString(safeTag.hashCode());
        }
        return safeTag + ":" + id;
    }

    private static String textOf(CharSequence cs) {
        return cs == null ? "" : cs.toString().trim();
    }

    private static String resolveAppName() {
        try {
            ApplicationInfo info = SdApkPackage.applicationInfo();
            if (info != null && info.nonLocalizedLabel != null) {
                String label = info.nonLocalizedLabel.toString().trim();
                if (!label.isEmpty()) return label;
            }
        } catch (Throwable ignored) {
        }
        try {
            Application app = ActivityThread.currentApplication();
            if (app != null && app.getPackageManager() != null) {
                CharSequence label = app.getPackageManager().getApplicationLabel(app.getApplicationInfo());
                if (label != null && label.length() > 0) return label.toString().trim();
            }
        } catch (Throwable ignored) {
        }
        return SdApkPackage.NAME;
    }

    private static long lastIconPruneMs;
    private static final long NOTIF_ICON_TTL_MS = 24L * 60L * 60L * 1000L;

    private static File notifIconsDir() {
        String runtimeDir = System.getenv("XDG_RUNTIME_DIR");
        if (runtimeDir == null || runtimeDir.isEmpty()) {
            runtimeDir = "/run/user/" + (android.os.Process.myUid() % 100000);
        }
        return new File(runtimeDir, "saildroid/notif-icons");
    }

    private static void pruneStaleNotifIcons(File dir) {
        long now = System.currentTimeMillis();
        if (now - lastIconPruneMs < 10L * 60L * 1000L) return;
        lastIconPruneMs = now;
        File[] files = dir.listFiles();
        if (files == null) return;
        long cutoff = now - NOTIF_ICON_TTL_MS;
        for (File f : files) {
            if (f.isFile() && f.lastModified() > 0 && f.lastModified() < cutoff) {
                f.delete();
            }
        }
    }

    private static String exportIconPath(Notification notification, String key) {
        Bitmap bmp = null;
        try {
            Icon large = notification.getLargeIcon();
            if (large != null) {
                Method getBitmap = Icon.class.getMethod("getBitmap");
                Object b = getBitmap.invoke(large);
                if (b instanceof Bitmap) bmp = (Bitmap) b;
            }
        } catch (Throwable ignored) {
        }
        if (bmp == null) {
            try {
                if (notification.largeIcon != null) bmp = notification.largeIcon;
            } catch (Throwable ignored) {
            }
        }
        if (bmp != null) {
            try {
                File dir = notifIconsDir();
                if (dir.isDirectory() || dir.mkdirs()) {
                    pruneStaleNotifIcons(dir);
                    String safeName = SdApkPackage.NAME + "-" + Integer.toHexString(key.hashCode()) + ".png";
                    File target = new File(dir, safeName);
                    File tmp = new File(dir, safeName + ".tmp");
                    try (FileOutputStream out = new FileOutputStream(tmp)) {
                        if (bmp.compress(Bitmap.CompressFormat.PNG, 90, out)) {
                            out.flush();
                            if (tmp.renameTo(target)) return target.getAbsolutePath();
                        }
                    } finally {
                        if (tmp.exists()) tmp.delete();
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        File appIcon = new File("/home/art/apps/" + SdApkPackage.NAME + "/icon.png");
        return appIcon.isFile() ? appIcon.getAbsolutePath() : "";
    }

    private static NotificationChannel findChannelQuietly(String channelId) {
        if (channelId == null || channelId.isEmpty()) return null;
        try {
            return read(entry("channels", channelId), NotificationChannel.CREATOR);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private void postNotificationLocked(String pkg, String opPkg, String tag, int id,
                                        Notification notification, int userId) {
        if (notification == null) return;
        if (!hostNotifier.available() || !isPolicyEnabled()) return;

        String channelId = "";
        try {
            if (notification.getChannelId() != null) channelId = notification.getChannelId();
        } catch (Throwable ignored) {
        }
        NotificationChannel channel = findChannelQuietly(channelId);
        if (channel != null && channel.getImportance() == NotificationManager.IMPORTANCE_NONE) {
            return;
        }

        String appName = resolveAppName();
        Bundle extras = notification.extras;
        String title = "";
        String body = "";
        int progress = 0;
        int progressMax = 0;
        if (extras != null) {
            title = textOf(extras.getCharSequence(Notification.EXTRA_TITLE));
            if (title.isEmpty()) title = textOf(extras.getCharSequence(Notification.EXTRA_TITLE_BIG));
            body = textOf(extras.getCharSequence(Notification.EXTRA_BIG_TEXT));
            if (body.isEmpty()) body = textOf(extras.getCharSequence(Notification.EXTRA_TEXT));
            if (body.isEmpty()) body = textOf(extras.getCharSequence(Notification.EXTRA_SUB_TEXT));
            if (body.isEmpty()) body = textOf(extras.getCharSequence(Notification.EXTRA_SUMMARY_TEXT));
            if (body.isEmpty()) {
                CharSequence[] lines = extras.getCharSequenceArray(Notification.EXTRA_TEXT_LINES);
                if (lines != null && lines.length > 0) {
                    StringBuilder sb = new StringBuilder();
                    for (CharSequence line : lines) {
                        String s = textOf(line);
                        if (!s.isEmpty()) {
                            if (sb.length() > 0) sb.append('\n');
                            sb.append(s);
                        }
                    }
                    body = sb.toString();
                }
            }
            boolean indeterminate = extras.getBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE, false);
            if (indeterminate) {
                progress = 0;
                progressMax = 100;
            } else {
                progress = extras.getInt(Notification.EXTRA_PROGRESS, 0);
                progressMax = extras.getInt(Notification.EXTRA_PROGRESS_MAX, 0);
            }
        }
        if (title.isEmpty()) title = textOf(notification.tickerText);
        if (title.isEmpty()) title = appName;
        if (body.isEmpty() && notification.tickerText != null) {
            String ticker = textOf(notification.tickerText);
            if (!ticker.equals(title)) body = ticker;
        }

        boolean ongoing = (notification.flags & (Notification.FLAG_ONGOING_EVENT | Notification.FLAG_FOREGROUND_SERVICE)) != 0;
        boolean autoCancel = (notification.flags & Notification.FLAG_AUTO_CANCEL) != 0;
        int priority = 0;
        if (channel != null) {
            int imp = channel.getImportance();
            if (imp >= NotificationManager.IMPORTANCE_HIGH) priority = 1;
            else if (imp <= NotificationManager.IMPORTANCE_LOW) priority = -1;
        } else {
            priority = Math.max(-2, Math.min(2, notification.priority));
        }

        String key = makeKey(tag, id);
        long nowMs = System.currentTimeMillis();
        Posted previous = active.get(key);
        boolean throttled = false;
        if (previous != null && (nowMs - previous.lastPostedMs) < 500L) {
            boolean sameText = title.equals(previous.lastTitle) && body.equals(previous.lastBody);
            boolean midProgress = progressMax > 0 && previous.lastProgressMax == progressMax
                    && progress > 0 && progress < progressMax
                    && Math.abs(progress - previous.lastProgress) * 20 < progressMax;
            if ((sameText && progress == previous.lastProgress && progressMax == previous.lastProgressMax)
                    || (midProgress && title.equals(previous.lastTitle))) {
                throttled = true;
            }
        }
        UserHandle userHandle = UserHandle.of(userId);
        StatusBarNotification sbn = new StatusBarNotification(
                pkg, opPkg != null ? opPkg : pkg, id, tag,
                android.os.Process.myUid(), 0, notification, userHandle,
                null, nowMs);
        active.put(key, new Posted(key, tag, id, sbn, notification.contentIntent,
                notification.deleteIntent, autoCancel, ongoing,
                title, body, progress, progressMax, throttled ? previous.lastPostedMs : nowMs));
        if (!throttled) {
            String iconPath = exportIconPath(notification, key);
            hostNotifier.post(pkg, key, tag != null ? tag : "", id, appName, title, body,
                    iconPath, channelId, priority, progress, progressMax, ongoing);
        }
    }

    public static void postForegroundServiceNotification(String tag, int id, Notification notification) {
        if (notification == null || id == 0) return;
        notification.flags |= Notification.FLAG_FOREGROUND_SERVICE | Notification.FLAG_ONGOING_EVENT;
        int userId = android.os.Process.myUid() / 100000;
        synchronized (instance) {
            instance.postNotificationLocked(SdApkPackage.NAME, SdApkPackage.NAME, tag, id, notification, userId);
        }
    }

    public static void cancelForegroundServiceNotification(String tag, int id) {
        if (id == 0) return;
        String key = makeKey(tag, id);
        synchronized (instance) {
            instance.active.remove(key);
        }
        hostNotifier.cancel(SdApkPackage.NAME, key);
    }

    public static void onHostNotificationClicked(final String key) {
        if (key == null || key.isEmpty()) return;
        final Posted posted;
        synchronized (instance) {
            posted = instance.active.get(key);
            if (posted != null && posted.autoCancel) {
                instance.active.remove(key);
            }
        }
        if (posted == null) {
            System.err.println("SDNOTIF=click_unknown|key=" + key);
            return;
        }
        if (posted.autoCancel) {
            hostNotifier.cancel(SdApkPackage.NAME, key);
        }
        final PendingIntent pi = posted.contentIntent;
        if (pi == null) {
            System.err.println("SDNOTIF=click_no_intent|key=" + key);
            return;
        }
        Runnable fire = new Runnable() {
            @Override public void run() {
                try {
                    pi.send();
                    System.err.println("SDNOTIF=click_dispatched|key=" + key);
                } catch (Throwable failure) {
                    System.err.println("SDNOTIF=click_failed|key=" + key + "|error=" + failure);
                }
            }
        };
        Looper main = null;
        try {
            main = Looper.getMainLooper();
        } catch (Throwable ignored) {
        }
        if (main != null && Looper.myLooper() != main) {
            new Handler(main).post(fire);
        } else {
            fire.run();
        }
    }

    public static void onHostNotificationDismissed(final String key) {
        if (key == null || key.isEmpty()) return;
        final Posted posted;
        synchronized (instance) {
            posted = instance.active.remove(key);
        }
        try {
            File icon = new File(notifIconsDir(), SdApkPackage.NAME + "-" + Integer.toHexString(key.hashCode()) + ".png");
            if (icon.isFile()) icon.delete();
        } catch (Throwable ignored) {
        }
        if (posted == null) {
            return;
        }
        final PendingIntent di = posted.deleteIntent;
        if (di == null) {
            System.err.println("SDNOTIF=dismissed|key=" + key);
            return;
        }
        Runnable fire = new Runnable() {
            @Override public void run() {
                try {
                    di.send();
                    System.err.println("SDNOTIF=dismiss_intent_dispatched|key=" + key);
                } catch (Throwable failure) {
                    System.err.println("SDNOTIF=dismiss_intent_failed|key=" + key + "|error=" + failure);
                }
            }
        };
        Looper main = null;
        try {
            main = Looper.getMainLooper();
        } catch (Throwable ignored) {
        }
        if (main != null && Looper.myLooper() != main) {
            new Handler(main).post(fire);
        } else {
            fire.run();
        }
    }

    @Override public synchronized Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if (name.equals("asBinder")) return binder;
        if (name.equals("toString")) return isHostAvailable() ? "SailDroid Lipstick notification bridge" : "SailDroid notification delivery disabled";
        if (name.equals("hashCode")) return System.identityHashCode(proxy);
        if (name.equals("equals")) return proxy == args[0];
        if (name.equals("enqueueToast")) { own(args[0]); SdToastQueue.enqueue((ITransientNotification) args[1], (Integer) args[2]); return null; }
        if (name.equals("cancelToast")) { own(args[0]); SdToastQueue.cancel((ITransientNotification) args[1]); return null; }
        // Toast.TN removes its own view through the local WindowSession before
        // finishToken. This backend has no separate WindowManager token table.
        if (name.equals("finishToken")) { own(args[0]); return null; }
        if (name.equals("areNotificationsEnabled")) {
            own(args[0]);
            return isHostAvailable();
        }
        if (name.equals("getPackageImportance")) {
            own(args[0]);
            return isHostAvailable() ? NotificationManager.IMPORTANCE_DEFAULT : NotificationManager.IMPORTANCE_NONE;
        }
        if (name.equals("areNotificationsEnabledForPackage")) {
            own(args[0]);
            uid(args[1]);
            return isHostAvailable();
        }
        if (name.equals("setNotificationsEnabledForPackage")) {
            own(args[0]);
            uid(args[1]);
            setPolicyEnabled(Boolean.TRUE.equals(args[2]));
            return null;
        }
        if (name.equals("getPrivateNotificationsAllowed")) return isHostAvailable();
        if (name.equals("getZenMode")) return android.provider.Settings.Global.ZEN_MODE_OFF;
        if (name.equals("getCurrentInterruptionFilter")) return NotificationManager.INTERRUPTION_FILTER_ALL;
        if (name.equals("getNotificationPolicy")) return new NotificationManager.Policy(0, 0, 0);
        if (name.equals("isNotificationListenerAccessGranted") || name.equals("isNotificationPolicyAccessGranted")) return false;
        if (name.equals("getEffectsSuppressor")) return null;
        if (name.equals("matchesCallFilter")) return true;
        if (name.equals("enqueueNotificationWithTag")) {
            own(args[0]);
            String pkg = (String) args[0];
            String opPkg = (String) args[1];
            String tag = (String) args[2];
            int id = (Integer) args[3];
            Notification notification = (Notification) args[4];
            int userId = (Integer) args[args.length - 1];
            user(userId);
            postNotificationLocked(pkg, opPkg, tag, id, notification, userId);
            return null;
        }
        if (name.equals("getActiveNotifications")) {
            own(args[0]);
            StatusBarNotification[] out = new StatusBarNotification[active.size()];
            int i = 0;
            for (Posted p : active.values()) out[i++] = p.sbn;
            return out;
        }
        if (name.equals("getAppActiveNotifications")) {
            own(args[0]);
            user(args[1]);
            ArrayList<StatusBarNotification> out = new ArrayList<StatusBarNotification>(active.size());
            for (Posted p : active.values()) out.add(p.sbn);
            return new ParceledListSlice<StatusBarNotification>(out);
        }
        if (name.equals("cancelNotificationWithTag")) {
            own(args[0]);
            String pkg = (String) args[0];
            String tag = (String) (args.length == 5 ? args[2] : args[1]);
            int id = (Integer) (args.length == 5 ? args[3] : args[2]);
            user(args[args.length - 1]);
            String key = makeKey(tag, id);
            active.remove(key);
            try {
                File icon = new File(notifIconsDir(), SdApkPackage.NAME + "-" + Integer.toHexString(key.hashCode()) + ".png");
                if (icon.isFile()) icon.delete();
            } catch (Throwable ignored) {
            }
            hostNotifier.cancel(pkg, key);
            return null;
        }
        if (name.equals("cancelAllNotifications")) {
            own(args[0]);
            user(args[1]);
            active.clear();
            hostNotifier.cancelAll((String) args[0]);
            return null;
        }
        if (name.equals("canShowBadge")) {
            own(args[0]);
            return false;
        }
        if (name.equals("setShowBadge")) {
            own(args[0]);
            return null;
        }
        if (name.equals("createNotificationChannels") || name.equals("createNotificationChannelGroups")
                || name.equals("getNotificationChannel") || name.equals("getNotificationChannelForPackage")
                || name.equals("getNotificationChannels") || name.equals("getNotificationChannelGroups")
                || name.equals("getNotificationChannelGroup") || name.equals("deleteNotificationChannel")
                || name.equals("deleteNotificationChannelGroup")) {
            own(args[0]);
            File lockFile = new File(root(), "metadata.lock");
            try (RandomAccessFile mutex = new RandomAccessFile(lockFile, "rw");
                 FileLock held = mutex.getChannel().lock()) {
                if (name.equals("createNotificationChannels")) {
                    for (Object value : ((ParceledListSlice<?>) args[1]).getList()) {
                        NotificationChannel incoming = (NotificationChannel) value;
                        File file = entry("channels", incoming.getId());
                        NotificationChannel previous = read(file, NotificationChannel.CREATOR);
                        if (previous != null) {
                            previous.setName(incoming.getName());
                            previous.setDescription(incoming.getDescription());
                            incoming = previous;
                        }
                        write(file, incoming);
                    }
                    return null;
                }
                if (name.equals("createNotificationChannelGroups")) {
                    for (Object value : ((ParceledListSlice<?>) args[1]).getList()) {
                        NotificationChannelGroup group = (NotificationChannelGroup) value;
                        write(entry("groups", group.getId()), group);
                    }
                    return null;
                }
                if (name.equals("getNotificationChannel")) {
                    int channelIndex = 1;
                    if (method.getParameterTypes().length == 4) {
                        user(args[1]);
                        own(args[2]);
                        channelIndex = 3;
                    }
                    return read(entry("channels", (String) args[channelIndex]), NotificationChannel.CREATOR);
                }
                if (name.equals("getNotificationChannelForPackage")) {
                    uid(args[1]);
                    return read(entry("channels", (String) args[2]), NotificationChannel.CREATOR);
                }
                if (name.equals("getNotificationChannels")) {
                    if (method.getParameterTypes().length == 3) {
                        own(args[1]);
                        user(args[2]);
                    }
                    return new ParceledListSlice<NotificationChannel>(list("channels", NotificationChannel.CREATOR));
                }
                if (name.equals("getNotificationChannelGroups")) {
                    return new ParceledListSlice<NotificationChannelGroup>(list("groups", NotificationChannelGroup.CREATOR));
                }
                if (name.equals("getNotificationChannelGroup")) {
                    return read(entry("groups", (String) args[1]), NotificationChannelGroup.CREATOR);
                }
                if (name.equals("deleteNotificationChannel")) {
                    File file = entry("channels", (String) args[1]);
                    if (file.exists() && !file.delete()) throw new IOException("Cannot delete notification channel");
                    return null;
                }
                String id = (String) args[1];
                File file = entry("groups", id);
                if (file.exists() && !file.delete()) throw new IOException("Cannot delete notification group");
                for (NotificationChannel channel : list("channels", NotificationChannel.CREATOR)) {
                    if (id.equals(channel.getGroup())) {
                        File channelFile = entry("channels", channel.getId());
                        if (!channelFile.delete()) throw new IOException("Cannot delete grouped notification channel");
                    }
                }
                return null;
            }
        }
        throw SdRuntimeDiagnostics.unsupported("Notification policy", method);
    }
}

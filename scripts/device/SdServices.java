/* SdServices —— 把系统服务换成进程内实现。
 *
 * 单进程运行时没有 system_server，也没有 binder servicemanager。
 * 框架里所有 ServiceManager.getService("xxx") 都会拿不到（甚至在 /dev/binder 上
 * 卡住或 abort）。这里做两件事：
 *
 *   1. 把 ServiceManager.sServiceManager 换成本地实现，它只查一张名字->binder 的表，
 *      查不到就返回 null —— 绝不碰 /dev/binder。
 *   2. 把我们自己的服务桩注册进去：package / window / display / mount。
 *      这些桩都是 Binder 子类，本地调用时 IMountService.Stub.asInterface() 会直接
 *      返回桩本身，不会走一次 IPC。
 *
 * 另外仍然把几个已经缓存过的单例直接注入一遍（兜底）：有些框架代码在第一次访问时
 * 就把 ServiceManager 的结果存到静态字段里了。
 */
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;

import java.lang.reflect.Array;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Collections;
import java.util.List;

public final class SdServices {

    private SdServices() {
    }

    private static boolean installed = false;
    private static SdActivityManagerService activityManager;

    public static String installAll() throws Exception {
        if (!installed) {
            installServiceManager();
            activityManager = new SdActivityManagerService();
            installed = true;
        }
        activityManager.installFrameworkCache();
        register("activity", activityManager.asBinder());
        register("package", SdPackageManagerService.binder());
        register("window", SdWindowManager.binder());
        register("input", SdInputManager.binder());
        register("input_method", SdInputMethods.binder());
        register("clipboard", SdClipboard.binder());
        register("textservices", SdTextServices.binder());
        register("appwidget", SdAppWidgets.binder());
        register("display", SdDisplayShim.binder());
        register("mount", SdStorageManager.binder());
        register("user", SdUsers.binder());
        register("content", SdContentService.binder());
        register("connectivity", SdConnectivity.binder());
        register("netstats", SdNetworkStats.binder());
        register("wifi", SdWifi.binder());
        register("trust", SdKeyguard.binder());
        register("notification", SdNotificationPolicy.binder());
        register("audio", SdAudio.binder());
        register("media_router", SdMediaRouter.binder());
        registerMediaSession();
        if (android.os.Build.VERSION.SDK_INT == 28) register("sip", SdSipService.binder());
        register("power", SdPower.binder());
        register("thermalservice", SdThermal.binder());
        register("deviceidle", SdDeviceIdle.binder());
        register("batterystats", SdBattery.stats());
        register("batteryproperties", SdBattery.properties());
        register("alarm", SdAlarmManager.binder());
        register("jobscheduler", SdJobScheduler.binder());
        register("location", SdLocationManager.binder());
        register("vibrator", SdVibratorService.binder());
        register("bluetooth_manager", SdBluetoothService.binder());
        register("account", SdAccounts.binder());
        register("telephony.registry", SdTelephonyRegistry.binder());
        register("shortcut", SdShortcuts.binder());
        register("device_identifiers", SdDeviceIdentifiers.binder());
        register("webviewupdate", SdWebViewProvider.updateServiceBinder());
        registerOptionalStub("appops", "com.android.internal.app.IAppOpsService");
        registerOptionalStub("usagestats", "android.app.usage.IUsageStatsManager");
        registerOptionalStub("storagestats", "android.app.usage.IStorageStatsManager");
        registerOptionalStub("dropbox", "com.android.internal.os.IDropBoxManagerService");
        registerOptionalStub("autofill", "android.view.autofill.IAutoFillManager");
        registerOptionalStub("media_projection", "android.media.projection.IMediaProjectionManager");
        register("uimode", SdUiModeManager.binder());
        registerOptionalStub("wallpaper", "android.app.IWallpaperManager");
        registerOptionalStub("search", "android.app.ISearchManager");
        register("android.security.keystore", SdKeystoreService.binder());
        registerOptionalStub("netpolicy", "android.net.INetworkPolicyManager");
        register("isub", SdTelephonyService.subBinder());
        register("phone", SdTelephonyService.phoneBinder());
        register("media.camera", SdCameraService.binder());
        registerOptionalStub("iphonesubinfo", "com.android.internal.telephony.IPhoneSubInfo");
        registerOptionalStub("isms", "com.android.internal.telephony.ISms");
        registerOptionalStub("lock_settings", "com.android.internal.widget.ILockSettings");
        registerOptionalStub("gatekeeper", "android.service.gatekeeper.IGateKeeperService");
        registerOptionalStub("android.service.gatekeeper.IGateKeeperService", "android.service.gatekeeper.IGateKeeperService");
        register("fingerprint", SdFingerprintService.binder());
        registerAccessibilityService();
        registerOptionalStub("usb", "android.hardware.usb.IUsbManager");
        registerOptionalStub("device_policy", "android.app.admin.IDevicePolicyManager");
        registerOptionalStub("hardware_properties", "android.os.IHardwarePropertiesManager");
        registerOptionalStub("telecom", "com.android.internal.telecom.ITelecomService");
        registerOptionalStub("statusbar", "com.android.internal.statusbar.IStatusBarService");
        registerOptionalStub("launcherapps", "android.content.pm.ILauncherApps");
        registerOptionalStub("restrictions", "android.content.IRestrictionsManager");
        registerOptionalStub("servicediscovery", "android.net.nsd.INsdManager");
        registerOptionalStub("country_detector", "android.location.ICountryDetector");
        registerOptionalStub("network_management", "android.os.INetworkManagementService");
        registerOptionalStub("midi", "android.media.midi.IMidiManager");
        registerOptionalStub("crossprofileapps", "android.content.pm.ICrossProfileApps");
        registerOptionalStub("network_score", "android.net.INetworkScoreService");
        SdTelephonyService.warmUpAsync();

        StringBuilder sb = new StringBuilder("服务表: ");
        sb.append("activity/package/window/display/mount");

        // 兜底注入（这些静态字段可能在服务表生效前就被赋值成 null 了）
        sb.append(" | ").append(SdDisplayShim.install());
        sb.append(" | ").append(SdDisplayShim.installWindowManager());
        sb.append(" | ").append(SdDisplayShim.installPackageManager());
        return sb.toString();
    }

    public static SdActivityManagerService activityManager(){if(!installed)throw new IllegalStateException("Services not installed");return activityManager;}

    static void notifyTimeZoneChanged(String identifier) throws Exception {
        if (!installed) return;
        android.content.Intent intent = new android.content.Intent(android.content.Intent.ACTION_TIMEZONE_CHANGED);
        intent.putExtra("time-zone", identifier);
        activityManager.deliverBroadcast(intent, null, 0, null, null, null,
                android.os.Process.myUid() / 100000, false);
    }

    public static void bindApplication(android.content.pm.ApplicationInfo info) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        android.content.pm.ApplicationInfo current=new android.content.pm.ApplicationInfo(info);current.processName=SdApkPackage.processName();activityManager.bindApplication(current);
    }

    private static final Object HOST_POWER_LOCK = new Object();
    private static long lastHostPowerSeq = -1L;
    private static boolean lastHostInteractive = true;
    private static boolean lastHostLocked = false;
    private static final long FAMILY_RESYNC_DEBOUNCE_NS = 200_000_000L;
    private static long lastFamilyResyncNs;

    public static void setActivityResumed(boolean resumed) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        activityManager.setActivityResumed(resumed);
    }

    public static void reportActivityResumed(IBinder token, boolean resumed) {
        if (!installed || activityManager == null) return;
        activityManager.reportActivityResumed(token, resumed);
    }

    public static void notifyConnectivityChanged(android.content.Intent intent) {
        if (!installed || activityManager == null || intent == null) return;
        if (SdActivityManagerService.currentSnapshot() == null) return;
        try {
            activityManager.deliverBroadcast(intent, null, 0, null, null, null,
                    android.os.Process.myUid() / 100000, false);
        } catch (Throwable ignored) {
        }
    }

    private static void deliverSystemBroadcast(String action, boolean registeredOnly) {
        if (!installed || activityManager == null) return;
        if (SdActivityManagerService.currentSnapshot() == null) return;
        try {
            android.content.Intent intent = new android.content.Intent(action);
            if (registeredOnly) {
                intent.addFlags(android.content.Intent.FLAG_RECEIVER_REGISTERED_ONLY);
            }
            activityManager.deliverBroadcast(intent, null, 0, null, null, null,
                    android.os.Process.myUid() / 100000, false);
        } catch (Throwable failure) {
            System.err.println("SDBROADCAST=system_failed|action=" + action
                    + "|type=" + failure.getClass().getName());
        }
    }

    public static void onFamilyResumed() {
        SdRemoteServices.invalidateProcessCache();
        long now = System.nanoTime();
        synchronized (HOST_POWER_LOCK) {
            if (lastFamilyResyncNs != 0L && (now - lastFamilyResyncNs) < FAMILY_RESYNC_DEBOUNCE_NS) {
                return;
            }
            lastFamilyResyncNs = now;
        }
        SdAlarmManager.resync();
        SdConnectivity.refreshNow();
    }

    public static void onProcessVisibilityChanged(boolean foreground) {
        if (foreground) {
            onFamilyResumed();
            SdRemoteServices.notifyFamilyState(true);
        } else {
            SdRemoteServices.notifyFamilyState(false);
        }
    }

    public static void onHostPowerState(long seq, boolean interactive, boolean locked, boolean isResume) {
        if (SdUiModeManager.isCarMode()) return;
        if (!installed || activityManager == null) return;
        boolean applyState = false;
        boolean seqCurrent = false;
        boolean prevInteractive;
        boolean prevLocked;
        synchronized (HOST_POWER_LOCK) {
            prevInteractive = lastHostInteractive;
            prevLocked = lastHostLocked;
            if (seq >= lastHostPowerSeq) {
                seqCurrent = true;
                applyState = (seq > lastHostPowerSeq)
                        || (prevInteractive != interactive)
                        || (prevLocked != locked);
                lastHostPowerSeq = seq;
                lastHostInteractive = interactive;
                lastHostLocked = locked;
            }
        }
        boolean turnedOff = applyState && prevInteractive && !interactive;
        boolean turnedOn = applyState && !prevInteractive && interactive;
        boolean unlocked = applyState && interactive && ((prevLocked && !locked) || (!prevInteractive && !locked));
        if (isResume || turnedOn || unlocked) {
            onFamilyResumed();
        }
        if (turnedOn) {
            deliverSystemBroadcast(android.content.Intent.ACTION_SCREEN_ON, true);
        }
        if ((applyState || (isResume && seqCurrent)) && SdWindowHost.isStarted()) {
            SdWindowSession.hostScreenState(interactive, locked);
        }
        if (turnedOff) {
            deliverSystemBroadcast(android.content.Intent.ACTION_SCREEN_OFF, true);
        } else if (applyState && interactive && prevLocked && !locked) {
            deliverSystemBroadcast(android.content.Intent.ACTION_USER_PRESENT, false);
        }
    }

    public static void registerActivity(IBinder token, android.content.pm.ActivityInfo info,
                                        android.content.Intent intent, int displayId) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        activityManager.registerActivity(token, info, intent, displayId);
    }

    public static android.app.ActivityManager.TaskDescription getActivityTaskDescription(IBinder token) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        return activityManager.getActivityTaskDescription(token);
    }

    private static Object safeStubDefault(Class<?> rt) {
        if (rt == Void.TYPE) return null;
        if (rt == Boolean.TYPE) return Boolean.FALSE;
        if (rt == Integer.TYPE) return Integer.valueOf(0);
        if (rt == Long.TYPE) return Long.valueOf(0L);
        if (rt == Float.TYPE) return Float.valueOf(0f);
        if (rt == Double.TYPE) return Double.valueOf(0d);
        if (rt == Byte.TYPE) return Byte.valueOf((byte) 0);
        if (rt == Short.TYPE) return Short.valueOf((short) 0);
        if (rt == Character.TYPE) return Character.valueOf((char) 0);
        if (rt.isArray()) return Array.newInstance(rt.getComponentType(), 0);
        if (rt == List.class) return Collections.emptyList();
        if ("android.content.pm.ParceledListSlice".equals(rt.getName())) {
            return new android.content.pm.ParceledListSlice<android.os.Parcelable>(
                    Collections.<android.os.Parcelable>emptyList());
        }
        if (rt == android.os.Bundle.class) {
            return new android.os.Bundle();
        }
        return null;
    }

    private static int evaluateAppOp(int code, String pkg) {
        if (pkg != null && !pkg.isEmpty() && !SdCallerIdentity.isAuthorizedPackageForCaller(pkg)) {
            return android.app.AppOpsManager.MODE_IGNORED;
        }
        if (code == 11 /* OP_POST_NOTIFICATION */) {
            return SdNotificationPolicy.isPolicyEnabled()
                    ? android.app.AppOpsManager.MODE_ALLOWED
                    : android.app.AppOpsManager.MODE_IGNORED;
        }
        if (code == 24 /* OP_SYSTEM_ALERT_WINDOW */) {
            return android.app.AppOpsManager.MODE_IGNORED;
        }
        if (code == 66 /* OP_REQUEST_INSTALL_PACKAGES */) {
            return android.app.AppOpsManager.MODE_ALLOWED;
        }
        String perm = null;
        switch (code) {
            case 0: perm = "android.permission.ACCESS_COARSE_LOCATION"; break;
            case 1: perm = "android.permission.ACCESS_FINE_LOCATION"; break;
            case 26: perm = "android.permission.CAMERA"; break;
            case 27: perm = "android.permission.RECORD_AUDIO"; break;
            case 59: perm = "android.permission.READ_EXTERNAL_STORAGE"; break;
            case 60: perm = "android.permission.WRITE_EXTERNAL_STORAGE"; break;
            default: break;
        }
        if (perm != null) {
            SdActivityManagerService am = activityManager;
            if (am != null && !am.holdsOwnPermission(perm)) {
                return android.app.AppOpsManager.MODE_IGNORED;
            }
        }
        return android.app.AppOpsManager.MODE_ALLOWED;
    }

    private static Object handleAppOps(String method, Object[] args, Class<?> rt) {
        if ("permissionToOpCode".equals(method)) {
            String perm = (args != null && args.length > 0 && args[0] instanceof String) ? (String) args[0] : null;
            if (perm == null) return Integer.valueOf(-1);
            try {
                return Integer.valueOf(android.app.AppOpsManager.permissionToOpCode(perm));
            } catch (Throwable ignored) {
                return Integer.valueOf(-1);
            }
        }
        if ("checkPackage".equals(method)) {
            int uid = (args != null && args.length > 0 && args[0] instanceof Number) ? ((Number) args[0]).intValue() : -1;
            String pkg = (args != null && args.length > 1 && args[1] instanceof String) ? (String) args[1] : null;
            boolean ok = (uid == android.os.Process.myUid())
                    && (pkg == null || SdCallerIdentity.isAuthorizedPackageForCaller(pkg));
            return Integer.valueOf(ok ? android.app.AppOpsManager.MODE_ALLOWED : android.app.AppOpsManager.MODE_ERRORED);
        }
        if ("checkOperation".equals(method) || "noteOperation".equals(method)
                || "startOperation".equals(method) || "checkAudioOperation".equals(method)) {
            int code = -1;
            String pkg = null;
            if (args != null) {
                if (args.length > 0 && args[0] instanceof Number) code = ((Number) args[0]).intValue();
                for (int i = 1; i < args.length; i++) {
                    if (args[i] instanceof String) { pkg = (String) args[i]; break; }
                }
            }
            return Integer.valueOf(evaluateAppOp(code, pkg));
        }
        if ("noteProxyOperation".equals(method)) {
            int code = (args != null && args.length > 0 && args[0] instanceof Number) ? ((Number) args[0]).intValue() : -1;
            String pkg = (args != null && args.length > 3 && args[3] instanceof String) ? (String) args[3] : null;
            return Integer.valueOf(evaluateAppOp(code, pkg));
        }
        return safeStubDefault(rt);
    }

    private static Object handleStorageStats(String method, Class<?> rt) {
        try {
            if ("getTotalBytes".equals(method)) {
                return Long.valueOf(new android.os.StatFs(SdApkPackage.DATA).getTotalBytes());
            }
            if ("getFreeBytes".equals(method)) {
                return Long.valueOf(new android.os.StatFs(SdApkPackage.DATA).getAvailableBytes());
            }
            if ("android.app.usage.StorageStats".equals(rt.getName())) {
                return rt.getDeclaredConstructor().newInstance();
            }
        } catch (Throwable ignored) {
        }
        return safeStubDefault(rt);
    }

    private static final class ActiveMediaSession {
        final Object callback;
        final String pkg;
        volatile boolean active;
        volatile android.media.MediaMetadata metadata;
        volatile android.media.session.PlaybackState playbackState;

        ActiveMediaSession(String pkg, Object callback) {
            this.pkg = pkg;
            this.callback = callback;
        }
    }

    private static volatile ActiveMediaSession activeMediaSession;
    private static final java.util.concurrent.ExecutorService MEDIA_PUSH_EXEC =
            java.util.concurrent.Executors.newSingleThreadExecutor(new java.util.concurrent.ThreadFactory() {
                public Thread newThread(Runnable r) {
                    Thread t = new Thread(r, "SailDroid-mpris-sync");
                    t.setDaemon(true);
                    return t;
                }
            });

    private static void pushMprisUpdate(final ActiveMediaSession sess, final boolean forceStop) {
        if (sess == null) return;
        final String pkg = (sess.pkg != null && !sess.pkg.isEmpty()) ? sess.pkg : SdApkPackage.NAME;
        final String appName;
        String resolvedApp = pkg;
        try {
            android.content.pm.ApplicationInfo ai = SdApkPackage.applicationInfo();
            if (ai != null && ai.nonLocalizedLabel != null && ai.nonLocalizedLabel.length() > 0) {
                resolvedApp = ai.nonLocalizedLabel.toString();
            }
        } catch (Throwable ignored) {
        }
        appName = resolvedApp;

        android.media.MediaMetadata meta = sess.metadata;
        android.media.session.PlaybackState pb = sess.playbackState;
        String title = "";
        String artist = "";
        String album = "";
        String artUrl = "";
        long durationUs = 0L;
        if (meta != null) {
            CharSequence t = meta.getText(android.media.MediaMetadata.METADATA_KEY_TITLE);
            if (t == null) t = meta.getText(android.media.MediaMetadata.METADATA_KEY_DISPLAY_TITLE);
            if (t != null) title = t.toString();
            CharSequence ar = meta.getText(android.media.MediaMetadata.METADATA_KEY_ARTIST);
            if (ar == null) ar = meta.getText(android.media.MediaMetadata.METADATA_KEY_ALBUM_ARTIST);
            if (ar != null) artist = ar.toString();
            CharSequence al = meta.getText(android.media.MediaMetadata.METADATA_KEY_ALBUM);
            if (al != null) album = al.toString();
            long durMs = meta.getLong(android.media.MediaMetadata.METADATA_KEY_DURATION);
            if (durMs > 0) durationUs = durMs * 1000L;
            String uri = meta.getString(android.media.MediaMetadata.METADATA_KEY_ALBUM_ART_URI);
            if (uri == null || uri.isEmpty()) uri = meta.getString(android.media.MediaMetadata.METADATA_KEY_ART_URI);
            if (uri == null || uri.isEmpty()) uri = meta.getString(android.media.MediaMetadata.METADATA_KEY_DISPLAY_ICON_URI);
            if (uri != null && (uri.startsWith("http://") || uri.startsWith("https://") || uri.startsWith("file://"))) {
                artUrl = uri;
            } else {
                android.graphics.Bitmap bmp = meta.getBitmap(android.media.MediaMetadata.METADATA_KEY_ALBUM_ART);
                if (bmp == null) bmp = meta.getBitmap(android.media.MediaMetadata.METADATA_KEY_ART);
                if (bmp == null) bmp = meta.getBitmap(android.media.MediaMetadata.METADATA_KEY_DISPLAY_ICON);
                if (bmp != null && !bmp.isRecycled()) {
                    try {
                        String dataDir = System.getenv("SAILDROID_DATA_DIR");
                        if (dataDir != null && !dataDir.isEmpty()) {
                            java.io.File cacheDir = new java.io.File(dataDir, "cache");
                            if (!cacheDir.exists()) cacheDir.mkdirs();
                            java.io.File tmpFile = new java.io.File(cacheDir, "mpris-art.png.tmp");
                            java.io.File outFile = new java.io.File(cacheDir, "mpris-art.png");
                            java.io.FileOutputStream fos = new java.io.FileOutputStream(tmpFile);
                            try {
                                bmp.compress(android.graphics.Bitmap.CompressFormat.PNG, 90, fos);
                            } finally {
                                fos.close();
                            }
                            if (tmpFile.renameTo(outFile)) {
                                artUrl = "file://" + outFile.getAbsolutePath();
                            }
                        }
                    } catch (Throwable ignored) {
                    }
                }
            }
        }
        final int state = (forceStop || !sess.active || pb == null)
                ? android.media.session.PlaybackState.STATE_STOPPED
                : pb.getState();
        final long posUs = (pb != null && pb.getPosition() > 0) ? pb.getPosition() * 1000L : 0L;
        final long actions = (pb != null) ? pb.getActions() : 0L;
        final String fTitle = title, fArtist = artist, fAlbum = album, fArtUrl = artUrl;
        final long fDurUs = durationUs;
        MEDIA_PUSH_EXEC.execute(new Runnable() {
            public void run() {
                try {
                    org.saildroid.host.HostApi.updateMediaSession(
                            pkg, appName, fTitle, fArtist, fAlbum, state, fDurUs, posUs, actions, fArtUrl);
                } catch (Throwable ignored) {
                }
            }
        });
    }

    public static void onHostMediaCommand(String cmd) {
        ActiveMediaSession sess = activeMediaSession;
        if (sess == null || sess.callback == null || cmd == null) return;
        if (cmd.startsWith("seek:")) {
            try {
                long posMs = Long.parseLong(cmd.substring("seek:".length()));
                if (posMs < 0L) posMs = 0L;
                Class<?> cbIface = Class.forName("android.media.session.ISessionCallback");
                Class<?> ctrlCbIface = Class.forName("android.media.session.ISessionControllerCallback");
                Method target = cbIface.getMethod("onSeekTo", String.class, int.class, int.class, ctrlCbIface, long.class);
                target.invoke(sess.callback, SdApkPackage.NAME,
                        Integer.valueOf(android.os.Process.myPid()),
                        Integer.valueOf(android.os.Process.myUid()),
                        null, Long.valueOf(posMs));
                System.err.println("SDMPRIS=dispatched|cmd=" + cmd + "|method=onSeekTo|pos_ms=" + posMs);
            } catch (Throwable failure) {
                System.err.println("SDMPRIS=dispatch_failed|cmd=" + cmd + "|error=" + failure);
            }
            return;
        }
        String methodName = null;
        if ("play".equals(cmd)) {
            methodName = "onPlay";
        } else if ("pause".equals(cmd)) {
            methodName = "onPause";
        } else if ("play_pause".equals(cmd)) {
            android.media.session.PlaybackState pb = sess.playbackState;
            boolean playing = pb != null && pb.getState() == android.media.session.PlaybackState.STATE_PLAYING;
            methodName = playing ? "onPause" : "onPlay";
        } else if ("next".equals(cmd)) {
            methodName = "onNext";
        } else if ("previous".equals(cmd)) {
            methodName = "onPrevious";
        } else if ("stop".equals(cmd)) {
            methodName = "onStop";
        }
        if (methodName == null) return;
        try {
            Class<?> cbIface = Class.forName("android.media.session.ISessionCallback");
            Class<?> ctrlCbIface = Class.forName("android.media.session.ISessionControllerCallback");
            Method target = cbIface.getMethod(methodName, String.class, int.class, int.class, ctrlCbIface);
            target.invoke(sess.callback, SdApkPackage.NAME,
                    Integer.valueOf(android.os.Process.myPid()),
                    Integer.valueOf(android.os.Process.myUid()),
                    null);
            System.err.println("SDMPRIS=dispatched|cmd=" + cmd + "|method=" + methodName);
        } catch (Throwable failure) {
            System.err.println("SDMPRIS=dispatch_failed|cmd=" + cmd + "|error=" + failure);
        }
    }

    private static void registerMediaSession() {
        try {
            final Class<?> mgrIface = Class.forName("android.media.session.ISessionManager");
            final Class<?> sessIface = Class.forName("android.media.session.ISession");
            final Class<?> ctrlIface = Class.forName("android.media.session.ISessionController");
            final Binder mgrBinder = new Binder();
            IInterface mgrProxy = (IInterface) Proxy.newProxyInstance(
                    mgrIface.getClassLoader(),
                    new Class<?>[]{mgrIface},
                    new InvocationHandler() {
                        public Object invoke(Object p, Method m, Object[] a) {
                            String n = m.getName();
                            if ("asBinder".equals(n)) return mgrBinder;
                            if ("toString".equals(n)) return mgrIface.getName() + "$Stub$Proxy@" + Integer.toHexString(System.identityHashCode(p));
                            if ("hashCode".equals(n)) return Integer.valueOf(System.identityHashCode(p));
                            if ("equals".equals(n)) return Boolean.valueOf(a != null && a.length > 0 && p == a[0]);
                            if ("createSession".equals(n)) {
                                final String pkg = (a != null && a.length > 0 && a[0] instanceof String) ? (String) a[0] : "";
                                final Object cb = (a != null && a.length > 1) ? a[1] : null;
                                final String tag = (a != null && a.length > 2 && a[2] instanceof String) ? (String) a[2] : "";
                                final ActiveMediaSession sessionState = new ActiveMediaSession(pkg, cb);
                                final long[] flags = new long[1];
                                final int[] ratingType = new int[1];
                                final Object[] metadata = new Object[1];
                                final Object[] playbackState = new Object[1];
                                final Object[] queueTitle = new Object[1];
                                final Object[] extras = new Object[1];
                                final Binder ctrlBinder = new Binder();
                                final IInterface ctrlProxy = (IInterface) Proxy.newProxyInstance(
                                        ctrlIface.getClassLoader(),
                                        new Class<?>[]{ctrlIface},
                                        new InvocationHandler() {
                                            public Object invoke(Object cp, Method cm, Object[] ca) {
                                                String cn = cm.getName();
                                                if ("asBinder".equals(cn)) return ctrlBinder;
                                                if ("toString".equals(cn)) return ctrlIface.getName() + "$Stub$Proxy@" + Integer.toHexString(System.identityHashCode(cp));
                                                if ("hashCode".equals(cn)) return Integer.valueOf(System.identityHashCode(cp));
                                                if ("equals".equals(cn)) return Boolean.valueOf(ca != null && ca.length > 0 && cp == ca[0]);
                                                if ("getPackageName".equals(cn)) return pkg;
                                                if ("getTag".equals(cn)) return tag;
                                                if ("getFlags".equals(cn)) return Long.valueOf(flags[0]);
                                                if ("getRatingType".equals(cn)) return Integer.valueOf(ratingType[0]);
                                                if ("getMetadata".equals(cn)) return metadata[0];
                                                if ("getPlaybackState".equals(cn)) return playbackState[0];
                                                if ("getQueueTitle".equals(cn)) return queueTitle[0];
                                                if ("getExtras".equals(cn)) return extras[0];
                                                if ("isTransportControlEnabled".equals(cn)) return Boolean.TRUE;
                                                return safeStubDefault(cm.getReturnType());
                                            }
                                        });
                                ctrlBinder.attachInterface(ctrlProxy, "android.media.session.ISessionController");
                                final Binder sessBinder = new Binder();
                                IInterface sessProxy = (IInterface) Proxy.newProxyInstance(
                                        sessIface.getClassLoader(),
                                        new Class<?>[]{sessIface},
                                        new InvocationHandler() {
                                            public Object invoke(Object sp, Method sm, Object[] sa) {
                                                String sn = sm.getName();
                                                if ("asBinder".equals(sn)) return sessBinder;
                                                if ("toString".equals(sn)) return sessIface.getName() + "$Stub$Proxy@" + Integer.toHexString(System.identityHashCode(sp));
                                                if ("hashCode".equals(sn)) return Integer.valueOf(System.identityHashCode(sp));
                                                if ("equals".equals(sn)) return Boolean.valueOf(sa != null && sa.length > 0 && sp == sa[0]);
                                                if ("getController".equals(sn)) return ctrlProxy;
                                                if ("setFlags".equals(sn) && sa != null && sa.length > 0 && sa[0] instanceof Number) {
                                                    flags[0] = ((Number) sa[0]).longValue();
                                                } else if ("setActive".equals(sn) && sa != null && sa.length > 0 && sa[0] instanceof Boolean) {
                                                    boolean act = ((Boolean) sa[0]).booleanValue();
                                                    sessionState.active = act;
                                                    if (act) {
                                                        activeMediaSession = sessionState;
                                                        pushMprisUpdate(sessionState, false);
                                                    } else if (activeMediaSession == sessionState) {
                                                        pushMprisUpdate(sessionState, true);
                                                    }
                                                } else if ("destroy".equals(sn)) {
                                                    sessionState.active = false;
                                                    if (activeMediaSession == sessionState) {
                                                        activeMediaSession = null;
                                                        pushMprisUpdate(sessionState, true);
                                                    }
                                                } else if ("setRatingType".equals(sn) && sa != null && sa.length > 0 && sa[0] instanceof Number) {
                                                    ratingType[0] = ((Number) sa[0]).intValue();
                                                } else if ("setMetadata".equals(sn) && sa != null && sa.length > 0) {
                                                    metadata[0] = sa[0];
                                                    if (sa[0] instanceof android.media.MediaMetadata) {
                                                        sessionState.metadata = (android.media.MediaMetadata) sa[0];
                                                    } else if (sa[0] == null) {
                                                        sessionState.metadata = null;
                                                    }
                                                    if (sessionState.active) {
                                                        activeMediaSession = sessionState;
                                                        pushMprisUpdate(sessionState, false);
                                                    }
                                                } else if ("setPlaybackState".equals(sn) && sa != null && sa.length > 0) {
                                                    playbackState[0] = sa[0];
                                                    if (sa[0] instanceof android.media.session.PlaybackState) {
                                                        android.media.session.PlaybackState pb =
                                                                (android.media.session.PlaybackState) sa[0];
                                                        sessionState.playbackState = pb;
                                                        if (pb.getState() == android.media.session.PlaybackState.STATE_PLAYING) {
                                                            sessionState.active = true;
                                                        }
                                                    } else if (sa[0] == null) {
                                                        sessionState.playbackState = null;
                                                    }
                                                    if (sessionState.active || activeMediaSession == sessionState) {
                                                        activeMediaSession = sessionState;
                                                        pushMprisUpdate(sessionState, false);
                                                    }
                                                } else if ("setQueueTitle".equals(sn) && sa != null && sa.length > 0) {
                                                    queueTitle[0] = sa[0];
                                                } else if ("setExtras".equals(sn) && sa != null && sa.length > 0) {
                                                    extras[0] = sa[0];
                                                }
                                                return safeStubDefault(sm.getReturnType());
                                            }
                                        });
                                sessBinder.attachInterface(sessProxy, "android.media.session.ISession");
                                return sessProxy;
                            }
                            if ("isTrusted".equals(n)) return Boolean.TRUE;
                            return safeStubDefault(m.getReturnType());
                        }
                    });
            mgrBinder.attachInterface(mgrProxy, "android.media.session.ISessionManager");
            register("media_session", mgrBinder);
        } catch (Throwable ignored) {
        }
    }

    private static void registerAccessibilityService() {
        try {
            final String descriptor = "android.view.accessibility.IAccessibilityManager";
            final boolean useBinderProxy = SdPackageManagerService.hasKernelBinderDriver();
            final Binder[] holder = new Binder[1];
            final android.view.accessibility.IAccessibilityManager.Stub stub =
                    new android.view.accessibility.IAccessibilityManager.Stub() {
                        @Override public IBinder asBinder() { return holder[0]; }
                        @Override public void interrupt(int userId) {}
                        @Override public void sendAccessibilityEvent(
                                android.view.accessibility.AccessibilityEvent uiEvent, int userId) {}
                        @Override public long addClient(
                                android.view.accessibility.IAccessibilityManagerClient client, int userId) {
                            return 0L;
                        }
                        @Override public List<android.accessibilityservice.AccessibilityServiceInfo>
                                getInstalledAccessibilityServiceList(int userId) {
                            return Collections.<android.accessibilityservice.AccessibilityServiceInfo>emptyList();
                        }
                        @Override public List<android.accessibilityservice.AccessibilityServiceInfo>
                                getEnabledAccessibilityServiceList(int feedbackType, int userId) {
                            return Collections.<android.accessibilityservice.AccessibilityServiceInfo>emptyList();
                        }
                        @Override public int addAccessibilityInteractionConnection(
                                android.view.IWindow windowToken,
                                android.view.accessibility.IAccessibilityInteractionConnection connection,
                                String packageName, int userId) {
                            return -1;
                        }
                        @Override public void removeAccessibilityInteractionConnection(
                                android.view.IWindow windowToken) {}
                        @Override public void setPictureInPictureActionReplacingConnection(
                                android.view.accessibility.IAccessibilityInteractionConnection connection) {}
                        @Override public void registerUiTestAutomationService(
                                IBinder owner,
                                android.accessibilityservice.IAccessibilityServiceClient client,
                                android.accessibilityservice.AccessibilityServiceInfo info,
                                int flags) {}
                        @Override public void unregisterUiTestAutomationService(
                                android.accessibilityservice.IAccessibilityServiceClient client) {}
                        @Override public void temporaryEnableAccessibilityStateUntilKeyguardRemoved(
                                android.content.ComponentName service, boolean touchExplorationEnabled) {}
                        @Override public IBinder getWindowToken(int windowId, int userId) {
                            return null;
                        }
                        @Override public void notifyAccessibilityButtonClicked() {}
                        @Override public void notifyAccessibilityButtonVisibilityChanged(boolean available) {}
                        @Override public void performAccessibilityShortcut() {}
                        @Override public boolean sendFingerprintGesture(int fingerprintKeyCode) {
                            return false;
                        }
                    };
            Binder localBinder = new Binder() {
                @Override public String getInterfaceDescriptor() { return descriptor; }
                @Override public IInterface queryLocalInterface(String desc) {
                    if (useBinderProxy) return null;
                    return descriptor.equals(desc) ? stub : null;
                }
                @Override protected boolean onTransact(int code, android.os.Parcel data,
                        android.os.Parcel reply, int flags) throws android.os.RemoteException {
                    return stub.onTransact(code, data, reply, flags);
                }
            };
            holder[0] = localBinder;
            if (!useBinderProxy) {
                localBinder.attachInterface(stub, descriptor);
            }
            register("accessibility", localBinder);
        } catch (Throwable ignored) {
            registerOptionalStub("accessibility", "android.view.accessibility.IAccessibilityManager");
        }
    }

    private static void registerOptionalStub(final String serviceName, final String aidlClassName) {
        try {
            final Class<?> iface = Class.forName(aidlClassName);
            final Binder localBinder = new Binder();
            IInterface proxy = (IInterface) Proxy.newProxyInstance(
                    iface.getClassLoader(),
                    new Class<?>[]{iface},
                    new InvocationHandler() {
                        public Object invoke(Object p, Method m, Object[] a) {
                            String n = m.getName();
                            if ("asBinder".equals(n)) return localBinder;
                            if ("toString".equals(n)) return aidlClassName + "$Stub$Proxy@" + Integer.toHexString(System.identityHashCode(p));
                            if ("hashCode".equals(n)) return Integer.valueOf(System.identityHashCode(p));
                            if ("equals".equals(n)) return Boolean.valueOf(a != null && a.length > 0 && p == a[0]);
                            if ("appops".equals(serviceName)) {
                                return handleAppOps(n, a, m.getReturnType());
                            } else if ("storagestats".equals(serviceName)) {
                                return handleStorageStats(n, m.getReturnType());
                            } else if ("uimode".equals(serviceName)) {
                                if ("getCurrentModeType".equals(n)) return Integer.valueOf(SdUiModeManager.isCarMode() ? 3 : 1);
                                if ("getNightMode".equals(n)) return Integer.valueOf(SdUiModeManager.currentNightMode());
                            } else if ("autofill".equals(serviceName)) {
                                if ("addClient".equals(n)) return Integer.valueOf(0);
                                if ("isServiceSupported".equals(n) || "isServiceEnabled".equals(n)) {
                                    return Boolean.FALSE;
                                }
                            } else if ("media_projection".equals(serviceName)) {
                                if ("hasProjectionPermission".equals(n) || "isValidMediaProjection".equals(n)) {
                                    return Boolean.FALSE;
                                }
                            } else if ("wallpaper".equals(serviceName)) {
                                if ("isWallpaperSupported".equals(n) || "isSetWallpaperAllowed".equals(n)) {
                                    return Boolean.FALSE;
                                }
                            } else if ("usagestats".equals(serviceName)) {
                                if ("getAppStandbyBucket".equals(n)) return Integer.valueOf(10);
                                if ("isAppInactive".equals(n)) return Boolean.FALSE;
                                if ("android.app.usage.UsageEvents".equals(m.getReturnType().getName())) {
                                    try {
                                        return m.getReturnType().getDeclaredConstructor().newInstance();
                                    } catch (Throwable ignored) {
                                        return null;
                                    }
                                }
                            } else if ("netpolicy".equals(serviceName)) {
                                if ("getRestrictBackgroundByCaller".equals(n)) return Integer.valueOf(1);
                                if ("getRestrictBackground".equals(n) || "isUidNetworkingBlocked".equals(n))
                                    return Boolean.FALSE;
                            } else if ("isub".equals(serviceName)) {
                                if (n.startsWith("getDefault") || "getSubId".equals(n) || "getSlotIndex".equals(n)) {
                                    if (m.getReturnType() == Integer.TYPE) return Integer.valueOf(-1);
                                }
                            } else if ("phone".equals(serviceName) || "iphonesubinfo".equals(serviceName)) {
                                if (n.startsWith("getDeviceId") || n.startsWith("getImei")
                                        || n.startsWith("getMeid") || n.startsWith("getSubscriberId")
                                        || n.startsWith("getIccSerialNumber") || n.startsWith("getNai")) {
                                    throw new SecurityException("UID " + Binder.getCallingUid()
                                            + " has no READ_PHONE_STATE identifier grant");
                                }
                                if ("isIdle".equals(n) || "isIdleForSubscriber".equals(n)) return Boolean.TRUE;
                            } else if ("fingerprint".equals(serviceName)) {
                                if ("isHardwareDetected".equals(n) || "hasEnrolledFingerprints".equals(n)) {
                                    return Boolean.FALSE;
                                }
                            } else if ("country_detector".equals(serviceName)) {
                                if ("detectCountry".equals(n)) {
                                    String iso = java.util.Locale.getDefault().getCountry();
                                    if (iso == null || iso.length() != 2) iso = "CN";
                                    return new android.location.Country(iso.toUpperCase(java.util.Locale.US), 3);
                                }
                            } else if ("device_policy".equals(serviceName)) {
                                if ("getStorageEncryptionStatus".equals(n)) {
                                    return Integer.valueOf(3); // ENCRYPTION_STATUS_ACTIVE
                                }
                            } else if ("telecom".equals(serviceName)) {
                                if ("isInCall".equals(n) || "isRinging".equals(n)
                                        || "isInManagedCall".equals(n)) {
                                    return Boolean.FALSE;
                                }
                            } else if ("lock_settings".equals(serviceName)) {
                                if ("havePassword".equals(n) || "havePattern".equals(n)) {
                                    return Boolean.valueOf(SdKeyguard.secure());
                                }
                                if ("getSeparateProfileChallengeEnabled".equals(n)) {
                                    return Boolean.FALSE;
                                }
                            } else if ("isms".equals(serviceName)) {
                                if ("getPreferredSmsSubscription".equals(n)) {
                                    return Integer.valueOf(1);
                                }
                            }
                            return safeStubDefault(m.getReturnType());
                        }
                    });
            localBinder.attachInterface(proxy, aidlClassName);
            register(serviceName, localBinder);
        } catch (Throwable ignored) {
        }
    }

    private static void installServiceManager() throws Exception {
        Class<?> sm = Class.forName("android.os.ServiceManager");
        Field f = sm.getDeclaredField("sServiceManager");
        f.setAccessible(true);
        f.set(null, SdServiceManagerStub.service());
    }

    private static java.util.HashMap<String, IBinder> serviceManagerCache;
    private static boolean serviceManagerCacheResolved;

    private static void register(String name, IBinder binder) {
        SdServiceManagerStub.put(name, binder);
        try {
            if (!serviceManagerCacheResolved) {
                serviceManagerCacheResolved = true;
                Class<?> sm = Class.forName("android.os.ServiceManager");
                Field c = sm.getDeclaredField("sCache");
                c.setAccessible(true);
                Object cache = c.get(null);
                if (cache instanceof java.util.HashMap) {
                    @SuppressWarnings("unchecked")
                    java.util.HashMap<String, IBinder> m = (java.util.HashMap<String, IBinder>) cache;
                    serviceManagerCache = m;
                }
            }
            if (serviceManagerCache != null) {
                serviceManagerCache.put(name, binder);
            }
        } catch (Throwable ignored) {
            /* 缓存塞不进也没关系，走 sServiceManager 一样能查到 */
        }
    }
}

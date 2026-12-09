import android.app.Activity;
import android.app.ActivityThread;
import android.app.Application;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.ContentResolver;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Parcelable;
import android.provider.Settings;
import java.io.*;
import java.util.*;
import org.json.JSONArray;
import org.json.JSONObject;

/** Bridges external URLs, Android Settings, Sailfish Share, and cross-app Intents. */
public final class SdExternalIntents {
    public static final String PACKAGE = "org.saildroid.external";
    public static final String URL_CLASS = SdExternalIntents.class.getName() + "$Browser";
    public static final String SETTINGS_CLASS = SdExternalIntents.class.getName() + "$Settings";
    public static final String SHARE_CLASS = SdExternalIntents.class.getName() + "$Share";
    public static final String INSTALLER_CLASS = SdExternalIntents.class.getName() + "$PackageInstaller";
    public static final String FILE_VIEW_CLASS = SdExternalIntents.class.getName() + "$FileViewer";
    private static final String APK_MIME = "application/vnd.android.package-archive";
    private static final long MAX_STAGED_FILE_BYTES = 64L * 1024L * 1024L;
    private static final long MAX_STAGED_APK_BYTES = 2L * 1024L * 1024L * 1024L;
    private static final long APK_STAGING_TTL_MS = 60L * 60L * 1000L;

    private static final class PendingCrossResult {
        final IBinder resultTo;
        final String resultWho;
        final int requestCode;
        PendingCrossResult(IBinder resultTo, String resultWho, int requestCode) {
            this.resultTo = resultTo;
            this.resultWho = resultWho;
            this.requestCode = requestCode;
        }
    }

    private static final HashMap<String, PendingCrossResult> pendingResults =
            new HashMap<String, PendingCrossResult>();

    private SdExternalIntents() {}

    public static Intent unwrapChooser(Intent intent) {
        if (intent == null) return null;
        if (!Intent.ACTION_CHOOSER.equals(intent.getAction())) return intent;
        ComponentName component = intent.getComponent();
        if (component != null && !PACKAGE.equals(component.getPackageName())) return intent;
        try {
            Parcelable inner = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (inner instanceof Intent) return (Intent) inner;
        } catch (Throwable ignored) {
        }
        return intent;
    }

    private static boolean isSupportedUrlScheme(String scheme) {
        if (scheme == null) return false;
        String lower = scheme.toLowerCase(Locale.US);
        return "http".equals(lower) || "https".equals(lower)
                || "mailto".equals(lower) || "tel".equals(lower)
                || "sms".equals(lower) || "smsto".equals(lower);
    }

    public static String extractExternalUrl(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return null;
        String action = intent.getAction();
        if (!Intent.ACTION_VIEW.equals(action)
                && !Intent.ACTION_DIAL.equals(action)
                && !Intent.ACTION_SENDTO.equals(action)) {
            return null;
        }
        ComponentName component = intent.getComponent();
        if (component != null && !PACKAGE.equals(component.getPackageName())) return null;
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty() && !PACKAGE.equals(pkg)
                && !"com.android.browser".equals(pkg)
                && !"com.android.chrome".equals(pkg)) {
            return null;
        }
        Uri data = intent.getData();
        if (data == null || !isSupportedUrlScheme(data.getScheme())) return null;
        String url = data.toString();
        if (url == null || url.isEmpty() || url.length() > 4096) return null;
        for (int i = 0; i < url.length(); i++) {
            char ch = url.charAt(i);
            if (ch < 0x20 || ch == 0x7f) return null;
        }
        return url;
    }

    public static boolean isSettingsIntent(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        ComponentName component = intent.getComponent();
        if (component != null) {
            String pkg = component.getPackageName();
            if ("com.android.settings".equals(pkg)) return true;
            if (PACKAGE.equals(pkg) && SETTINGS_CLASS.equals(component.getClassName())) return true;
            return false;
        }
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty() && !PACKAGE.equals(pkg)
                && !"com.android.settings".equals(pkg)
                && !SdPermissionController.PACKAGE.equals(pkg)) {
            return false;
        }
        String action = intent.getAction();
        if (action == null) return false;
        return action.startsWith("android.settings.")
                || action.startsWith("android.app.action.") && action.contains("SETTINGS")
                || "android.net.vpn.SETTINGS".equals(action);
    }

    public static boolean isShareIntent(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        ComponentName component = intent.getComponent();
        if (component != null) {
            return PACKAGE.equals(component.getPackageName())
                    && SHARE_CLASS.equals(component.getClassName());
        }
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty() && !PACKAGE.equals(pkg)) return false;
        String action = intent.getAction();
        return Intent.ACTION_SEND.equals(action) || Intent.ACTION_SEND_MULTIPLE.equals(action);
    }

    public static String mapSettingsPage(Intent raw) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return "";
        String action = intent.getAction();
        if (action == null) {
            ComponentName component = intent.getComponent();
            String cls = component == null ? "" : component.getClassName().toLowerCase(Locale.US);
            if (cls.contains("wifi") || cls.contains("wlan")) return "system_settings/connectivity/wlan";
            if (cls.contains("bluetooth")) return "system_settings/connectivity/bluetooth";
            if (cls.contains("location") || cls.contains("gps")) return "system_settings/connectivity/gps_and_location";
            if (cls.contains("display")) return "system_settings/look_and_feel/display";
            if (cls.contains("sound")) return "system_settings/look_and_feel/sounds";
            if (cls.contains("date")) return "system_settings/system/date_time";
            if (cls.contains("locale") || cls.contains("language")) return "system_settings/system/language_and_region";
            if (cls.contains("storage")) return "system_settings/system/storage";
            if (cls.contains("battery") || cls.contains("power")) return "system_settings/system/battery";
            if (cls.contains("security")) return "system_settings/security/device_lock";
            if (cls.contains("development") || cls.contains("developer")) return "system_settings/system/developer_mode";
            if (cls.contains("deviceinfo") || cls.contains("about")) return "system_settings/info/about_device";
            return "";
        }
        if (Settings.ACTION_WIFI_SETTINGS.equals(action) || Settings.ACTION_WIFI_IP_SETTINGS.equals(action)) {
            return "system_settings/connectivity/wlan";
        }
        if (Settings.ACTION_BLUETOOTH_SETTINGS.equals(action)) {
            return "system_settings/connectivity/bluetooth";
        }
        if (Settings.ACTION_LOCATION_SOURCE_SETTINGS.equals(action)) {
            return "system_settings/connectivity/gps_and_location";
        }
        if (Settings.ACTION_DISPLAY_SETTINGS.equals(action)
                || Settings.ACTION_NIGHT_DISPLAY_SETTINGS.equals(action)
                || Settings.ACTION_CAST_SETTINGS.equals(action)) {
            return "system_settings/look_and_feel/display";
        }
        if (Settings.ACTION_SOUND_SETTINGS.equals(action)
                || Settings.ACTION_NOTIFICATION_POLICY_ACCESS_SETTINGS.equals(action)
                || "android.settings.ZEN_MODE_PRIORITY_SETTINGS".equals(action)) {
            return "system_settings/look_and_feel/sounds";
        }
        if (Settings.ACTION_DATE_SETTINGS.equals(action)) {
            return "system_settings/system/date_time";
        }
        if (Settings.ACTION_LOCALE_SETTINGS.equals(action)) {
            return "system_settings/system/language_and_region";
        }
        if (Settings.ACTION_AIRPLANE_MODE_SETTINGS.equals(action)
                || Settings.ACTION_WIRELESS_SETTINGS.equals(action)) {
            return "system_settings/connectivity/flight";
        }
        if (Settings.ACTION_DATA_ROAMING_SETTINGS.equals(action)
                || Settings.ACTION_NETWORK_OPERATOR_SETTINGS.equals(action)
                || Settings.ACTION_APN_SETTINGS.equals(action)) {
            return "system_settings/connectivity/mobile";
        }
        if (Settings.ACTION_NFC_SETTINGS.equals(action)
                || Settings.ACTION_NFCSHARING_SETTINGS.equals(action)
                || Settings.ACTION_NFC_PAYMENT_SETTINGS.equals(action)) {
            return "system_settings/connectivity/nfc";
        }
        if (Settings.ACTION_VPN_SETTINGS.equals(action) || "android.net.vpn.SETTINGS".equals(action)) {
            return "system_settings/connectivity/vpn";
        }
        if (Settings.ACTION_INTERNAL_STORAGE_SETTINGS.equals(action)
                || Settings.ACTION_MEMORY_CARD_SETTINGS.equals(action)) {
            return "system_settings/system/storage";
        }
        if (Settings.ACTION_BATTERY_SAVER_SETTINGS.equals(action)
                || "android.intent.action.POWER_USAGE_SUMMARY".equals(action)) {
            return "system_settings/system/battery";
        }
        if (Settings.ACTION_INPUT_METHOD_SETTINGS.equals(action)
                || Settings.ACTION_INPUT_METHOD_SUBTYPE_SETTINGS.equals(action)) {
            return "system_settings/system/text_input";
        }
        if (Settings.ACTION_SECURITY_SETTINGS.equals(action)
                || Settings.ACTION_PRIVACY_SETTINGS.equals(action)) {
            return "system_settings/security/device_lock";
        }
        if (Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS.equals(action)) {
            return "system_settings/system/developer_mode";
        }
        if (Settings.ACTION_DEVICE_INFO_SETTINGS.equals(action)) {
            return "system_settings/info/about_device";
        }
        if (Settings.ACTION_SYNC_SETTINGS.equals(action) || Settings.ACTION_ADD_ACCOUNT.equals(action)) {
            return "accounts";
        }
        return "";
    }

    public static boolean isInstallPackageIntent(Intent raw) {
        return isInstallPackageIntent(raw, raw != null ? raw.getType() : null);
    }

    public static boolean isInstallPackageIntent(Intent raw, String resolvedType) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        ComponentName component = intent.getComponent();
        if (component != null) {
            String cp = component.getPackageName();
            boolean known = (PACKAGE.equals(cp) && INSTALLER_CLASS.equals(component.getClassName()))
                    || "org.saildroid.manager".equals(cp)
                    || "com.android.packageinstaller".equals(cp)
                    || "com.google.android.packageinstaller".equals(cp);
            if (!known) return false;
        }
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty()
                && !PACKAGE.equals(pkg)
                && !"org.saildroid.manager".equals(pkg)
                && !"com.android.packageinstaller".equals(pkg)
                && !"com.google.android.packageinstaller".equals(pkg)) {
            return false;
        }
        String action = intent.getAction();
        Uri data = intent.getData();
        if (data == null) return false;
        String scheme = data.getScheme();
        if (!"file".equalsIgnoreCase(scheme) && !"content".equalsIgnoreCase(scheme)) {
            return false;
        }
        if (Intent.ACTION_INSTALL_PACKAGE.equals(action)) {
            return true;
        }
        if (!Intent.ACTION_VIEW.equals(action)) {
            return false;
        }
        String mime = resolvedType != null && !resolvedType.isEmpty() ? resolvedType : intent.getType();
        if (APK_MIME.equalsIgnoreCase(mime)) {
            return true;
        }
        if ((mime == null || mime.isEmpty()) && "content".equalsIgnoreCase(scheme)) {
            try {
                Application app = ActivityThread.currentApplication();
                if (app != null) {
                    String crType = app.getContentResolver().getType(data);
                    if (APK_MIME.equalsIgnoreCase(crType)) return true;
                }
            } catch (Throwable ignored) {
            }
        }
        String path = data.getPath();
        return path != null && path.toLowerCase(Locale.US).endsWith(".apk");
    }

    public static boolean isViewLocalFileIntent(Intent raw, String resolvedType) {
        Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        if (!Intent.ACTION_VIEW.equals(intent.getAction())) return false;
        ComponentName component = intent.getComponent();
        if (component != null) {
            return PACKAGE.equals(component.getPackageName())
                    && FILE_VIEW_CLASS.equals(component.getClassName());
        }
        String pkg = intent.getPackage();
        if (pkg != null && !pkg.isEmpty() && !PACKAGE.equals(pkg)) return false;
        Uri data = intent.getData();
        if (data == null) return false;
        String scheme = data.getScheme();
        if (!"file".equalsIgnoreCase(scheme) && !"content".equalsIgnoreCase(scheme)) return false;
        return !isInstallPackageIntent(intent, resolvedType);
    }

    public static boolean accepts(Intent intent) {
        return isInstallPackageIntent(intent)
                || extractExternalUrl(intent) != null
                || isSettingsIntent(intent)
                || isShareIntent(intent)
                || isViewLocalFileIntent(intent, intent != null ? intent.getType() : null);
    }

    public static ActivityInfo activityInfo(String className, String label) {
        ActivityInfo info = new ActivityInfo();
        info.packageName = PACKAGE;
        info.name = className;
        info.processName = SdApkPackage.processName();
        info.applicationInfo = SdApkPackage.applicationInfo();
        info.nonLocalizedLabel = label;
        info.enabled = true;
        info.exported = true;
        return info;
    }

    public static ResolveInfo resolve(Intent intent, String type) {
        if (isInstallPackageIntent(intent, type)) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(INSTALLER_CLASS, "SailDroid 应用安装器");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_TYPE;
            return info;
        }
        if (extractExternalUrl(intent) != null) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(URL_CLASS, "Sailfish 浏览器");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_SCHEME;
            return info;
        }
        if (isSettingsIntent(intent)) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(SETTINGS_CLASS, "系统设置");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_EMPTY;
            return info;
        }
        if (isShareIntent(intent)) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(SHARE_CLASS, "Sailfish 分享");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_TYPE;
            return info;
        }
        if (isViewLocalFileIntent(intent, type)) {
            ResolveInfo info = new ResolveInfo();
            info.activityInfo = activityInfo(FILE_VIEW_CLASS, "Sailfish 原生查看器");
            info.isDefault = true;
            info.match = IntentFilter.MATCH_CATEGORY_TYPE;
            return info;
        }
        return null;
    }

    private static final long STAGING_TTL_MS = 30L * 60L * 1000L;

    private static void pruneStaleStagingFiles(File dir) {
        File[] files = dir.listFiles();
        if (files == null) return;
        long cutoff = System.currentTimeMillis() - STAGING_TTL_MS;
        for (File f : files) {
            if (f.isFile() && f.lastModified() > 0 && f.lastModified() < cutoff) {
                f.delete();
            }
        }
    }

    static File installStagingDir() {
        File dir = new File("/var/tmp/saildroid-install-staging");
        if (!dir.isDirectory()) {
            dir.mkdirs();
            dir.setReadable(true, false);
            dir.setWritable(true, false);
            dir.setExecutable(true, false);
        } else {
            File[] files = dir.listFiles();
            if (files != null) {
                long cutoff = System.currentTimeMillis() - APK_STAGING_TTL_MS;
                for (File f : files) {
                    if (f.lastModified() > 0 && f.lastModified() < cutoff) {
                        deleteRecursive(f);
                    }
                }
            }
        }
        return dir;
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) {
                for (File k : kids) deleteRecursive(k);
            }
        }
        f.delete();
    }

    private static String stageApkToDiskPath(Uri uri, String token) {
        if (uri == null) return null;
        String scheme = uri.getScheme();
        if ("file".equalsIgnoreCase(scheme)) {
            String path = uri.getPath();
            if (path != null) {
                File f = new File(path);
                if (f.isFile() && f.canRead()) {
                    try {
                        return f.getCanonicalPath();
                    } catch (IOException ignored) {
                        return f.getAbsolutePath();
                    }
                }
            }
            return null;
        }
        if (!"content".equalsIgnoreCase(scheme)) return null;
        try {
            Application app = ActivityThread.currentApplication();
            if (app == null) return null;
            ContentResolver cr = app.getContentResolver();
            // Zero-copy fast path for FileProvider / MediaStore content:// URIs backed by a real local file.
            try (android.os.ParcelFileDescriptor pfd = cr.openFileDescriptor(uri, "r")) {
                if (pfd != null) {
                    int fd = pfd.getFd();
                    if (fd >= 0) {
                        String resolved = android.system.Os.readlink("/proc/self/fd/" + fd);
                        if (resolved != null && resolved.startsWith("/") && !resolved.contains(" (deleted)")) {
                            File direct = new File(resolved);
                            if (direct.isFile() && direct.canRead() && direct.length() >= 64) {
                                return direct.getCanonicalPath();
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
            String name = safeFileName(uri.getLastPathSegment(), ".apk");
            if (!name.toLowerCase(Locale.US).endsWith(".apk")) {
                name = name + ".apk";
            }
            File out = new File(installStagingDir(), token + "-" + name);
            try (InputStream in = cr.openInputStream(uri);
                 OutputStream os = new FileOutputStream(out)) {
                if (in == null) return null;
                byte[] buf = new byte[131072];
                long total = 0;
                int n;
                while ((n = in.read(buf)) > 0) {
                    total += n;
                    if (total > MAX_STAGED_APK_BYTES) {
                        out.delete();
                        return null;
                    }
                    os.write(buf, 0, n);
                }
            }
            out.setReadable(true, false);
            return out.getAbsolutePath();
        } catch (Throwable failure) {
            System.err.println("SDEXTERNAL=apk_stage_failed|uri=" + uri
                    + "|error=" + failure.getClass().getSimpleName() + ":" + failure.getMessage());
            return null;
        }
    }

    private static final Object INSTALL_DEDUP_LOCK = new Object();
    private static String lastInstallUri;
    private static long lastInstallUptimeMs;

    private static boolean dispatchPackageInstall(Intent raw, final IBinder resultTo,
                                                  final String resultWho, final int requestCode) {
        final Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        final Uri data = intent.getData();
        if (data == null) return false;
        final String uriKey = data.toString();
        final long nowMs = android.os.SystemClock.uptimeMillis();
        synchronized (INSTALL_DEDUP_LOCK) {
            if (uriKey.equals(lastInstallUri) && (nowMs - lastInstallUptimeMs) < 1500L) {
                if (requestCode >= 0 && resultTo != null) {
                    SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK, null);
                }
                return true;
            }
            lastInstallUri = uriKey;
            lastInstallUptimeMs = nowMs;
        }
        final String token = "apk-" + Long.toHexString(System.nanoTime());
        Thread worker = new Thread(new Runnable() {
            @Override
            public void run() {
                String path = stageApkToDiskPath(data, token);
                if (path == null || path.isEmpty()) {
                    System.err.println("SDEXTERNAL=install_failed|reason=unreadable_apk|uri=" + data);
                    if (requestCode >= 0 && resultTo != null) {
                        SdActivityHost.deliverExternalResult(
                                resultTo, resultWho, requestCode, Activity.RESULT_CANCELED, null);
                    }
                    return;
                }
                try {
                    org.saildroid.host.HostApi.openInstaller(path);
                    System.err.println("SDEXTERNAL=install_dispatched|path=" + path);
                    if (requestCode >= 0 && resultTo != null) {
                        SdActivityHost.deliverExternalResult(
                                resultTo, resultWho, requestCode, Activity.RESULT_OK, null);
                    }
                } catch (LinkageError | RuntimeException failure) {
                    System.err.println("SDEXTERNAL=install_failed|path=" + path
                            + "|error=" + failure.getClass().getSimpleName() + ":" + failure.getMessage());
                    if (requestCode >= 0 && resultTo != null) {
                        SdActivityHost.deliverExternalResult(
                                resultTo, resultWho, requestCode, Activity.RESULT_CANCELED, null);
                    }
                }
            }
        }, "SailDroid package install");
        worker.setDaemon(true);
        worker.start();
        return true;
    }

    private static File stagingDir() {
        String rt = System.getenv("XDG_RUNTIME_DIR");
        if (rt == null || rt.isEmpty()) {
            rt = "/run/user/" + (android.os.Process.myUid() % 100000);
        }
        File dir = new File(rt, "saildroid/share-staging");
        if (!dir.isDirectory()) {
            dir.mkdirs();
            dir.setReadable(true, true);
            dir.setWritable(true, true);
            dir.setExecutable(true, true);
        } else {
            pruneStaleStagingFiles(dir);
        }
        return dir;
    }

    private static String safeFileName(String raw, String fallbackExt) {
        String base = raw == null ? "" : raw;
        int slash = base.lastIndexOf('/');
        if (slash >= 0) base = base.substring(slash + 1);
        base = base.replaceAll("[^A-Za-z0-9._-]", "_");
        while (base.startsWith(".")) base = base.substring(1);
        if (base.isEmpty()) base = "shared" + (fallbackExt != null ? fallbackExt : "");
        if (base.length() > 96) base = base.substring(base.length() - 96);
        return base;
    }

    private static String stageUriToFilePath(Uri uri, String token, int index) {
        if (uri == null) return null;
        String scheme = uri.getScheme();
        if ("file".equalsIgnoreCase(scheme)) {
            String path = uri.getPath();
            if (path != null && new File(path).isFile()) return path;
            return null;
        }
        if (!"content".equalsIgnoreCase(scheme)) return null;
        try {
            Application app = ActivityThread.currentApplication();
            if (app == null) return null;
            ContentResolver cr = app.getContentResolver();
            String mime = cr.getType(uri);
            String ext = "";
            if (mime != null && mime.contains("/")) {
                String sub = mime.substring(mime.indexOf('/') + 1).replaceAll("[^A-Za-z0-9]", "");
                if (!sub.isEmpty() && sub.length() <= 8) ext = "." + sub;
            }
            String name = safeFileName(uri.getLastPathSegment(), ext);
            if (!name.contains(".") && !ext.isEmpty()) name = name + ext;
            File out = new File(stagingDir(), token + "-" + index + "-" + name);
            try (InputStream in = cr.openInputStream(uri);
                 OutputStream os = new FileOutputStream(out)) {
                if (in == null) return null;
                byte[] buf = new byte[32768];
                long total = 0;
                int n;
                while ((n = in.read(buf)) > 0) {
                    total += n;
                    if (total > MAX_STAGED_FILE_BYTES) {
                        out.delete();
                        return null;
                    }
                    os.write(buf, 0, n);
                }
            }
            out.setReadable(true, true);
            return out.getAbsolutePath();
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static String serializeIntent(Intent intent, String token) {
        if (intent == null) return "{}";
        try {
            JSONObject obj = new JSONObject();
            if (intent.getAction() != null) obj.put("action", intent.getAction());
            if (intent.getType() != null) obj.put("type", intent.getType());
            obj.put("flags", intent.getFlags());
            ComponentName comp = intent.getComponent();
            if (comp != null) {
                obj.put("componentPkg", comp.getPackageName());
                obj.put("componentCls", comp.getClassName());
            }
            int stageIdx = 0;
            Uri data = intent.getData();
            if (data != null) {
                String staged = ("content".equalsIgnoreCase(data.getScheme()) && token != null)
                        ? stageUriToFilePath(data, token, stageIdx++) : null;
                obj.put("data", staged != null ? Uri.fromFile(new File(staged)).toString() : data.toString());
            }
            Set<String> cats = intent.getCategories();
            if (cats != null && !cats.isEmpty()) {
                JSONArray cArr = new JSONArray();
                for (String c : cats) cArr.put(c);
                obj.put("categories", cArr);
            }
            Bundle extras = intent.getExtras();
            if (extras != null && !extras.isEmpty()) {
                JSONObject eObj = new JSONObject();
                for (String key : extras.keySet()) {
                    Object val = extras.get(key);
                    if (val == null) continue;
                    JSONObject item = new JSONObject();
                    if (val instanceof String) {
                        item.put("t", "s"); item.put("v", (String) val);
                    } else if (val instanceof CharSequence) {
                        item.put("t", "s"); item.put("v", val.toString());
                    } else if (val instanceof Integer) {
                        item.put("t", "i"); item.put("v", ((Integer) val).intValue());
                    } else if (val instanceof Long) {
                        item.put("t", "l"); item.put("v", ((Long) val).longValue());
                    } else if (val instanceof Boolean) {
                        item.put("t", "b"); item.put("v", ((Boolean) val).booleanValue());
                    } else if (val instanceof Double) {
                        item.put("t", "d"); item.put("v", ((Double) val).doubleValue());
                    } else if (val instanceof Float) {
                        item.put("t", "f"); item.put("v", ((Float) val).doubleValue());
                    } else if (val instanceof String[]) {
                        item.put("t", "sa");
                        JSONArray arr = new JSONArray();
                        for (String s : (String[]) val) arr.put(s);
                        item.put("v", arr);
                    } else if (val instanceof Uri) {
                        Uri u = (Uri) val;
                        String staged = ("content".equalsIgnoreCase(u.getScheme()) && token != null)
                                ? stageUriToFilePath(u, token, stageIdx++) : null;
                        item.put("t", "u");
                        item.put("v", staged != null ? Uri.fromFile(new File(staged)).toString() : u.toString());
                    } else if (val instanceof ArrayList<?>) {
                        ArrayList<?> list = (ArrayList<?>) val;
                        if (!list.isEmpty() && list.get(0) instanceof Uri) {
                            item.put("t", "ul");
                            JSONArray arr = new JSONArray();
                            for (Object elem : list) {
                                if (elem instanceof Uri) {
                                    Uri u = (Uri) elem;
                                    String staged = ("content".equalsIgnoreCase(u.getScheme()) && token != null)
                                            ? stageUriToFilePath(u, token, stageIdx++) : null;
                                    arr.put(staged != null ? Uri.fromFile(new File(staged)).toString() : u.toString());
                                }
                            }
                            item.put("v", arr);
                        } else {
                            continue;
                        }
                    } else {
                        continue;
                    }
                    eObj.put(key, item);
                }
                if (eObj.length() > 0) obj.put("extras", eObj);
            }
            return obj.toString();
        } catch (Throwable ignored) {
            return "{}";
        }
    }

    public static Intent deserializeIntent(String rawJson) {
        Intent intent = new Intent();
        if (rawJson == null || rawJson.isEmpty()) return intent;
        try {
            JSONObject obj = new JSONObject(rawJson);
            String action = obj.optString("action", null);
            if (action != null && !action.isEmpty()) intent.setAction(action);
            String dataStr = obj.optString("data", null);
            String type = obj.optString("type", null);
            if (dataStr != null && !dataStr.isEmpty() && type != null && !type.isEmpty()) {
                intent.setDataAndType(Uri.parse(dataStr), type);
            } else if (dataStr != null && !dataStr.isEmpty()) {
                intent.setData(Uri.parse(dataStr));
            } else if (type != null && !type.isEmpty()) {
                intent.setType(type);
            }
            int flags = obj.optInt("flags", 0);
            if (flags != 0) intent.setFlags(flags);
            String cPkg = obj.optString("componentPkg", null);
            String cCls = obj.optString("componentCls", null);
            if (cPkg != null && !cPkg.isEmpty() && cCls != null && !cCls.isEmpty()) {
                intent.setComponent(new ComponentName(cPkg, cCls));
            }
            JSONArray cats = obj.optJSONArray("categories");
            if (cats != null) {
                for (int i = 0; i < cats.length(); i++) {
                    String c = cats.optString(i, null);
                    if (c != null && !c.isEmpty()) intent.addCategory(c);
                }
            }
            JSONObject extras = obj.optJSONObject("extras");
            if (extras != null) {
                Iterator<String> it = extras.keys();
                while (it.hasNext()) {
                    String k = it.next();
                    JSONObject item = extras.optJSONObject(k);
                    if (item == null) continue;
                    String t = item.optString("t", "");
                    if ("s".equals(t)) intent.putExtra(k, item.optString("v", ""));
                    else if ("i".equals(t)) intent.putExtra(k, item.optInt("v", 0));
                    else if ("l".equals(t)) intent.putExtra(k, item.optLong("v", 0L));
                    else if ("b".equals(t)) intent.putExtra(k, item.optBoolean("v", false));
                    else if ("d".equals(t)) intent.putExtra(k, item.optDouble("v", 0.0));
                    else if ("f".equals(t)) intent.putExtra(k, (float) item.optDouble("v", 0.0));
                    else if ("sa".equals(t)) {
                        JSONArray arr = item.optJSONArray("v");
                        if (arr != null) {
                            String[] sa = new String[arr.length()];
                            for (int i = 0; i < arr.length(); i++) sa[i] = arr.optString(i, "");
                            intent.putExtra(k, sa);
                        }
                    } else if ("u".equals(t)) {
                        String us = item.optString("v", "");
                        if (!us.isEmpty()) intent.putExtra(k, Uri.parse(us));
                    } else if ("ul".equals(t)) {
                        JSONArray arr = item.optJSONArray("v");
                        if (arr != null) {
                            ArrayList<Uri> ul = new ArrayList<Uri>(arr.length());
                            for (int i = 0; i < arr.length(); i++) {
                                String us = arr.optString(i, "");
                                if (!us.isEmpty()) ul.add(Uri.parse(us));
                            }
                            intent.putParcelableArrayListExtra(k, ul);
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return intent;
    }

    private static boolean dispatchHostFileView(Intent raw, final IBinder resultTo,
                                                final String resultWho, final int requestCode) {
        final Intent intent = unwrapChooser(raw);
        if (intent == null || intent.getData() == null) return false;
        final Uri data = intent.getData();
        final String token = "view-" + Long.toHexString(System.nanoTime());
        Thread worker = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    String path = null;
                    if ("file".equalsIgnoreCase(data.getScheme())) {
                        String direct = data.getPath();
                        if (direct != null) {
                            File f = new File(direct);
                            if (f.isFile() && f.canRead()) {
                                String canon = f.getCanonicalPath();
                                if (canon.startsWith("/home/art/data/shared/")
                                        || canon.startsWith("/home/defaultuser/")) {
                                    path = canon;
                                } else {
                                    // Private app file: copy safely into share-staging for host viewer.
                                    File out = new File(stagingDir(), token + "-0-" + safeFileName(f.getName(), ""));
                                    try (InputStream in = new FileInputStream(f);
                                         OutputStream os = new FileOutputStream(out)) {
                                        byte[] buf = new byte[32768];
                                        long total = 0;
                                        int n;
                                        while ((n = in.read(buf)) > 0) {
                                            total += n;
                                            if (total > MAX_STAGED_FILE_BYTES) {
                                                out.delete();
                                                path = null;
                                                break;
                                            }
                                            os.write(buf, 0, n);
                                        }
                                        if (total <= MAX_STAGED_FILE_BYTES) {
                                            out.setReadable(true, true);
                                            path = out.getAbsolutePath();
                                        }
                                    }
                                }
                            }
                        }
                    } else {
                        path = stageUriToFilePath(data, token, 0);
                    }
                    if (path == null || path.isEmpty()) {
                        System.err.println("SDEXTERNAL=file_view_failed|reason=unreadable|uri=" + data);
                        return;
                    }
                    org.saildroid.host.HostApi.openExternalUrl("file://" + path);
                    System.err.println("SDEXTERNAL=file_viewed|path=" + path);
                } catch (Throwable failure) {
                    System.err.println("SDEXTERNAL=file_view_failed|error=" + failure.getClass().getSimpleName());
                }
            }
        }, "SailDroid host file view");
        worker.setDaemon(true);
        worker.start();
        if (requestCode >= 0 && resultTo != null) {
            SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK, null);
        }
        return true;
    }

    private static boolean dispatchSailfishShare(Intent raw, final IBinder resultTo,
                                                 final String resultWho, final int requestCode) {
        final Intent intent = unwrapChooser(raw);
        if (intent == null) return false;
        final String token = "share-" + Long.toHexString(System.nanoTime());
        CharSequence titleCs = raw != null ? raw.getCharSequenceExtra(Intent.EXTRA_TITLE) : null;
        if (titleCs == null) titleCs = intent.getCharSequenceExtra(Intent.EXTRA_SUBJECT);
        final String title = titleCs != null ? titleCs.toString() : "Share";
        final String mime = intent.getType() != null ? intent.getType() : "text/plain";
        CharSequence textCs = intent.getCharSequenceExtra(Intent.EXTRA_TEXT);
        final String text = textCs != null ? textCs.toString() : "";

        final JSONArray stagedFiles = new JSONArray();
        int idx = 0;
        Parcelable singleStream = intent.getParcelableExtra(Intent.EXTRA_STREAM);
        if (singleStream instanceof Uri) {
            String path = stageUriToFilePath((Uri) singleStream, token, idx++);
            if (path != null) stagedFiles.put(path);
        }
        ArrayList<Parcelable> multiStreams = intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
        if (multiStreams != null) {
            for (Parcelable p : multiStreams) {
                if (p instanceof Uri) {
                    String path = stageUriToFilePath((Uri) p, token, idx++);
                    if (path != null) stagedFiles.put(path);
                }
            }
        }
        ClipData clip = intent.getClipData();
        if (stagedFiles.length() == 0 && clip != null) {
            for (int i = 0; i < clip.getItemCount(); i++) {
                Uri u = clip.getItemAt(i).getUri();
                if (u != null) {
                    String path = stageUriToFilePath(u, token, idx++);
                    if (path != null) stagedFiles.put(path);
                }
            }
        }
        final String filesJson = stagedFiles.toString();
        Thread worker = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    boolean ok = org.saildroid.host.HostApi.shareToHost(title, mime, text, filesJson);
                    System.err.println("SDEXTERNAL=share_dispatched|mime=" + mime
                            + "|files=" + stagedFiles.length() + "|ok=" + ok);
                } catch (LinkageError | RuntimeException failure) {
                    System.err.println("SDEXTERNAL=share_failed|error=" + failure.getClass().getSimpleName());
                }
            }
        }, "SailDroid host share");
        worker.setDaemon(true);
        worker.start();
        if (requestCode >= 0 && resultTo != null) {
            SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK, null);
        }
        return true;
    }

    private static boolean dispatchCrossApp(Intent raw, ResolveInfo resolved,
                                            final IBinder resultTo, final String resultWho,
                                            final int requestCode) {
        if (resolved == null || resolved.activityInfo == null) return false;
        final String targetPkg = resolved.activityInfo.packageName;
        final String targetCls = resolved.activityInfo.name;
        if (targetPkg == null || targetPkg.isEmpty() || SdApkPackage.NAME.equals(targetPkg)) return false;
        final Intent unwrapped = unwrapChooser(raw);
        final Intent outgoing = unwrapped != null ? new Intent(unwrapped) : new Intent();
        outgoing.setComponent(new ComponentName(targetPkg, targetCls));
        final String reqToken = "ci-" + Long.toHexString(System.nanoTime()) + "-"
                + Integer.toHexString(System.identityHashCode(outgoing));
        final String serialized = serializeIntent(outgoing, reqToken);
        if (requestCode >= 0 && resultTo != null) {
            synchronized (pendingResults) {
                pendingResults.put(reqToken, new PendingCrossResult(resultTo, resultWho, requestCode));
            }
        }
        Thread worker = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    org.saildroid.host.HostApi.startCrossAppIntent(
                            SdApkPackage.NAME, targetPkg, targetCls, serialized, reqToken);
                    System.err.println("SDCROSS_INTENT=dispatched|target=" + targetPkg
                            + "|class=" + targetCls + "|token=" + reqToken);
                } catch (LinkageError | RuntimeException failure) {
                    synchronized (pendingResults) {
                        pendingResults.remove(reqToken);
                    }
                    System.err.println("SDCROSS_INTENT=dispatch_failed|target=" + targetPkg
                            + "|error=" + failure.getClass().getSimpleName());
                    if (requestCode >= 0 && resultTo != null) {
                        SdActivityHost.deliverExternalResult(
                                resultTo, resultWho, requestCode, Activity.RESULT_CANCELED, null);
                    }
                }
            }
        }, "SailDroid cross-app intent");
        worker.setDaemon(true);
        worker.start();
        return true;
    }

    public static void onHostCrossAppIntent(final String token) {
        if (token == null || token.isEmpty()) return;
        try {
            String rawWrapper = org.saildroid.host.HostApi.fetchCrossAppPayload(token);
            if (rawWrapper == null || rawWrapper.isEmpty()) {
                System.err.println("SDCROSS_INTENT=payload_missing|token=" + token);
                return;
            }
            JSONObject wrapper = new JSONObject(rawWrapper);
            String targetPkg = wrapper.optString("targetPackage", "");
            String targetCls = wrapper.optString("targetClass", "");
            String callerPkg = wrapper.optString("callerPackage", "");
            String intentJson = wrapper.optString("intent", "{}");
            if (!SdApkPackage.NAME.equals(targetPkg)) {
                System.err.println("SDCROSS_INTENT=target_mismatch|expected=" + SdApkPackage.NAME + "|got=" + targetPkg);
                return;
            }
            Intent incoming = deserializeIntent(intentJson);
            if (targetCls != null && !targetCls.isEmpty()) {
                incoming.setComponent(new ComponentName(targetPkg, targetCls));
            }
            SdActivityHost.launchCrossAppIntent(incoming, callerPkg, token);
        } catch (Throwable failure) {
            System.err.println("SDCROSS_INTENT=receive_failed|token=" + token + "|error=" + failure);
        }
    }

    public static void sendCrossAppResult(final String token, final int resultCode, final Intent resultData) {
        if (token == null || token.isEmpty()) return;
        final String serialized = serializeIntent(resultData, "res-" + token);
        Thread worker = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    org.saildroid.host.HostApi.deliverCrossAppResult(token, resultCode, serialized);
                } catch (Throwable failure) {
                    System.err.println("SDCROSS_INTENT=send_result_failed|token=" + token + "|error=" + failure);
                }
            }
        }, "SailDroid cross-app result");
        worker.setDaemon(true);
        worker.start();
    }

    public static void onHostCrossAppResult(final String token) {
        if (token == null || token.isEmpty()) return;
        PendingCrossResult pending;
        synchronized (pendingResults) {
            pending = pendingResults.remove(token);
        }
        if (pending == null) return;
        try {
            String rawWrapper = org.saildroid.host.HostApi.fetchCrossAppPayload("res-" + token);
            int resultCode = Activity.RESULT_CANCELED;
            Intent resultIntent = null;
            if (rawWrapper != null && !rawWrapper.isEmpty()) {
                JSONObject wrapper = new JSONObject(rawWrapper);
                resultCode = wrapper.optInt("resultCode", Activity.RESULT_CANCELED);
                String intentJson = wrapper.optString("intent", "");
                if (intentJson != null && !intentJson.isEmpty() && !"{}".equals(intentJson)) {
                    resultIntent = deserializeIntent(intentJson);
                }
            }
            SdActivityHost.deliverExternalResult(
                    pending.resultTo, pending.resultWho, pending.requestCode, resultCode, resultIntent);
            System.err.println("SDCROSS_INTENT=result_delivered|token=" + token + "|code=" + resultCode);
        } catch (Throwable failure) {
            System.err.println("SDCROSS_INTENT=result_receive_failed|token=" + token + "|error=" + failure);
        }
    }

    public static boolean dispatch(Intent raw, final IBinder resultTo, final String resultWho, final int requestCode) {
        // 0. APK installation intents -> SailDroid Manager (org.saildroid.manager).
        if (isInstallPackageIntent(raw)) {
            return dispatchPackageInstall(raw, resultTo, resultWho, requestCode);
        }
        // 1. Check installed cross-app Android targets first (explicit or implicit).
        Intent unwrapped = unwrapChooser(raw);
        if (unwrapped != null) {
            List<ResolveInfo> cross = SdIntentRegistry.query(unwrapped, unwrapped.getType(), SdApkPackage.NAME, 0);
            if (!cross.isEmpty()) {
                return dispatchCrossApp(raw, cross.get(0), resultTo, resultWho, requestCode);
            }
        }
        // 2. External URL -> Sailfish Browser / xdg-open.
        final String url = extractExternalUrl(raw);
        if (url != null) {
            final String scheme = url.substring(0, url.indexOf(':')).toLowerCase(Locale.US);
            Thread worker = new Thread(new Runnable() {
                @Override public void run() {
                    try {
                        org.saildroid.host.HostApi.openExternalUrl(url);
                        System.err.println("SDEXTERNAL=url_opened|scheme=" + scheme);
                    } catch (LinkageError | RuntimeException failure) {
                        System.err.println("SDEXTERNAL=url_failed|scheme=" + scheme + "|error=" + failure.getClass().getSimpleName());
                    }
                }
            }, "SailDroid external URL");
            worker.setDaemon(true);
            worker.start();
            if (requestCode >= 0 && resultTo != null) {
                SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK, null);
            }
            return true;
        }
        // 3. Android Settings -> Sailfish Settings D-Bus.
        if (isSettingsIntent(raw)) {
            final String action = unwrapped != null ? String.valueOf(unwrapped.getAction()) : "component";
            final String page = mapSettingsPage(raw);
            Thread worker = new Thread(new Runnable() {
                @Override public void run() {
                    try {
                        org.saildroid.host.HostApi.openHostSettings(page);
                        System.err.println("SDEXTERNAL=settings_opened|action=" + action + "|page=" + (page.isEmpty() ? "root" : page));
                    } catch (LinkageError | RuntimeException failure) {
                        System.err.println("SDEXTERNAL=settings_failed|action=" + action + "|error=" + failure.getClass().getSimpleName());
                    }
                }
            }, "SailDroid host settings");
            worker.setDaemon(true);
            worker.start();
            if (requestCode >= 0 && resultTo != null) {
                SdActivityHost.deliverExternalResult(resultTo, resultWho, requestCode, Activity.RESULT_OK, null);
            }
            return true;
        }
        // 4. ACTION_SEND / ACTION_SEND_MULTIPLE -> Sailfish native org.sailfishos.share.
        if (isShareIntent(raw)) {
            return dispatchSailfishShare(raw, resultTo, resultWho, requestCode);
        }
        // 5. ACTION_VIEW local content:// or file:// document/media -> Sailfish native viewer.
        if (isViewLocalFileIntent(raw, unwrapped != null ? unwrapped.getType() : null)) {
            return dispatchHostFileView(raw, resultTo, resultWho, requestCode);
        }
        return false;
    }
}

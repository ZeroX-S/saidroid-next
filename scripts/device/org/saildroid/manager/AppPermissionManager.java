package org.saildroid.manager;

import android.content.pm.PermissionInfo;
import android.content.res.AssetManager;
import android.content.res.XmlResourceParser;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.channels.FileLock;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.TreeSet;
import org.json.JSONObject;
import org.xmlpull.v1.XmlPullParser;

/** Per-app Android -> Sailfish OS runtime permission inspector and synchronizer for SailDroid Manager. */
public final class AppPermissionManager {
    private static final String ANDROID_NS = "http://schemas.android.com/apk/res/android";
    private static final String READ_STORAGE = "android.permission.READ_EXTERNAL_STORAGE";
    private static final String WRITE_STORAGE = "android.permission.WRITE_EXTERNAL_STORAGE";

    private static final class ManifestPerms {
        final Map<String, Integer> declared;
        final Set<String> requested;

        ManifestPerms(Map<String, Integer> declared, Set<String> requested) {
            this.declared = declared;
            this.requested = requested;
        }
    }

    private static volatile Map<String, Integer> cachedPlatformPerms;
    private static final Map<String, ManifestPerms> cachedManifestPerms =
            Collections.synchronizedMap(new HashMap<String, ManifestPerms>());
    private static volatile int nativeLoadedState; // 0 = unloaded, 1 = ok, -1 = failed

    private static native boolean nativeSetPermissions(String packageName, String[] keys, String[] values);
    private static native boolean nativeClearPermissions(String packageName);
    private static native boolean nativeBrokerActive();

    public static final class PermissionEntry {
        public final String name;
        public final String title;
        public final String sfosBridgeNote;
        public final boolean supported;
        public final String state; // "granted", "denied", "ask"

        PermissionEntry(String name, String title, String sfosBridgeNote, boolean supported, String state) {
            this.name = name;
            this.title = title;
            this.sfosBridgeNote = sfosBridgeNote;
            this.supported = supported;
            this.state = state;
        }

        public boolean isGranted() {
            return supported && "granted".equals(state);
        }
    }

    public static final class AppPermissionSummary {
        public final String packageName;
        public final int supportedCount;
        public final int grantedCount;
        public final int isolatedCount;
        public final boolean sfosBrokerOnline;
        public final List<PermissionEntry> entries;

        AppPermissionSummary(String packageName, int supportedCount, int grantedCount,
                             int isolatedCount, boolean sfosBrokerOnline, List<PermissionEntry> entries) {
            this.packageName = packageName;
            this.supportedCount = supportedCount;
            this.grantedCount = grantedCount;
            this.isolatedCount = isolatedCount;
            this.sfosBrokerOnline = sfosBrokerOnline;
            this.entries = entries;
        }
    }

    private AppPermissionManager() {}

    static boolean ensureNativeLoaded() {
        int s = nativeLoadedState;
        if (s != 0) return s == 1;
        synchronized (AppPermissionManager.class) {
            if (nativeLoadedState != 0) return nativeLoadedState == 1;
            try {
                String root = System.getenv("ANDROID_ROOT");
                File lib = root != null ? new File(root, "lib/libsdpermissions.so") : null;
                if (lib != null && lib.isFile()) {
                    System.load(lib.getAbsolutePath());
                    nativeLoadedState = 1;
                    return true;
                }
            } catch (Throwable ignored) {
            }
            nativeLoadedState = -1;
            return false;
        }
    }

    public static boolean clearPermissions(String packageName) {
        if (packageName == null || packageName.isEmpty() || !ensureNativeLoaded()) return false;
        try {
            return nativeClearPermissions(packageName);
        } catch (Throwable ignored) {
            return false;
        }
    }

    public static boolean isBrokerActive() {
        if (!ensureNativeLoaded()) return false;
        try {
            return nativeBrokerActive();
        } catch (Throwable ignored) {
            return false;
        }
    }

    public static String titleFor(String perm) {
        if ("android.permission.CAMERA".equals(perm)) return "摄像头（拍照与视频录制）";
        if ("android.permission.RECORD_AUDIO".equals(perm)) return "麦克风（语音与音频采集）";
        if ("android.permission.READ_EXTERNAL_STORAGE".equals(perm)) return "读取共享存储（图片与文件）";
        if ("android.permission.WRITE_EXTERNAL_STORAGE".equals(perm)) return "写入共享存储（保存下载与媒体）";
        if ("android.permission.USE_SIP".equals(perm)) return "网络语音通话 (SIP)";
        if ("android.permission.ACCESS_FINE_LOCATION".equals(perm)) return "精确位置信息 (GPS)";
        if ("android.permission.ACCESS_COARSE_LOCATION".equals(perm)) return "大致位置信息 (网络)";
        if ("android.permission.READ_PHONE_STATE".equals(perm)) return "读取手机识别码与通话状态";
        if ("android.permission.CALL_PHONE".equals(perm)) return "直接拨打电话";
        if ("android.permission.READ_CONTACTS".equals(perm)) return "读取系统通讯录";
        if ("android.permission.WRITE_CONTACTS".equals(perm)) return "写入系统通讯录";
        if ("android.permission.READ_CALENDAR".equals(perm)) return "读取日历日程";
        if ("android.permission.WRITE_CALENDAR".equals(perm)) return "修改日历日程";
        if ("android.permission.BODY_SENSORS".equals(perm)) return "身体与运动隐私传感器";
        if ("android.permission.READ_SMS".equals(perm) || "android.permission.SEND_SMS".equals(perm)
                || "android.permission.RECEIVE_SMS".equals(perm)) return "短信读写访问 (" + perm.substring(19) + ")";
        return perm.startsWith("android.permission.") ? perm.substring(19) : perm;
    }

    public static String bridgeNoteFor(String perm, boolean supported) {
        if (!supported) {
            return "SFOS 隐私安全隔离 · 默认拒绝且不暴露宿主隐私数据";
        }
        if ("android.permission.CAMERA".equals(perm)) return "映射至 SFOS DroidMedia Camera HAL · Lipstick 原生确认";
        if ("android.permission.RECORD_AUDIO".equals(perm)) return "映射至 SFOS PulseAudio 录音通道 · Lipstick 原生确认";
        if (READ_STORAGE.equals(perm)) return "映射至 SFOS 用户共享存储目录 · Lipstick 原生确认";
        if (WRITE_STORAGE.equals(perm)) return "映射至 SFOS 用户共享存储写入 · Lipstick 原生确认";
        if ("android.permission.USE_SIP".equals(perm)) return "映射至 SailDroid RTP/SIP 语音桥 · Lipstick 原生确认";
        if ("android.permission.ACCESS_FINE_LOCATION".equals(perm)
                || "android.permission.ACCESS_COARSE_LOCATION".equals(perm)) {
            return "映射至 SFOS Geoclue 定位服务 · Lipstick 原生确认";
        }
        return "SFOS 权限受控桥接";
    }

    public static boolean isPermissionBackendSupported(String perm) {
        String root = System.getenv("ANDROID_ROOT");
        if ("android.permission.CAMERA".equals(perm)) {
            return root != null && new File(root, "libexec/sdcamera-helper").canExecute();
        }
        if ("android.permission.RECORD_AUDIO".equals(perm)) {
            return root != null && new File(root, "lib/libsdhostapi.so").isFile();
        }
        if ("android.permission.USE_SIP".equals(perm)) {
            return root != null && new File(root, "lib/libsdvoip.so").isFile();
        }
        if ("android.permission.ACCESS_FINE_LOCATION".equals(perm)
                || "android.permission.ACCESS_COARSE_LOCATION".equals(perm)) {
            return root != null && new File(root, "lib/libsdhostapi.so").isFile();
        }
        if (READ_STORAGE.equals(perm) || WRITE_STORAGE.equals(perm)) {
            String ext = System.getenv("EXTERNAL_STORAGE");
            File shared = ext != null ? new File(ext) : new File(System.getenv("HOME"), "android_storage");
            if (!shared.isDirectory()) shared = new File(System.getenv("HOME"));
            return shared.isDirectory() && shared.canRead()
                    && (!WRITE_STORAGE.equals(perm) || shared.canWrite());
        }
        return false;
    }

    private static Map<String, Integer> loadPlatformDeclarations() throws Exception {
        Map<String, Integer> existing = cachedPlatformPerms;
        if (existing != null) return existing;
        synchronized (AppPermissionManager.class) {
            if (cachedPlatformPerms != null) return cachedPlatformPerms;
            String fwApk = System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk";
            Map<String, Integer> map = new HashMap<String, Integer>();
            parseManifest(fwApk, "android", map, null);
            cachedPlatformPerms = Collections.unmodifiableMap(map);
            return cachedPlatformPerms;
        }
    }

    private static void parseManifest(String apkPath, String expectedPkg,
                                      Map<String, Integer> outDeclared, Set<String> outRequested) throws Exception {
        AssetManager assets = new AssetManager();
        XmlResourceParser xml = null;
        try {
            int cookie = assets.addAssetPath(apkPath);
            if (cookie == 0) throw new IOException("无法读取安装包清单: " + apkPath);
            xml = assets.openXmlResourceParser(cookie, "AndroidManifest.xml");
            for (int event = xml.next(); event != XmlPullParser.END_DOCUMENT; event = xml.next()) {
                if (event != XmlPullParser.START_TAG) continue;
                String tag = xml.getName();
                if (xml.getDepth() == 1 && "manifest".equals(tag) && expectedPkg != null) {
                    String pkg = xml.getAttributeValue(null, "package");
                    if (!expectedPkg.equals(pkg)) throw new SecurityException("安装包名不匹配");
                }
                if (xml.getDepth() != 2) continue;
                String name = xml.getAttributeValue(ANDROID_NS, "name");
                if (name == null) continue;
                if ("permission".equals(tag) && outDeclared != null) {
                    outDeclared.put(name, xml.getAttributeIntValue(ANDROID_NS, "protectionLevel", 0));
                } else if (outRequested != null && ("uses-permission".equals(tag)
                        || "uses-permission-sdk-23".equals(tag)
                        || "uses-permission-sdk-m".equals(tag))) {
                    int maxSdk = xml.getAttributeIntValue(ANDROID_NS, "maxSdkVersion", Integer.MAX_VALUE);
                    if (maxSdk >= 28) outRequested.add(name);
                }
            }
        } finally {
            if (xml != null) {
                try { xml.close(); } catch (Throwable ignored) {}
            }
            // Avoid racing AssetManager.close() with FinalizerDaemon's ApkAssets.finalize();
            // let GC finalize the native AssetManager handle cleanly.
            assets = null;
        }
    }

    private static ManifestPerms loadManifestCached(String apkPath, String expectedPkg) throws Exception {
        File apkFile = new File(apkPath);
        String key = expectedPkg + "|" + apkPath + "|" + apkFile.length() + "|" + apkFile.lastModified();
        ManifestPerms cached = cachedManifestPerms.get(key);
        if (cached != null) return cached;
        Map<String, Integer> appDecls = new HashMap<String, Integer>();
        Set<String> requested = new LinkedHashSet<String>();
        parseManifest(apkPath, expectedPkg, appDecls, requested);
        if (requested.contains(WRITE_STORAGE)) requested.add(READ_STORAGE);
        ManifestPerms created = new ManifestPerms(
                Collections.unmodifiableMap(appDecls),
                Collections.unmodifiableSet(requested));
        cachedManifestPerms.put(key, created);
        return created;
    }

    private static String canonicalSigners(JSONObject appRecord) {
        org.json.JSONArray arr = appRecord != null ? appRecord.optJSONArray("signers") : null;
        if (arr == null || arr.length() == 0) return "";
        List<String> list = new ArrayList<String>(arr.length());
        for (int i = 0; i < arr.length(); i++) {
            String item = arr.optString(i, "").trim().toLowerCase(java.util.Locale.US);
            if (!item.isEmpty()) list.add(item);
        }
        Collections.sort(list);
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < list.size(); i++) {
            if (i > 0) sb.append(',');
            sb.append(list.get(i));
        }
        return sb.toString();
    }

    private static Properties readMergedDecisions(String pkg, String expectedSigners, String expectedSha, File dataDir) {
        Properties local = new Properties();
        File localFile = new File(dataDir, "saildroid-runtime-permissions.properties");
        if (Files.isRegularFile(localFile.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            try (FileInputStream in = new FileInputStream(localFile)) {
                local.load(in);
            } catch (IOException ignored) {
            }
        }

        Properties sfos = new Properties();
        File sfosFile = new File("/var/lib/saildroid-app-permissions", pkg + ".properties");
        if (Files.isRegularFile(sfosFile.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            Properties raw = new Properties();
            try (FileInputStream in = new FileInputStream(sfosFile)) {
                raw.load(in);
                String storedSigners = raw.getProperty("signers", "").trim().toLowerCase(java.util.Locale.US);
                String storedSha = raw.getProperty("apk.sha256", "").trim().toLowerCase(java.util.Locale.US);
                boolean identityMatches = pkg.equals(raw.getProperty("package"))
                        && ((!storedSigners.isEmpty() && storedSigners.equals(expectedSigners))
                            || (storedSigners.isEmpty()
                                && (expectedSha == null || expectedSha.equalsIgnoreCase(storedSha))));
                if (identityMatches) {
                    for (String k : raw.stringPropertyNames()) {
                        if (k.startsWith("android.permission.")) {
                            String v = raw.getProperty(k);
                            if ("granted".equals(v) || "denied".equals(v)) sfos.setProperty(k, v);
                        }
                    }
                }
            } catch (IOException ignored) {
            }
        }

        // Root-owned SFOS broker store is authoritative over app-writable local properties.
        Properties merged = new Properties();
        merged.putAll(local);
        merged.putAll(sfos);
        return merged;
    }

    private static ManifestPerms loadManifestFromRecordOrApk(JSONObject appRecord, String apkPath, String expectedPkg) throws Exception {
        // Perf #7: prefer persisted permission metadata from record.json to avoid
        // repeatedly opening AssetManager during dashboard refreshes.
        org.json.JSONArray reqArr = appRecord != null ? appRecord.optJSONArray("requestedPermissions") : null;
        if (reqArr != null) {
            Set<String> requested = new LinkedHashSet<String>(reqArr.length());
            for (int i = 0; i < reqArr.length(); i++) {
                String p = reqArr.optString(i, "");
                if (!p.isEmpty()) requested.add(p);
            }
            if (requested.contains(WRITE_STORAGE)) requested.add(READ_STORAGE);
            Map<String, Integer> appDecls = new HashMap<String, Integer>();
            org.json.JSONArray declArr = appRecord.optJSONArray("declaredPermissions");
            if (declArr != null) {
                for (int i = 0; i < declArr.length(); i++) {
                    String p = declArr.optString(i, "");
                    if (!p.isEmpty()) appDecls.put(p, 0);
                }
            }
            return new ManifestPerms(
                    Collections.unmodifiableMap(appDecls),
                    Collections.unmodifiableSet(requested));
        }
        return loadManifestCached(apkPath, expectedPkg);
    }

    public static AppPermissionSummary inspect(JSONObject appRecord) throws Exception {
        String pkg = appRecord.getString("package");
        String apkPath = appRecord.getString("apk");
        String apkSha = appRecord.optString("apkSha256", null);
        String signers = canonicalSigners(appRecord);
        File dataDir = new File(appRecord.getString("data"));

        ManifestPerms manifest = loadManifestFromRecordOrApk(appRecord, apkPath, pkg);
        Map<String, Integer> appDecls = manifest.declared;
        Set<String> requested = manifest.requested;

        Map<String, Integer> platform = loadPlatformDeclarations();
        Properties decisions = readMergedDecisions(pkg, signers, apkSha, dataDir);

        Set<String> dangerous = new TreeSet<String>();
        for (String perm : requested) {
            if (appDecls.containsKey(perm)) continue;
            Integer prot = platform.get(perm);
            if (prot != null && (prot & PermissionInfo.PROTECTION_MASK_BASE) == PermissionInfo.PROTECTION_DANGEROUS) {
                dangerous.add(perm);
            }
        }

        List<PermissionEntry> supportedList = new ArrayList<PermissionEntry>();
        List<PermissionEntry> isolatedList = new ArrayList<PermissionEntry>();
        int grantedCount = 0;

        for (String perm : dangerous) {
            boolean sup = isPermissionBackendSupported(perm);
            String rawState = decisions.getProperty(perm);
            if (rawState == null && READ_STORAGE.equals(perm) && dangerous.contains(WRITE_STORAGE)
                    && "granted".equals(decisions.getProperty(WRITE_STORAGE))
                    && isPermissionBackendSupported(WRITE_STORAGE)) {
                rawState = "granted";
            }
            String normalized = ("granted".equals(rawState) || "denied".equals(rawState)) ? rawState : "ask";
            PermissionEntry item = new PermissionEntry(
                    perm, titleFor(perm), bridgeNoteFor(perm, sup), sup, sup ? normalized : "denied");
            if (sup) {
                supportedList.add(item);
                if (item.isGranted()) grantedCount++;
            } else {
                isolatedList.add(item);
            }
        }

        List<PermissionEntry> all = new ArrayList<PermissionEntry>(supportedList.size() + isolatedList.size());
        all.addAll(supportedList);
        all.addAll(isolatedList);
        return new AppPermissionSummary(
                pkg, supportedList.size(), grantedCount, isolatedList.size(), isBrokerActive(), all);
    }

    /** Persist updated permission states ("granted", "denied", or "default") to both app data and SFOS broker. */
    public static boolean updatePermissions(JSONObject appRecord, Map<String, String> updates) throws Exception {
        String pkg = appRecord.getString("package");
        File dataDir = new File(appRecord.getString("data"));
        if (!dataDir.isDirectory() && !dataDir.mkdirs()) {
            throw new IOException("无法访问应用权限目录");
        }
        File dest = new File(dataDir, "saildroid-runtime-permissions.properties");
        Path lockPath = new File(dataDir, "saildroid-runtime-permissions.lock").toPath();
        if (Files.isSymbolicLink(lockPath)) throw new SecurityException("权限锁文件异常");

        Path temp = null;
        try (FileOutputStream lockOut = new FileOutputStream(lockPath.toFile(), true);
             FileLock ignoredLock = lockOut.getChannel().lock()) {
            Properties current = new Properties();
            if (Files.exists(dest.toPath(), LinkOption.NOFOLLOW_LINKS)) {
                if (!Files.isRegularFile(dest.toPath(), LinkOption.NOFOLLOW_LINKS)) {
                    throw new IllegalStateException("权限文件不是普通文件");
                }
                try (FileInputStream in = new FileInputStream(dest)) {
                    current.load(in);
                }
            }
            for (Map.Entry<String, String> entry : updates.entrySet()) {
                String k = entry.getKey();
                String v = entry.getValue();
                if ("default".equals(v) || "ask".equals(v) || v == null) {
                    current.remove(k);
                } else if ("granted".equals(v) || "denied".equals(v)) {
                    current.setProperty(k, v);
                }
            }
            temp = Files.createTempFile(dataDir.toPath(), ".saildroid-permissions-", ".tmp");
            try (FileOutputStream out = new FileOutputStream(temp.toFile())) {
                current.store(out, "Explicit per-application SailDroid runtime permission choices");
                out.getFD().sync();
            }
            Files.move(temp, dest.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } finally {
            if (temp != null) {
                try { Files.deleteIfExists(temp); } catch (IOException ignored) {}
            }
        }

        boolean brokerSynced = false;
        if (!updates.isEmpty() && ensureNativeLoaded()) {
            String[] keys = new String[updates.size()];
            String[] vals = new String[updates.size()];
            int idx = 0;
            for (Map.Entry<String, String> entry : updates.entrySet()) {
                keys[idx] = entry.getKey();
                String v = entry.getValue();
                vals[idx] = ("granted".equals(v) || "denied".equals(v)) ? v : "default";
                idx++;
            }
            for (int attempt = 0; attempt < 2 && !brokerSynced; attempt++) {
                try {
                    brokerSynced = nativeSetPermissions(pkg, keys, vals);
                } catch (Throwable ignored) {
                    brokerSynced = false;
                }
                if (!brokerSynced && attempt == 0) {
                    try { Thread.sleep(150L); } catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
                }
            }
        }
        System.err.println("INSTALLER=permissions_saved|package=" + pkg
                + "|count=" + updates.size() + "|sfos_broker=" + brokerSynced);
        return brokerSynced;
    }

    public static boolean updateSinglePermission(JSONObject appRecord, String permission, String state) throws Exception {
        Map<String, String> single = new LinkedHashMap<String, String>(2);
        single.put(permission, state);
        return updatePermissions(appRecord, single);
    }
}

import android.accounts.AuthenticatorDescription;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser;
import android.content.pm.PermissionInfo;
import android.content.pm.ProviderInfo;
import android.content.pm.ResolveInfo;
import android.content.pm.ServiceInfo;
import android.content.pm.Signature;
import android.content.res.AssetManager;
import android.content.res.XmlResourceParser;
import android.net.Uri;
import java.io.*;
import java.nio.channels.FileLock;
import java.util.*;
import org.json.JSONArray;
import org.json.JSONObject;
import org.xmlpull.v1.XmlPullParser;

/** Shared cross-app exported Activity & IntentFilter registry for SailDroid apps. */
public final class SdIntentRegistry {
    private static final String SCHEMA = "saildroid-intent-registry-v1";
    private static final Object LOCK = new Object();
    private static JSONObject cachedRoot;
    private static long cachedMtime = -1L;
    private static long cachedStatNs = 0L;
    private static boolean scannedOnce;

    private SdIntentRegistry() {}

    public static File registryFile() {
        return new File(System.getProperty(
                "saildroid.intent.registry",
                "/home/art/data/shared-registry/intents.json"));
    }

    private static File appsDir() {
        return new File(System.getProperty("saidroid.apps.directory", "/home/art/apps"));
    }

    public static void resetCacheForTesting() {
        synchronized (LOCK) {
            cachedRoot = null;
            cachedMtime = -1L;
            cachedStatNs = 0L;
            scannedOnce = false;
        }
    }

    public static void invalidateCache() {
        synchronized (LOCK) {
            cachedMtime = -1L;
            cachedStatNs = 0L;
        }
    }

    private static JSONObject readFileUnlocked(File file) {
        if (!file.isFile()) return null;
        try (FileInputStream in = new FileInputStream(file);
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            JSONObject obj = new JSONObject(new String(out.toByteArray(), "UTF-8"));
            if (SCHEMA.equals(obj.optString("schema")) && obj.optJSONObject("packages") != null) {
                return obj;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static JSONObject emptyRoot() throws Exception {
        JSONObject root = new JSONObject();
        root.put("schema", SCHEMA);
        root.put("packages", new JSONObject());
        return root;
    }

    private static void writeFileAtomicUnlocked(File file, JSONObject root) throws Exception {
        File parent = file.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            throw new IOException("Cannot create shared intent registry directory");
        }
        File tmp = File.createTempFile(".intents-", ".tmp", parent);
        boolean ok = false;
        try {
            byte[] bytes = root.toString(2).getBytes("UTF-8");
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(bytes);
                out.getFD().sync();
            }
            tmp.setReadable(true, false);
            if (!tmp.renameTo(file)) {
                throw new IOException("Cannot commit shared intent registry");
            }
            ok = true;
        } finally {
            if (!ok) tmp.delete();
        }
    }

    private static JSONArray serializeFilters(List<? extends IntentFilter> intents) throws Exception {
        JSONArray filters = new JSONArray();
        if (intents == null) return filters;
        for (IntentFilter f : intents) {
            if (f == null) continue;
            JSONObject fObj = new JSONObject();
            JSONArray actions = new JSONArray();
            for (int i = 0; i < f.countActions(); i++) actions.put(f.getAction(i));
            JSONArray categories = new JSONArray();
            for (int i = 0; i < f.countCategories(); i++) categories.put(f.getCategory(i));
            JSONArray schemes = new JSONArray();
            for (int i = 0; i < f.countDataSchemes(); i++) schemes.put(f.getDataScheme(i));
            JSONArray hosts = new JSONArray();
            for (int i = 0; i < f.countDataAuthorities(); i++) {
                IntentFilter.AuthorityEntry auth = f.getDataAuthority(i);
                if (auth != null && auth.getHost() != null) hosts.put(auth.getHost());
            }
            JSONArray mimes = new JSONArray();
            for (int i = 0; i < f.countDataTypes(); i++) {
                String dt = f.getDataType(i);
                if (dt != null) {
                    mimes.put(dt.indexOf('/') < 0 ? (dt + "/*") : dt);
                }
            }
            fObj.put("actions", actions);
            fObj.put("categories", categories);
            fObj.put("schemes", schemes);
            fObj.put("hosts", hosts);
            fObj.put("mimeTypes", mimes);
            fObj.put("priority", f.getPriority());
            filters.put(fObj);
        }
        return filters;
    }

    private static JSONObject parseAuthenticatorXml(String apkPath, int xmlResId, String pkgName) {
        if (apkPath == null || apkPath.isEmpty() || xmlResId == 0) return null;
        AssetManager assets = new AssetManager();
        XmlResourceParser xml = null;
        try {
            int cookie = assets.addAssetPath(apkPath);
            if (cookie == 0) return null;
            android.content.res.Resources sys = android.content.res.Resources.getSystem();
            android.content.res.Resources res = new android.content.res.Resources(
                    assets, sys.getDisplayMetrics(), sys.getConfiguration());
            xml = res.getXml(xmlResId);
            String ns = "http://schemas.android.com/apk/res/android";
            for (int ev = xml.next(); ev != XmlPullParser.END_DOCUMENT; ev = xml.next()) {
                if (ev != XmlPullParser.START_TAG) continue;
                if (!"account-authenticator".equals(xml.getName())) continue;
                int typeRes = xml.getAttributeResourceValue(ns, "accountType", 0);
                String accountType = typeRes != 0 ? res.getString(typeRes) : xml.getAttributeValue(ns, "accountType");
                if (accountType == null || accountType.isEmpty()) return null;
                int labelId = xml.getAttributeResourceValue(ns, "label", 0);
                int iconId = xml.getAttributeResourceValue(ns, "icon", 0);
                int smallIconId = xml.getAttributeResourceValue(ns, "smallIcon", 0);
                int prefsId = xml.getAttributeResourceValue(ns, "accountPreferences", 0);
                boolean customTokens = xml.getAttributeBooleanValue(ns, "customTokens", false);
                JSONObject auth = new JSONObject();
                auth.put("type", accountType);
                auth.put("packageName", pkgName);
                auth.put("labelId", labelId);
                auth.put("iconId", iconId);
                auth.put("smallIconId", smallIconId);
                auth.put("accountPreferencesId", prefsId);
                auth.put("customTokens", customTokens);
                return auth;
            }
        } catch (Throwable ignored) {
        } finally {
            if (xml != null) {
                try { xml.close(); } catch (Throwable ignored) {}
            }
            // Avoid racing AssetManager.close() with FinalizerDaemon's ApkAssets.finalize();
            // let GC finalize the native AssetManager handle cleanly (matching SdAppRegistry).
            assets = null;
        }
        return null;
    }

    public static JSONObject buildPackageEntry(PackageParser.Package pkg, String label, String apkPath) throws Exception {
        JSONObject entry = new JSONObject();
        entry.put("label", label != null && !label.isEmpty() ? label : pkg.packageName);
        entry.put("apk", apkPath != null ? apkPath : "");
        long mtime = apkPath != null ? new File(apkPath).lastModified() : 0L;
        entry.put("mtime", mtime);
        long installTs = mtime > 0L ? mtime : System.currentTimeMillis();
        entry.put("firstInstallTime", installTs);
        entry.put("lastUpdateTime", installTs);
        entry.put("versionName", pkg.mVersionName != null ? pkg.mVersionName : "");
        entry.put("versionCode", pkg.mVersionCode);
        entry.put("targetSdk", pkg.applicationInfo != null && pkg.applicationInfo.targetSdkVersion > 0
                ? pkg.applicationInfo.targetSdkVersion : 28);
        if (SdGmsPolicy.isFakeSignatureAllowed(pkg.packageName)) {
            Signature[] spoofed = SdGmsPolicy.resolveSpoofedSignatures(pkg.packageName, pkg.mAppMetaData, apkPath);
            if (spoofed != null && spoofed.length > 0 && spoofed[0] != null) {
                entry.put("fakeSignature", spoofed[0].toCharsString());
            }
        }
        try {
            if (pkg.mSigningDetails != null
                    && pkg.mSigningDetails != PackageParser.SigningDetails.UNKNOWN
                    && pkg.mSigningDetails.signatures != null) {
                JSONArray certs = new JSONArray();
                for (android.content.pm.Signature sig : pkg.mSigningDetails.signatures) {
                    if (sig != null) {
                        certs.put(android.util.Base64.encodeToString(sig.toByteArray(), android.util.Base64.NO_WRAP));
                    }
                }
                if (certs.length() > 0) entry.put("certificates", certs);
            }
        } catch (Throwable ignored) {
        }
        String defaultProc = (pkg.applicationInfo != null && pkg.applicationInfo.processName != null)
                ? pkg.applicationInfo.processName : pkg.packageName;
        JSONArray activities = new JSONArray();
        if (pkg.activities != null) {
            for (PackageParser.Activity act : pkg.activities) {
                if (act == null || act.info == null || !act.info.enabled || !act.info.exported) {
                    continue;
                }
                JSONObject actObj = new JSONObject();
                actObj.put("name", act.info.name);
                String actLabel = act.info.nonLocalizedLabel != null
                        ? act.info.nonLocalizedLabel.toString() : entry.optString("label", pkg.packageName);
                actObj.put("label", actLabel);
                actObj.put("exported", true);
                actObj.put("filters", serializeFilters(act.intents));
                activities.put(actObj);
            }
        }
        entry.put("activities", activities);

        JSONArray services = new JSONArray();
        JSONArray authenticators = new JSONArray();
        if (pkg.services != null) {
            for (PackageParser.Service svc : pkg.services) {
                if (svc == null || svc.info == null || !svc.info.enabled) {
                    continue;
                }
                boolean isAuthenticator = false;
                if (svc.metaData != null) {
                    int authRes = svc.metaData.getInt("android.accounts.AccountAuthenticator", 0);
                    if (authRes != 0) {
                        JSONObject authObj = parseAuthenticatorXml(apkPath, authRes, pkg.packageName);
                        if (authObj != null) {
                            authObj.put("serviceName", svc.info.name);
                            authenticators.put(authObj);
                            isAuthenticator = true;
                        }
                    }
                }
                if (!svc.info.exported && !isAuthenticator) {
                    continue;
                }
                JSONObject svcObj = new JSONObject();
                svcObj.put("name", svc.info.name);
                svcObj.put("processName", svc.info.processName != null ? svc.info.processName : defaultProc);
                svcObj.put("permission", svc.info.permission != null ? svc.info.permission : "");
                svcObj.put("exported", svc.info.exported);
                if (isAuthenticator) svcObj.put("authenticator", true);
                svcObj.put("filters", serializeFilters(svc.intents));
                services.put(svcObj);
            }
        }
        entry.put("services", services);
        entry.put("authenticatorIndexed", true);
        if (authenticators.length() > 0) entry.put("authenticators", authenticators);

        JSONArray providers = new JSONArray();
        if (pkg.providers != null) {
            for (PackageParser.Provider prv : pkg.providers) {
                if (prv == null || prv.info == null || !prv.info.enabled || !prv.info.exported
                        || prv.info.authority == null || prv.info.authority.isEmpty()) {
                    continue;
                }
                JSONObject prvObj = new JSONObject();
                prvObj.put("name", prv.info.name);
                prvObj.put("authority", prv.info.authority);
                prvObj.put("processName", prv.info.processName != null ? prv.info.processName : defaultProc);
                prvObj.put("readPermission", prv.info.readPermission != null ? prv.info.readPermission : "");
                prvObj.put("writePermission", prv.info.writePermission != null ? prv.info.writePermission : "");
                prvObj.put("exported", true);
                prvObj.put("multiprocess", prv.info.multiprocess);
                prvObj.put("grantUriPermissions", prv.info.grantUriPermissions);
                prvObj.put("initOrder", prv.info.initOrder);
                providers.put(prvObj);
            }
        }
        entry.put("providers", providers);

        JSONArray receivers = new JSONArray();
        if (pkg.receivers != null) {
            for (PackageParser.Activity rcv : pkg.receivers) {
                if (rcv == null || rcv.info == null || !rcv.info.enabled || !rcv.info.exported) {
                    continue;
                }
                JSONObject rcvObj = new JSONObject();
                rcvObj.put("name", rcv.info.name);
                rcvObj.put("processName", rcv.info.processName != null ? rcv.info.processName : defaultProc);
                rcvObj.put("permission", rcv.info.permission != null ? rcv.info.permission : "");
                rcvObj.put("exported", true);
                rcvObj.put("filters", serializeFilters(rcv.intents));
                receivers.put(rcvObj);
            }
        }
        entry.put("receivers", receivers);

        JSONArray permissions = new JSONArray();
        if (pkg.permissions != null) {
            for (PackageParser.Permission perm : pkg.permissions) {
                if (perm == null || perm.info == null || perm.info.name == null || perm.info.name.isEmpty()) {
                    continue;
                }
                JSONObject pObj = new JSONObject();
                pObj.put("name", perm.info.name);
                pObj.put("protectionLevel", perm.info.protectionLevel);
                if (perm.info.group != null) pObj.put("group", perm.info.group);
                permissions.put(pObj);
            }
        }
        entry.put("permissions", permissions);
        return entry;
    }

    public static void indexPackage(PackageParser.Package pkg, String label, String apkPath) {
        if (pkg == null || pkg.packageName == null || pkg.packageName.startsWith("org.saildroid.")) return;
        synchronized (LOCK) {
            File file = registryFile();
            File parent = file.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs()) return;
            File lockFile = new File(parent, "intents.lock");
            try (RandomAccessFile raf = new RandomAccessFile(lockFile, "rw");
                 FileLock held = raf.getChannel().lock()) {
                JSONObject root = readFileUnlocked(file);
                if (root == null) root = emptyRoot();
                root.getJSONObject("packages").put(pkg.packageName, buildPackageEntry(pkg, label, apkPath));
                writeFileAtomicUnlocked(file, root);
                cachedRoot = root;
                cachedMtime = file.lastModified();
            } catch (Throwable failure) {
                System.err.println("SDINTENT_REGISTRY=index_failed|package=" + pkg.packageName
                        + "|error=" + failure.getClass().getSimpleName());
            }
        }
    }

    public static void removePackage(String packageName) {
        if (packageName == null || packageName.isEmpty()) return;
        synchronized (LOCK) {
            File file = registryFile();
            if (!file.isFile()) return;
            File lockFile = new File(file.getParentFile(), "intents.lock");
            try (RandomAccessFile raf = new RandomAccessFile(lockFile, "rw");
                 FileLock held = raf.getChannel().lock()) {
                JSONObject root = readFileUnlocked(file);
                if (root == null) return;
                root.getJSONObject("packages").remove(packageName);
                writeFileAtomicUnlocked(file, root);
                cachedRoot = root;
                cachedMtime = file.lastModified();
            } catch (Throwable ignored) {
            }
        }
    }

    private static boolean canWriteSharedRegistry() {
        return "org.saildroid.manager".equals(System.getProperty("saidroid.package", ""))
                || Boolean.getBoolean("saidroid.cli.offline");
    }

    public static void refreshIfStaleAsync() {
        if (!canWriteSharedRegistry()) return;
        Thread worker = new Thread(new Runnable() {
            @Override public void run() {
                synchronized (LOCK) {
                    loadRootLocked();
                }
            }
        }, "SailDroid intent registry refresh");
        worker.setDaemon(true);
        worker.start();
    }

    private static JSONObject loadRootLocked() {
        long nowNs = System.nanoTime();
        if (cachedRoot != null && cachedStatNs != 0L && (nowNs - cachedStatNs) < 500_000_000L) {
            return cachedRoot;
        }
        File file = registryFile();
        long mtime = file.isFile() ? file.lastModified() : -1L;
        if (cachedRoot != null && mtime == cachedMtime) {
            cachedStatNs = nowNs;
            return cachedRoot;
        }
        JSONObject parsed = readFileUnlocked(file);
        if (parsed != null) {
            if (!scannedOnce && canWriteSharedRegistry() && needsMetadataRefresh(parsed)) {
                scannedOnce = true;
                try {
                    JSONObject rebuilt = scanInstalledApps();
                    if (rebuilt != null) {
                        cachedRoot = rebuilt;
                        cachedMtime = file.isFile() ? file.lastModified() : -1L;
                        cachedStatNs = nowNs;
                        return cachedRoot;
                    }
                } catch (Throwable ignored) {
                }
            }
            cachedRoot = parsed;
            cachedMtime = mtime;
            cachedStatNs = nowNs;
            return cachedRoot;
        }
        if (!scannedOnce && canWriteSharedRegistry()) {
            scannedOnce = true;
            try {
                JSONObject built = scanInstalledApps();
                if (built != null) {
                    cachedRoot = built;
                    cachedMtime = file.isFile() ? file.lastModified() : -1L;
                    return cachedRoot;
                }
            } catch (Throwable ignored) {
            }
        }
        try {
            cachedRoot = emptyRoot();
        } catch (Exception ignored) {
            cachedRoot = new JSONObject();
        }
        cachedMtime = mtime;
        return cachedRoot;
    }

    private static boolean needsMetadataRefresh(JSONObject root) {
        JSONObject pkgs = root != null ? root.optJSONObject("packages") : null;
        if (pkgs == null || pkgs.length() == 0) return false;
        Iterator<String> keys = pkgs.keys();
        while (keys.hasNext()) {
            JSONObject entry = pkgs.optJSONObject(keys.next());
            if (entry != null && (!entry.has("versionCode") || !entry.has("services")
                    || !entry.has("providers") || !entry.optBoolean("authenticatorIndexed", false))) {
                return true;
            }
        }
        return false;
    }

    private static JSONObject scanInstalledApps() {
        if (!canWriteSharedRegistry()) return null;
        File apps = appsDir();
        if (!apps.isDirectory()) return null;
        File[] dirs = apps.listFiles();
        if (dirs == null) return null;
        try {
            JSONObject root = emptyRoot();
            JSONObject packages = root.getJSONObject("packages");
            PackageParser parser = new PackageParser();
            for (File dir : dirs) {
                if (!dir.isDirectory() || dir.getName().startsWith(".")) continue;
                File recFile = new File(dir, "record.json");
                if (!recFile.isFile()) continue;
                try (FileInputStream in = new FileInputStream(recFile);
                     ByteArrayOutputStream out = new ByteArrayOutputStream()) {
                    byte[] buf = new byte[8192];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                    JSONObject rec = new JSONObject(new String(out.toByteArray(), "UTF-8"));
                    String pkgName = rec.optString("package", "");
                    String apkPath = rec.optString("apk", "");
                    String label = rec.optString("label", pkgName);
                    if (pkgName.isEmpty() || apkPath.isEmpty()) continue;
                    File apkFile = new File(apkPath);
                    if (!apkFile.isFile()) continue;
                    PackageParser.Package parsed = parser.parsePackage(apkFile, 0);
                    if (parsed != null && pkgName.equals(parsed.packageName)) {
                        JSONObject built = buildPackageEntry(parsed, label, apkPath);
                        JSONArray recCerts = rec.optJSONArray("certificates");
                        if (recCerts != null && recCerts.length() > 0 && !built.has("certificates")) {
                            built.put("certificates", recCerts);
                        }
                        packages.put(pkgName, built);
                    }
                } catch (Throwable ignored) {
                }
            }
            File regFile = registryFile();
            File parent = regFile.getParentFile();
            if (parent != null && (parent.isDirectory() || parent.mkdirs())) {
                File lockFile = new File(parent, "intents.lock");
                try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(lockFile, "rw");
                     java.nio.channels.FileLock fl = raf.getChannel().lock()) {
                    writeFileAtomicUnlocked(regFile, root);
                } catch (Throwable ignored) {
                }
            }
            return root;
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static JSONObject packageSnapshot(String packageName) {
        if (packageName == null || packageName.isEmpty()) return null;
        synchronized (LOCK) {
            JSONObject root = loadRootLocked();
            JSONObject pkgs = root != null ? root.optJSONObject("packages") : null;
            return pkgs != null ? pkgs.optJSONObject(packageName) : null;
        }
    }

    public static List<String> installedPackageNames() {
        synchronized (LOCK) {
            JSONObject root = loadRootLocked();
            JSONObject pkgs = root != null ? root.optJSONObject("packages") : null;
            if (pkgs == null) return Collections.emptyList();
            ArrayList<String> out = new ArrayList<String>();
            Iterator<String> keys = pkgs.keys();
            while (keys.hasNext()) {
                String k = keys.next();
                if (k != null && !k.isEmpty()) out.add(k);
            }
            return out;
        }
    }

    private static boolean containsString(JSONArray arr, String value) {
        if (arr == null || value == null) return false;
        for (int i = 0; i < arr.length(); i++) {
            if (value.equals(arr.optString(i, null))) return true;
        }
        return false;
    }

    private static boolean containsIgnoreCase(JSONArray arr, String value) {
        if (arr == null || value == null) return false;
        for (int i = 0; i < arr.length(); i++) {
            if (value.equalsIgnoreCase(arr.optString(i, ""))) return true;
        }
        return false;
    }

    private static boolean mimeMatches(String pattern, String actual) {
        if (pattern == null || actual == null) return false;
        String p = pattern.toLowerCase(Locale.US);
        String a = actual.toLowerCase(Locale.US);
        if ("*/*".equals(p) || p.equals(a)) return true;
        int slash = p.indexOf('/');
        if (slash > 0 && "*".equals(p.substring(slash + 1))) {
            return a.startsWith(p.substring(0, slash + 1));
        }
        return false;
    }

    private static int matchFilter(JSONObject fObj, Intent intent, String resolvedType, int flags) {
        String action = intent.getAction();
        JSONArray actions = fObj.optJSONArray("actions");
        if (action != null && !containsString(actions, action)) return -1;
        if (action == null && actions != null && actions.length() > 0) return -1;

        JSONArray categories = fObj.optJSONArray("categories");
        if ((flags & PackageManager.MATCH_DEFAULT_ONLY) != 0) {
            if (!containsString(categories, Intent.CATEGORY_DEFAULT)) return -1;
        }
        Set<String> reqCats = intent.getCategories();
        if (reqCats != null) {
            for (String cat : reqCats) {
                if (!containsString(categories, cat)) return -1;
            }
        }

        Uri data = intent.getData();
        String scheme = data != null ? data.getScheme() : intent.getScheme();
        JSONArray schemes = fObj.optJSONArray("schemes");
        JSONArray hosts = fObj.optJSONArray("hosts");
        JSONArray mimes = fObj.optJSONArray("mimeTypes");
        int score = IntentFilter.MATCH_CATEGORY_EMPTY;

        if (scheme != null && !scheme.isEmpty()) {
            if (schemes != null && schemes.length() > 0) {
                if (!containsIgnoreCase(schemes, scheme)) return -1;
                score = IntentFilter.MATCH_CATEGORY_SCHEME;
                if (hosts != null && hosts.length() > 0) {
                    String host = data != null ? data.getHost() : null;
                    if (host == null || !containsIgnoreCase(hosts, host)) return -1;
                    score = IntentFilter.MATCH_CATEGORY_HOST;
                }
            } else if (!"content".equalsIgnoreCase(scheme) && !"file".equalsIgnoreCase(scheme)) {
                return -1;
            }
        } else if (schemes != null && schemes.length() > 0) {
            return -1;
        }

        String mime = resolvedType != null ? resolvedType : intent.getType();
        if (mime != null && !mime.isEmpty()) {
            if (mimes == null || mimes.length() == 0) return -1;
            boolean matched = false;
            for (int i = 0; i < mimes.length(); i++) {
                if (mimeMatches(mimes.optString(i, null), mime)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) return -1;
            score = Math.max(score, IntentFilter.MATCH_CATEGORY_TYPE);
        } else if (mimes != null && mimes.length() > 0) {
            return -1;
        }

        return score;
    }

    private static ApplicationInfo buildCrossAppInfo(String pkgName, String appLabel, String apkPath, JSONObject pkgObj) {
        ApplicationInfo appInfo = new ApplicationInfo();
        appInfo.packageName = pkgName;
        appInfo.processName = pkgName;
        appInfo.sourceDir = apkPath;
        appInfo.publicSourceDir = apkPath;
        appInfo.dataDir = "/home/art/apps/" + pkgName + "/data";
        appInfo.nonLocalizedLabel = appLabel;
        appInfo.targetSdkVersion = pkgObj != null ? pkgObj.optInt("targetSdk", 28) : 28;
        appInfo.flags = ApplicationInfo.FLAG_INSTALLED | SdGmsPolicy.extraAppFlags(pkgName);
        appInfo.enabled = true;
        return appInfo;
    }

    private static ResolveInfo toResolveInfo(String pkgName, String appLabel, String apkPath,
                                             JSONObject actObj, int match, int priority) {
        ApplicationInfo appInfo = buildCrossAppInfo(pkgName, appLabel, apkPath, null);

        ActivityInfo ai = new ActivityInfo();
        ai.packageName = pkgName;
        ai.name = actObj.optString("name", "");
        ai.processName = pkgName;
        ai.applicationInfo = appInfo;
        ai.nonLocalizedLabel = actObj.optString("label", appLabel);
        ai.enabled = true;
        ai.exported = true;

        ResolveInfo ri = new ResolveInfo();
        ri.activityInfo = ai;
        ri.match = match;
        ri.priority = priority;
        ri.nonLocalizedLabel = ai.nonLocalizedLabel;
        return ri;
    }

    private static ServiceInfo toServiceInfo(String pkgName, String appLabel, String apkPath,
                                             JSONObject pkgObj, JSONObject svcObj) {
        ServiceInfo si = new ServiceInfo();
        si.packageName = pkgName;
        si.name = svcObj.optString("name", "");
        si.processName = svcObj.optString("processName", pkgName);
        if (si.processName.isEmpty()) si.processName = pkgName;
        String perm = svcObj.optString("permission", "");
        si.permission = perm.isEmpty() ? null : perm;
        si.applicationInfo = buildCrossAppInfo(pkgName, appLabel, apkPath, pkgObj);
        si.enabled = true;
        si.exported = svcObj.optBoolean("exported", true);
        return si;
    }

    private static ActivityInfo toReceiverInfo(String pkgName, String appLabel, String apkPath,
                                               JSONObject pkgObj, JSONObject rcvObj) {
        ActivityInfo ai = new ActivityInfo();
        ai.packageName = pkgName;
        ai.name = rcvObj.optString("name", "");
        ai.processName = rcvObj.optString("processName", pkgName);
        if (ai.processName.isEmpty()) ai.processName = pkgName;
        String perm = rcvObj.optString("permission", "");
        ai.permission = perm.isEmpty() ? null : perm;
        ai.applicationInfo = buildCrossAppInfo(pkgName, appLabel, apkPath, pkgObj);
        ai.enabled = true;
        ai.exported = rcvObj.optBoolean("exported", true);
        return ai;
    }

    private static ProviderInfo toProviderInfo(String pkgName, String appLabel, String apkPath,
                                               JSONObject pkgObj, JSONObject prvObj) {
        ProviderInfo pi = new ProviderInfo();
        pi.packageName = pkgName;
        pi.name = prvObj.optString("name", "");
        pi.authority = prvObj.optString("authority", "");
        pi.processName = prvObj.optString("processName", pkgName);
        if (pi.processName.isEmpty()) pi.processName = pkgName;
        String rp = prvObj.optString("readPermission", "");
        String wp = prvObj.optString("writePermission", "");
        pi.readPermission = rp.isEmpty() ? null : rp;
        pi.writePermission = wp.isEmpty() ? null : wp;
        pi.exported = prvObj.optBoolean("exported", true);
        pi.multiprocess = prvObj.optBoolean("multiprocess", false);
        pi.grantUriPermissions = prvObj.optBoolean("grantUriPermissions", false);
        pi.initOrder = prvObj.optInt("initOrder", 0);
        pi.applicationInfo = buildCrossAppInfo(pkgName, appLabel, apkPath, pkgObj);
        pi.enabled = true;
        return pi;
    }

    public static ServiceInfo resolveServiceInfo(ComponentName comp, String selfPackage) {
        if (comp == null) return null;
        String pkgName = comp.getPackageName();
        String clsName = comp.getClassName();
        if (pkgName == null || clsName == null || pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) {
            return null;
        }
        JSONObject pkgObj = packageSnapshot(pkgName);
        if (pkgObj == null) return null;
        JSONArray services = pkgObj.optJSONArray("services");
        if (services == null) return null;
        String appLabel = pkgObj.optString("label", pkgName);
        String apkPath = pkgObj.optString("apk", "");
        for (int i = 0; i < services.length(); i++) {
            JSONObject svcObj = services.optJSONObject(i);
            if (svcObj != null
                    && (svcObj.optBoolean("exported", false) || svcObj.optBoolean("authenticator", false))
                    && clsName.equals(svcObj.optString("name", ""))) {
                return toServiceInfo(pkgName, appLabel, apkPath, pkgObj, svcObj);
            }
        }
        return null;
    }

    public static List<ResolveInfo> queryServices(Intent intent, String resolvedType, String selfPackage, int flags) {
        ArrayList<ResolveInfo> out = new ArrayList<ResolveInfo>();
        if (intent == null) return out;
        ComponentName comp = intent.getComponent();
        if (comp != null) {
            ServiceInfo si = resolveServiceInfo(comp, selfPackage);
            if (si != null) {
                ResolveInfo ri = new ResolveInfo();
                ri.serviceInfo = si;
                ri.match = IntentFilter.MATCH_CATEGORY_EMPTY;
                out.add(ri);
            }
            return out;
        }
        JSONObject root;
        synchronized (LOCK) { root = loadRootLocked(); }
        JSONObject packages = root != null ? root.optJSONObject("packages") : null;
        if (packages == null) return out;
        String explicitPkg = intent.getPackage();
        if (explicitPkg != null && (explicitPkg.equals(selfPackage) || explicitPkg.startsWith("org.saildroid."))) {
            return out;
        }
        int serviceFlags = flags & ~PackageManager.MATCH_DEFAULT_ONLY;
        Iterator<String> keys = packages.keys();
        while (keys.hasNext()) {
            String pkgName = keys.next();
            if (pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) continue;
            if (explicitPkg != null && !explicitPkg.equals(pkgName)) continue;
            JSONObject pkgObj = packages.optJSONObject(pkgName);
            if (pkgObj == null) continue;
            JSONArray services = pkgObj.optJSONArray("services");
            if (services == null) continue;
            String appLabel = pkgObj.optString("label", pkgName);
            String apkPath = pkgObj.optString("apk", "");
            boolean isAuthQuery = "android.accounts.AccountAuthenticator".equals(intent.getAction());
            for (int i = 0; i < services.length(); i++) {
                JSONObject svcObj = services.optJSONObject(i);
                if (svcObj == null) continue;
                if (!svcObj.optBoolean("exported", false)
                        && !(isAuthQuery && svcObj.optBoolean("authenticator", false))) continue;
                JSONArray filters = svcObj.optJSONArray("filters");
                if (filters == null) continue;
                int bestMatch = -1;
                int bestPriority = Integer.MIN_VALUE;
                for (int j = 0; j < filters.length(); j++) {
                    JSONObject fObj = filters.optJSONObject(j);
                    if (fObj == null) continue;
                    int score = matchFilter(fObj, intent, resolvedType, serviceFlags);
                    if (score >= 0) {
                        int prio = fObj.optInt("priority", 0);
                        if (score > bestMatch || (score == bestMatch && prio > bestPriority)) {
                            bestMatch = score;
                            bestPriority = prio;
                        }
                    }
                }
                if (bestMatch >= 0) {
                    ResolveInfo ri = new ResolveInfo();
                    ri.serviceInfo = toServiceInfo(pkgName, appLabel, apkPath, pkgObj, svcObj);
                    ri.match = bestMatch;
                    ri.priority = bestPriority;
                    out.add(ri);
                }
            }
        }
        Collections.sort(out, new Comparator<ResolveInfo>() {
            @Override public int compare(ResolveInfo a, ResolveInfo b) {
                if (b.priority != a.priority) return Integer.compare(b.priority, a.priority);
                if (b.match != a.match) return Integer.compare(b.match, a.match);
                return a.serviceInfo.packageName.compareTo(b.serviceInfo.packageName);
            }
        });
        return out;
    }

    public static ActivityInfo resolveReceiverInfo(ComponentName comp, String selfPackage) {
        if (comp == null) return null;
        String pkgName = comp.getPackageName();
        String clsName = comp.getClassName();
        if (pkgName == null || clsName == null || pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) {
            return null;
        }
        JSONObject pkgObj = packageSnapshot(pkgName);
        if (pkgObj == null) return null;
        JSONArray receivers = pkgObj.optJSONArray("receivers");
        if (receivers == null) return null;
        String appLabel = pkgObj.optString("label", pkgName);
        String apkPath = pkgObj.optString("apk", "");
        for (int i = 0; i < receivers.length(); i++) {
            JSONObject rcvObj = receivers.optJSONObject(i);
            if (rcvObj != null && rcvObj.optBoolean("exported", false)
                    && clsName.equals(rcvObj.optString("name", ""))) {
                return toReceiverInfo(pkgName, appLabel, apkPath, pkgObj, rcvObj);
            }
        }
        return null;
    }

    public static List<ResolveInfo> queryReceivers(Intent intent, String resolvedType, String selfPackage, int flags) {
        ArrayList<ResolveInfo> out = new ArrayList<ResolveInfo>();
        if (intent == null) return out;
        ComponentName comp = intent.getComponent();
        if (comp != null) {
            ActivityInfo ai = resolveReceiverInfo(comp, selfPackage);
            if (ai != null) {
                ResolveInfo ri = new ResolveInfo();
                ri.activityInfo = ai;
                ri.match = IntentFilter.MATCH_CATEGORY_EMPTY;
                out.add(ri);
            }
            return out;
        }
        JSONObject root;
        synchronized (LOCK) { root = loadRootLocked(); }
        JSONObject packages = root != null ? root.optJSONObject("packages") : null;
        if (packages == null) return out;
        String explicitPkg = intent.getPackage();
        if (explicitPkg != null && (explicitPkg.equals(selfPackage) || explicitPkg.startsWith("org.saildroid."))) {
            return out;
        }
        int rcvFlags = flags & ~PackageManager.MATCH_DEFAULT_ONLY;
        Iterator<String> keys = packages.keys();
        while (keys.hasNext()) {
            String pkgName = keys.next();
            if (pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) continue;
            if (explicitPkg != null && !explicitPkg.equals(pkgName)) continue;
            JSONObject pkgObj = packages.optJSONObject(pkgName);
            if (pkgObj == null) continue;
            JSONArray receivers = pkgObj.optJSONArray("receivers");
            if (receivers == null) continue;
            String appLabel = pkgObj.optString("label", pkgName);
            String apkPath = pkgObj.optString("apk", "");
            for (int i = 0; i < receivers.length(); i++) {
                JSONObject rcvObj = receivers.optJSONObject(i);
                if (rcvObj == null || !rcvObj.optBoolean("exported", false)) continue;
                JSONArray filters = rcvObj.optJSONArray("filters");
                if (filters == null) continue;
                int bestMatch = -1;
                int bestPriority = Integer.MIN_VALUE;
                for (int j = 0; j < filters.length(); j++) {
                    JSONObject fObj = filters.optJSONObject(j);
                    if (fObj == null) continue;
                    int score = matchFilter(fObj, intent, resolvedType, rcvFlags);
                    if (score >= 0) {
                        int prio = fObj.optInt("priority", 0);
                        if (score > bestMatch || (score == bestMatch && prio > bestPriority)) {
                            bestMatch = score;
                            bestPriority = prio;
                        }
                    }
                }
                if (bestMatch >= 0) {
                    ResolveInfo ri = new ResolveInfo();
                    ri.activityInfo = toReceiverInfo(pkgName, appLabel, apkPath, pkgObj, rcvObj);
                    ri.match = bestMatch;
                    ri.priority = bestPriority;
                    out.add(ri);
                }
            }
        }
        return out;
    }

    public static ProviderInfo resolveProviderByAuthority(String authority, String selfPackage) {
        if (authority == null || authority.isEmpty()) return null;
        JSONObject root;
        synchronized (LOCK) { root = loadRootLocked(); }
        JSONObject packages = root != null ? root.optJSONObject("packages") : null;
        if (packages == null) return null;
        Iterator<String> keys = packages.keys();
        while (keys.hasNext()) {
            String pkgName = keys.next();
            if (pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) continue;
            JSONObject pkgObj = packages.optJSONObject(pkgName);
            if (pkgObj == null) continue;
            JSONArray providers = pkgObj.optJSONArray("providers");
            if (providers == null) continue;
            String appLabel = pkgObj.optString("label", pkgName);
            String apkPath = pkgObj.optString("apk", "");
            for (int i = 0; i < providers.length(); i++) {
                JSONObject prvObj = providers.optJSONObject(i);
                if (prvObj == null || !prvObj.optBoolean("exported", false)) continue;
                String authStr = prvObj.optString("authority", "");
                if (authStr.isEmpty()) continue;
                for (String a : authStr.split(";")) {
                    if (authority.equals(a)) {
                        return toProviderInfo(pkgName, appLabel, apkPath, pkgObj, prvObj);
                    }
                }
            }
        }
        return null;
    }

    public static ProviderInfo resolveProviderInfo(ComponentName comp, String selfPackage) {
        if (comp == null) return null;
        String pkgName = comp.getPackageName();
        String clsName = comp.getClassName();
        if (pkgName == null || clsName == null || pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) {
            return null;
        }
        JSONObject pkgObj = packageSnapshot(pkgName);
        if (pkgObj == null) return null;
        JSONArray providers = pkgObj.optJSONArray("providers");
        if (providers == null) return null;
        String appLabel = pkgObj.optString("label", pkgName);
        String apkPath = pkgObj.optString("apk", "");
        for (int i = 0; i < providers.length(); i++) {
            JSONObject prvObj = providers.optJSONObject(i);
            if (prvObj != null && prvObj.optBoolean("exported", false)
                    && clsName.equals(prvObj.optString("name", ""))) {
                return toProviderInfo(pkgName, appLabel, apkPath, pkgObj, prvObj);
            }
        }
        return null;
    }

    public static PermissionInfo resolvePermission(String permName) {
        if (permName == null || permName.isEmpty()) return null;
        JSONObject root;
        synchronized (LOCK) { root = loadRootLocked(); }
        JSONObject packages = root != null ? root.optJSONObject("packages") : null;
        if (packages == null) return null;
        Iterator<String> keys = packages.keys();
        while (keys.hasNext()) {
            String pkgName = keys.next();
            JSONObject pkgObj = packages.optJSONObject(pkgName);
            if (pkgObj == null) continue;
            JSONArray perms = pkgObj.optJSONArray("permissions");
            if (perms == null) continue;
            for (int i = 0; i < perms.length(); i++) {
                JSONObject pObj = perms.optJSONObject(i);
                if (pObj != null && permName.equals(pObj.optString("name", ""))) {
                    PermissionInfo pi = new PermissionInfo();
                    pi.name = permName;
                    pi.packageName = pkgName;
                    pi.protectionLevel = pObj.optInt("protectionLevel", PermissionInfo.PROTECTION_NORMAL);
                    String grp = pObj.optString("group", "");
                    if (!grp.isEmpty()) pi.group = grp;
                    pi.nonLocalizedLabel = permName;
                    return pi;
                }
            }
        }
        return null;
    }

    public static List<AuthenticatorDescription> queryAuthenticators() {
        ArrayList<AuthenticatorDescription> out = new ArrayList<AuthenticatorDescription>();
        JSONObject root;
        synchronized (LOCK) { root = loadRootLocked(); }
        JSONObject packages = root != null ? root.optJSONObject("packages") : null;
        if (packages == null) return out;
        Iterator<String> keys = packages.keys();
        while (keys.hasNext()) {
            String pkgName = keys.next();
            JSONObject pkgObj = packages.optJSONObject(pkgName);
            if (pkgObj == null) continue;
            JSONArray auths = pkgObj.optJSONArray("authenticators");
            if (auths == null) continue;
            for (int i = 0; i < auths.length(); i++) {
                JSONObject a = auths.optJSONObject(i);
                if (a == null) continue;
                String type = a.optString("type", "");
                if (type.isEmpty()) continue;
                out.add(new AuthenticatorDescription(
                        type,
                        a.optString("packageName", pkgName),
                        a.optInt("labelId", 0),
                        a.optInt("iconId", 0),
                        a.optInt("smallIconId", 0),
                        a.optInt("accountPreferencesId", 0),
                        a.optBoolean("customTokens", false)));
            }
        }
        return out;
    }

    public static List<ResolveInfo> query(Intent intent, String resolvedType, String selfPackage, int flags) {
        ArrayList<ResolveInfo> out = new ArrayList<ResolveInfo>();
        if (intent == null) return out;
        JSONObject root;
        synchronized (LOCK) {
            root = loadRootLocked();
        }
        JSONObject packages = root != null ? root.optJSONObject("packages") : null;
        if (packages == null) return out;

        ComponentName comp = intent.getComponent();
        String explicitPkg = comp != null ? comp.getPackageName() : intent.getPackage();
        if (explicitPkg != null && (explicitPkg.equals(selfPackage) || explicitPkg.startsWith("org.saildroid."))) {
            return out;
        }

        Iterator<String> keys = packages.keys();
        while (keys.hasNext()) {
            String pkgName = keys.next();
            if (pkgName.equals(selfPackage) || pkgName.startsWith("org.saildroid.")) continue;
            if (explicitPkg != null && !explicitPkg.equals(pkgName)) continue;
            JSONObject pkgObj = packages.optJSONObject(pkgName);
            if (pkgObj == null) continue;
            String appLabel = pkgObj.optString("label", pkgName);
            String apkPath = pkgObj.optString("apk", "");
            JSONArray activities = pkgObj.optJSONArray("activities");
            if (activities == null) continue;

            for (int i = 0; i < activities.length(); i++) {
                JSONObject actObj = activities.optJSONObject(i);
                if (actObj == null || !actObj.optBoolean("exported", false)) continue;
                String actName = actObj.optString("name", "");
                if (actName.isEmpty()) continue;

                if (comp != null) {
                    if (actName.equals(comp.getClassName())) {
                        out.add(toResolveInfo(pkgName, appLabel, apkPath, actObj,
                                IntentFilter.MATCH_CATEGORY_EMPTY, 0));
                        return out;
                    }
                    continue;
                }

                JSONArray filters = actObj.optJSONArray("filters");
                if (filters == null) continue;
                int bestMatch = -1;
                int bestPriority = Integer.MIN_VALUE;
                for (int j = 0; j < filters.length(); j++) {
                    JSONObject fObj = filters.optJSONObject(j);
                    if (fObj == null) continue;
                    int score = matchFilter(fObj, intent, resolvedType, flags);
                    if (score >= 0) {
                        int prio = fObj.optInt("priority", 0);
                        if (score > bestMatch || (score == bestMatch && prio > bestPriority)) {
                            bestMatch = score;
                            bestPriority = prio;
                        }
                    }
                }
                if (bestMatch >= 0) {
                    out.add(toResolveInfo(pkgName, appLabel, apkPath, actObj, bestMatch, bestPriority));
                }
            }
        }

        Collections.sort(out, new Comparator<ResolveInfo>() {
            @Override public int compare(ResolveInfo a, ResolveInfo b) {
                if (b.priority != a.priority) return Integer.compare(b.priority, a.priority);
                if (b.match != a.match) return Integer.compare(b.match, a.match);
                return a.activityInfo.packageName.compareTo(b.activityInfo.packageName);
            }
        });
        return out;
    }
}

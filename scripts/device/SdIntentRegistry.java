import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.pm.PackageParser;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import java.io.*;
import java.nio.channels.FileLock;
import java.util.*;
import org.json.JSONArray;
import org.json.JSONObject;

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

    public static JSONObject buildPackageEntry(PackageParser.Package pkg, String label, String apkPath) throws Exception {
        JSONObject entry = new JSONObject();
        entry.put("label", label != null && !label.isEmpty() ? label : pkg.packageName);
        entry.put("apk", apkPath != null ? apkPath : "");
        entry.put("mtime", apkPath != null ? new File(apkPath).lastModified() : 0L);
        entry.put("versionName", pkg.mVersionName != null ? pkg.mVersionName : "");
        entry.put("versionCode", pkg.mVersionCode);
        entry.put("targetSdk", pkg.applicationInfo != null && pkg.applicationInfo.targetSdkVersion > 0
                ? pkg.applicationInfo.targetSdkVersion : 28);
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
                JSONArray filters = new JSONArray();
                if (act.intents != null) {
                    for (PackageParser.ActivityIntentInfo f : act.intents) {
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
                                // Android IntentFilter strips trailing "/*" internally when stored via addDataType.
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
                }
                actObj.put("filters", filters);
                activities.put(actObj);
            }
        }
        entry.put("activities", activities);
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

    private static ResolveInfo toResolveInfo(String pkgName, String appLabel, String apkPath,
                                             JSONObject actObj, int match, int priority) {
        ApplicationInfo appInfo = new ApplicationInfo();
        appInfo.packageName = pkgName;
        appInfo.processName = pkgName;
        appInfo.sourceDir = apkPath;
        appInfo.publicSourceDir = apkPath;
        appInfo.nonLocalizedLabel = appLabel;
        appInfo.enabled = true;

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

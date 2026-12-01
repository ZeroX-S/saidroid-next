import android.content.pm.PermissionInfo;
import android.content.res.AssetManager;
import android.content.res.XmlResourceParser;
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.channels.FileLock;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.TreeSet;
import org.xmlpull.v1.XmlPullParser;

/** Narrow local-app grants derived from the actual binary APK manifest.
 * Host permissions and permissions owned by other packages are not inferred.
 */
public final class SdAppPermissions {
    private static final String ANDROID = "http://schemas.android.com/apk/res/android";
    private static final String READ_STORAGE = "android.permission.READ_EXTERNAL_STORAGE";
    private static final String WRITE_STORAGE = "android.permission.WRITE_EXTERNAL_STORAGE";
    private static final int CACHE_MAGIC = 0x5344504D; // "SDPM"
    private static final int CACHE_VERSION = 1;
    private static final Object DECISION_LOCK = new Object();
    private static volatile String cachedFrameworkKey;
    private static volatile Map<String, Integer> cachedFrameworkDeclarations;

    private final String owner;
    private final Map<String, Integer> declarations = new HashMap<String, Integer>();
    private final Map<String, Integer> platformDeclarations = new HashMap<String, Integer>();
    private final Set<String> requested = new HashSet<String>();
    private static final Set<String> SESSION_GRANTS = Collections.synchronizedSet(new HashSet<String>());
    private Properties cachedDecisions;
    private long cachedDecisionsMtime = Long.MIN_VALUE;
    private long cachedDecisionsLength = -1L;
    private long cachedSfosMtime = Long.MIN_VALUE;
    private long cachedSfosLength = -1L;

    public SdAppPermissions(String apk, String expectedPackage) throws Exception {
        if (apk == null) throw new IllegalArgumentException("APK path is required");
        owner = expectedPackage;
        String fwApk = System.getenv("ANDROID_ROOT") + "/framework/framework-res.apk";
        if (!tryLoadCompiledCache(apk, expectedPackage, fwApk)) {
            readManifest(apk, expectedPackage, declarations, true);
            // API28 PackageParser splits WRITE into READ for every supported target.
            if (android.os.Build.VERSION.SDK_INT == 28 && requested.contains(WRITE_STORAGE)) {
                requested.add(READ_STORAGE);
            }
            platformDeclarations.putAll(loadPlatformDeclarations(fwApk));
            trySaveCompiledCache(apk, expectedPackage, fwApk);
        }
    }

    private static Map<String, Integer> loadPlatformDeclarations(String fwApk) throws Exception {
        File fwFile = new File(fwApk);
        String key = fwApk + "|" + fwFile.length() + "|" + fwFile.lastModified();
        Map<String, Integer> existing = cachedFrameworkDeclarations;
        if (existing != null && key.equals(cachedFrameworkKey)) {
            return existing;
        }
        synchronized (SdAppPermissions.class) {
            existing = cachedFrameworkDeclarations;
            if (existing != null && key.equals(cachedFrameworkKey)) {
                return existing;
            }
            Map<String, Integer> parsed = new HashMap<String, Integer>();
            readManifestStatic(fwApk, "android", parsed, null);
            Map<String, Integer> immutable = Collections.unmodifiableMap(parsed);
            cachedFrameworkDeclarations = immutable;
            cachedFrameworkKey = key;
            return immutable;
        }
    }

    private File compiledCacheFile() {
        if (!SdApkPackage.NAME.equals(owner)) return null;
        File dir = new File(SdApkPackage.DATA, "code_cache");
        if (!dir.isDirectory() || Files.isSymbolicLink(dir.toPath())) return null;
        return new File(dir, "compiled-permissions.bin");
    }

    private boolean tryLoadCompiledCache(String apk, String expectedPackage, String fwApk) {
        try {
            if (!SdApkPackage.NAME.equals(expectedPackage) || !apk.equals(SdApkPackage.APK)) return false;
            File cache = compiledCacheFile();
            if (cache == null) return false;
            Path cachePath = cache.toPath();
            if (!Files.exists(cachePath, LinkOption.NOFOLLOW_LINKS)
                    || !Files.isRegularFile(cachePath, LinkOption.NOFOLLOW_LINKS)) {
                return false;
            }
            File apkFile = new File(apk);
            File fwFile = new File(fwApk);
            if (!apkFile.isFile() || !fwFile.isFile()) return false;
            try (DataInputStream in = new DataInputStream(new BufferedInputStream(new FileInputStream(cache), 8192))) {
                if (in.readInt() != CACHE_MAGIC || in.readInt() != CACHE_VERSION) return false;
                if (in.readInt() != android.os.Build.VERSION.SDK_INT) return false;
                if (!expectedPackage.equals(in.readUTF())) return false;
                if (!apkFile.getCanonicalPath().equals(in.readUTF())) return false;
                if (in.readLong() != apkFile.length() || in.readLong() != apkFile.lastModified()) return false;
                if (in.readLong() != fwFile.length() || in.readLong() != fwFile.lastModified()) return false;

                int declCount = in.readInt();
                if (declCount < 0 || declCount > 4096) return false;
                Map<String, Integer> loadedDecl = new HashMap<String, Integer>(declCount * 2 + 1);
                for (int i = 0; i < declCount; i++) {
                    loadedDecl.put(in.readUTF(), in.readInt());
                }
                int reqCount = in.readInt();
                if (reqCount < 0 || reqCount > 4096) return false;
                Set<String> loadedReq = new HashSet<String>(reqCount * 2 + 1);
                for (int i = 0; i < reqCount; i++) {
                    loadedReq.add(in.readUTF());
                }
                int platCount = in.readInt();
                if (platCount <= 0 || platCount > 8192) return false;
                Map<String, Integer> loadedPlat = new HashMap<String, Integer>(platCount * 2 + 1);
                for (int i = 0; i < platCount; i++) {
                    loadedPlat.put(in.readUTF(), in.readInt());
                }
                declarations.putAll(loadedDecl);
                requested.addAll(loadedReq);
                platformDeclarations.putAll(loadedPlat);
                return true;
            }
        } catch (Throwable ignored) {
            declarations.clear();
            requested.clear();
            platformDeclarations.clear();
            return false;
        }
    }

    private void trySaveCompiledCache(String apk, String expectedPackage, String fwApk) {
        Path tmp = null;
        try {
            if (!SdApkPackage.NAME.equals(expectedPackage) || !apk.equals(SdApkPackage.APK)) return;
            File cache = compiledCacheFile();
            if (cache == null) return;
            File apkFile = new File(apk);
            File fwFile = new File(fwApk);
            if (!apkFile.isFile() || !fwFile.isFile()) return;
            tmp = Files.createTempFile(cache.getParentFile().toPath(), ".compiled-permissions-", ".tmp");
            try (DataOutputStream out = new DataOutputStream(new BufferedOutputStream(new FileOutputStream(tmp.toFile()), 8192))) {
                out.writeInt(CACHE_MAGIC);
                out.writeInt(CACHE_VERSION);
                out.writeInt(android.os.Build.VERSION.SDK_INT);
                out.writeUTF(expectedPackage);
                out.writeUTF(apkFile.getCanonicalPath());
                out.writeLong(apkFile.length());
                out.writeLong(apkFile.lastModified());
                out.writeLong(fwFile.length());
                out.writeLong(fwFile.lastModified());
                out.writeInt(declarations.size());
                for (Map.Entry<String, Integer> e : declarations.entrySet()) {
                    out.writeUTF(e.getKey());
                    out.writeInt(e.getValue());
                }
                out.writeInt(requested.size());
                for (String r : requested) {
                    out.writeUTF(r);
                }
                out.writeInt(platformDeclarations.size());
                for (Map.Entry<String, Integer> e : platformDeclarations.entrySet()) {
                    out.writeUTF(e.getKey());
                    out.writeInt(e.getValue());
                }
            }
            Files.move(tmp, cache.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        } catch (Throwable ignored) {
            if (tmp != null) {
                try { Files.deleteIfExists(tmp); } catch (IOException ignored2) {}
            }
        }
    }

    private void readManifest(String apk, String expectedPackage, Map<String, Integer> target,
                              boolean collectRequested) throws Exception {
        readManifestStatic(apk, expectedPackage, target, collectRequested ? requested : null);
    }

    private static void readManifestStatic(String apk, String expectedPackage, Map<String, Integer> target,
                                           Set<String> requestedOut) throws Exception {
        if (apk == null) throw new IllegalArgumentException("APK path is required");
        AssetManager assets = new AssetManager();
        XmlResourceParser xml = null;
        try {
            int cookie = assets.addAssetPath(apk);
            if (cookie == 0) throw new IllegalArgumentException("Cannot read APK: " + apk);
            xml = assets.openXmlResourceParser(cookie, "AndroidManifest.xml");
            boolean verified = false;
            for (int event = xml.next(); event != XmlPullParser.END_DOCUMENT; event = xml.next()) {
                if (event != XmlPullParser.START_TAG) continue;
                String tag = xml.getName();
                if (xml.getDepth() == 1 && "manifest".equals(tag)) {
                    if (!expectedPackage.equals(xml.getAttributeValue(null, "package"))) {
                        throw new SecurityException("Manifest package differs from the bound owner");
                    }
                    verified = true;
                }
                if (xml.getDepth() != 2) continue;
                String name = xml.getAttributeValue(ANDROID, "name");
                if (name == null) continue;
                if ("permission".equals(tag)) {
                    target.put(name, xml.getAttributeIntValue(ANDROID, "protectionLevel", 0));
                } else if (requestedOut != null && ("uses-permission".equals(tag)
                        || "uses-permission-sdk-23".equals(tag) || "uses-permission-sdk-m".equals(tag))) {
                    int maxSdk = xml.getAttributeIntValue(ANDROID, "maxSdkVersion", Integer.MAX_VALUE);
                    if (maxSdk >= android.os.Build.VERSION.SDK_INT) requestedOut.add(name);
                }
            }
            if (!verified) throw new SecurityException("Missing manifest identity");
        } finally {
            if (xml != null) xml.close();
            assets.close();
        }
    }

    public boolean holds(String permission) {
        if (permission == null) return true;
        if (!requested.contains(permission)) return false;
        Integer protection = declarations.get(permission);
        if (protection == null) {
            protection = platformDeclarations.get(permission);
            if (protection == null) return false;
            int base = protection & PermissionInfo.PROTECTION_MASK_BASE;
            return base == PermissionInfo.PROTECTION_NORMAL
                    || (base == PermissionInfo.PROTECTION_DANGEROUS
                    && runtimeGranted(permission) && supported(permission));
        }
        int base = protection & PermissionInfo.PROTECTION_MASK_BASE;
        // The single hosted app is also the declaring/signing owner. This does
        // not confer signature privileges owned by android or another APK.
        return base == PermissionInfo.PROTECTION_NORMAL || base == PermissionInfo.PROTECTION_SIGNATURE;
    }

    public void grantSessionOnly(java.util.Collection<String> names) {
        if (!SdApkPackage.NAME.equals(owner) || names == null) return;
        for (String name : names) {
            if (name != null && canRequest(name) && supported(name)) {
                SESSION_GRANTS.add(owner + "|" + name);
            }
        }
    }

    private boolean runtimeGranted(String permission) {
        if (SdApkPackage.NAME.equals(owner) && SESSION_GRANTS.contains(owner + "|" + permission)) {
            return true;
        }
        Properties state = decisions();
        String decision = state.getProperty(permission);
        if ("granted".equals(decision)) return true;
        // An explicit READ denial remains authoritative for existing records.
        return decision == null && android.os.Build.VERSION.SDK_INT == 28
                && READ_STORAGE.equals(permission) && (SESSION_GRANTS.contains(owner + "|" + WRITE_STORAGE)
                || (canRequest(WRITE_STORAGE) && "granted".equals(state.getProperty(WRITE_STORAGE))
                && supported(WRITE_STORAGE)));
    }

    private File decisionFile() {
        if (!SdApkPackage.NAME.equals(owner)) throw new SecurityException("Runtime grant owner differs");
        return new File(SdApkPackage.DATA, "saildroid-runtime-permissions.properties");
    }

    private File sfosDecisionFile() {
        return new File("/var/lib/saildroid-app-permissions", owner + ".properties");
    }

    private static Properties readSfosProperties(File sfosFile, String expectedOwner) {
        if (sfosFile == null) return null;
        Path sfosPath = sfosFile.toPath();
        if (!Files.exists(sfosPath, LinkOption.NOFOLLOW_LINKS)
                || !Files.isRegularFile(sfosPath, LinkOption.NOFOLLOW_LINKS)) {
            return null;
        }
        Properties loaded = new Properties();
        try (FileInputStream in = new FileInputStream(sfosFile)) {
            loaded.load(in);
        } catch (IOException ignored) {
            return null;
        }
        if (!expectedOwner.equals(loaded.getProperty("package"))) {
            return null;
        }
        Properties filtered = new Properties();
        for (String name : loaded.stringPropertyNames()) {
            if (name.startsWith("android.permission.")) {
                String val = loaded.getProperty(name);
                if ("granted".equals(val) || "denied".equals(val)) {
                    filtered.setProperty(name, val);
                }
            }
        }
        return filtered;
    }

    private synchronized Properties decisions() {
        if (!SdApkPackage.NAME.equals(owner)) return new Properties();
        File rawFile = decisionFile();
        Path path = rawFile.toPath();
        boolean rawExists = Files.exists(path, LinkOption.NOFOLLOW_LINKS);
        if (rawExists && !Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS)) {
            throw new IllegalStateException("Runtime permission record must be a regular file");
        }
        long len = rawExists ? rawFile.length() : 0L;
        long mtime = rawExists ? rawFile.lastModified() : 0L;

        File sfosFile = sfosDecisionFile();
        Path sfosPath = sfosFile.toPath();
        boolean sfosExists = Files.exists(sfosPath, LinkOption.NOFOLLOW_LINKS)
                && Files.isRegularFile(sfosPath, LinkOption.NOFOLLOW_LINKS);
        long sfosLen = sfosExists ? sfosFile.length() : 0L;
        long sfosMtime = sfosExists ? sfosFile.lastModified() : 0L;

        if (cachedDecisions != null && len == cachedDecisionsLength && mtime == cachedDecisionsMtime
                && sfosLen == cachedSfosLength && sfosMtime == cachedSfosMtime) {
            return cachedDecisions;
        }

        Properties localProps = new Properties();
        if (rawExists) {
            try (FileInputStream input = new FileInputStream(rawFile)) {
                localProps.load(input);
            } catch (IOException failure) {
                throw new IllegalStateException("Cannot read runtime grants", failure);
            }
        }
        Properties sfosProps = sfosExists ? readSfosProperties(sfosFile, owner) : null;

        Properties result = new Properties();
        if (sfosProps != null && (!rawExists || sfosMtime > mtime)) {
            result.putAll(localProps);
            result.putAll(sfosProps);
        } else {
            if (sfosProps != null) result.putAll(sfosProps);
            result.putAll(localProps);
        }

        cachedDecisions = result;
        cachedDecisionsLength = len;
        cachedDecisionsMtime = mtime;
        cachedSfosLength = sfosLen;
        cachedSfosMtime = sfosMtime;
        return result;
    }

    private synchronized void invalidateDecisionsCache() {
        cachedDecisions = null;
        cachedDecisionsLength = -1L;
        cachedDecisionsMtime = Long.MIN_VALUE;
        cachedSfosLength = -1L;
        cachedSfosMtime = Long.MIN_VALUE;
    }

    public boolean canRequest(String name) {
        Integer protection = platformDeclarations.get(name);
        return requested.contains(name) && !declarations.containsKey(name) && protection != null
                && (protection & PermissionInfo.PROTECTION_MASK_BASE) == PermissionInfo.PROTECTION_DANGEROUS;
    }

    public Set<String> getRuntimePermissions() {
        Set<String> result = new TreeSet<String>();
        for (String name : requested) if (canRequest(name)) result.add(name);
        return java.util.Collections.unmodifiableSet(result);
    }

    public boolean supported(String name) {
        if (!SdApkPackage.NAME.equals(owner) || !canRequest(name)) return false;
        if ("android.permission.CAMERA".equals(name)) return SdCamera.available();
        if ("android.permission.RECORD_AUDIO".equals(name)) return SdAudio.recordingAvailable();
        if ("android.permission.USE_SIP".equals(name)) return android.os.Build.VERSION.SDK_INT == 28 && SdSipService.available();
        boolean write = "android.permission.WRITE_EXTERNAL_STORAGE".equals(name);
        if (!write && !"android.permission.READ_EXTERNAL_STORAGE".equals(name)) return false;
        String shared = System.getenv("EXTERNAL_STORAGE");
        if (shared == null) return false;
        File directory = new File(shared);
        return directory.isDirectory() && directory.canRead() && (!write || directory.canWrite());
    }

    public boolean shouldShowRationale(String name) {
        return canRequest(name) && !holds(name) && "denied".equals(decisions().getProperty(name));
    }

    /** Merge choices under a cross-process lock and atomically publish one record. */
    public void decide(Map<String, Boolean> choices) {
        File destination = decisionFile();
        for (Map.Entry<String, Boolean> choice : choices.entrySet()) {
            if (!canRequest(choice.getKey()) || choice.getValue() == null) {
                throw new SecurityException("Permission is not declared for runtime authorization");
            }
            if (choice.getValue() && !supported(choice.getKey())) {
                throw new SecurityException("Permission backend is unavailable");
            }
        }
        if (choices.isEmpty()) return;
        synchronized (DECISION_LOCK) {
            Path lockPath = new File(destination.getParentFile(), "saildroid-runtime-permissions.lock").toPath();
            if (Files.isSymbolicLink(lockPath)) throw new SecurityException("Runtime permission lock is a symbolic link");
            Path temporary = null;
            try (FileOutputStream lockOutput = new FileOutputStream(lockPath.toFile(), true);
                 FileLock lock = lockOutput.getChannel().lock()) {
                invalidateDecisionsCache();
                Properties state = new Properties();
                Path destPath = destination.toPath();
                if (Files.exists(destPath, LinkOption.NOFOLLOW_LINKS)) {
                    if (!Files.isRegularFile(destPath, LinkOption.NOFOLLOW_LINKS)) {
                        throw new IllegalStateException("Runtime permission record must be a regular file");
                    }
                    try (FileInputStream input = new FileInputStream(destination)) {
                        state.load(input);
                    }
                }
                for (Map.Entry<String, Boolean> choice : choices.entrySet()) {
                    SESSION_GRANTS.remove(owner + "|" + choice.getKey());
                    state.setProperty(choice.getKey(), choice.getValue() ? "granted" : "denied");
                }
                temporary = Files.createTempFile(destination.getParentFile().toPath(), ".saildroid-permissions-", ".tmp");
                try (FileOutputStream output = new FileOutputStream(temporary.toFile())) {
                    state.store(output, "Explicit per-application SailDroid runtime permission choices");
                    output.getFD().sync();
                }
                Files.move(temporary, destination.toPath(), StandardCopyOption.ATOMIC_MOVE,
                        StandardCopyOption.REPLACE_EXISTING);
                invalidateDecisionsCache();
            } catch (IOException failure) {
                throw new IllegalStateException("Cannot save runtime permission decision", failure);
            } finally {
                if (temporary != null) {
                    try { Files.deleteIfExists(temporary); }
                    catch (IOException failure) {
                        System.err.println("SDPERMISSION=temporary_cleanup_failed|type=" + failure.getClass().getName());
                    }
                }
            }
            if (Boolean.FALSE.equals(choices.get("android.permission.USE_SIP")) && android.os.Build.VERSION.SDK_INT == 28) {
                SdSipService.permissionChanged();
            }
        }
    }

    public Set<String> getOwnedGrants() {
        Set<String> result = new HashSet<String>();
        for (String name : declarations.keySet()) if (holds(name)) result.add(name);
        return java.util.Collections.unmodifiableSet(result);
    }
}

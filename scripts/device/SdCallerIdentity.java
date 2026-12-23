import android.os.Binder;
import android.os.Process;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Resolves peer package identity across SailDroid's single-Linux-UID private Binder topology
 * by inspecting /proc/<pid>/status (same UID) and /proc/<pid>/cmdline (set via Process.setArgV0).
 */
public final class SdCallerIdentity {
    private static final class CachedPid {
        final String packageName;
        final long expiresAtNs;
        CachedPid(String packageName, long expiresAtNs) {
            this.packageName = packageName;
            this.expiresAtNs = expiresAtNs;
        }
    }

    private static final long PID_CACHE_TTL_NS = 2_000_000_000L;
    private static final ConcurrentHashMap<Integer, CachedPid> PID_CACHE =
            new ConcurrentHashMap<Integer, CachedPid>();

    private SdCallerIdentity() {}

    public static boolean isValidPackageName(String pkg) {
        if (pkg == null || pkg.length() < 3 || pkg.length() > 192 || pkg.indexOf('.') < 0) {
            return false;
        }
        for (int i = 0; i < pkg.length(); i++) {
            char c = pkg.charAt(i);
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9') || c == '_' || c == '.')) {
                return false;
            }
        }
        return !pkg.startsWith(".") && !pkg.endsWith(".") && !pkg.contains("..");
    }

    private static String appsRoot() {
        String env = System.getenv("SAILDROID_APPS_DIR");
        if (env != null && !env.isEmpty()) return env;
        String prop = System.getProperty("saidroid.apps.dir");
        if (prop != null && !prop.isEmpty()) return prop;
        return "/home/art/apps";
    }

    public static boolean isInstalledPackage(String pkg) {
        if (!isValidPackageName(pkg)) return false;
        if (pkg.equals(SdApkPackage.NAME)) return true;
        return new File(new File(appsRoot(), pkg), "record.json").isFile();
    }

    private static boolean hasSameUid(int pid, int expectedUid) {
        try (BufferedReader reader = new BufferedReader(new FileReader("/proc/" + pid + "/status"))) {
            String line;
            while ((line = reader.readLine()) != null) {
                if (line.startsWith("Uid:")) {
                    int i = 4;
                    while (i < line.length() && line.charAt(i) <= ' ') i++;
                    long val = 0;
                    int digits = 0;
                    while (i < line.length()) {
                        char ch = line.charAt(i);
                        if (ch < '0' || ch > '9') break;
                        val = val * 10L + (ch - '0');
                        digits++;
                        i++;
                    }
                    return digits > 0 && val == expectedUid;
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    public static String packageForPid(int pid) {
        if (pid <= 0) return null;
        if (pid == Process.myPid()) return SdApkPackage.NAME;
        long now = System.nanoTime();
        CachedPid cached = PID_CACHE.get(Integer.valueOf(pid));
        if (cached != null && now < cached.expiresAtNs) {
            return cached.packageName;
        }
        if (!hasSameUid(pid, Process.myUid())) {
            return null;
        }
        String resolved = null;
        try (FileInputStream in = new FileInputStream("/proc/" + pid + "/cmdline")) {
            byte[] buf = new byte[256];
            int n = in.read(buf);
            if (n > 0) {
                int end = 0;
                while (end < n && buf[end] != 0) end++;
                String raw = new String(buf, 0, end, StandardCharsets.UTF_8).trim();
                int colon = raw.indexOf(':');
                String candidate = colon > 0 ? raw.substring(0, colon) : raw;
                if (isValidPackageName(candidate)) {
                    resolved = candidate;
                }
            }
        } catch (Throwable ignored) {
        }
        if (resolved != null) {
            if (PID_CACHE.size() > 128) PID_CACHE.clear();
            PID_CACHE.put(Integer.valueOf(pid), new CachedPid(resolved, now + PID_CACHE_TTL_NS));
        }
        return resolved;
    }

    public static String callingPackageOrSelf() {
        int callingPid = Binder.getCallingPid();
        if (callingPid > 0 && callingPid != Process.myPid()) {
            String peer = packageForPid(callingPid);
            if (peer != null && !peer.isEmpty()) return peer;
        }
        return SdApkPackage.NAME;
    }

    public static boolean isAuthorizedPackageForCaller(String pkg) {
        if (pkg == null || pkg.isEmpty()) return true;
        if (pkg.equals(SdApkPackage.NAME)) return true;
        int callingPid = Binder.getCallingPid();
        if (callingPid > 0 && callingPid != Process.myPid()) {
            String peer = packageForPid(callingPid);
            if (pkg.equals(peer)) return true;
        }
        return isInstalledPackage(pkg);
    }
}

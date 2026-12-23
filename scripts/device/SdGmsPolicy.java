import android.content.pm.ApplicationInfo;
import android.content.pm.Signature;
import android.content.res.AssetManager;
import android.content.res.Resources;
import android.os.Bundle;
import java.io.File;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Isolated microG / GMS compatibility policy.
 *
 * Strictly scopes privileged GMS affordances (system-app flags, signature spoofing
 * presentation, power-save exemption, and background freeze exemption) to the
 * three standard GMS/microG system packages without exposing them to ordinary apps.
 */
public final class SdGmsPolicy {
    public static final String GMS_PACKAGE = "com.google.android.gms";
    public static final String GSF_PACKAGE = "com.google.android.gsf";
    public static final String VENDING_PACKAGE = "com.android.vending";
    public static final String FAKE_SIGNATURE_PERMISSION = "android.permission.FAKE_PACKAGE_SIGNATURE";

    private static final Set<String> ALLOWLIST = Collections.unmodifiableSet(
            new HashSet<String>(Arrays.asList(GMS_PACKAGE, GSF_PACKAGE, VENDING_PACKAGE)));

    private static final Signature[] NONE = new Signature[0];
    private static final ConcurrentHashMap<String, Signature[]> SPOOF_CACHE =
            new ConcurrentHashMap<String, Signature[]>();

    private SdGmsPolicy() {}

    public static boolean isGmsPackage(String packageName) {
        return packageName != null && ALLOWLIST.contains(packageName);
    }

    public static boolean isFakeSignatureAllowed(String packageName) {
        return isGmsPackage(packageName);
    }

    public static boolean isPowerSaveExempt(String packageName) {
        return isGmsPackage(packageName);
    }

    public static boolean isUnfreezable(String packageName) {
        return GMS_PACKAGE.equals(packageName) || GSF_PACKAGE.equals(packageName);
    }

    public static int extraAppFlags(String packageName) {
        if (!isGmsPackage(packageName)) return 0;
        return ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_UPDATED_SYSTEM_APP;
    }

    public static boolean isGmsInstalled() {
        if (GMS_PACKAGE.equals(System.getProperty("saidroid.package", ""))) return true;
        return SdIntentRegistry.packageSnapshot(GMS_PACKAGE) != null;
    }

    public static long installTimestamp(String apkPath) {
        if (apkPath != null && !apkPath.isEmpty()) {
            try {
                long m = new File(apkPath).lastModified();
                if (m > 0L) return m;
            } catch (Throwable ignored) {
            }
        }
        return System.currentTimeMillis();
    }

    private static boolean isValidHex(String s) {
        if (s == null) return false;
        int n = s.length();
        if (n < 16 || (n & 1) != 0) return false;
        for (int i = 0; i < n; i++) {
            char c = s.charAt(i);
            boolean ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!ok) return false;
        }
        return true;
    }

    public static Signature[] spoofedSignaturesFromHex(String packageName, String hex) {
        if (!isFakeSignatureAllowed(packageName) || !isValidHex(hex)) return null;
        try {
            return new Signature[]{new Signature(hex)};
        } catch (Throwable ignored) {
            return null;
        }
    }

    /**
     * Resolve microG's `<meta-data android:name="fake-signature">` (literal hex or
     * `@string/...` resource reference) for allowlisted GMS packages only.
     * Never alters real installation/update signer verification.
     */
    public static Signature[] resolveSpoofedSignatures(String packageName, Bundle appMetaData, String apkPath) {
        if (!isFakeSignatureAllowed(packageName) || appMetaData == null) return null;
        String cacheKey = packageName + "|" + (apkPath != null ? apkPath : "");
        Signature[] cached = SPOOF_CACHE.get(cacheKey);
        if (cached != null) return cached.length == 0 ? null : cached.clone();

        Signature[] resolved = null;
        try {
            Object raw = appMetaData.get("fake-signature");
            String hex = null;
            if (raw instanceof String) {
                hex = ((String) raw).trim();
            } else if (raw instanceof Integer) {
                int resId = ((Integer) raw).intValue();
                if (resId != 0 && apkPath != null && !apkPath.isEmpty()) {
                    AssetManager assets = new AssetManager();
                    try {
                        if (assets.addAssetPath(apkPath) != 0) {
                            Resources sys = Resources.getSystem();
                            Resources res = new Resources(assets, sys.getDisplayMetrics(), sys.getConfiguration());
                            String val = res.getString(resId);
                            if (val != null) hex = val.trim();
                        }
                    } finally {
                        // Avoid racing AssetManager.close() with FinalizerDaemon's ApkAssets.finalize();
                        // let GC finalize the native AssetManager handle cleanly (matching SdAppRegistry).
                        assets = null;
                    }
                }
            }
            if (isValidHex(hex)) {
                resolved = new Signature[]{new Signature(hex)};
            }
        } catch (Throwable ignored) {
            resolved = null;
        }
        SPOOF_CACHE.put(cacheKey, resolved != null ? resolved : NONE);
        return resolved != null ? resolved.clone() : null;
    }
}

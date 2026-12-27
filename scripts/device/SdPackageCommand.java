import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.FeatureInfo;
import android.content.pm.ProviderInfo;
import android.content.pm.ResolveInfo;
import android.content.res.AssetManager;
import android.content.res.XmlResourceParser;
import android.net.Uri;
import android.os.Process;
import android.system.Os;
import java.io.File;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;
import org.json.JSONArray;
import org.json.JSONObject;
import org.xmlpull.v1.XmlPullParser;

/** The shell receives only a projection of the bound caller's package service.
 * No permission bit, registry directory or package lookup authority is passed. */
final class SdPackageCommand {
    private static final String ANDROID = "http://schemas.android.com/apk/res/android";

    // API 28 PackageParser predates <queries>. Read it from the same verified APK.
    static Set<String> manifestQueries() {
        try {
            AssetManager assets = new AssetManager();
            int cookie = assets.addAssetPath(SdApkPackage.APK);
            if (cookie == 0) return Collections.emptySet();
            try (XmlResourceParser xml = assets.openXmlResourceParser(cookie, "AndroidManifest.xml")) {
                return readQueries(xml, SdApkPackage.NAME);
            }
        } catch (Exception ignored) {
            return Collections.emptySet();
        }
    }

    static Set<String> readQueries(XmlPullParser xml, String caller) throws Exception {
        Set<String> names = new HashSet<>();
        boolean verified = false, queries = false;
        for (int event = xml.next(); event != XmlPullParser.END_DOCUMENT; event = xml.next()) {
            if (event != XmlPullParser.START_TAG) continue;
            String tag = xml.getName();
            if (xml.getDepth() == 1) {
                verified = "manifest".equals(tag) && caller.equals(xml.getAttributeValue(null, "package"));
                if (!verified) return Collections.emptySet();
            } else if (xml.getDepth() == 2) {
                queries = verified && "queries".equals(tag);
            } else if (queries && xml.getDepth() == 3) {
                if ("package".equals(tag)) {
                    String name = xml.getAttributeValue(ANDROID, "name");
                    if (name != null) names.add(name);
                } else if ("provider".equals(tag)) {
                    String authorities = xml.getAttributeValue(ANDROID, "authorities");
                    if (authorities == null) continue;
                    for (String authority : authorities.split(";")) {
                        ProviderInfo p = SdIntentRegistry.resolveProviderByAuthority(authority, caller);
                        if (p != null && p.exported) names.add(p.packageName);
                    }
                } else if ("intent".equals(tag)) {
                    Intent query = readIntent(xml);
                    if (query == null) continue;
                    String type = query.getType();
                    for (ResolveInfo r : SdIntentRegistry.query(query, type, caller, 0))
                        if (r.activityInfo.exported) names.add(r.activityInfo.packageName);
                    for (ResolveInfo r : SdIntentRegistry.queryReceivers(query, type, caller, 0))
                        if (r.activityInfo.exported) names.add(r.activityInfo.packageName);
                    for (ResolveInfo r : SdIntentRegistry.queryServices(query, type, caller, 0))
                        if (r.serviceInfo.exported) names.add(r.serviceInfo.packageName);
                }
            }
        }
        return names;
    }

    private static Intent readIntent(XmlPullParser xml) throws Exception {
        Intent intent = new Intent();
        String scheme = null, host = null, type = null;
        int depth = xml.getDepth();
        for (int e = xml.next(); e != XmlPullParser.END_DOCUMENT; e = xml.next()) {
            if (e == XmlPullParser.END_TAG && xml.getDepth() == depth) break;
            if (e != XmlPullParser.START_TAG || xml.getDepth() != depth + 1) continue;
            String name = xml.getAttributeValue(ANDROID, "name");
            if ("action".equals(xml.getName()) && name != null && intent.getAction() == null) {
                intent.setAction(name);
            } else if ("category".equals(xml.getName()) && name != null) {
                intent.addCategory(name);
            } else if ("data".equals(xml.getName())) {
                for (int i = 0; i < xml.getAttributeCount(); ++i) {
                    String attr = xml.getAttributeName(i);
                    if ("scheme".equals(attr) && scheme == null) scheme = xml.getAttributeValue(i);
                    else if ("host".equals(attr) && host == null) host = xml.getAttributeValue(i);
                    else if ("mimeType".equals(attr) && type == null) type = xml.getAttributeValue(i);
                    else return null;
                }
            } else return null;
        }
        if (intent.getAction() == null || (host != null && scheme == null)) return null;
        Uri data = scheme == null ? null : new Uri.Builder().scheme(scheme).authority(host).build();
        return intent.setDataAndType(data, type);
    }

    private static boolean apk(String path) {
        return path != null && path.startsWith("/") && new File(path).isFile();
    }

    private static boolean guestCanonicalApkPath(String path) {
        return path != null
                && path.startsWith("/data/app/")
                && path.endsWith(".apk")
                && !path.contains("..")
                && path.indexOf('\n') < 0
                && path.indexOf('\r') < 0
                && path.indexOf('\0') < 0;
    }

    private static String buildConfigQualifier(int physW, int physH, int dpi) {
        int w = physW > 0 ? physW : 1080;
        int h = physH > 0 ? physH : 2160;
        int d = dpi > 0 ? dpi : 420;
        int wdp = (w * 160) / d;
        int hdp = (h * 160) / d;
        int swdp = Math.min(wdp, hdp);
        boolean land = false;
        boolean night = false;
        boolean rtl = false;
        int mcc = 0, mnc = 0;
        java.util.Locale loc = java.util.Locale.getDefault();
        try {
            Class<?> resCls = Class.forName("android.content.res.Resources");
            Object sysRes = resCls.getMethod("getSystem").invoke(null);
            Object cfg = resCls.getMethod("getConfiguration").invoke(sysRes);
            if (cfg != null) {
                Class<?> cc = cfg.getClass();
                int cw = cc.getField("screenWidthDp").getInt(cfg);
                int ch = cc.getField("screenHeightDp").getInt(cfg);
                int csw = cc.getField("smallestScreenWidthDp").getInt(cfg);
                int cdpi = cc.getField("densityDpi").getInt(cfg);
                int ori = cc.getField("orientation").getInt(cfg);
                int ui = cc.getField("uiMode").getInt(cfg);
                int sl = cc.getField("screenLayout").getInt(cfg);
                mcc = cc.getField("mcc").getInt(cfg);
                mnc = cc.getField("mnc").getInt(cfg);
                if (cdpi > 0) d = cdpi;
                if (cw > 0) wdp = cw;
                if (ch > 0) hdp = ch;
                if (csw > 0) swdp = csw;
                land = (ori == 2);
                night = ((ui & 0x30) == 0x20);
                rtl = ((sl & 0xc0) == 0x80);
                Object cloc = cc.getField("locale").get(cfg);
                if (cloc instanceof java.util.Locale) loc = (java.util.Locale) cloc;
            }
        } catch (Throwable ignored) {
            land = w > h;
        }
        StringBuilder sb = new StringBuilder();
        if (mcc != 0) {
            sb.append("mcc").append(mcc);
            if (mnc != 0) sb.append("-mnc").append(mnc);
            sb.append('-');
        }
        String lang = (loc != null && loc.getLanguage() != null && !loc.getLanguage().isEmpty())
                ? loc.getLanguage() : "zh";
        String country = (loc != null && loc.getCountry() != null && !loc.getCountry().isEmpty())
                ? loc.getCountry() : ("zh".equals(lang) ? "CN" : "US");
        sb.append(lang).append("-r").append(country);
        sb.append(rtl ? "-ldrtl" : "-ldltr");
        sb.append("-sw").append(swdp).append("dp");
        sb.append("-w").append(wdp).append("dp");
        sb.append("-h").append(hdp).append("dp");
        int maxDp = Math.max(wdp, hdp);
        String sizeBucket = swdp >= 720 ? "xlarge" : (swdp >= 600 ? "large" : (maxDp < 470 ? "small" : "normal"));
        boolean isLong = (maxDp * 3) >= (Math.min(wdp, hdp) * 5);
        sb.append('-').append(sizeBucket);
        sb.append(isLong ? "-long" : "-notlong");
        sb.append("-notround-lowdr-nowidecg");
        sb.append(land ? "-land" : "-port");
        sb.append(night ? "-night" : "-notnight");
        sb.append('-').append(d).append("dpi");
        sb.append("-finger-keyshidden-nokeys-navhidden-nonav-v28");
        return sb.toString();
    }

    private static void populateDisplayAndConfig(JSONObject out) {
        int physW = 0, physH = 0, dpi = 0;
        try {
            Class<?> shim = Class.forName("SdDisplayShim");
            physW = shim.getField("PHYS_WIDTH").getInt(null);
            physH = shim.getField("PHYS_HEIGHT").getInt(null);
            dpi = shim.getField("DENSITY").getInt(null);
            if (physW > 0 && physH > 0 && dpi > 0) {
                out.put("display", new JSONObject()
                        .put("width", physW)
                        .put("height", physH)
                        .put("density", dpi));
            }
        } catch (Throwable ignored) {
        }
        try {
            JSONObject cfgObj = new JSONObject();
            String qual = buildConfigQualifier(physW, physH, dpi);
            if (qual != null && !qual.isEmpty()) {
                cfgObj.put("config", qual);
            }
            try {
                Class<?> buildCls = Class.forName("android.os.Build");
                Object abis = buildCls.getField("SUPPORTED_ABIS").get(null);
                if (abis instanceof String[] && ((String[]) abis).length > 0) {
                    StringBuilder sb = new StringBuilder();
                    for (String abi : (String[]) abis) {
                        if (abi == null || abi.isEmpty()) continue;
                        if (sb.length() > 0) sb.append(',');
                        sb.append(abi);
                    }
                    if (sb.length() > 0) cfgObj.put("abi", sb.toString());
                }
            } catch (Throwable ignored) {
            }
            if (cfgObj.length() > 0) out.put("config", cfgObj);
        } catch (Throwable ignored) {
        }
    }

    static String snapshot() throws Exception {
        JSONObject packages = new JSONObject();
        boolean guestAppView = SdApkPackage.APK != null && SdApkPackage.APK.startsWith("/data/app/");
        for (ApplicationInfo app : SdPackageManagerService.commandApplications()) {
            String path = app.sourceDir;
            File flat = new File(new File(SdPackageManagerService.appsDirectory(), app.packageName), "base.apk");
            if (!"android".equals(app.packageName)
                    && (path == null || !path.startsWith("/data/app/") || (!guestAppView && !apk(path)))
                    && flat.isFile()) {
                path = flat.getAbsolutePath();
            }
            boolean validBase = apk(path)
                    || (guestAppView && !"android".equals(app.packageName) && guestCanonicalApkPath(path));
            if (!validBase) continue;
            JSONArray paths = new JSONArray().put(path);
            if (app.splitSourceDirs != null) {
                for (String split : app.splitSourceDirs) {
                    if (apk(split) || (guestAppView && guestCanonicalApkPath(split))) {
                        paths.put(split);
                    }
                }
            }
            long versionCode = 1L;
            String versionName = "";
            int targetSdk = app.targetSdkVersion > 0 ? app.targetSdkVersion : 28;
            long firstInstallTime = 0L, lastUpdateTime = 0L;
            try {
                android.content.pm.PackageInfo pi = SdPackageManagerService.service()
                        .getPackageInfo(app.packageName, 0, Process.myUid() / 100000);
                if (pi != null) {
                    long lvc = pi.getLongVersionCode();
                    versionCode = lvc != 0L ? lvc : (pi.versionCode != 0 ? pi.versionCode : 1L);
                    if (pi.versionName != null) versionName = pi.versionName;
                    firstInstallTime = pi.firstInstallTime;
                    lastUpdateTime = pi.lastUpdateTime;
                }
            } catch (Throwable ignored) {
            }
            JSONObject pkgJson = new JSONObject().put("paths", paths)
                    .put("system", (app.flags & ApplicationInfo.FLAG_SYSTEM) != 0)
                    .put("versionCode", versionCode)
                    .put("targetSdk", targetSdk);
            if (!versionName.isEmpty()) pkgJson.put("versionName", versionName);
            if (firstInstallTime > 0L) pkgJson.put("firstInstallTime", firstInstallTime);
            if (lastUpdateTime > 0L) pkgJson.put("lastUpdateTime", lastUpdateTime);
            packages.put(app.packageName, pkgJson);
        }
        JSONArray features = new JSONArray();
        for (FeatureInfo feature : SdPackageManagerService.availableFeatures())
            if (feature.name != null) features.put(feature.name);
        JSONArray libraries = new JSONArray();
        for (String name : SdSharedLibraries.names()) libraries.put(name);
        JSONObject out = new JSONObject().put("caller", SdApkPackage.NAME).put("uid", Process.myUid())
                .put("packages", packages).put("features", features).put("libraries", libraries);
        populateDisplayAndConfig(out);
        return out.toString();
    }

    private static int publishedParts;

    static synchronized void refreshIfBound() {
        if (publishedParts != 0) publish();
    }

    static synchronized void publish() {
        try {
            if (!SdApkPackage.NAME.equals(System.getenv("SAILDROID_PACKAGE"))) return;
            Os.unsetenv("SAILDROID_PM_PARTS");
            for (int i = 0; i < publishedParts; ++i) Os.unsetenv("SAILDROID_PM_VIEW_" + i);
            String view = snapshot();
            // Stay below Linux's per-string exec limit even with many split APKs.
            // Commit the count last so incomplete metadata always fails closed.
            int offset = 0, parts = 0;
            while (offset < view.length()) {
                if (parts == 16) throw new IllegalStateException("Package view too large");
                int end = Math.min(view.length(), offset + 32768);
                if (Character.isHighSurrogate(view.charAt(end - 1))) --end;
                Os.setenv("SAILDROID_PM_VIEW_" + parts++, view.substring(offset, end), true);
                offset = end;
            }
            publishedParts = parts;
            Os.setenv("SAILDROID_PM_PARTS", Integer.toString(parts), true);
        } catch (Exception | LinkageError failure) {
            System.err.println("SDRUNTIME=pm_unavailable|type=" + failure.getClass().getName());
        }
    }
}

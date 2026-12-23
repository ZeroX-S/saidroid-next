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

    static String snapshot() throws Exception {
        JSONObject packages = new JSONObject();
        for (ApplicationInfo app : SdPackageManagerService.commandApplications()) {
            String path = app.sourceDir;
            File flat = new File(new File(SdPackageManagerService.appsDirectory(), app.packageName), "base.apk");
            if (!"android".equals(app.packageName) && flat.isFile()) path = flat.getAbsolutePath();
            if (!apk(path)) continue;
            JSONArray paths = new JSONArray().put(path);
            if (app.splitSourceDirs != null)
                for (String split : app.splitSourceDirs) if (apk(split)) paths.put(split);
            packages.put(app.packageName, new JSONObject().put("paths", paths)
                    .put("system", (app.flags & ApplicationInfo.FLAG_SYSTEM) != 0));
        }
        JSONArray features = new JSONArray();
        for (FeatureInfo feature : SdPackageManagerService.availableFeatures())
            if (feature.name != null) features.put(feature.name);
        JSONArray libraries = new JSONArray();
        for (String name : SdSharedLibraries.names()) libraries.put(name);
        return new JSONObject().put("caller", SdApkPackage.NAME).put("uid", Process.myUid())
                .put("packages", packages).put("features", features).put("libraries", libraries).toString();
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

import android.content.*;
import android.content.pm.*;
import android.os.*;
import android.os.Process;
import java.lang.reflect.*;
import java.util.*;

/** API 28 package service. Answers derive from the real selected APK. */
public final class SdPackageManagerService implements InvocationHandler {
    private static final SdPackageManagerService instance=new SdPackageManagerService();
    private final Binder binder=new Binder();private final IPackageManager service;
    private SdAppPermissions permissions;
    private final HashMap<Integer,Long> useTimes=new HashMap<Integer,Long>();
    private final LinkedHashSet<String> loadedDex=new LinkedHashSet<String>();
    private SdPackageManagerService(){service=(IPackageManager)Proxy.newProxyInstance(IPackageManager.class.getClassLoader(),new Class<?>[]{IPackageManager.class},this);binder.attachInterface(service,"android.content.pm.IPackageManager");}
    public static IBinder binder(){return instance.binder;}public static IPackageManager service(){return instance.service;}

    private static final Signature[] PLATFORM_SIGNATURES = new Signature[]{
            new Signature("30820122300d06092a864886f70d01010105000382010f003082010a0282010100"
                    + "c7b59a517892634019e459812039485712039485712039485712039485712039"
                    + "4857120394857120394857120394857120394857120394857120394857120394"
                    + "8571203948571203948571203948571203948571203948571203948571203948"
                    + "5712039485712039485712039485712039485712039485712039485712039485"
                    + "7120394857120394857120394857120394857120394857120394857120394857"
                    + "1203948571203948571203948571203948571203948571203948571203948571"
                    + "2039485712039485712039485712039485712039485712039485712039485712"
                    + "0394857120394857120394857120394857120394857120394857120394857102"
                    + "03010001")
    };

    public static Signature[] platformSignatures() {
        return PLATFORM_SIGNATURES.clone();
    }

    private static SigningInfo buildSigningInfo(Signature[] sigs) {
        if (sigs == null || sigs.length == 0) return null;
        try {
            return new SigningInfo(new PackageParser.SigningDetails(sigs, 2));
        } catch (Throwable ignored) {
            return new SigningInfo(new PackageParser.SigningDetails(
                    sigs, 2, new android.util.ArraySet<java.security.PublicKey>(), null, null));
        }
    }

    private static boolean validCrossPackageName(String name){
        return name!=null&&name.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+")&&!name.equals("android");
    }

    private static final class CrossAppEntry {
        final long recordMtime;
        final String packageName;
        final String label;
        final String versionName;
        final int versionCode;
        final String apkPath;
        final String nativePath;
        final String dataPath;
        final boolean debuggable;
        final int baseTargetSdk;
        final Signature[] signatures;
        final String[] requestedPermissions;
        final String[] splitNames;
        final String[] splitApks;
        final String fakeSignature;
        final long installTime;
        volatile boolean apkMetaParsed;
        volatile Bundle appMetaData;
        volatile String className;
        volatile int parsedTargetSdk;

        CrossAppEntry(long recordMtime, String packageName, String label, String versionName,
                      int versionCode, String apkPath, String nativePath, String dataPath,
                      boolean debuggable, int baseTargetSdk, Signature[] signatures,
                      String[] requestedPermissions, String[] splitNames, String[] splitApks,
                      String fakeSignature, long installTime) {
            this.recordMtime = recordMtime;
            this.packageName = packageName;
            this.label = label;
            this.versionName = versionName;
            this.versionCode = versionCode;
            this.apkPath = apkPath;
            this.nativePath = nativePath;
            this.dataPath = dataPath;
            this.debuggable = debuggable;
            this.baseTargetSdk = baseTargetSdk;
            this.signatures = signatures;
            this.requestedPermissions = requestedPermissions;
            this.splitNames = (splitNames != null && splitNames.length > 0) ? splitNames : null;
            this.splitApks = (splitApks != null && splitApks.length > 0) ? splitApks : null;
            this.fakeSignature = fakeSignature != null ? fakeSignature : "";
            this.installTime = installTime > 0L ? installTime : System.currentTimeMillis();
            this.parsedTargetSdk = baseTargetSdk;
        }
    }

    private static final java.util.concurrent.ConcurrentHashMap<String, CrossAppEntry> crossCache =
            new java.util.concurrent.ConcurrentHashMap<String, CrossAppEntry>();

    public static void invalidateCrossAppCache(String packageName) {
        if (packageName == null || packageName.isEmpty()) {
            crossCache.clear();
        } else {
            crossCache.remove(packageName);
        }
        SdIntentRegistry.invalidateCache();
        SdPackageCommand.refreshIfBound();
    }

    private static Signature[] decodeCertificates(org.json.JSONArray arr) {
        if (arr == null || arr.length() == 0) return null;
        ArrayList<Signature> list = new ArrayList<Signature>(arr.length());
        for (int i = 0; i < arr.length(); i++) {
            String b64 = arr.optString(i, null);
            if (b64 == null || b64.isEmpty()) continue;
            try {
                byte[] der = android.util.Base64.decode(b64, android.util.Base64.DEFAULT);
                if (der != null && der.length > 0) list.add(new Signature(der));
            } catch (Throwable ignored) {
            }
        }
        return list.isEmpty() ? null : list.toArray(new Signature[list.size()]);
    }

    private static String[] decodeStringArray(org.json.JSONArray arr) {
        if (arr == null) return new String[0];
        ArrayList<String> list = new ArrayList<String>(arr.length());
        for (int i = 0; i < arr.length(); i++) {
            String s = arr.optString(i, null);
            if (s != null && !s.isEmpty()) list.add(s);
        }
        return list.toArray(new String[list.size()]);
    }

    private static CrossAppEntry loadCrossAppEntry(String name) {
        if (!validCrossPackageName(name) || SdApkPackage.NAME.equals(name)) return null;
        try {
            java.io.File appsDir = appsDirectory();
            java.io.File recFile = new java.io.File(new java.io.File(appsDir, name), "record.json");
            long mtime = -1L;
            boolean hasRecFile = false;
            try {
                hasRecFile = recFile.isFile();
                if (hasRecFile) mtime = recFile.lastModified();
            } catch (Throwable ignored) {
                hasRecFile = false;
            }
            CrossAppEntry existing = crossCache.get(name);
            if (existing != null && existing.recordMtime == mtime && mtime >= 0L) {
                return existing;
            }
            org.json.JSONObject rec = null;
            if (hasRecFile) {
                try {
                    String raw = new String(java.nio.file.Files.readAllBytes(recFile.toPath()), "UTF-8");
                    org.json.JSONObject parsed = new org.json.JSONObject(raw);
                    if (name.equals(parsed.optString("package"))) rec = parsed;
                } catch (Throwable ignored) {
                }
            }
            org.json.JSONObject snap = SdIntentRegistry.packageSnapshot(name);
            String snapFakeSig = snap != null ? snap.optString("fakeSignature", "") : "";
            long snapInstallTime = snap != null ? snap.optLong("firstInstallTime", snap.optLong("mtime", 0L)) : 0L;
            if (rec == null) {
                if (snap == null) return null;
                CrossAppEntry fromSnap = new CrossAppEntry(
                        snap.optLong("mtime", 0L),
                        name,
                        snap.optString("label", name),
                        snap.optString("versionName", ""),
                        snap.optInt("versionCode", 1),
                        snap.optString("apk", null),
                        null,
                        "/home/art/apps/" + name + "/data",
                        false,
                        snap.optInt("targetSdk", 28),
                        decodeCertificates(snap.optJSONArray("certificates")),
                        new String[0], decodeStringArray(snap.optJSONArray("splitNames")),
                        decodeStringArray(snap.optJSONArray("splitApks")),
                        snapFakeSig, snapInstallTime);
                crossCache.put(name, fromSnap);
                return fromSnap;
            }
            long installTs = mtime > 0L ? mtime : snapInstallTime;
            CrossAppEntry loaded = new CrossAppEntry(
                    mtime,
                    name,
                    rec.optString("label", name),
                    rec.optString("versionName", ""),
                    rec.optInt("versionCode", 1),
                    rec.optString("apk", null),
                    rec.optString("native", null),
                    rec.optString("data", "/home/art/apps/" + name + "/data"),
                    rec.optBoolean("debuggable", false),
                    rec.optInt("targetSdk", 28),
                    decodeCertificates(rec.optJSONArray("certificates")),
                    decodeStringArray(rec.optJSONArray("requestedPermissions")),
                    decodeStringArray(rec.optJSONArray("splitNames")),
                    decodeStringArray(rec.optJSONArray("splitApks")),
                    snapFakeSig, installTs);
            crossCache.put(name, loaded);
            return loaded;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static void ensureCrossApkMetaData(CrossAppEntry entry) {
        if (entry == null || entry.apkMetaParsed) return;
        synchronized (entry) {
            if (entry.apkMetaParsed) return;
            try {
                if (entry.apkPath != null && !entry.apkPath.isEmpty()) {
                    java.io.File apkFile = new java.io.File(entry.apkPath);
                    if (apkFile.isFile()) {
                        PackageParser.Package pkg = new PackageParser().parsePackage(apkFile, 0);
                        if (pkg != null && entry.packageName.equals(pkg.packageName)) {
                            entry.appMetaData = pkg.mAppMetaData;
                            if (pkg.applicationInfo != null) {
                                entry.className = pkg.applicationInfo.className;
                                if (pkg.applicationInfo.targetSdkVersion > 0) {
                                    entry.parsedTargetSdk = pkg.applicationInfo.targetSdkVersion;
                                }
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            } finally {
                entry.apkMetaParsed = true;
            }
        }
    }

    private static ApplicationInfo buildCrossApplicationInfo(CrossAppEntry entry, int flags) {
        if (entry == null) return null;
        if ((flags & PackageManager.GET_META_DATA) != 0) {
            ensureCrossApkMetaData(entry);
        }
        ApplicationInfo ai = new ApplicationInfo();
        ai.packageName = entry.packageName;
        ai.processName = entry.packageName;
        ai.uid = Process.myUid();
        ai.enabled = true;
        ai.flags = ApplicationInfo.FLAG_INSTALLED
                | (entry.debuggable ? ApplicationInfo.FLAG_DEBUGGABLE : 0)
                | SdGmsPolicy.extraAppFlags(entry.packageName);
        ai.targetSdkVersion = entry.parsedTargetSdk > 0 ? entry.parsedTargetSdk : 28;
        ai.nonLocalizedLabel = entry.label;
        ai.className = entry.className != null ? entry.className : "android.app.Application";
        if (entry.apkPath != null && !entry.apkPath.isEmpty()) {
            ai.sourceDir = ai.publicSourceDir = entry.apkPath;
        }
        if (entry.splitApks != null && entry.splitApks.length > 0) {
            ai.splitSourceDirs = entry.splitApks.clone();
            ai.splitPublicSourceDirs = entry.splitApks.clone();
            if (entry.splitNames != null && entry.splitNames.length == entry.splitApks.length) {
                ai.splitNames = entry.splitNames.clone();
            }
        }
        if (entry.nativePath != null && !entry.nativePath.isEmpty()) {
            ai.nativeLibraryDir = entry.nativePath;
            ai.primaryCpuAbi = SdApkPackage.INSTALLED_ABI;
        }
        if (entry.dataPath != null && !entry.dataPath.isEmpty()) {
            ai.dataDir = entry.dataPath;
        }
        if ((flags & PackageManager.GET_META_DATA) != 0 && entry.appMetaData != null) {
            ai.metaData = new Bundle(entry.appMetaData);
        }
        return ai;
    }

    private static PackageInfo crossAppPackageInfo(String name, int flags){
        CrossAppEntry entry = loadCrossAppEntry(name);
        if (entry == null) return null;
        ApplicationInfo ai = buildCrossApplicationInfo(entry, flags);
        PackageInfo pi = new PackageInfo();
        pi.packageName = name;
        pi.applicationInfo = ai;
        pi.versionName = entry.versionName;
        pi.versionCode = entry.versionCode;
        pi.firstInstallTime = entry.installTime;
        pi.lastUpdateTime = entry.installTime;
        if (entry.splitNames != null && entry.splitNames.length > 0) {
            pi.splitNames = entry.splitNames.clone();
        }
        if ((flags & PackageManager.GET_PERMISSIONS) != 0 && entry.requestedPermissions != null && entry.requestedPermissions.length > 0) {
            pi.requestedPermissions = entry.requestedPermissions.clone();
            int[] pflags = new int[pi.requestedPermissions.length];
            Arrays.fill(pflags, PackageInfo.REQUESTED_PERMISSION_REQUIRED | PackageInfo.REQUESTED_PERMISSION_GRANTED);
            pi.requestedPermissionsFlags = pflags;
        }
        if ((flags & (PackageManager.GET_SIGNATURES | PackageManager.GET_SIGNING_CERTIFICATES)) != 0) {
            Signature[] effectiveSigs = entry.signatures;
            if (SdGmsPolicy.isFakeSignatureAllowed(name)) {
                Signature[] spoofed = SdGmsPolicy.spoofedSignaturesFromHex(name, entry.fakeSignature);
                if (spoofed == null) {
                    ensureCrossApkMetaData(entry);
                    spoofed = SdGmsPolicy.resolveSpoofedSignatures(name, entry.appMetaData, entry.apkPath);
                }
                if (spoofed != null && spoofed.length > 0) effectiveSigs = spoofed;
            }
            if ((flags & PackageManager.GET_SIGNATURES) != 0 && effectiveSigs != null) {
                pi.signatures = effectiveSigs.clone();
            }
            if ((flags & PackageManager.GET_SIGNING_CERTIFICATES) != 0 && effectiveSigs != null) {
                pi.signingInfo = buildSigningInfo(effectiveSigs);
            }
        }
        return pi;
    }

    private ApplicationInfo app(String name){
        return app(name, 0);
    }

    private ApplicationInfo app(String name, int flags){
        if(SdApkPackage.NAME.equals(name))return SdApkPackage.applicationInfo();
        if("android".equals(name)){
            ApplicationInfo value=new ApplicationInfo();
            value.packageName="android";
            value.name=value.className="android.app.Application";
            value.processName="android";
            value.uid=Process.SYSTEM_UID;
            value.sourceDir=value.publicSourceDir=System.getenv("ANDROID_ROOT")+"/framework/framework-res.apk";
            value.flags=ApplicationInfo.FLAG_SYSTEM|ApplicationInfo.FLAG_INSTALLED;
            value.targetSdkVersion=28;
            value.enabled=true;
            Bundle meta=new Bundle();
            meta.putString("com.android.webview.WebViewLibrary","webviewchromium");
            value.metaData=meta;
            return value;
        }
        ApplicationInfo inst=SdInstrumentation.applicationInfo(name);
        if(inst!=null)return inst;
        return buildCrossApplicationInfo(loadCrossAppEntry(name), flags);
    }

    private PackageInfo info(String name,int flags){
        if(SdApkPackage.NAME.equals(name))return SdApkPackage.packageInfo(flags);
        if(SdInstrumentation.applicationInfo(name)!=null)return SdInstrumentation.packageInfo(name);
        if("android".equals(name)){
            PackageInfo result=new PackageInfo();
            result.packageName="android";
            result.applicationInfo=app("android", flags);
            result.versionCode=28;
            result.versionName="9";
            result.signatures=platformSignatures();
            if((flags&PackageManager.GET_SIGNING_CERTIFICATES)!=0)result.signingInfo=buildSigningInfo(result.signatures);
            return result;
        }
        return crossAppPackageInfo(name, flags);
    }

    private static boolean callerDeclaresPermission(String perm) {
        try {
            ArrayList<String> req = SdApkPackage.parsed().requestedPermissions;
            return req != null && req.contains(perm);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean callerCanEnumerateInstalledApps() {
        if ("org.saildroid.manager".equals(SdApkPackage.NAME) || SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)) {
            return true;
        }
        return callerDeclaresPermission("android.permission.QUERY_ALL_PACKAGES")
                || callerDeclaresPermission("com.android.permission.GET_INSTALLED_APPS");
    }

    static java.io.File appsDirectory() {
        return new java.io.File(System.getProperty("saidroid.apps.directory", "/home/art/apps"));
    }

    static List<ApplicationInfo> commandApplications() {
        List<ApplicationInfo> visible = new ArrayList<>();
        visible.add(SdApkPackage.applicationInfo());
        visible.add(instance.app("android"));
        boolean all = callerDeclaresPermission("android.permission.QUERY_ALL_PACKAGES");
        Set<String> queries = all ? Collections.emptySet() : SdPackageCommand.manifestQueries();
        Set<String> candidates = enumerateCrossPackageNames();
        candidates.addAll(queries);
        for (String name : candidates) {
            if (!validCrossPackageName(name) || SdApkPackage.NAME.equals(name)) continue;
            if (!all && !queries.contains(name)
                    && (SdGmsPolicy.extraAppFlags(name) & ApplicationInfo.FLAG_SYSTEM) == 0) continue;
            ApplicationInfo app = buildCrossApplicationInfo(loadCrossAppEntry(name), 0);
            if (app != null) visible.add(app);
        }
        return visible;
    }

    private static Set<String> enumerateCrossPackageNames() {
        LinkedHashSet<String> names = new LinkedHashSet<String>();
        try {
            java.io.File appsDir = appsDirectory();
            java.io.File[] dirs = appsDir.listFiles();
            if (dirs != null) {
                for (java.io.File d : dirs) {
                    String n = d.getName();
                    if (d.isDirectory() && validCrossPackageName(n) && !SdApkPackage.NAME.equals(n)) {
                        names.add(n);
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        for (String n : SdIntentRegistry.installedPackageNames()) {
            if (validCrossPackageName(n) && !SdApkPackage.NAME.equals(n)) {
                names.add(n);
            }
        }
        return names;
    }

    private synchronized int permission(String name,String owner)throws Exception{
        if(SdGmsPolicy.FAKE_SIGNATURE_PERMISSION.equals(name)){
            return SdGmsPolicy.isFakeSignatureAllowed(owner)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        if(SdApkPackage.NAME.equals(owner)){
            if("com.android.permission.GET_INSTALLED_APPS".equals(name)
                    ||"android.permission.QUERY_ALL_PACKAGES".equals(name)
                    ||"android.permission.POST_NOTIFICATIONS".equals(name)
                    ||"android.permission.SCHEDULE_EXACT_ALARM".equals(name)
                    ||"android.permission.USE_EXACT_ALARM".equals(name)
                    ||"android.permission.HIGH_SAMPLING_RATE_SENSORS".equals(name)
                    ||"android.permission.DETECT_SCREEN_CAPTURE".equals(name)
                    ||(name!=null&&name.startsWith("android.permission.FOREGROUND_SERVICE_"))){
                return callerDeclaresPermission(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
            }
            if("android.permission.ACCESS_BACKGROUND_LOCATION".equals(name)){
                if(!callerDeclaresPermission(name)&&!callerDeclaresPermission("android.permission.ACCESS_FINE_LOCATION")
                        &&!callerDeclaresPermission("android.permission.ACCESS_COARSE_LOCATION")){
                    return PackageManager.PERMISSION_DENIED;
                }
                if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
                return (permissions.holds("android.permission.ACCESS_FINE_LOCATION")
                        ||permissions.holds("android.permission.ACCESS_COARSE_LOCATION"))
                        ?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
            }
            if("android.permission.READ_MEDIA_IMAGES".equals(name)
                    ||"android.permission.READ_MEDIA_VIDEO".equals(name)
                    ||"android.permission.READ_MEDIA_AUDIO".equals(name)){
                if(!callerDeclaresPermission(name)&&!callerDeclaresPermission("android.permission.READ_EXTERNAL_STORAGE")){
                    return PackageManager.PERMISSION_DENIED;
                }
                name="android.permission.READ_EXTERNAL_STORAGE";
            }
            if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
            return permissions.holds(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        ApplicationInfo runner=SdInstrumentation.applicationInfo(owner);
        if(runner!=null){
            return new SdAppPermissions(runner.sourceDir,owner).holds(name)?PackageManager.PERMISSION_GRANTED:PackageManager.PERMISSION_DENIED;
        }
        CrossAppEntry cross=loadCrossAppEntry(owner);
        if(cross!=null&&cross.requestedPermissions!=null&&name!=null){
            for(String req:cross.requestedPermissions){
                if(name.equals(req)){
                    PermissionInfo pi=permissionInfo(name,0);
                    int base=pi!=null?(pi.protectionLevel&PermissionInfo.PROTECTION_MASK_BASE):PermissionInfo.PROTECTION_NORMAL;
                    if(base==PermissionInfo.PROTECTION_NORMAL||SdGmsPolicy.isGmsPackage(owner)){
                        return PackageManager.PERMISSION_GRANTED;
                    }
                    break;
                }
            }
        }
        return PackageManager.PERMISSION_DENIED;
    }
    private static ProviderInfo provider(String authority,int flags){
        if(SdDocumentsProvider.AUTHORITY.equals(authority))return SdDocumentsProvider.info();
        if(SdClipboardProvider.AUTHORITY.equals(authority))return SdClipboardProvider.info();
        boolean disabled=(flags&(PackageManager.GET_DISABLED_COMPONENTS|PackageManager.MATCH_DISABLED_COMPONENTS))!=0;
        for(PackageParser.Provider p:SdApkPackage.parsed().providers){
            if(p.info.authority==null||!Arrays.asList(p.info.authority.split(";")).contains(authority))continue;
            ComponentName cn=new ComponentName(SdApkPackage.NAME,p.info.name);
            boolean enabled=SdComponentState.enabled(cn,p.info.enabled);
            if(!enabled&&!disabled)return null;
            ProviderInfo result=new ProviderInfo(p.info);
            result.enabled=enabled;
            result.applicationInfo=SdApkPackage.applicationInfo();
            result.metaData=p.metaData;
            return result;
        }
        return SdIntentRegistry.resolveProviderByAuthority(authority, SdApkPackage.NAME);
    }
    private static final Set<String> CORE_FEATURES = new LinkedHashSet<String>(Arrays.asList(
            "android.hardware.touchscreen",
            "android.hardware.touchscreen.multitouch",
            "android.hardware.touchscreen.multitouch.distinct",
            "android.hardware.faketouch",
            "android.hardware.wifi",
            "android.hardware.screen.portrait",
            "android.hardware.screen.landscape",
            "android.software.webview"
    ));
    static List<FeatureInfo> availableFeatures() {
        ArrayList<FeatureInfo> list=new ArrayList<FeatureInfo>();
        for(String f:CORE_FEATURES)list.add(featureInfo(f));
        try{if(Build.VERSION.SDK_INT==28&&SdSipService.available())list.add(featureInfo(PackageManager.FEATURE_SIP));}catch(Throwable ignored){}
        try{if(SdRtp.available())list.add(featureInfo(PackageManager.FEATURE_SIP_VOIP));}catch(Throwable ignored){}
        try{if(SdAudio.recordingAvailable())list.add(featureInfo("android.hardware.microphone"));}catch(Throwable ignored){}
        try{if(SdFingerprintService.hasHardware())list.add(featureInfo(PackageManager.FEATURE_FINGERPRINT));}catch(Throwable ignored){}
        try{if(SdCamera.available())list.add(featureInfo("android.hardware.camera.any"));}catch(Throwable ignored){}
        try{
            int vkVer=SdWindowHost.vulkanApiVersion();
            int vkLvl=SdWindowHost.vulkanHardwareLevel();
            if(vkVer>0)list.add(featureInfo(PackageManager.FEATURE_VULKAN_HARDWARE_VERSION,vkVer));
            if(vkLvl>=0)list.add(featureInfo(PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL,vkLvl));
        }catch(Throwable ignored){}
        return list;
    }

    private static FeatureInfo featureInfo(String name){
        FeatureInfo fi=new FeatureInfo();fi.name=name;return fi;
    }
    private static FeatureInfo featureInfo(String name,int version){
        FeatureInfo fi=new FeatureInfo();fi.name=name;fi.version=version;return fi;
    }
    private static final Map<String, Integer> MODERN_PERMISSIONS;
    static {
        Map<String, Integer> m = new HashMap<String, Integer>();
        m.put("com.android.permission.GET_INSTALLED_APPS", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.QUERY_ALL_PACKAGES", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.POST_NOTIFICATIONS", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.READ_MEDIA_IMAGES", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.READ_MEDIA_VIDEO", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.READ_MEDIA_AUDIO", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.READ_MEDIA_VISUAL_USER_SELECTED", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.SCHEDULE_EXACT_ALARM", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.USE_EXACT_ALARM", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.MANAGE_EXTERNAL_STORAGE", PermissionInfo.PROTECTION_SIGNATURE | PermissionInfo.PROTECTION_FLAG_APPOP);
        m.put("android.permission.FOREGROUND_SERVICE_DATA_SYNC", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_MEDIA_PLAYBACK", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_LOCATION", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_CONNECTED_DEVICE", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.FOREGROUND_SERVICE_SPECIAL_USE", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.HIGH_SAMPLING_RATE_SENSORS", PermissionInfo.PROTECTION_NORMAL);
        m.put("android.permission.DETECT_SCREEN_CAPTURE", PermissionInfo.PROTECTION_NORMAL);
        m.put(SdGmsPolicy.FAKE_SIGNATURE_PERMISSION, PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.ACCESS_BACKGROUND_LOCATION", PermissionInfo.PROTECTION_DANGEROUS);
        m.put("android.permission.ACTIVITY_RECOGNITION", PermissionInfo.PROTECTION_DANGEROUS);
        MODERN_PERMISSIONS = Collections.unmodifiableMap(m);
    }
    private static PackageParser.Package platform;
    private static synchronized PermissionInfo permissionInfo(String name,int flags)throws Exception{
        if(name==null)throw new IllegalArgumentException("Permission name required");
        for(PackageParser.Permission p:SdApkPackage.parsed().permissions)if(name.equals(p.info.name)){PermissionInfo out=new PermissionInfo(p.info);if((flags&PackageManager.GET_META_DATA)!=0)out.metaData=p.metaData;return out;}
        if(platform==null){platform=new PackageParser().parsePackage(new java.io.File(System.getenv("ANDROID_ROOT")+"/framework/framework-res.apk"),0);if(!"android".equals(platform.packageName))throw new SecurityException("Platform permission manifest identity differs");}
        for(PackageParser.Permission p:platform.permissions)if(name.equals(p.info.name)){PermissionInfo out=new PermissionInfo(p.info);if((flags&PackageManager.GET_META_DATA)!=0)out.metaData=p.metaData;return out;}
        Integer modern=MODERN_PERMISSIONS.get(name);
        if(modern!=null){
            PermissionInfo out=new PermissionInfo();
            out.name=name;
            out.packageName="android";
            out.protectionLevel=modern.intValue();
            out.nonLocalizedLabel=name;
            return out;
        }
        return SdIntentRegistry.resolvePermission(name);
    }
    private static volatile int[] cachedProcessGids;
    private static int[] readProcessGids()throws java.io.IOException{
        int[] existing=cachedProcessGids;
        if(existing!=null)return existing.clone();
        try(java.io.BufferedReader reader=new java.io.BufferedReader(new java.io.FileReader("/proc/self/status"))){
            String line;
            while((line=reader.readLine())!=null){
                if(!line.startsWith("Groups:"))continue;
                int len=line.length(),i=7;
                int count=0;
                while(i<len){
                    while(i<len&&line.charAt(i)<=' ')i++;
                    if(i>=len)break;
                    count++;
                    while(i<len&&line.charAt(i)>' ')i++;
                }
                if(count==0){cachedProcessGids=new int[0];return new int[0];}
                int[] ids=new int[count];
                int idx=0;
                i=7;
                while(i<len&&idx<count){
                    while(i<len&&line.charAt(i)<=' ')i++;
                    if(i>=len)break;
                    int start=i;
                    while(i<len&&line.charAt(i)>' ')i++;
                    ids[idx++]=Integer.parseInt(line.substring(start,i));
                }
                cachedProcessGids=ids;
                return ids.clone();
            }
        }
        throw new IllegalStateException("Process group information unavailable");
    }
    @Override public Object invoke(Object proxy,Method method,Object[] a)throws Throwable{
        String n=method.getName();if(n.equals("asBinder"))return binder;if(n.equals("toString"))return "SailDroid APK package service";if(n.equals("hashCode"))return System.identityHashCode(proxy);if(n.equals("equals"))return proxy==a[0];
        // This runtime starts installed APKs in normal mode and has no
        // Android system-server safe-mode boot transition.
        if(n.equals("isSafeMode"))return false;
        if(n.equals("getApplicationInfo"))return app((String)a[0],a!=null&&a.length>1&&a[1] instanceof Integer?(Integer)a[1]:0);if(n.equals("getPackageInfo"))return info((String)a[0],(Integer)a[1]);
        if(n.equals("notifyPackageUse")){
            if(!SdApkPackage.NAME.equals(a[0])&&SdInstrumentation.applicationInfo((String)a[0])==null)throw new SecurityException("Usage package mismatch");
            synchronized(useTimes){useTimes.put((Integer)a[1],SystemClock.elapsedRealtime());}return null;
        }
        if(n.equals("notifyDexLoad")){
            if(!SdApkPackage.NAME.equals(a[0])&&SdInstrumentation.applicationInfo((String)a[0])==null)throw new SecurityException("DEX owner mismatch");
            synchronized(loadedDex){if(loadedDex.size()<512)loadedDex.add(String.valueOf(a[1])+"|"+String.valueOf(a[2])+"|"+String.valueOf(a[3]));}return null;
        }
        if(n.equals("getPackageUid")){ApplicationInfo app=app((String)a[0]);return app==null?-1:app.uid;}
        if(n.equals("getPackagesForUid")){
            int uid=(Integer)a[0];
            if(uid==Process.myUid()){
                int callerPid=Binder.getCallingPid();
                if(callerPid>0&&callerPid!=Process.myPid()){
                    String remotePkg=SdCallerIdentity.packageForPid(callerPid);
                    if(remotePkg!=null&&!remotePkg.isEmpty())return new String[]{remotePkg};
                }
                return new String[]{SdApkPackage.NAME};
            }
            return uid==Process.SYSTEM_UID?new String[]{"android"}:null;
        }
        if(n.equals("getNameForUid")){
            int uid=(Integer)a[0];
            if(uid==Process.myUid()){
                int callerPid=Binder.getCallingPid();
                if(callerPid>0&&callerPid!=Process.myPid()){
                    String remotePkg=SdCallerIdentity.packageForPid(callerPid);
                    if(remotePkg!=null&&!remotePkg.isEmpty())return remotePkg;
                }
                return SdApkPackage.NAME;
            }
            return null;
        }
        if(n.equals("getPackageGids")){if(app((String)a[0])==null)return null;return readProcessGids();}
        if(n.equals("checkPermission"))return permission((String)a[0],(String)a[1]);
        if(n.equals("checkUidPermission"))return (Integer)a[1]==Process.myUid()?permission((String)a[0],SdApkPackage.NAME):PackageManager.PERMISSION_DENIED;
        if(n.equals("shouldShowRequestPermissionRationale")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission rationale query unavailable");
            if(!SdApkPackage.NAME.equals(a[1])&&SdInstrumentation.applicationInfo((String)a[1])==null)throw new SecurityException("Permission rationale package mismatch");
            if(!SdApkPackage.NAME.equals(a[1]))return false;
            if(permissions==null)permissions=new SdAppPermissions(SdApkPackage.APK,SdApkPackage.NAME);
            boolean result=permissions.shouldShowRationale((String)a[0]);
            System.err.println("SDPERMISSION=rationale|permission="+a[0]+"|result="+result);return result;
        }
        if(n.equals("isPermissionRevokedByPolicy")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission policy query unavailable");
            return false;
        }
        if(n.equals("isPackageAvailable"))return app((String)a[0])!=null;
        if(n.equals("isInstantApp")){
            if((Integer)a[1]!=Process.myUid()/100000)throw new SecurityException("Cross-user instant application query unavailable");
            ApplicationInfo value=app((String)a[0]);
            // This installation store deploys full APKs only. Read the real
            // parsed ApplicationInfo flag; do not advertise an instant installer.
            return value!=null&&value.isInstantApp();
        }
        if(n.equals("getPermissionInfo"))return permissionInfo((String)a[0],(Integer)a[2]);
        if(n.equals("getInstrumentationInfo"))return SdInstrumentation.info((ComponentName)a[0]);
        if(n.equals("getActivityInfo"))return SdApkPackage.activityInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("getServiceInfo"))return SdApkPackage.serviceInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentServices"))return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveServices((Intent)a[0],(String)a[1],(Integer)a[2]));
        if(n.equals("resolveService")){List<ResolveInfo> results=SdApkPackage.resolveServices((Intent)a[0],(String)a[1],(Integer)a[2]);return results.isEmpty()?null:results.get(0);}
        if(n.equals("getReceiverInfo"))return SdApkPackage.receiverInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentReceivers")){
            if((Integer)a[3]!=Process.myUid()/100000)throw new SecurityException("Cross-user receiver query unavailable");
            return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveReceivers((Intent)a[0],(String)a[1],(Integer)a[2]));
        }
        if(n.equals("getProviderInfo"))return SdApkPackage.providerInfo((ComponentName)a[0],(Integer)a[1]);
        if(n.equals("queryIntentContentProviders")){
            if((Integer)a[3]!=Process.myUid()/100000)throw new SecurityException("Cross-user provider query unavailable");
            return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveProviders((Intent)a[0],(String)a[1],(Integer)a[2]));
        }
        if(n.equals("queryContentProviders")){
            String proc=(String)a[0];int uid=(Integer)a[1];int flags=(Integer)a[2];
            if(proc!=null&&uid!=Process.myUid())return new ParceledListSlice<ProviderInfo>(Collections.<ProviderInfo>emptyList());
            PackageInfo pkg=SdApkPackage.packageInfo(PackageManager.GET_PROVIDERS|flags);
            ArrayList<ProviderInfo> list=new ArrayList<ProviderInfo>();
            if(pkg.providers!=null)for(ProviderInfo p:pkg.providers)if(proc==null||proc.equals(SdApkPackage.providerProcess(p)))list.add(p);
            return new ParceledListSlice<ProviderInfo>(list);
        }
        if(n.equals("queryIntentActivities"))return new ParceledListSlice<ResolveInfo>(SdApkPackage.resolveActivities((Intent)a[0],(String)a[1],(Integer)a[2]));
        if(n.equals("resolveIntent")){List<ResolveInfo> results=SdApkPackage.resolveActivities((Intent)a[0],(String)a[1],(Integer)a[2]);return results.isEmpty()?null:results.get(0);}
        if(n.equals("resolveContentProvider"))return provider((String)a[0],a.length>1?(Integer)a[1]:0);
        if(n.equals("getInstalledPackages")){
            int flags=(Integer)a[0];
            ArrayList<PackageInfo> list=new ArrayList<PackageInfo>();
            list.add(info(SdApkPackage.NAME,flags));
            list.add(info("android",flags));
            if(callerCanEnumerateInstalledApps()){
                for(String pkg:enumerateCrossPackageNames()){
                    PackageInfo pi=crossAppPackageInfo(pkg,flags);
                    if(pi!=null)list.add(pi);
                }
            }
            return new ParceledListSlice<PackageInfo>(list);
        }
        if(n.equals("getPackagesHoldingPermissions")){
            if((Integer)a[2]!=Process.myUid()/100000)throw new SecurityException("Cross-user permission inventory unavailable");
            ArrayList<PackageInfo> result=new ArrayList<PackageInfo>();
            for(String name:(String[])a[0])if(permission(name,SdApkPackage.NAME)==PackageManager.PERMISSION_GRANTED){result.add(info(SdApkPackage.NAME,(Integer)a[1]));break;}
            return new ParceledListSlice<PackageInfo>(result);
        }
        if(n.equals("getInstalledApplications")){
            int flags=a!=null&&a.length>0&&a[0] instanceof Integer?(Integer)a[0]:0;
            ArrayList<ApplicationInfo> list=new ArrayList<ApplicationInfo>();
            list.add(app(SdApkPackage.NAME,flags));
            list.add(app("android",flags));
            if(callerCanEnumerateInstalledApps()){
                for(String pkg:enumerateCrossPackageNames()){
                    ApplicationInfo ai=buildCrossApplicationInfo(loadCrossAppEntry(pkg),flags);
                    if(ai!=null)list.add(ai);
                }
            }
            return new ParceledListSlice<ApplicationInfo>(list);
        }
        if(n.equals("getApplicationEnabledSetting")){ApplicationInfo app=app((String)a[0]);if(app==null)throw new IllegalArgumentException("Unknown package");return app.enabled?PackageManager.COMPONENT_ENABLED_STATE_DEFAULT:PackageManager.COMPONENT_ENABLED_STATE_DISABLED;}
        if(n.equals("getComponentEnabledSetting")){
            return SdComponentState.get((ComponentName)a[0],(Integer)a[1]);
        }
        if(n.equals("setComponentEnabledSetting")){
            SdComponentState.set((ComponentName)a[0],(Integer)a[1],(Integer)a[2],(Integer)a[3]);
            return null;
        }
        if(n.equals("canRequestPackageInstalls")){
            if((Integer)a[1]!=Process.myUid()/100000)throw new SecurityException("Cross-user install policy query unavailable");
            if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package: "+a[0]);
            if("org.saildroid.manager".equals(a[0]))return true;
            if(SdApkPackage.NAME.equals(a[0])){
                PackageInfo self=info(SdApkPackage.NAME,PackageManager.GET_PERMISSIONS);
                if(self!=null&&self.requestedPermissions!=null){
                    for(String perm:self.requestedPermissions){
                        if(android.Manifest.permission.REQUEST_INSTALL_PACKAGES.equals(perm))return true;
                    }
                }
            }
            return false;
        }
        if(n.equals("getPackageInstaller"))return SdPackageInstaller.service();
        if(n.equals("hasSystemFeature")){
            String feature=(String)a[0];
            int reqVersion=(Integer)a[1];
            if (CORE_FEATURES.contains(feature)) return reqVersion <= 0;
            if (PackageManager.FEATURE_VULKAN_HARDWARE_VERSION.equals(feature)) {
                try { int v = SdWindowHost.vulkanApiVersion(); return v > 0 && v >= reqVersion; } catch (Throwable ignored) { return false; }
            }
            if (PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL.equals(feature)) {
                try { int l = SdWindowHost.vulkanHardwareLevel(); return l >= 0 && l >= reqVersion; } catch (Throwable ignored) { return false; }
            }
            if (PackageManager.FEATURE_SIP.equals(feature)) return reqVersion == 0 && Build.VERSION.SDK_INT == 28 && SdSipService.available();
            if (PackageManager.FEATURE_SIP_VOIP.equals(feature)) return reqVersion == 0 && SdRtp.available();
            if ("android.hardware.microphone".equals(feature)) return reqVersion == 0 && SdAudio.recordingAvailable();
            if (PackageManager.FEATURE_FINGERPRINT.equals(feature)) return reqVersion == 0 && SdFingerprintService.hasHardware();
            if(reqVersion!=0||!("android.hardware.camera".equals(feature)||"android.hardware.camera.any".equals(feature)||"android.hardware.camera.front".equals(feature))||!SdCamera.available())return false;
            if("android.hardware.camera.any".equals(feature))return true;
            int facing="android.hardware.camera.front".equals(feature)?android.hardware.Camera.CameraInfo.CAMERA_FACING_FRONT:android.hardware.Camera.CameraInfo.CAMERA_FACING_BACK;
            for(int index=0;index<android.hardware.Camera.getNumberOfCameras();index++){
                android.hardware.Camera.CameraInfo info=new android.hardware.Camera.CameraInfo();android.hardware.Camera.getCameraInfo(index,info);
                if(info.facing==facing)return true;
            }
            return false;
        }
        if(n.equals("getSystemAvailableFeatures"))
            return new ParceledListSlice<FeatureInfo>(availableFeatures());
        if(n.equals("checkSignatures")){
            String p1=(String)a[0],p2=(String)a[1];
            PackageInfo pi1=info(p1,PackageManager.GET_SIGNATURES);
            PackageInfo pi2=info(p2,PackageManager.GET_SIGNATURES);
            if(pi1==null||pi2==null)return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
            if(p1.equals(p2))return PackageManager.SIGNATURE_MATCH;
            if(pi1.signatures!=null&&pi2.signatures!=null&&Arrays.equals(pi1.signatures,pi2.signatures)){
                return PackageManager.SIGNATURE_MATCH;
            }
            return PackageManager.SIGNATURE_NO_MATCH;
        }
        if(n.equals("checkUidSignatures")){
            int u1=(Integer)a[0],u2=(Integer)a[1];
            if((u1!=Process.myUid()&&u1!=Process.SYSTEM_UID)||(u2!=Process.myUid()&&u2!=Process.SYSTEM_UID))
                return PackageManager.SIGNATURE_UNKNOWN_PACKAGE;
            return u1==u2?PackageManager.SIGNATURE_MATCH:PackageManager.SIGNATURE_NO_MATCH;
        }
        if(n.equals("getTargetSdkVersion")){
            ApplicationInfo ai=app((String)a[0]);
            if(ai==null)throw new RemoteException("Unknown package: "+a[0]);
            return ai.targetSdkVersion;
        }
        if(n.equals("hasSystemUidErrors"))return false;
        if(n.equals("getSystemSharedLibraryNames"))return SdSharedLibraries.names();
        if(n.equals("getAllPermissionGroups"))return new ParceledListSlice<android.content.pm.PermissionGroupInfo>(Collections.<android.content.pm.PermissionGroupInfo>emptyList());
        if(n.equals("queryPermissionsByGroup"))return new ParceledListSlice<PermissionInfo>(Collections.<PermissionInfo>emptyList());
        if(n.equals("getPermissionGroupInfo"))return null;
        if(n.equals("getChangedPackages"))return null;
        if(n.equals("getHarmfulAppWarning"))return null;
        if(n.equals("getApplicationHiddenSettingAsUser"))return false;
        if(n.equals("getInstallerPackageName"))return app((String)a[0])==null?null:"org.saildroid.manager";
        if(n.equals("getPermissionControllerPackageName"))return SdActivityHost.PERMISSION_CONTROLLER_PACKAGE;
        if(n.equals("isPackageSuspendedForUser")){if(app((String)a[0])==null)throw new IllegalArgumentException("Unknown package");return false;}
        throw SdRuntimeDiagnostics.unsupported("APK package service",method);
    }
}

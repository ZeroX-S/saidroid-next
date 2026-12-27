import java.io.File;
import java.util.*;

/** Native search bindings for the one Android application in this Linux process.
 * App/boot loaders share that process's bionic link map; ART retains each JNI
 * library's real defining ClassLoader. This does not create kernel namespaces.
 */
public final class SdClassLoaderNamespaces {
    private static final Object BOUNDS_LOCK = new Object();
    private static volatile List<String> allowedDataRoots = Collections.emptyList();
    private static volatile List<String> allowedNativeRoots = Collections.emptyList();
    private static volatile List<String> allowedArchives = Collections.emptyList();

    private static String optionalStringField(Object obj, String name) {
        if (obj == null) return null;
        try {
            java.lang.reflect.Field f = obj.getClass().getField(name);
            Object v = f.get(obj);
            return v instanceof String ? (String) v : null;
        } catch (ReflectiveOperationException ignored) {
            return null;
        }
    }

    private static String[] optionalStringArrayField(Object obj, String name) {
        if (obj == null) return null;
        try {
            java.lang.reflect.Field f = obj.getClass().getField(name);
            Object v = f.get(obj);
            return v instanceof String[] ? (String[]) v : null;
        } catch (ReflectiveOperationException ignored) {
            return null;
        }
    }

    // A bind mount has two canonical paths. Persisted native-library paths
    // remain valid only while both names refer to this app's data inode.
    private static File backingData(File data) throws java.io.IOException {
        String pkg = System.getProperty("saidroid.package", "");
        if (pkg.isEmpty() || !data.getName().equals(pkg) || !"/data/user/0".equals(data.getParent()))
            return null;
        File backing = new File("/home/art/apps/" + pkg, "data");
        return backing.isDirectory() && backing.equals(backing.getCanonicalFile()) &&
                java.nio.file.Files.isSameFile(data.toPath(), backing.toPath()) ? backing : null;
    }

    private static File backingNative(File natDir) throws java.io.IOException {
        String pkg = System.getProperty("saidroid.package", "");
        if (pkg.isEmpty() || !natDir.getPath().equals("/data/app/" + pkg + "-1/lib/arm64"))
            return null;
        File flat = new File("/home/art/apps/" + pkg, "base.apk");
        if (!flat.isFile()) return null;
        File verDir = flat.getCanonicalFile().getParentFile();
        if (verDir == null) return null;
        File backing = new File(verDir, "lib");
        return backing.isDirectory() && backing.equals(backing.getCanonicalFile()) &&
                java.nio.file.Files.isSameFile(natDir.toPath(), backing.toPath()) ? backing : null;
    }

    private static File backingArchive(File archive) throws java.io.IOException {
        String pkg = System.getProperty("saidroid.package", "");
        if (pkg.isEmpty() || !("/data/app/" + pkg + "-1").equals(archive.getParent()))
            return null;
        File flat = new File("/home/art/apps/" + pkg, "base.apk");
        if (!flat.isFile()) return null;
        File verDir = flat.getCanonicalFile().getParentFile();
        if (verDir == null) return null;
        File backing = "base.apk".equals(archive.getName()) ? flat.getCanonicalFile()
                : new File(verDir, archive.getName()).getCanonicalFile();
        return backing.isFile() && java.nio.file.Files.isSameFile(archive.toPath(), backing.toPath())
                ? backing : null;
    }

    public static void allowApplicationPaths(String dataDir, String deviceProtectedDir,
            String nativeLibraryDir, String sourceDir, String[] splitSourceDirs) throws java.io.IOException {
        synchronized (BOUNDS_LOCK) {
            LinkedHashSet<String> dataSet = new LinkedHashSet<String>(allowedDataRoots);
            LinkedHashSet<String> nativeSet = new LinkedHashSet<String>(allowedNativeRoots);
            LinkedHashSet<String> archiveSet = new LinkedHashSet<String>(allowedArchives);
            if (dataDir != null && !dataDir.isEmpty()) {
                File data = new File(dataDir).getCanonicalFile();
                dataSet.add(data.getPath());
                File backing = backingData(data);
                if (backing != null) dataSet.add(backing.getPath());
            }
            if (deviceProtectedDir != null && !deviceProtectedDir.isEmpty())
                dataSet.add(new File(deviceProtectedDir).getCanonicalPath());
            if (nativeLibraryDir != null && !nativeLibraryDir.isEmpty()) {
                File nat = new File(nativeLibraryDir).getCanonicalFile();
                nativeSet.add(nat.getPath());
                File backing = backingNative(nat);
                if (backing != null) nativeSet.add(backing.getPath());
            }
            if (sourceDir != null && !sourceDir.isEmpty()) {
                File src = new File(sourceDir).getCanonicalFile();
                archiveSet.add(src.getPath());
                File backing = backingArchive(src);
                if (backing != null) archiveSet.add(backing.getPath());
            }
            if (splitSourceDirs != null) {
                for (String split : splitSourceDirs) {
                    if (split != null && !split.isEmpty()) {
                        File sp = new File(split).getCanonicalFile();
                        archiveSet.add(sp.getPath());
                        File backing = backingArchive(sp);
                        if (backing != null) archiveSet.add(backing.getPath());
                    }
                }
            }
            allowedDataRoots = Collections.unmodifiableList(new ArrayList<String>(dataSet));
            allowedNativeRoots = Collections.unmodifiableList(new ArrayList<String>(nativeSet));
            allowedArchives = Collections.unmodifiableList(new ArrayList<String>(archiveSet));
        }
    }

    private static boolean underAnyRoot(String canonicalPath, List<String> roots) {
        for (String root : roots) {
            if (canonicalPath.equals(root) || canonicalPath.startsWith(root + File.separator)) return true;
        }
        return false;
    }

    private static void ensureFallbackBounds() {
        if (!allowedDataRoots.isEmpty()) return;
        String propData = System.getProperty("saidroid.data");
        if (propData == null || propData.isEmpty()) return;
        try {
            String rawSplits = System.getProperty("saidroid.split.apks", "");
            String[] splits = (rawSplits != null && !rawSplits.isEmpty()) ? rawSplits.split(":") : null;
            allowApplicationPaths(propData, propData + "/device-protected",
                    System.getProperty("saidroid.native"), System.getProperty("saidroid.apk"), splits);
        } catch (java.io.IOException ignored) { }
    }

    private static String normalizeAbsoluteNoDotDot(String raw) {
        if (raw == null || !raw.startsWith("/") || raw.indexOf("!/") >= 0) return null;
        String[] parts = raw.split("/");
        StringBuilder sb = new StringBuilder();
        for (String part : parts) {
            if (part.isEmpty() || ".".equals(part)) continue;
            if ("..".equals(part)) return null;
            sb.append('/').append(part);
        }
        return sb.length() == 0 ? "/" : sb.toString();
    }

    private static boolean matchesArchLibDir(String norm, String prefix) {
        if (!norm.startsWith(prefix)) return false;
        String rest = norm.substring(prefix.length());
        return rest.isEmpty()
                || rest.startsWith("/")
                || rest.equals("64") || rest.startsWith("64/")
                || rest.equals("32") || rest.startsWith("32/")
                || rest.equals("x32") || rest.startsWith("x32/");
    }

    private static boolean isHostSystemLibRoot(String norm) {
        return "/".equals(norm)
                || "/usr".equals(norm) || norm.startsWith("/usr/")
                || "/lib".equals(norm) || norm.startsWith("/lib/")
                || "/lib64".equals(norm) || norm.startsWith("/lib64/")
                || "/tmp".equals(norm) || norm.startsWith("/tmp/")
                || "/var/tmp".equals(norm) || norm.startsWith("/var/tmp/");
    }

    private static boolean isSkippedPlatformLibraryPath(String raw) {
        String norm = normalizeAbsoluteNoDotDot(raw);
        if (norm == null) return false;
        if (matchesArchLibDir(norm, "/system/lib")
                || matchesArchLibDir(norm, "/system/fake-libs")
                || matchesArchLibDir(norm, "/system/vendor/lib")
                || matchesArchLibDir(norm, "/system/product/lib")
                || matchesArchLibDir(norm, "/system/system_ext/lib")
                || matchesArchLibDir(norm, "/system/odm/lib")
                || matchesArchLibDir(norm, "/vendor/lib")
                || matchesArchLibDir(norm, "/odm/lib")
                || matchesArchLibDir(norm, "/product/lib")
                || matchesArchLibDir(norm, "/product_services/lib")
                || matchesArchLibDir(norm, "/system_ext/lib")
                || matchesArchLibDir(norm, "/oem/lib")
                || "/apex".equals(norm) || norm.startsWith("/apex/")
                || "/home/art/current".equals(norm) || norm.startsWith("/home/art/current/")
                || "/home/art/lib".equals(norm) || norm.startsWith("/home/art/lib/")) {
            return true;
        }
        String androidRoot = normalizeAbsoluteNoDotDot(System.getenv("ANDROID_ROOT"));
        if (androidRoot != null && !"/".equals(androidRoot)) {
            if (norm.equals(androidRoot) || norm.startsWith(androidRoot + "/")) return true;
            try {
                String canonRoot = new File(androidRoot).getCanonicalPath();
                if (!"/".equals(canonRoot) && (norm.equals(canonRoot) || norm.startsWith(canonRoot + "/"))) {
                    return true;
                }
            } catch (java.io.IOException ignored) { }
        }
        String jlp = System.getProperty("java.library.path");
        if (jlp != null && !jlp.isEmpty()) {
            for (String entry : jlp.split(File.pathSeparator)) {
                String entryNorm = normalizeAbsoluteNoDotDot(entry);
                if (entryNorm != null && !isHostSystemLibRoot(entryNorm) && norm.equals(entryNorm)) {
                    return true;
                }
            }
        }
        return false;
    }

    private static boolean isSkippedPlatformArchive(String archiveRaw) {
        String norm = normalizeAbsoluteNoDotDot(archiveRaw);
        if (norm == null) return false;
        if (norm.startsWith("/system/") || norm.startsWith("/vendor/") || norm.startsWith("/odm/")
                || norm.startsWith("/product/") || norm.startsWith("/system_ext/")
                || norm.startsWith("/oem/") || norm.startsWith("/apex/")
                || norm.startsWith("/home/art/current/system/")
                || norm.startsWith("/home/art/current/framework/")) {
            return true;
        }
        String androidRoot = normalizeAbsoluteNoDotDot(System.getenv("ANDROID_ROOT"));
        if (androidRoot != null && !"/".equals(androidRoot)) {
            if (norm.startsWith(androidRoot + "/system/") || norm.startsWith(androidRoot + "/framework/")) {
                return true;
            }
            try {
                String canonRoot = new File(androidRoot).getCanonicalPath();
                if (!"/".equals(canonRoot)
                        && (norm.startsWith(canonRoot + "/system/") || norm.startsWith(canonRoot + "/framework/"))) {
                    return true;
                }
            } catch (java.io.IOException ignored) { }
        }
        return false;
    }

    static List<String> canonicalizeAllowedPaths(Collection<String> rawPaths) {
        if (rawPaths == null || rawPaths.isEmpty()) return Collections.emptyList();
        ensureFallbackBounds();
        List<String> dataRoots = allowedDataRoots;
        List<String> nativeRoots = allowedNativeRoots;
        List<String> archives = allowedArchives;
        if (dataRoots.isEmpty()) {
            throw new SecurityException("Application private data directory is not configured");
        }
        ArrayList<String> canonicalized = new ArrayList<String>();
        for (String raw : rawPaths) {
            if (raw == null) {
                throw new SecurityException("Null native library path");
            }
            if (raw.isEmpty()) {
                continue;
            }
            if (!raw.startsWith("/")) {
                throw new SecurityException("Relative native library path rejected: " + raw);
            }
            int bang = raw.indexOf("!/");
            if (bang >= 0) {
                String archiveRaw = raw.substring(0, bang);
                String entry = raw.substring(bang + 2);
                if (archiveRaw.isEmpty() || entry.isEmpty() || entry.startsWith("/") || entry.indexOf('!') >= 0) {
                    throw new SecurityException("Invalid embedded native library path: " + raw);
                }
                for (String seg : entry.split("/")) {
                    if (seg.isEmpty() || ".".equals(seg) || "..".equals(seg)) {
                        throw new SecurityException("Unsafe embedded native library entry: " + raw);
                    }
                }
                if (isSkippedPlatformArchive(archiveRaw)) {
                    continue;
                }
                String canonicalArchive;
                try {
                    canonicalArchive = new File(archiveRaw).getCanonicalPath();
                } catch (java.io.IOException failure) {
                    throw new SecurityException("Cannot canonicalize native library archive: " + raw, failure);
                }
                if (!underAnyRoot(canonicalArchive, dataRoots) && !archives.contains(canonicalArchive)) {
                    throw new SecurityException("Native library archive outside app-private storage: " + raw);
                }
                canonicalized.add(canonicalArchive + "!/" + entry);
                continue;
            }
            if (isSkippedPlatformLibraryPath(raw)) {
                continue;
            }
            String canonical;
            try {
                canonical = new File(raw).getCanonicalPath();
            } catch (java.io.IOException failure) {
                throw new SecurityException("Cannot canonicalize native library path: " + raw, failure);
            }
            if (!underAnyRoot(canonical, dataRoots) && !underAnyRoot(canonical, nativeRoots)) {
                throw new SecurityException("Native library path outside app-private storage: " + raw);
            }
            canonicalized.add(canonical);
        }
        return canonicalized;
    }

    /** Android permits generated native code in this application's code cache.
     * Register only canonical cache roots; the linker canonicalizes each loaded
     * file's parent, so symlinks outside the root do not match its wildcard. */
    public static void registerApplicationCodeCache(android.content.pm.ApplicationInfo app)throws java.io.IOException {
        File data=new File(app.dataDir).getCanonicalFile();
        ArrayList<File> roots=new ArrayList<File>();roots.add(data);
        String canonicalDevice=null;
        if(app.deviceProtectedDataDir!=null){
            File device=new File(app.deviceProtectedDataDir).getCanonicalFile();
            if(!device.equals(new File(data,"device-protected")))throw new SecurityException("Device code cache escaped private application data");
            roots.add(device);
            canonicalDevice=device.getPath();
        }
        ArrayList<String> paths=new ArrayList<String>();
        for(File root:roots)for(String kind:new String[]{"code_cache","cache"}){
            File cache=new File(root,kind);
            if(!cache.isDirectory()&&!cache.mkdirs())throw new java.io.IOException("Cannot create application native cache");
            if(!cache.getCanonicalFile().equals(cache))throw new SecurityException("Application native cache is a symbolic link");
            String path=cache.getPath();paths.add(path);paths.add(path+"/*");
        }
        // Validate every root before one atomic append to the native loader.
        // Native RS C++ callers legitimately use Context.getCacheDir(), while
        // Java RS uses code_cache. Both remain within this installed app.
        if(!SdBridge.addBionicLibraryPath(String.join(File.pathSeparator,paths)))throw new IllegalStateException("Application native cache path registration failed");
        synchronized (BOUNDS_LOCK) {
            allowedDataRoots = Collections.emptyList();
            allowedNativeRoots = Collections.emptyList();
            allowedArchives = Collections.emptyList();
        }
        allowApplicationPaths(data.getPath(), canonicalDevice,
                optionalStringField(app, "nativeLibraryDir"),
                optionalStringField(app, "sourceDir"),
                optionalStringArrayField(app, "splitSourceDirs"));
        System.err.println("SDNAMESPACE=code_cache_bound|package="+app.packageName+"|roots="+roots.size()+"|cacheDirectories="+(paths.size()/2)+"|scope=private-application-native-cache");
    }
    /** Allow System.load() of app-extracted Bionic libraries under private app data
     * (e.g. Context.getDir("lib", ...) -> data/app_lib, data/files/*). The native linker
     * canonicalizes dirname(path) via realpath() before matching, preventing symlink escapes. */
    public static void registerApplicationPrivateLibRoots(android.content.pm.ApplicationInfo app)throws java.io.IOException {
        if(app==null||app.dataDir==null||app.dataDir.isEmpty())return;
        File data=new File(app.dataDir).getCanonicalFile();
        ArrayList<String> paths=new ArrayList<String>();
        paths.add(data.getPath()+"/*");
        File backing = backingData(data);
        if (backing != null) paths.add(backing.getPath()+"/*");
        if(app.deviceProtectedDataDir!=null&&!app.deviceProtectedDataDir.isEmpty()){
            File device=new File(app.deviceProtectedDataDir).getCanonicalFile();
            if(device.equals(new File(data,"device-protected"))){
                paths.add(device.getPath()+"/*");
            }
        }
        if(!SdBridge.addBionicLibraryPath(String.join(File.pathSeparator,paths))){
            throw new IllegalStateException("Application private data library path registration failed");
        }
        System.err.println("SDNAMESPACE=private_data_libs_bound|package="+app.packageName+"|roots="+paths.size());
    }
    private static final WeakHashMap<ClassLoader,Binding> bindings=new WeakHashMap<ClassLoader,Binding>();
    public static String bindLegacy(ClassLoader loader,int sdk,String libraries,String permitted,boolean shared,boolean vendor){
        if(!(loader instanceof dalvik.system.BaseDexClassLoader))return "Only DEX class loaders are supported";
        if(vendor)return "Vendor class loaders are outside this application runtime";
        try{
            java.lang.reflect.Field pathList=dalvik.system.BaseDexClassLoader.class.getDeclaredField("pathList");pathList.setAccessible(true);
            Object paths=pathList.get(loader);
            java.lang.reflect.Field elements=paths.getClass().getDeclaredField("dexElements");elements.setAccessible(true);
            ArrayList<String> dexPaths=new ArrayList<String>();
            for(Object element:(Object[])elements.get(paths)){
                java.lang.reflect.Field file=element.getClass().getDeclaredField("dexFile");file.setAccessible(true);
                dalvik.system.DexFile dex=(dalvik.system.DexFile)file.get(element);
                if(dex!=null)dexPaths.add(dex.getName());
            }
            return bind(loader,sdk,libraries,permitted,shared,String.join(File.pathSeparator,dexPaths));
        }catch(ReflectiveOperationException failure){return "Cannot read the DEX class loader identity: "+failure;}
    }
    private static final class Binding {
        final int sdk;final String libraries,permitted,dex;final boolean shared;
        Binding(int sdk,String libraries,String permitted,boolean shared,String dex){this.sdk=sdk;this.libraries=libraries;this.permitted=permitted;this.shared=shared;this.dex=dex;}
    }
    public static void installNativePathListener()throws Exception{
        final Class<?> listener=Class.forName("dalvik.system.BaseDexClassLoader$NativeLibraryPathListener");
        Object callback=java.lang.reflect.Proxy.newProxyInstance(listener.getClassLoader(),new Class<?>[]{listener},new java.lang.reflect.InvocationHandler(){
            public Object invoke(Object proxy,java.lang.reflect.Method method,Object[] args){
                if(method.getName().equals("pathsAdded")){
                    Collection<String> paths=(Collection<String>)args[1];
                    List<String> validated=canonicalizeAllowedPaths(paths);
                    String joined=String.join(File.pathSeparator,validated);
                    if(!joined.isEmpty()&&!SdBridge.addBionicLibraryPath(joined))throw new IllegalStateException("Native library search update failed");
                    return null;
                }
                if(method.getName().equals("toString"))return "SailDroid native library search updates";
                if(method.getName().equals("hashCode"))return System.identityHashCode(proxy);
                if(method.getName().equals("equals"))return proxy==args[0];
                throw new UnsupportedOperationException(method.toString());
            }
        });
        dalvik.system.BaseDexClassLoader.class.getMethod("setNativeLibraryPathListener",listener).invoke(null,callback);
    }
    public static synchronized String bind(ClassLoader loader,int sdk,String libraries,String permitted,boolean shared,String dex){
        if(loader==null)return "ClassLoader is required";
        if(!(loader instanceof dalvik.system.BaseDexClassLoader))return "Only DEX class loaders are supported";
        if(sdk<1||dex==null||dex.isEmpty())return "Complete namespace identity is required";
        Binding existing=bindings.get(loader);
        if(existing!=null){return existing.sdk==sdk&&Objects.equals(existing.libraries,libraries)&&Objects.equals(existing.permitted,permitted)&&existing.shared==shared&&existing.dex.equals(dex)?null:"ClassLoader namespace identity changed";}
        try{
            if(libraries!=null&&!libraries.isEmpty()){
                ArrayList<String> filtered=new ArrayList<String>();
                for(String path:libraries.split(File.pathSeparator)){
                    if(path.isEmpty())continue;
                    if(!path.startsWith("/"))return "Library paths must be absolute";
                    int bang=path.indexOf("!/");
                    if(bang>=0?isSkippedPlatformArchive(path.substring(0,bang)):isSkippedPlatformLibraryPath(path))continue;
                    filtered.add(path);
                }
                if(!filtered.isEmpty()&&!SdBridge.addBionicLibraryPath(String.join(File.pathSeparator,filtered)))return "Bionic library path could not be registered";
            }
            bindings.put(loader,new Binding(sdk,libraries,permitted,shared,dex));
            System.err.println("SDNAMESPACE=bound|sdk="+sdk+"|shared="+shared+"|scope=application-process");return null;
        }catch(RuntimeException failure){return failure.getMessage()==null?failure.getClass().getName():failure.getMessage();}
    }
}

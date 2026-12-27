import android.app.ActivityThread;
import android.content.pm.ApplicationInfo;
import android.content.pm.ProviderInfo;
import android.content.res.CompatibilityInfo;
import android.content.res.Configuration;
import android.os.Bundle;
import android.os.Looper;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;

/** Product entry point: bind the real installed app, then run its main Activity. */
public final class SdRuntime {
    private static volatile boolean uiBackendsInstalled;

    /** Preload strictly app-agnostic Android framework classes in Zygote before fork() for CoW sharing. */
    public static void flushPendingPersistenceBeforeExit() {
        try {
            android.app.QueuedWork.waitToFinish();
        } catch (Throwable ignored) {
        }
        try {
            SdWebCookies.flushAllSync();
        } catch (Throwable ignored) {
        }
    }

    public static void preloadZygote() {
        long t0 = System.nanoTime();
        String[] classes = {
            "android.os.Handler", "android.os.Looper", "android.os.Message",
            "android.os.Bundle", "android.os.Parcel", "android.content.Intent",
            "android.content.IntentFilter", "android.content.ComponentName",
            "android.content.res.Configuration", "android.content.res.Resources",
            "android.graphics.Rect", "android.graphics.Point", "android.graphics.Matrix",
            "android.graphics.Paint", "android.graphics.Canvas", "android.graphics.Path",
            "android.view.View", "android.view.ViewGroup", "android.view.MotionEvent",
            "android.view.WindowManager$LayoutParams", "android.widget.TextView",
            "android.widget.LinearLayout", "android.widget.FrameLayout",
            "android.widget.ImageView", "org.json.JSONObject", "org.json.JSONArray"
        };
        int loaded = 0;
        ClassLoader cl = SdRuntime.class.getClassLoader();
        for (String name : classes) {
            try {
                Class.forName(name, false, cl);
                loaded++;
            } catch (Throwable ignored) {
            }
        }
        System.gc();
        System.runFinalization();
        System.gc();
        long elapsedMs = (System.nanoTime() - t0) / 1000000L;
        System.err.println("SDZYGOTE=preloaded|classes=" + loaded + "|elapsed_ms=" + elapsedMs);
    }

    private static synchronized void ensureUiBackends() {
        if (uiBackendsInstalled) return;
        SdMediaPlayer.installBackend();
        if (android.graphics.Typeface.DEFAULT == null) {
            throw new IllegalStateException("Android system font map unavailable");
        }
        uiBackendsInstalled = true;
    }

    public static void ensureUiHost(){
        ensureUiHost(false);
    }

    public static void ensureUiHost(boolean embedded){
        if(SdWindowHost.isStarted())return;
        ensureUiBackends();
        SdAudio.install();
        SdRuntimeControl.stop();
        if(SdWindowHost.hardware()){
            android.view.ThreadedRenderer.sRendererDisabled=false;
            android.view.ThreadedRenderer.sSystemRendererDisabled=false;
            android.view.ThreadedRenderer.setIsolatedProcess(true);
            System.err.println("SDHWUI=enabled|pipeline=android-hwui-gles-wayland|cpu_readback=0|promoted=service");
        }
        String proc = SdApkPackage.processName();
        boolean useEmbedded = embedded && proc != null && !proc.equals(SdApkPackage.NAME);
        SdWindowHost.setEmbeddedMode(useEmbedded);
        SdWindowHost.install(System.getProperty("saidroid.window.library",System.getenv("ANDROID_ROOT")+"/lib/libsdwindow.so"));
        SdWindowHost.start(SdApkPackage.NAME,"org.saildroid.app.p"+packageHash(),true);
    }

    private static String packageHash(){
        try{byte[] value=java.security.MessageDigest.getInstance("SHA-256").digest(SdApkPackage.NAME.getBytes("UTF-8"));StringBuilder out=new StringBuilder();for(int i=0;i<10;i++)out.append(String.format(java.util.Locale.US,"%02x",value[i]&255));return out.toString();}
        catch(Exception failure){throw new IllegalStateException(failure);}
    }

    private static void set(Object object,String name,Object value)throws Exception{Field field=object.getClass().getDeclaredField(name);field.setAccessible(true);field.set(object,value);}

    private static void preloadJ2V8(ApplicationInfo app, ClassLoader loader) {
        if (app.nativeLibraryDir == null ||
                !new java.io.File(app.nativeLibraryDir, "libj2v8.so").isFile()) return;
        try {
            Class<?> v8 = Class.forName("com.eclipsesource.v8.V8", false, loader);
            if (v8.getClassLoader() != loader) return;
            Method flags = v8.getDeclaredMethod("_setFlags", String.class);
            if (!java.lang.reflect.Modifier.isNative(flags.getModifiers())) return;
            // Some J2V8 loaders mark the library as loaded after a failed load.
            // Give ART the bundled provider in the owner's namespace first.
            Method load = Runtime.class.getDeclaredMethod("loadLibrary0", ClassLoader.class, String.class);
            load.setAccessible(true);
            load.invoke(Runtime.getRuntime(), v8.getClassLoader(), "j2v8");
            System.err.println("SDAPP_NATIVE=ready|library=j2v8|owner=application-classloader");
        } catch (ReflectiveOperationException | LinkageError failure) {
            Throwable cause = failure.getCause() != null ? failure.getCause() : failure;
            System.err.println("SDAPP_NATIVE=unavailable|library=j2v8|error=" + cause);
        }
    }

    private static void preloadMmkv(ApplicationInfo app, ClassLoader loader) {
        if (app.nativeLibraryDir == null ||
                !new java.io.File(app.nativeLibraryDir, "libmmkv.so").isFile()) return;
        try {
            Class<?> mmkv = Class.forName("com.tencent.mmkv.MMKV", false, loader);
            Method load = Runtime.class.getDeclaredMethod("loadLibrary0", ClassLoader.class, String.class);
            load.setAccessible(true);
            load.invoke(Runtime.getRuntime(), mmkv.getClassLoader(), "mmkv");
        } catch (ReflectiveOperationException | LinkageError failure) {
            Throwable cause = failure.getCause() != null ? failure.getCause() : failure;
            System.err.println("SDAPP_NATIVE=unavailable|library=mmkv|error=" + cause);
        }
    }

    public static void initializeFramework(boolean application)throws Exception{
        initializeFramework(application,false,false);
    }

    private static void initializeFramework(boolean application,boolean deferUiBackends)throws Exception{
        initializeFramework(application,deferUiBackends,false);
    }

    private static void initializeFramework(boolean application,boolean deferUiBackends,boolean deferWebView)throws Exception{
        String androidRoot=System.getenv("ANDROID_ROOT");
        String defaultBridge=(androidRoot!=null&&!androidRoot.isEmpty()?androidRoot:"/home/art/current")+"/lib/libsdbridge.so";
        System.load(System.getProperty("saidroid.bridge.library",defaultBridge));
        String nativeRuntime=System.getProperty("saidroid.native.runtime",System.getenv("ANDROID_ROOT")+"/android-libs");
        if(!SdBridge.loadBionicLibrary(nativeRuntime+"/libandroid_runtime.so",nativeRuntime))throw new IllegalStateException("Android native bootstrap failed");
        SdCryptoProvider.install();
        if(deferWebView)SdWebViewProvider.installLazy();
        else SdWebViewProvider.install();
        String driver=System.getProperty("saidroid.binder.driver");
        if(driver!=null&&!SdBridge.configurePrivateBinder(driver))throw new IllegalStateException("Private Binder setup failed");
        if(SdBridge.registerFrameworkNatives()<1)throw new IllegalStateException("Android native registration failed");
        SdTls.install();
        SdConnectivity.installResolver();
        if(application){
            if(!SdBridge.installClassLoaderNamespaces())throw new IllegalStateException("Application native namespace backend unavailable");
            SdClassLoaderNamespaces.installNativePathListener();
            // ActivityThread binds the graphics JNI even in a headless process.
            if (!SdBridge.installGraphicsEnvironment()) {
                throw new IllegalStateException("Graphics configuration backend unavailable");
            }
            // P1-13: Register MediaPlayer & MediaCodec JNI even in headless background
            // processes (push/audio/transcode services).
            SdMediaPlayer.installBackend();
            if(!deferUiBackends){
                ensureUiBackends();
            }
        }
        if(Boolean.getBoolean("saidroid.vmExitDiagnostics")){SdBridge.installExitDiagnostics();SdRuntimeDiagnostics.captureUncaught();}
        if(!deferUiBackends&&android.graphics.Typeface.DEFAULT==null)throw new IllegalStateException("Android system font map unavailable");
        if(android.os.Build.VERSION.SDK_INT!=28)throw new IllegalStateException("SailDroid requires its actual API 28 framework");
        System.err.println("SDRUNTIME=platform|sdk="+android.os.Build.VERSION.SDK_INT
            +"|release="+android.os.Build.VERSION.RELEASE);

        // Public hardware fields share the immutable component property source.
        // Capture the framework values before any application code is loaded.
        System.err.println("SDHARDWARE=framework|manufacturer="+android.os.Build.MANUFACTURER
            +"|brand="+android.os.Build.BRAND+"|model="+android.os.Build.MODEL
            +"|product="+android.os.Build.PRODUCT+"|device="+android.os.Build.DEVICE);
        installThawWatchdogGuard();
    }

    private static void registerJitProfileIfAvailable(ApplicationInfo app) {
        String profilePath = System.getProperty("saidroid.profile");
        if (profilePath == null || profilePath.isEmpty() || app == null || app.sourceDir == null) return;
        try {
            Method reg = dalvik.system.VMRuntime.class.getDeclaredMethod(
                    "registerAppInfo", String.class, String[].class);
            reg.setAccessible(true);
            String[] codePaths;
            if (app.splitSourceDirs != null && app.splitSourceDirs.length > 0) {
                codePaths = new String[1 + app.splitSourceDirs.length];
                codePaths[0] = app.sourceDir;
                System.arraycopy(app.splitSourceDirs, 0, codePaths, 1, app.splitSourceDirs.length);
            } else {
                codePaths = new String[]{app.sourceDir};
            }
            reg.invoke(null, profilePath, codePaths);
        } catch (Throwable ignored) {
        }
    }

    private static volatile boolean javaPathSandboxInstalled;
    private static volatile boolean nativePathView;

    private static void checkPathSandbox(String op, String path, boolean write)
            throws android.system.ErrnoException {
        if (path == null) return;
        int err = SdBridge.pathSandboxErrno(path, write);
        if (err != 0) throw new android.system.ErrnoException(op, err);
    }

    /**
     * Direct subclass of {@link libcore.io.ForwardingOs} so hot fd-based I/O
     * (read, write, poll, fstat, recvfrom, sendto, close) avoids dynamic-proxy
     * reflection, varargs allocation, and primitive boxing.
     */
    private static final class PathSandboxOs extends libcore.io.ForwardingOs {
        PathSandboxOs(libcore.io.Os os) {
            super(os);
        }

        @Override
        public java.io.FileDescriptor open(String path, int flags, int mode)
                throws android.system.ErrnoException {
            int acc = flags & android.system.OsConstants.O_ACCMODE;
            boolean write = acc == android.system.OsConstants.O_WRONLY
                    || acc == android.system.OsConstants.O_RDWR
                    || (flags & (android.system.OsConstants.O_CREAT
                    | android.system.OsConstants.O_TRUNC
                    | android.system.OsConstants.O_APPEND)) != 0;
            checkPathSandbox("open", path, write);
            return super.open(path, flags, mode);
        }

        @Override
        public boolean access(String path, int mode) throws android.system.ErrnoException {
            checkPathSandbox("access", path, (mode & android.system.OsConstants.W_OK) != 0);
            return super.access(path, mode);
        }

        @Override
        public void rename(String oldPath, String newPath) throws android.system.ErrnoException {
            checkPathSandbox("rename", oldPath, true);
            checkPathSandbox("rename", newPath, true);
            super.rename(oldPath, newPath);
        }

        @Override
        public void symlink(String oldPath, String newPath) throws android.system.ErrnoException {
            checkPathSandbox("symlink", newPath, true);
            super.symlink(oldPath, newPath);
        }

        @Override
        public void link(String oldPath, String newPath) throws android.system.ErrnoException {
            checkPathSandbox("link", newPath, true);
            super.link(oldPath, newPath);
        }

        @Override
        public void remove(String path) throws android.system.ErrnoException {
            checkPathSandbox("remove", path, true);
            super.remove(path);
        }

        @Override
        public void unlink(String pathname) throws android.system.ErrnoException {
            checkPathSandbox("unlink", pathname, true);
            super.unlink(pathname);
        }

        @Override
        public void mkdir(String path, int mode) throws android.system.ErrnoException {
            checkPathSandbox("mkdir", path, true);
            super.mkdir(path, mode);
        }

        @Override
        public void mkfifo(String path, int mode) throws android.system.ErrnoException {
            checkPathSandbox("mkfifo", path, true);
            super.mkfifo(path, mode);
        }

        @Override
        public void chmod(String path, int mode) throws android.system.ErrnoException {
            checkPathSandbox("chmod", path, true);
            super.chmod(path, mode);
        }

        @Override
        public void chown(String path, int uid, int gid) throws android.system.ErrnoException {
            checkPathSandbox("chown", path, true);
            super.chown(path, uid, gid);
        }

        @Override
        public void lchown(String path, int uid, int gid) throws android.system.ErrnoException {
            checkPathSandbox("lchown", path, true);
            super.lchown(path, uid, gid);
        }

        @Override
        public void setxattr(String path, String name, byte[] value, int flags)
                throws android.system.ErrnoException {
            checkPathSandbox("setxattr", path, true);
            super.setxattr(path, name, value, flags);
        }

        @Override
        public void removexattr(String path, String name) throws android.system.ErrnoException {
            checkPathSandbox("removexattr", path, true);
            super.removexattr(path, name);
        }

        @Override
        public android.system.StructStat stat(String path) throws android.system.ErrnoException {
            checkPathSandbox("stat", path, false);
            return super.stat(path);
        }

        @Override
        public android.system.StructStat lstat(String path) throws android.system.ErrnoException {
            checkPathSandbox("lstat", path, false);
            return super.lstat(path);
        }

        @Override
        public String readlink(String path) throws android.system.ErrnoException {
            checkPathSandbox("readlink", path, false);
            return super.readlink(path);
        }

        @Override
        public android.system.StructStatVfs statvfs(String path) throws android.system.ErrnoException {
            // The native handler checks the backing path. Checking the virtual
            // directory first would reject capacity queries on private roots.
            if (!nativePathView) checkPathSandbox("statvfs", path, false);
            return super.statvfs(path);
        }

        @Override
        public byte[] getxattr(String path, String name) throws android.system.ErrnoException {
            checkPathSandbox("getxattr", path, false);
            return super.getxattr(path, name);
        }

        @Override
        public String[] listxattr(String path) throws android.system.ErrnoException {
            checkPathSandbox("listxattr", path, false);
            return super.listxattr(path);
        }

        @Override
        public void execv(String filename, String[] argv) throws android.system.ErrnoException {
            checkPathSandbox("execv", filename, false);
            super.execv(filename, argv);
        }

        @Override
        public void execve(String filename, String[] argv, String[] envp)
                throws android.system.ErrnoException {
            checkPathSandbox("execve", filename, false);
            super.execve(filename, argv, envp);
        }
    }

    private static long readPositiveSysfsLong(java.io.File file) {
        if (file == null || !file.isFile() || !file.canRead()) return -1L;
        try {
            String raw = new String(java.nio.file.Files.readAllBytes(file.toPath()),
                    java.nio.charset.StandardCharsets.US_ASCII).trim();
            if (raw.isEmpty()) return -1L;
            long val = Long.parseLong(raw);
            return val > 0L ? val : -1L;
        } catch (Throwable ignored) {
            return -1L;
        }
    }

    private static double detectHardwareBatteryCapacityMah() {
        java.io.File root = new java.io.File("/sys/class/power_supply");
        java.io.File[] entries = root.isDirectory() ? root.listFiles() : null;
        if (entries == null) return -1.0;
        double bestMah = -1.0;
        for (java.io.File dir : entries) {
            if (dir == null || !dir.isDirectory()) continue;
            java.io.File typeFile = new java.io.File(dir, "type");
            try {
                if (!typeFile.isFile()) continue;
                String type = new String(java.nio.file.Files.readAllBytes(typeFile.toPath()),
                        java.nio.charset.StandardCharsets.US_ASCII).trim();
                if (!"Battery".equalsIgnoreCase(type)) continue;
            } catch (Throwable ignored) {
                continue;
            }
            long charge = readPositiveSysfsLong(new java.io.File(dir, "charge_full_design"));
            if (charge <= 0L) charge = readPositiveSysfsLong(new java.io.File(dir, "charge_full"));
            double mah = -1.0;
            if (charge >= 100_000L) {
                mah = Math.round(charge / 1000.0);
            } else if (charge > 1000L && charge <= 50_000L) {
                mah = (double) charge;
            } else {
                long energy = readPositiveSysfsLong(new java.io.File(dir, "energy_full_design"));
                if (energy <= 0L) energy = readPositiveSysfsLong(new java.io.File(dir, "energy_full"));
                if (energy >= 1_000_000L) {
                    long uv = readPositiveSysfsLong(new java.io.File(dir, "voltage_min_design"));
                    if (uv <= 0L) uv = readPositiveSysfsLong(new java.io.File(dir, "voltage_now"));
                    double volts = (uv >= 2_500_000L && uv <= 20_000_000L) ? (uv / 1_000_000.0) : 3.85;
                    mah = Math.round((energy / 1000.0) / volts);
                }
            }
            if (mah > 1000.0 && mah <= 50_000.0 && mah > bestMah) {
                bestMah = mah;
            }
        }
        return bestMah;
    }

    @SuppressWarnings("unchecked")
    private static void seedHardwarePowerProfile(ActivityThread thread) {
        try {
            double mah = detectHardwareBatteryCapacityMah();
            if (!(mah > 1000.0 && mah <= 50_000.0)) return;
            android.content.Context sysCtx = thread.getSystemContext();
            if (sysCtx == null) return;
            Class<?> ppClass = Class.forName("com.android.internal.os.PowerProfile");
            ppClass.getConstructor(android.content.Context.class).newInstance(sysCtx);
            Field mapField = ppClass.getDeclaredField("sPowerItemMap");
            mapField.setAccessible(true);
            Object rawMap = mapField.get(null);
            if (rawMap instanceof java.util.Map) {
                ((java.util.Map<String, Double>) rawMap).put("battery.capacity", Double.valueOf(mah));
            }
        } catch (Throwable ignored) {
        }
    }

    private static boolean isHostPrivateLibDir(String p) {
        if (p == null || p.isEmpty()) return true;
        return p.startsWith("/opt/saildroid") || p.startsWith("/home/art");
    }

    @SuppressWarnings("unchecked")
    private static void sanitizeJavaLibraryPath() {
        if ("org.saildroid.manager".equals(SdApkPackage.NAME)) return;
        final String[] stdDirs = {"/system/lib64", "/vendor/lib64", "/odm/lib64", "/product/lib64"};
        System.setProperty("java.library.path", "/system/lib64:/vendor/lib64:/odm/lib64:/product/lib64");
        try {
            ClassLoader sysLoader = ClassLoader.getSystemClassLoader();
            if (!(sysLoader instanceof dalvik.system.BaseDexClassLoader)) return;
            Field pathListField = dalvik.system.BaseDexClassLoader.class.getDeclaredField("pathList");
            pathListField.setAccessible(true);
            Object pathList = pathListField.get(sysLoader);
            if (pathList == null) return;
            Class<?> plClass = pathList.getClass();
            ArrayList<java.io.File> cleanSys = new ArrayList<java.io.File>(stdDirs.length);
            for (String d : stdDirs) cleanSys.add(new java.io.File(d));
            try {
                Field sysField = plClass.getDeclaredField("systemNativeLibraryDirectories");
                sysField.setAccessible(true);
                sysField.set(pathList, cleanSys);
            } catch (NoSuchFieldException ignored) {
            }
            try {
                Field natField = plClass.getDeclaredField("nativeLibraryDirectories");
                natField.setAccessible(true);
                Object rawNat = natField.get(pathList);
                if (rawNat instanceof java.util.List) {
                    ArrayList<java.io.File> filtered = new ArrayList<java.io.File>();
                    for (Object item : (java.util.List<?>) rawNat) {
                        if (item instanceof java.io.File && !isHostPrivateLibDir(((java.io.File) item).getPath())) {
                            filtered.add((java.io.File) item);
                        }
                    }
                    natField.set(pathList, filtered);
                }
            } catch (NoSuchFieldException ignored) {
            }
            try {
                Field elemField = plClass.getDeclaredField("nativeLibraryPathElements");
                elemField.setAccessible(true);
                Object rawElems = elemField.get(pathList);
                if (rawElems instanceof Object[]) {
                    Object[] arr = (Object[]) rawElems;
                    ArrayList<Object> kept = new ArrayList<Object>(arr.length);
                    Field pField = null;
                    for (Object el : arr) {
                        if (el == null) continue;
                        if (pField == null) {
                            pField = el.getClass().getDeclaredField("path");
                            pField.setAccessible(true);
                        }
                        Object fObj = pField.get(el);
                        String p = (fObj instanceof java.io.File) ? ((java.io.File) fObj).getPath() : null;
                        if (p == null || !isHostPrivateLibDir(p)) kept.add(el);
                    }
                    Object newArr = java.lang.reflect.Array.newInstance(arr.getClass().getComponentType(), kept.size());
                    for (int i = 0; i < kept.size(); i++) java.lang.reflect.Array.set(newArr, i, kept.get(i));
                    elemField.set(pathList, newArr);
                }
            } catch (Throwable ignored) {
            }
        } catch (Throwable ignored) {
        }
    }

    private static void installJavaPathSandbox() {
        if (javaPathSandboxInstalled) return;
        if ("org.saildroid.manager".equals(SdApkPackage.NAME)) return;
        if ("1".equals(System.getenv("SAILDROID_DISABLE_PATH_SANDBOX"))) return;
        try {
            libcore.io.Os delegate = libcore.io.Libcore.os;
            if (delegate == null) return;
            if (!(delegate instanceof PathSandboxOs)) {
                libcore.io.Libcore.os = new PathSandboxOs(delegate);
            }
            // Keep framework bootstrap on host I/O. Activate the native view
            // only here, under the same role and opt-out checks as the guard.
            nativePathView = SdBridge.enableJavaPathView();
            javaPathSandboxInstalled = true;
            System.err.println("SDRUNTIME=java_path_sandbox|package=" + SdApkPackage.NAME
                    + "|status=active|native_view=" + nativePathView);
        } catch (Throwable failure) {
            System.err.println("SDRUNTIME=java_path_sandbox_error|type=" + failure.getClass().getName());
        }
    }

    private static final long THAW_WATCHDOG_GRACE_MS = 15000L;
    private static void installThawWatchdogGuard() {
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            @Override
            public void uncaughtException(Thread thread, Throwable failure) {
                if (thread != null && "FinalizerWatchdogDaemon".equals(thread.getName())
                        && failure instanceof java.util.concurrent.TimeoutException) {
                    long lastThaw = 0L;
                    try { lastThaw = SdBridge.lastThawMonoMs(); } catch (LinkageError ignored) {}
                    long nowMs = System.nanoTime() / 1000000L;
                    if (lastThaw > 0L && nowMs >= lastThaw && (nowMs - lastThaw) < THAW_WATCHDOG_GRACE_MS) {
                        System.err.println("SDRUNTIME=watchdog_suppressed|reason=post-thaw|since_thaw_ms="
                                + (nowMs - lastThaw) + "|thread=" + thread.getName());
                        return;
                    }
                }
                if (previous != null) {
                    previous.uncaughtException(thread, failure);
                    return;
                }
                System.err.print("Exception in thread \"" + (thread != null ? thread.getName() : "unknown") + "\" ");
                if (failure != null) failure.printStackTrace(System.err);
                if ((Looper.getMainLooper() != null && thread == Looper.getMainLooper().getThread())
                        || (thread != null && "FinalizerWatchdogDaemon".equals(thread.getName()))) {
                    Runtime.getRuntime().halt(10);
                }
            }
        });
    }

    public static void main(String[] args){
        try{
            boolean serviceProcess=System.getProperty("saidroid.service")!=null||System.getProperty("saidroid.activity")!=null||System.getProperty("saidroid.provider")!=null||System.getProperty("saidroid.receiver")!=null;
            boolean headlessMain=!serviceProcess&&Boolean.getBoolean("saidroid.headless");
            boolean headlessBackground=(serviceProcess||headlessMain)&&System.getProperty("saidroid.activity")==null&&!SdInstrumentation.requested();
            SdStartup.phase("framework_start");initializeFramework(true,headlessBackground,true);SdStartup.phase("framework_ready");
            if(!headlessBackground)SdAudio.install();
            else SdAudio.installCore();
            SdServices.installAll();SdKeystoreService.installProvider();sanitizeJavaLibraryPath();Looper.prepareMainLooper();SdStartup.phase("services_ready");
            SdStartup.phase("apk_metadata_start");
            ApplicationInfo initialApp=SdApkPackage.applicationInfo();
            int targetSdk=initialApp.targetSdkVersion;
            if(targetSdk<1)throw new IllegalStateException("APK target SDK is invalid");
            // Android normally sets this during process/application binding.
            // Set it before loading any APK code: this setter updates both
            // libcore's Java state and ART's native hidden-API target policy.
            dalvik.system.VMRuntime.getRuntime().setTargetSdkVersion(targetSdk);
            if(dalvik.system.VMRuntime.getRuntime().getTargetSdkVersion()!=targetSdk)
                throw new IllegalStateException("ART target SDK did not match the real APK");
            System.err.println("SDRUNTIME=sdk_policy|target="+targetSdk+"|source=parsed-apk-manifest|before_apk_classloader=true");
            installJavaPathSandbox();
            boolean debuggable=(initialApp.flags&ApplicationInfo.FLAG_DEBUGGABLE)!=0;
            if(debuggable!=Boolean.getBoolean("saidroid.package.debuggable")||debuggable!=dalvik.system.VMRuntime.getRuntime().isJavaDebuggable())
                throw new SecurityException("Runtime debugging policy differs from actual APK manifest; refresh installed metadata");
            if((initialApp.flags&ApplicationInfo.FLAG_HARDWARE_ACCELERATED)==0)
                SdWindowHost.appOptedOutOfHardware();
            if(!headlessBackground&&SdWindowHost.hardware()){
                android.view.ThreadedRenderer.setIsolatedProcess(true);
                System.err.println("SDHWUI=enabled|pipeline=android-hwui-gles-wayland|cpu_readback=0");
            }else android.view.ThreadedRenderer.disable(true);
            SdStartup.phase("apk_metadata_ready");
            // Publish Android's actual process identity before the Wayland
            // surface maps, so Sailfish can merge its cold-start Cover too.
            android.os.Process.setArgV0(SdApkPackage.processName());
            // The registry boots in parallel with this VM; wait only before
            // the first private Binder use.
            if(SdKernelServices.enabled()){org.saildroid.host.HostApi.awaitBroker();SdStartup.phase("broker_ready");SdBridge.startBinderPool();}
            if(!serviceProcess&&!headlessMain&&!SdInstrumentation.requested()){SdWindowHost.install(System.getProperty("saidroid.window.library",System.getenv("ANDROID_ROOT")+"/lib/libsdwindow.so"));String desktopId=System.getenv("SAILDROID_DESKTOP_ID");SdWindowHost.start(SdApkPackage.NAME,desktopId!=null?desktopId:"saildroid-"+SdApkPackage.NAME);}
            else if((serviceProcess||headlessMain)&&!SdInstrumentation.requested()){SdWindowHost.installHeadless(System.getProperty("saidroid.window.library",System.getenv("ANDROID_ROOT")+"/lib/libsdwindow.so"));}
            try{org.saildroid.host.HostApi.releaseHeavy();}catch(LinkageError | RuntimeException ignored){}
            // This is an application process. systemMain() initializes Android's
            // system-process renderer and is not its application attach path.
            Constructor<ActivityThread> threadConstructor=ActivityThread.class.getDeclaredConstructor();threadConstructor.setAccessible(true);
            ActivityThread thread=threadConstructor.newInstance();
            Method attach=ActivityThread.class.getDeclaredMethod("attach",boolean.class,long.class);attach.setAccessible(true);attach.invoke(thread,false,0L);SdStartup.phase("thread_attached");
            // ActivityThread.main publishes this handler after attach. Framework
            // callbacks such as background SharedPreferences listener delivery
            // use it directly, before any Activity needs to be created.
            Method getHandler=ActivityThread.class.getDeclaredMethod("getHandler");getHandler.setAccessible(true);
            android.os.Handler mainHandler=(android.os.Handler)getHandler.invoke(thread);
            if(mainHandler.getLooper()!=Looper.getMainLooper())throw new IllegalStateException("Application handler must use the main Looper");
            Field sharedHandler=ActivityThread.class.getDeclaredField("sMainThreadHandler");sharedHandler.setAccessible(true);
            if(sharedHandler.get(null)==null)sharedHandler.set(null,mainHandler);
            System.err.println("SDRUNTIME=main_thread_handler_ready|looper=main|before_application_bind=true");
            System.err.println("SDRUNTIME=application_thread_attached");
            if(Boolean.getBoolean("saidroid.vmDiagnostics"))System.err.println("VM_CODE_MAPS_START\n"+new String(java.nio.file.Files.readAllBytes(java.nio.file.Paths.get("/proc/self/maps")),"UTF-8")+"VM_CODE_MAPS_END");
            Configuration hostConfiguration=SdActivityHost.displayConfiguration();
            android.util.DisplayMetrics metrics=new android.util.DisplayMetrics();metrics.setToDefaults();
            metrics.widthPixels=SdDisplayShim.WIDTH;metrics.heightPixels=SdDisplayShim.HEIGHT;metrics.densityDpi=SdDisplayShim.DENSITY;metrics.density=metrics.scaledDensity=SdDisplayShim.DENSITY/160f;metrics.xdpi=metrics.ydpi=SdDisplayShim.DENSITY;
            android.content.res.Resources.getSystem().updateConfiguration(hostConfiguration,metrics);
            seedHardwarePowerProfile(thread);
            ApplicationInfo app=SdApkPackage.applicationInfo();SdServices.bindApplication(app);
            SdPackageCommand.publish();
            registerJitProfileIfAvailable(app);
            android.app.LoadedApk loaded=thread.getPackageInfoNoCheck(app,CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO);
            SdBridge.addBionicLibraryPath(app.nativeLibraryDir);
            SdClassLoaderNamespaces.registerApplicationCodeCache(app);
            SdClassLoaderNamespaces.registerApplicationPrivateLibRoots(app);
            SdStartup.phase("apk_classloader_start");ClassLoader loader=loaded.getClassLoader();SdStartup.phase("apk_classloader_ready");
            // Preserve the actual loader ownership required by MMKV's JNI registration.
            SdStartup.phase("mmkv_start");
            preloadMmkv(app, loader);
            SdStartup.phase("mmkv_ready");
            preloadJ2V8(app, loader);
            Class<?> binding=Class.forName("android.app.ActivityThread$AppBindData");
            Constructor<?> constructor=binding.getDeclaredConstructor();constructor.setAccessible(true);Object data=constructor.newInstance();
            set(data,"appInfo",app);set(data,"info",loaded);set(data,"processName",SdApkPackage.processName());set(data,"compatInfo",CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO);
            set(data,"config",hostConfiguration);
            // Android 9 copies this binding value into the public Build.SERIAL
            // field. The component has no device-identifier service.
            set(data,"buildSerial",android.os.Build.UNKNOWN);
            ArrayList<ProviderInfo> providers=new ArrayList<ProviderInfo>();
            for(android.content.pm.PackageParser.Provider provider:SdApkPackage.parsed().providers){
                if(!SdComponentState.enabled(new android.content.ComponentName(SdApkPackage.NAME,provider.info.name),provider.info.enabled))continue;
                String process=SdApkPackage.providerProcess(provider.info);if(!process.equals(SdApkPackage.processName()))continue;
                ProviderInfo info=new ProviderInfo(provider.info);info.enabled=true;info.processName=process;info.applicationInfo=app;info.metaData=provider.metaData;providers.add(info);
            }
            set(data,"providers",providers);
            if(SdInstrumentation.requested())SdInstrumentation.bind(data);
            if(SdInstrumentation.requested())SdRuntimeControl.start();
            if(serviceProcess||headlessMain){if(!SdKernelServices.enabled())throw new IllegalStateException("Secondary service process requires private Binder");SdRuntimeControl.start();}
            if(SdKernelServices.enabled())SdServiceEndpoint.publish();
            Field core=ActivityThread.class.getDeclaredField("mCoreSettings");core.setAccessible(true);core.set(thread,new Bundle());
            boolean preQueueMainActivity=!serviceProcess&&!headlessMain&&!SdInstrumentation.requested();
            if(preQueueMainActivity){
                SdIntentRegistry.refreshIfStaleAsync();
                if(!SdExternalIntents.consumeEarlyCrossAppIntents()){
                    SdActivityHost.launchMainActivity(app.sourceDir);
                }
            }
            Method bind=ActivityThread.class.getDeclaredMethod("handleBindApplication",binding);bind.setAccessible(true);SdStartup.phase("application_bind_start");bind.invoke(thread,data);SdStartup.phase("application_bind_ready");
            SdWebViewProvider.installAfterApplicationBind();
            System.err.println("SDRUNTIME=application_ready|package="+app.packageName);
            if(serviceProcess||headlessMain){org.saildroid.host.HostApi.ready();System.err.println("SDRUNTIME=service_process_ready|process="+SdApkPackage.processName()+"|pid="+android.os.Process.myPid()+"|headless_main="+headlessMain);Looper.loop();return;}
            if(SdInstrumentation.requested()){org.saildroid.host.HostApi.ready();System.err.println("SDINSTRUMENTATION=running|target="+app.packageName);Looper.loop();return;}
            if(!preQueueMainActivity){
                SdIntentRegistry.refreshIfStaleAsync();
                if(!SdExternalIntents.consumeEarlyCrossAppIntents()){
                    SdActivityHost.launchMainActivity(app.sourceDir);
                }
            }
            System.err.println("SDRUNTIME=activity_queued|package="+app.packageName);
            final String capture=System.getProperty("saidroid.capture.path");
            if(capture!=null)new android.os.Handler(Looper.getMainLooper()).postDelayed(new Runnable(){public void run(){
                try{SdSurfaceStore.saveSnapshot(capture);System.err.println("SDCAPTURE=saved");}
                catch(Exception failure){System.err.println("SDCAPTURE=failed|type="+failure.getClass().getName());}
            }},1500);
            Looper.loop();
        }catch(Throwable failure){while(failure.getCause()!=null)failure=failure.getCause();failure.printStackTrace();
            /* 崩在框架里（例如测量阶段读到 null LayoutParams）时，栈里只有框架类名，
               定位不到是哪个子 View。halt(10) 之前把整棵 View 树打出来，这是唯一
               还没丢掉现场的时刻。2026-10-27 QQBrowserActivity 的 MarginLayoutParams NPE 就靠这个。 */
            try{SdViewDump.dump();}catch(Throwable ignored){}
            System.err.println("SDRUNTIME=failed|type="+failure.getClass().getName());Runtime.getRuntime().halt(10);}
    }
}

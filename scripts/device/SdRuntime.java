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
        SdWindowHost.install(System.getProperty("saidroid.window.library",System.getenv("ANDROID_ROOT")+"/lib/libsdwindow.so"));
        SdWindowHost.start(SdApkPackage.NAME,"org.saildroid.app.p"+packageHash());
        org.saildroid.host.HostApi.activateSelf();
    }

    private static String packageHash(){
        try{byte[] value=java.security.MessageDigest.getInstance("SHA-256").digest(SdApkPackage.NAME.getBytes("UTF-8"));StringBuilder out=new StringBuilder();for(int i=0;i<10;i++)out.append(String.format(java.util.Locale.US,"%02x",value[i]&255));return out.toString();}
        catch(Exception failure){throw new IllegalStateException(failure);}
    }

    private static void set(Object object,String name,Object value)throws Exception{Field field=object.getClass().getDeclaredField(name);field.setAccessible(true);field.set(object,value);}

    private static void preloadJ2V8(ApplicationInfo app, ClassLoader loader) {
        if (!"com.xingin.xhs".equals(app.packageName) || app.nativeLibraryDir == null ||
                !new java.io.File(app.nativeLibraryDir, "libj2v8.so").isFile()) return;
        try {
            Class<?> v8 = Class.forName("com.eclipsesource.v8.V8", false, loader);
            if (v8.getClassLoader() != loader) return;
            Method flags = v8.getDeclaredMethod("_setFlags", String.class);
            if (!java.lang.reflect.Modifier.isNative(flags.getModifiers())) return;
            // This app's J2V8 loader can mark the library as loaded after a failed
            // load. Give ART the bundled provider in the owner's namespace first.
            Method load = Runtime.class.getDeclaredMethod("loadLibrary0", ClassLoader.class, String.class);
            load.setAccessible(true);
            load.invoke(Runtime.getRuntime(), v8.getClassLoader(), "j2v8");
            System.err.println("SDAPP_NATIVE=ready|library=j2v8|owner=application-classloader");
        } catch (ReflectiveOperationException | LinkageError failure) {
            Throwable cause = failure.getCause() != null ? failure.getCause() : failure;
            System.err.println("SDAPP_NATIVE=unavailable|library=j2v8|error=" + cause);
        }
    }

    public static void initializeFramework(boolean application)throws Exception{
        initializeFramework(application,false,false);
    }

    private static void initializeFramework(boolean application,boolean deferUiBackends)throws Exception{
        initializeFramework(application,deferUiBackends,false);
    }

    private static void initializeFramework(boolean application,boolean deferUiBackends,boolean deferWebView)throws Exception{
        System.load(System.getProperty("saidroid.bridge.library","/home/art/lib/libsdbridge.so"));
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
            reg.invoke(null, profilePath, new String[]{app.sourceDir});
        } catch (Throwable ignored) {
        }
    }

    private static volatile boolean javaPathSandboxInstalled;

    private static void installJavaPathSandbox() {
        if (javaPathSandboxInstalled) return;
        if ("org.saildroid.manager".equals(SdApkPackage.NAME)) return;
        if ("1".equals(System.getenv("SAILDROID_DISABLE_PATH_SANDBOX"))) return;
        try {
            Class<?> libcoreClass = Class.forName("libcore.io.Libcore");
            Class<?> osInterface = Class.forName("libcore.io.Os");
            Field osField = libcoreClass.getField("os");
            final Object delegate = osField.get(null);
            if (delegate == null) return;
            Object guarded = java.lang.reflect.Proxy.newProxyInstance(
                    osInterface.getClassLoader(),
                    new Class<?>[]{osInterface},
                    new java.lang.reflect.InvocationHandler() {
                        @Override
                        public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
                            String name = method.getName();
                            if (args != null && args.length >= 1 && args[0] instanceof String) {
                                String p0 = (String) args[0];
                                if ("open".equals(name) && args.length >= 2 && args[1] instanceof Integer) {
                                    int flags = ((Integer) args[1]).intValue();
                                    int acc = flags & android.system.OsConstants.O_ACCMODE;
                                    boolean write = acc == android.system.OsConstants.O_WRONLY
                                            || acc == android.system.OsConstants.O_RDWR
                                            || (flags & (android.system.OsConstants.O_CREAT
                                            | android.system.OsConstants.O_TRUNC
                                            | android.system.OsConstants.O_APPEND)) != 0;
                                    if (!SdBridge.isPathSandboxAllowed(p0, write)) {
                                        throw new android.system.ErrnoException("open", android.system.OsConstants.EACCES);
                                    }
                                } else if ("access".equals(name) && args.length >= 2 && args[1] instanceof Integer) {
                                    boolean write = (((Integer) args[1]).intValue() & android.system.OsConstants.W_OK) != 0;
                                    if (!SdBridge.isPathSandboxAllowed(p0, write)) {
                                        throw new android.system.ErrnoException("access", android.system.OsConstants.EACCES);
                                    }
                                } else if ("rename".equals(name) && args.length >= 2 && args[1] instanceof String) {
                                    if (!SdBridge.isPathSandboxAllowed(p0, true)
                                            || !SdBridge.isPathSandboxAllowed((String) args[1], true)) {
                                        throw new android.system.ErrnoException("rename", android.system.OsConstants.EACCES);
                                    }
                                } else if ("symlink".equals(name) && args.length >= 2 && args[1] instanceof String) {
                                    if (!SdBridge.isPathSandboxAllowed((String) args[1], true)) {
                                        throw new android.system.ErrnoException("symlink", android.system.OsConstants.EACCES);
                                    }
                                } else if ("remove".equals(name) || "mkdir".equals(name)
                                        || "chmod".equals(name) || "chown".equals(name) || "lchown".equals(name)
                                        || "setxattr".equals(name) || "removexattr".equals(name)) {
                                    if (!SdBridge.isPathSandboxAllowed(p0, true)) {
                                        throw new android.system.ErrnoException(name, android.system.OsConstants.EACCES);
                                    }
                                } else if ("stat".equals(name) || "lstat".equals(name) || "readlink".equals(name)
                                        || "statvfs".equals(name) || "getxattr".equals(name) || "listxattr".equals(name)
                                        || "execv".equals(name) || "execve".equals(name)) {
                                    if (!SdBridge.isPathSandboxAllowed(p0, false)) {
                                        throw new android.system.ErrnoException(name, android.system.OsConstants.EACCES);
                                    }
                                }
                            }
                            try {
                                return method.invoke(delegate, args);
                            } catch (java.lang.reflect.InvocationTargetException ite) {
                                throw ite.getTargetException();
                            }
                        }
                    });
            osField.set(null, guarded);
            javaPathSandboxInstalled = true;
            System.err.println("SDRUNTIME=java_path_sandbox|package=" + SdApkPackage.NAME + "|status=active");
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
            boolean headlessBackground=serviceProcess&&System.getProperty("saidroid.activity")==null&&!SdInstrumentation.requested();
            SdStartup.phase("framework_start");initializeFramework(true,headlessBackground,true);SdStartup.phase("framework_ready");
            if(!headlessBackground)SdAudio.install();
            else SdAudio.installCore();
            SdServices.installAll();Looper.prepareMainLooper();SdStartup.phase("services_ready");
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
            if(!serviceProcess&&!SdInstrumentation.requested()){SdWindowHost.install(System.getProperty("saidroid.window.library",System.getenv("ANDROID_ROOT")+"/lib/libsdwindow.so"));String desktopId=System.getenv("SAILDROID_DESKTOP_ID");SdWindowHost.start(SdApkPackage.NAME,desktopId!=null?desktopId:"saildroid-"+SdApkPackage.NAME);}
            else if(serviceProcess&&!SdInstrumentation.requested()){SdWindowHost.installHeadless(System.getProperty("saidroid.window.library",System.getenv("ANDROID_ROOT")+"/lib/libsdwindow.so"));}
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
            ApplicationInfo app=SdApkPackage.applicationInfo();SdServices.bindApplication(app);
            registerJitProfileIfAvailable(app);
            android.app.LoadedApk loaded=thread.getPackageInfoNoCheck(app,CompatibilityInfo.DEFAULT_COMPATIBILITY_INFO);
            SdBridge.addBionicLibraryPath(app.nativeLibraryDir);
            SdClassLoaderNamespaces.registerApplicationCodeCache(app);
            SdClassLoaderNamespaces.registerApplicationPrivateLibRoots(app);
            SdStartup.phase("apk_classloader_start");ClassLoader loader=loaded.getClassLoader();SdStartup.phase("apk_classloader_ready");
            // Preserve the actual loader ownership required by MMKV's JNI registration.
            SdStartup.phase("mmkv_start");
            if(new java.io.File(app.nativeLibraryDir,"libmmkv.so").isFile()){
                Class<?> mmkv=Class.forName("com.tencent.mmkv.MMKV",false,loader);
                Method load=Runtime.class.getDeclaredMethod("loadLibrary0",ClassLoader.class,String.class);load.setAccessible(true);
                load.invoke(Runtime.getRuntime(),mmkv.getClassLoader(),"mmkv");
            }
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
            if(serviceProcess){if(!SdKernelServices.enabled())throw new IllegalStateException("Secondary service process requires private Binder");SdRuntimeControl.start();}
            if(SdKernelServices.enabled())SdServiceEndpoint.publish();
            Field core=ActivityThread.class.getDeclaredField("mCoreSettings");core.setAccessible(true);core.set(thread,new Bundle());
            Method bind=ActivityThread.class.getDeclaredMethod("handleBindApplication",binding);bind.setAccessible(true);SdStartup.phase("application_bind_start");bind.invoke(thread,data);SdStartup.phase("application_bind_ready");
            SdWebViewProvider.installAfterApplicationBind();
            System.err.println("SDRUNTIME=application_ready|package="+app.packageName);
            if(serviceProcess){org.saildroid.host.HostApi.ready();System.err.println("SDRUNTIME=service_process_ready|process="+SdApkPackage.processName()+"|pid="+android.os.Process.myPid());Looper.loop();return;}
            if(SdInstrumentation.requested()){org.saildroid.host.HostApi.ready();System.err.println("SDINSTRUMENTATION=running|target="+app.packageName);Looper.loop();return;}
            SdActivityHost.launchMainActivity(app.sourceDir);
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

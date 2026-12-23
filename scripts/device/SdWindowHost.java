import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import dalvik.annotation.optimization.FastNative;

/** Process-owned Wayland host. Shell events never wait for Android lifecycle work. */
public final class SdWindowHost {
    private static Handler main;
    private static volatile boolean installed;
    private static volatile boolean hardwareInitialized;
    private static volatile boolean started;
    private static boolean pendingSbValid, pendingSbVisible, pendingSbLightIcons;
    private static int pendingSbWidth, pendingSbHeight, pendingSbBgColor;
    private static float pendingSbDim;
    private static java.lang.ref.WeakReference<android.view.View> pendingSbRoot;
    private static volatile long focusSerial;
    private static volatile boolean focused;
    private static final int VISIBILITY_UNKNOWN = -1;
    private static volatile long visibilitySerial;
    private static volatile int latestVisibility = VISIBILITY_UNKNOWN;
    private static final int INPUT_POOL_SIZE = 64;
    private static final Object INPUT_POOL_LOCK = new Object();
    private static final InputTask[] INPUT_POOL = new InputTask[INPUT_POOL_SIZE];
    private static int inputPoolCount;

    private static final class InputTask implements Runnable {
        int action, id;
        float x, y;
        long timestamp;
        @Override public void run() {
            int a = action, pointer = id;
            float px = x, py = y;
            long ts = timestamp;
            synchronized (INPUT_POOL_LOCK) {
                if (inputPoolCount < INPUT_POOL_SIZE) {
                    INPUT_POOL[inputPoolCount++] = this;
                }
            }
            boolean trace = (a == 0 || a == 1) && activityTimingEnabled();
            if (trace) inputPhase("looper_begin", a, pointer);
            try {
                SdWindowSession.input(a, pointer, px, py, ts);
            } finally {
                if (trace) inputPhase("looper_end", a, pointer);
            }
        }
    }

    private static native void nativeInstall();
    @FastNative
    private static native boolean nativeActivityTimingEnabled();
    static boolean activityTimingEnabled() {
        return installed && nativeActivityTimingEnabled();
    }
    private static void inputPhase(String phase, int action, int pointer) {
        SdRuntimeDiagnostics.write("SDINPUT_PHASE=" + phase + "|action=" + (action == 0 ? "down" : "up")
                + "|id=" + pointer + "|time_ns=" + System.nanoTime());
    }
    private static native boolean nativeStart(String title,String appId,int width,int height);
    private static native void nativeRequestFrame();
    private static native void nativePresent(int[] pixels,int width,int height);
    private static native void nativeStop();
    private static native long nativeCoverFrame(int[] pixels,int width,int height);
    private static native void nativeCoverLifecycleComplete(long generation);
    private static native void nativeCoverCancel();
    private static native long nativeCoverRestoreRetained();
    private static native void nativeCoverClearRetained();
    private static native void nativeMarkAppWindow(int id);
    private static native int[] nativeCoverSubsurfaces();
    private static native int[] nativeCoverCaptureLayer(int id,int maxW,int maxH,int[] outDims);
    private static native void nativeCoverCaptureEnd();
    private static native boolean nativeMoveTaskToBack();
    private static native void nativeUnmapIdle();
    private static native void nativeDeferStartupBackdrop(boolean defer);
    private static native void nativeSetWindowCategory(String category);
    private static volatile String windowCategory = "";
    private static native boolean nativeSetEmbeddedMode(boolean enabled, String socketPath);
    private static native boolean nativeIsEmbeddedMode();
    private static native void nativeRaiseEmbedded();
    private static native void nativeSetEmbeddedAbove(boolean above);
    private static native boolean nativeIsEmbeddedActive();
    private static native int nativePackCoverFd(int[] pixels);
    private static native int[] nativeUnpackCoverFd(int fd, int count);
    private static volatile boolean pendingEmbedded;
    private static volatile String pendingEmbeddedSocket;
    private static volatile boolean embeddedMode;
    private static native void nativeSetDimLayer(int belowZ, float dimAmount);
    private static native void nativeSetOrientation(int rotation);
    private static native void nativeUpdateBackIndicator(int side, int y, float progress, boolean armed);
    private static native boolean nativeUpdateStatusBar(boolean visible, int[] pixels, int width, int height);
    @FastNative
    private static native int nativeClientHeight();
    private static native void nativeHardwareInitialize();
    public static native long nativeHardwareRetain(long pointer);
    public static native void nativeHardwareZ(long pointer,int z);
    public static native void nativeHardwareLayout(long pointer,int x,int y,int width,int height,boolean visible);
    private static boolean hardwareSelected="1".equals(System.getenv("SAILDROID_HWUI"));
    private static native void nativeSelectHardware(boolean enabled);
    private static native int nativeVulkanApiVersion();
    private static native int nativeVulkanLevel();
    private static volatile int cachedVulkanVersion=-1;
    private static volatile int cachedVulkanLevel=-2;
    public static boolean hardware(){return hardwareSelected;}
    public static int vulkanApiVersion(){
        if(!installed||!hardwareSelected)return 0;
        int v=cachedVulkanVersion;
        if(v<0){
            try{v=nativeVulkanApiVersion();}catch(Throwable ignored){v=0;}
            if(v<0)v=0;
            cachedVulkanVersion=v;
        }
        return v;
    }
    public static int vulkanHardwareLevel(){
        if(!installed||!hardwareSelected)return -1;
        int l=cachedVulkanLevel;
        if(l<-1){
            try{l=nativeVulkanLevel();}catch(Throwable ignored){l=-1;}
            if(l<-1)l=-1;
            cachedVulkanLevel=l;
        }
        return l;
    }
    public static boolean vulkanAvailable(){return vulkanApiVersion()>=0x400000;}
    public static void appOptedOutOfHardware(){
        if(installed)throw new IllegalStateException("Window backend has already been selected");
        if(hardwareSelected)System.err.println("SDHWUI=app_opt_out|selected=software-wayland");
        hardwareSelected=false;
    }
    public static native long nativeHardwareSurface(int id,int width,int height);
    public static native void nativeHardwareRelease(long pointer);
    public static synchronized void installHeadless(String library) {
        if(installed)return;
        System.load(library);
        nativeSelectHardware(false);
        nativeInstall();
        installed=true;
    }
    public static synchronized void install(String library) {
        if(!installed) {
            System.load(library);
            nativeSelectHardware(hardwareSelected);
            nativeInstall();
            installed=true;
        } else {
            nativeSelectHardware(hardwareSelected);
        }
        if(!started) {
            try {
                if(pendingEmbedded) {
                    boolean applied = nativeSetEmbeddedMode(true, pendingEmbeddedSocket);
                    embeddedMode = applied || nativeIsEmbeddedMode();
                } else {
                    embeddedMode = nativeIsEmbeddedMode();
                }
            } catch (UnsatisfiedLinkError ignored) {
                embeddedMode = false;
            }
        }
        if(hardware() && !hardwareInitialized) {
            nativeHardwareInitialize();
            // Restore BufferQueue Surface natives after the window replacements.
            SdTexture.install();
            SdCamera.install();
            SdSurfaceViews.install();
            hardwareInitialized=true;
        }
    }
    public static synchronized void start(String title,String appId) {
        start(title, appId, false);
    }
    public static synchronized void setWindowCategory(String category){
        windowCategory = category == null ? "" : category;
        if(installed){
            try{nativeSetWindowCategory(windowCategory);}catch(UnsatisfiedLinkError ignored){}
        }
    }
    public static boolean isDialogWindow(){return "dialog".equals(windowCategory);}
    public static synchronized boolean setEmbeddedMode(boolean enabled){
        return setEmbeddedMode(enabled, null);
    }
    public static synchronized boolean setEmbeddedMode(boolean enabled, String socketPath){
        pendingEmbedded = enabled;
        pendingEmbeddedSocket = socketPath;
        if(installed){
            try{
                boolean applied = nativeSetEmbeddedMode(enabled, socketPath);
                embeddedMode = applied ? enabled : nativeIsEmbeddedMode();
                return applied;
            }catch(UnsatisfiedLinkError ignored){
                embeddedMode = false;
                return !enabled;
            }
        }
        embeddedMode = enabled;
        return true;
    }
    public static boolean isEmbedded(){return embeddedMode;}
    public static void raiseEmbedded(){
        if(!started||!embeddedMode)return;
        try{nativeRaiseEmbedded();}catch(UnsatisfiedLinkError ignored){}
    }
    public static void setEmbeddedAbove(boolean above){
        if(!started)return;
        try{nativeSetEmbeddedAbove(above);}catch(UnsatisfiedLinkError ignored){}
    }
    public static boolean isEmbeddedActive(){
        if(!started)return false;
        try{return nativeIsEmbeddedActive();}catch(UnsatisfiedLinkError ignored){return false;}
    }
    static int packCoverFd(int[] pixels){
        if(!installed||pixels==null)return -1;
        try{return nativePackCoverFd(pixels);}catch(UnsatisfiedLinkError ignored){return -1;}
    }
    static int[] unpackCoverFd(int fd, int count){
        if(!installed||fd<0||count<1)return null;
        try{return nativeUnpackCoverFd(fd, count);}catch(UnsatisfiedLinkError ignored){return null;}
    }
    public static synchronized void start(String title,String appId,boolean deferStartupBackdrop) {
        if(started)return;
        if(!installed)throw new IllegalStateException("Window native backend is not installed");
        if(!windowCategory.isEmpty()){
            try{nativeSetWindowCategory(windowCategory);}catch(UnsatisfiedLinkError ignored){}
        }
        if(deferStartupBackdrop){
            try{nativeDeferStartupBackdrop(true);}catch(UnsatisfiedLinkError ignored){}
        }
        android.text.Hyphenator.init();
        main=new Handler(Looper.getMainLooper());
        int width=SdDisplayShim.dimension("SAILDROID_DISPLAY_WIDTH",0);
        int height=SdDisplayShim.dimension("SAILDROID_DISPLAY_HEIGHT",0);
        if(!nativeStart(title,appId,width,height)) {
            throw new IllegalStateException("Wayland window could not be created");
        }
        try{embeddedMode=nativeIsEmbeddedMode();}catch(UnsatisfiedLinkError ignored){}
        started=true;
        SdDisplayShim.configureFromHost();
        if (pendingSbValid) {
            pendingSbValid = false;
            android.view.View root = pendingSbRoot != null ? pendingSbRoot.get() : null;
            pendingSbRoot = null;
            SdStatusBar.update(pendingSbVisible, pendingSbWidth, pendingSbHeight,
                    pendingSbLightIcons, pendingSbBgColor, root, pendingSbDim);
        }
    }
    public static final int TIMING_T2_UI_DISPATCH = 2;
    public static final int TIMING_T3_DRAW_END = 3;
    public static boolean timingEnabled(){
        if(!started)return false;
        try{return nativeTimingEnabled();}catch(UnsatisfiedLinkError ignored){return false;}
    }
    public static long currentTimingFrameId(){
        if(!started)return 0L;
        try{return nativeTimingFrameId();}catch(UnsatisfiedLinkError ignored){return 0L;}
    }
    public static void recordTimingStage(int stage, long frameId, long aux0, long aux1){
        if(!started)return;
        try{nativeRecordTimingStage(stage, frameId, aux0, aux1);}catch(UnsatisfiedLinkError ignored){}
    }
    private static native boolean nativeTimingEnabled();
    private static native long nativeTimingFrameId();
    private static native void nativeRecordTimingStage(int stage, long frameId, long aux0, long aux1);
    public static final int WEBVIEW_CAP_DMABUF     = 1 << 0;
    public static final int WEBVIEW_CAP_WLPROXY    = 1 << 1;
    public static final int WEBVIEW_CAP_SYNCOBJ    = 1 << 2;
    public static final int WEBVIEW_CAP_VIEWPORTER = 1 << 3;
    public static String webViewTransportSocket(){
        if(!started)return null;
        try{return nativeWebViewTransportSocket();}catch(UnsatisfiedLinkError ignored){return null;}
    }
    public static String webViewProxySocket(){
        if(!started)return null;
        try{return nativeWebViewProxySocket();}catch(UnsatisfiedLinkError ignored){return null;}
    }
    public static int webViewCapabilities(){
        if(!started)return 0;
        try{return nativeWebViewCapabilities();}catch(UnsatisfiedLinkError ignored){return 0;}
    }
    public static void setWebViewLayout(int viewId, int x, int y, int width, int height, boolean visible){
        if(!started)return;
        try{nativeWebViewSetLayout(viewId, x, y, width, height, visible);}catch(UnsatisfiedLinkError ignored){}
    }
    public static void removeWebView(int viewId){
        if(!started)return;
        try{nativeWebViewRemove(viewId);}catch(UnsatisfiedLinkError ignored){}
    }
    private static native String nativeWebViewTransportSocket();
    private static native String nativeWebViewProxySocket();
    private static native int nativeWebViewCapabilities();
    private static native void nativeWebViewSetLayout(int viewId, int x, int y, int width, int height, boolean visible);
    private static native void nativeWebViewRemove(int viewId);
    public static void requestFrame(){if(!started)throw new IllegalStateException("Wayland host is not running");nativeRequestFrame();}
    public static boolean isStarted(){return started;}
    public static int clientHeight(){return started?nativeClientHeight():SdDisplayShim.HEIGHT;}
    public static void present(int[] pixels){if(!started)throw new IllegalStateException("Wayland host is not running");nativePresent(pixels,SdDisplayShim.WIDTH,SdDisplayShim.HEIGHT);}
    /** Direct path: a ByteBuffer over the spare wl_shm buffer, or null when the
        direct copy is off or both buffers are busy. */
    public static java.nio.ByteBuffer directAcquire(){if(!started)throw new IllegalStateException("Wayland host is not running");return nativeDirectAcquire();}
    public static boolean directCommit(){if(!started)return false;return nativeDirectCommit();}
    private static native java.nio.ByteBuffer nativeDirectAcquire();
    private static native boolean nativeDirectCommit();
    public static void stop(){if(started){nativeStop();started=false;}}
    public static boolean moveTaskToBack(){return started&&nativeMoveTaskToBack();}
    public static void unmapIdle(){
        if(!started)return;
        try{nativeUnmapIdle();}catch(UnsatisfiedLinkError ignored){nativeMoveTaskToBack();}
    }
    static void setDimLayer(int belowZ, float dimAmount){
        if(!installed||!hardware())return;
        try{nativeSetDimLayer(belowZ, dimAmount);}catch(UnsatisfiedLinkError ignored){}
    }
    static SdCoverSnapshot.Frame captureCover(){
        return captureCover(false);
    }
    static SdCoverSnapshot.Frame captureCover(boolean transparent){
        if(!started||!hardware())return null;
        return SdCoverSnapshot.capture(transparent);
    }
    static long commitCover(SdCoverSnapshot.Frame cover){
        if(cover==null||!started||!hardware())return -1;
        return nativeCoverFrame(cover.pixels,cover.width,cover.height);
    }
    static void completeCoverLifecycle(long generation){
        if(generation>=0&&started&&hardware())nativeCoverLifecycleComplete(generation);
    }
    static void cancelCover(){
        if(started&&hardware())nativeCoverCancel();
    }
    static long restoreRetainedCover(){
        if(!started||!hardware())return -1;
        try{return nativeCoverRestoreRetained();}catch(UnsatisfiedLinkError ignored){return -1;}
    }
    static void clearRetainedCover(){
        if(!started||!hardware())return;
        try{nativeCoverClearRetained();}catch(UnsatisfiedLinkError ignored){}
    }
    static void markAppWindow(long id){
        if(!installed||!hardware()||id<=0||id>Integer.MAX_VALUE)return;
        try{nativeMarkAppWindow((int)id);}catch(UnsatisfiedLinkError ignored){}
    }
    static int[] coverSubsurfaces(){
        if(!started||!hardware())return null;
        try{return nativeCoverSubsurfaces();}catch(UnsatisfiedLinkError ignored){return null;}
    }
    static int[] captureCoverLayer(int id,int maxW,int maxH,int[] outDims){
        if(!started||!hardware()||id<=0)return null;
        try{return nativeCoverCaptureLayer(id,maxW,maxH,outDims);}catch(UnsatisfiedLinkError ignored){return null;}
    }
    static void coverCaptureEnd(){
        if(!started||!hardware())return;
        try{nativeCoverCaptureEnd();}catch(UnsatisfiedLinkError ignored){}
    }
    static void setOrientation(int rotation){
        if(!installed)return;
        try{nativeSetOrientation(rotation);}catch(UnsatisfiedLinkError ignored){}
    }
    static void updateBackIndicator(int side, int y, float progress, boolean armed){
        if(!started||!installed)return;
        try{nativeUpdateBackIndicator(side,y,progress,armed);}catch(UnsatisfiedLinkError ignored){}
    }
    static void updateStatusBar(boolean visible, int width, int height, boolean lightIcons, int bgColor){
        updateStatusBar(visible, width, height, lightIcons, bgColor, null, 0.0f);
    }
    static void updateStatusBar(boolean visible, int width, int height, boolean lightIcons, int bgColor,
                                android.view.View controllerRoot, float dimAbove){
        if(!started||!installed){
            synchronized(SdWindowHost.class){
                if(!started||!installed){
                    pendingSbValid=true;
                    pendingSbVisible=visible;
                    pendingSbWidth=width;
                    pendingSbHeight=height;
                    pendingSbLightIcons=lightIcons;
                    pendingSbBgColor=bgColor;
                    pendingSbDim=dimAbove;
                    pendingSbRoot=controllerRoot!=null?new java.lang.ref.WeakReference<android.view.View>(controllerRoot):null;
                    return;
                }
            }
        }
        SdStatusBar.update(visible, width, height, lightIcons, bgColor, controllerRoot, dimAbove);
    }
    static boolean commitStatusBar(boolean visible, int[] pixels, int width, int height){
        if(!started||!installed)return false;
        try{return nativeUpdateStatusBar(visible, pixels, width, height);}catch(UnsatisfiedLinkError ignored){return false;}
    }
    private static void postEvent(Runnable callback){Message event=Message.obtain(main,callback);event.setAsynchronous(true);main.sendMessage(event);}
    private static void onNativeFrame(long timestamp){SdDisplayFrames.onFrame(timestamp);}
    private static void onNativeInput(int action,int id,float x,float y,long timestamp){
        InputTask task;
        synchronized (INPUT_POOL_LOCK) {
            task = inputPoolCount > 0 ? INPUT_POOL[--inputPoolCount] : null;
        }
        if (task == null) task = new InputTask();
        task.action = action;
        task.id = id;
        task.x = x;
        task.y = y;
        task.timestamp = timestamp;
        postEvent(task);
    }
    private static void onNativeFocus(final boolean value){
        focused=value;final long serial=++focusSerial;
        postEvent(new Runnable(){@Override public void run(){if(serial==focusSerial)SdWindowSession.focus(focused);}});
    }
    private static void onNativeVisibility(final int value){
        latestVisibility=value;final long serial=++visibilitySerial;
        postEvent(new Runnable(){@Override public void run(){if(serial==visibilitySerial)SdWindowSession.visibility(latestVisibility);}});
    }
    private static boolean onNativeOpenUri(final String value){
        if(!"org.saildroid.manager".equals(SdApkPackage.NAME))return false;
        final android.net.Uri uri=android.net.Uri.parse(value);
        if(!"file".equals(uri.getScheme())||uri.getAuthority()!=null&&!uri.getAuthority().isEmpty())return false;
        postEvent(new Runnable(){public void run(){SdActivityHost.openInstallerFile(uri);}});return true;
    }
    private static void onNativeClosed(){if(main!=null)postEvent(new Runnable(){@Override public void run(){
        System.err.println("SDWINDOW=closed");SdActivityHost.closeTask();
    }});}
    private static void onNativeActivated(){if(main!=null)postEvent(new Runnable(){@Override public void run(){
        SdActivityHost.onHostActivated();
    }});}
    private static void onNativeResize(final int w,final int h){if(main!=null)postEvent(new Runnable(){@Override public void run(){
        SdDisplayShim.resizeFromHost(w,h);
    }});}
}

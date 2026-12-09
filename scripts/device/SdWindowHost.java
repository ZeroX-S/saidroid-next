import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import dalvik.annotation.optimization.FastNative;

/** Process-owned Wayland host. Shell events never wait for Android lifecycle work. */
public final class SdWindowHost {
    private static Handler main;
    private static volatile boolean installed;
    private static volatile boolean hardwareInitialized;
    private static boolean started;
    private static volatile long focusSerial;
    private static volatile boolean focused;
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
    private static native void nativeMarkAppWindow(int id);
    private static native int[] nativeCoverSubsurfaces();
    private static native int[] nativeCoverCaptureLayer(int id,int maxW,int maxH,int[] outDims);
    private static native void nativeCoverCaptureEnd();
    private static native boolean nativeMoveTaskToBack();
    private static native void nativeSetOrientation(int rotation);
    private static native void nativeUpdateBackIndicator(int side, int y, float progress, boolean armed);
    @FastNative
    private static native int nativeClientHeight();
    private static native void nativeHardwareInitialize();
    public static native long nativeHardwareRetain(long pointer);
    public static native void nativeHardwareZ(long pointer,int z);
    public static native void nativeHardwareLayout(long pointer,int x,int y,int width,int height,boolean visible);
    private static boolean hardwareSelected="1".equals(System.getenv("SAILDROID_HWUI"));
    private static native void nativeSelectHardware(boolean enabled);
    public static boolean hardware(){return hardwareSelected;}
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
        if(started)return;
        if(!installed)throw new IllegalStateException("Window native backend is not installed");
        android.text.Hyphenator.init();
        main=new Handler(Looper.getMainLooper());
        int width=SdDisplayShim.dimension("SAILDROID_DISPLAY_WIDTH",0);
        int height=SdDisplayShim.dimension("SAILDROID_DISPLAY_HEIGHT",0);
        if(!nativeStart(title,appId,width,height)) {
            throw new IllegalStateException("Wayland window could not be created");
        }
        started=true;
        SdDisplayShim.configureFromHost();
    }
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
    static SdCoverSnapshot.Frame captureCover(){
        if(!started||!hardware())return null;
        return SdCoverSnapshot.capture();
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
    private static void onNativeVisibility(final int value){postEvent(new Runnable(){public void run(){SdWindowSession.visibility(value);}});}
    private static boolean onNativeOpenUri(final String value){
        if(!"org.saildroid.manager".equals(SdApkPackage.NAME))return false;
        final android.net.Uri uri=android.net.Uri.parse(value);
        if(!"file".equals(uri.getScheme())||uri.getAuthority()!=null&&!uri.getAuthority().isEmpty())return false;
        postEvent(new Runnable(){public void run(){SdActivityHost.openInstallerFile(uri);}});return true;
    }
    private static void onNativeClosed(){if(main!=null)postEvent(new Runnable(){@Override public void run(){
        System.err.println("SDWINDOW=closed");SdActivityHost.closeTask();
    }});}
}

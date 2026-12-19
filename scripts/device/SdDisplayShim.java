import android.hardware.display.DisplayManagerGlobal;
import android.hardware.display.IDisplayManager;
import android.hardware.display.IDisplayManagerCallback;
import android.view.DisplayInfo;
import android.os.Binder;
import android.os.IBinder;
import java.lang.reflect.*;
import java.util.*;

/** API 28 display service for the actual process-owned Wayland output. */
public final class SdDisplayShim {
    public static volatile int WIDTH=dimension("SAILDROID_DISPLAY_WIDTH",1080);
    public static volatile int HEIGHT=dimension("SAILDROID_DISPLAY_HEIGHT",2160);
    public static volatile int PHYS_WIDTH=WIDTH;
    public static volatile int PHYS_HEIGHT=HEIGHT;
    public static volatile int ROTATION=android.view.Surface.ROTATION_0;
    public static volatile float REFRESH_RATE=refreshRate("SAILDROID_DISPLAY_REFRESH_HZ",60.0f);
    public static volatile int DENSITY=density("SAILDROID_DISPLAY_DENSITY",420);
    public static final int DISPLAY_ID=0;
    private SdDisplayShim(){}
    public static boolean isLandscape() {
        return ROTATION == android.view.Surface.ROTATION_90
                || ROTATION == android.view.Surface.ROTATION_270;
    }
    static int density(String name, int fallback) {
        String value = System.getenv(name);
        if (value == null || value.isEmpty()) return fallback;
        try {
            int dpi = Integer.parseInt(value);
            if (dpi >= 120 && dpi <= 640) return dpi;
        } catch (NumberFormatException ignored) {}
        return fallback;
    }
    static int dimension(String name, int fallback) {
        String value = System.getenv(name);
        if (value == null) return fallback;
        int pixels = Integer.parseInt(value);
        if (pixels <= 0) throw new IllegalArgumentException("Invalid display dimension: " + name);
        return pixels;
    }
    static float refreshRate(String name, float fallback) {
        String value = System.getenv(name);
        if (value == null || value.isEmpty()) return fallback;
        try {
            float hz = Float.parseFloat(value);
            if (Float.isFinite(hz) && hz >= 30.0f && hz <= 240.0f) return hz;
        } catch (NumberFormatException ignored) {}
        return fallback;
    }
    public static void configureFromHost() {
        int physW = dimension("SAILDROID_DISPLAY_WIDTH", PHYS_WIDTH);
        int physH = dimension("SAILDROID_DISPLAY_HEIGHT", PHYS_HEIGHT);
        int dpi = density("SAILDROID_DISPLAY_DENSITY", DENSITY);
        float hz = refreshRate("SAILDROID_DISPLAY_REFRESH_HZ", REFRESH_RATE);
        boolean land = isLandscape();
        int width = land ? physH : physW;
        int height = land ? physW : physH;
        if (physW == PHYS_WIDTH && physH == PHYS_HEIGHT && width == WIDTH && height == HEIGHT && hz == REFRESH_RATE && dpi == DENSITY) return;
        PHYS_WIDTH = physW;
        PHYS_HEIGHT = physH;
        WIDTH = width;
        HEIGHT = height;
        DENSITY = dpi;
        REFRESH_RATE = hz;
        local.displayChanged();
        android.app.ActivityThread thread = android.app.ActivityThread.currentActivityThread();
        if (thread != null) {
            try {
                SdActivityHost.applyDisplayConfiguration(thread);
            } catch (Exception failure) {
                throw new IllegalStateException("Display configuration failed", failure);
            }
        }
    }
    public static void resizeFromHost(int physW, int physH) {
        if (physW <= 0 || physH <= 0) return;
        boolean land = isLandscape();
        int width = land ? physH : physW;
        int height = land ? physW : physH;
        if (physW == PHYS_WIDTH && physH == PHYS_HEIGHT && width == WIDTH && height == HEIGHT) return;
        PHYS_WIDTH = physW;
        PHYS_HEIGHT = physH;
        WIDTH = width;
        HEIGHT = height;
        local.displayChanged();
        android.app.ActivityThread thread = android.app.ActivityThread.currentActivityThread();
        if (thread != null) {
            try {
                SdActivityHost.applyDisplayConfiguration(thread);
            } catch (Exception failure) {
                System.err.println("SDDISPLAY=resize_config_failed|error=" + failure.getClass().getSimpleName());
            }
        }
        SdWindowSession.onDisplayRotationChanged();
        System.err.println("SDDISPLAY=resized|logical=" + WIDTH + "x" + HEIGHT
                + "|physical=" + PHYS_WIDTH + "x" + PHYS_HEIGHT);
    }
    public static synchronized boolean setRotation(int rotation) {
        int normalized = (rotation == android.view.Surface.ROTATION_90
                || rotation == android.view.Surface.ROTATION_270)
                ? rotation : android.view.Surface.ROTATION_0;
        if (normalized == ROTATION) return false;
        ROTATION = normalized;
        boolean land = (normalized == android.view.Surface.ROTATION_90
                || normalized == android.view.Surface.ROTATION_270);
        WIDTH = land ? PHYS_HEIGHT : PHYS_WIDTH;
        HEIGHT = land ? PHYS_WIDTH : PHYS_HEIGHT;
        SdWindowHost.setOrientation(normalized);
        local.displayChanged();
        SdWindowManager.notifyRotationChanged(normalized);
        System.err.println("SDDISPLAY=rotation|rot=" + normalized
                + "|logical=" + WIDTH + "x" + HEIGHT
                + "|physical=" + PHYS_WIDTH + "x" + PHYS_HEIGHT);
        return true;
    }
    public static DisplayInfo makeDisplayInfo(){
        DisplayInfo d=new DisplayInfo();d.name="Built-in Screen";d.uniqueId="local:0";
        int rot=ROTATION;
        int w=WIDTH,h=HEIGHT;
        int minDim=Math.min(PHYS_WIDTH,PHYS_HEIGHT),maxDim=Math.max(PHYS_WIDTH,PHYS_HEIGHT);
        d.rotation=rot;
        d.appWidth=d.logicalWidth=w;
        d.appHeight=d.logicalHeight=h;
        d.smallestNominalAppWidth=minDim;d.smallestNominalAppHeight=minDim;
        d.largestNominalAppWidth=maxDim;d.largestNominalAppHeight=maxDim;
        d.logicalDensityDpi=DENSITY;d.physicalXDpi=d.physicalYDpi=DENSITY;
        d.type=android.view.Display.TYPE_BUILT_IN;d.state=android.view.Display.STATE_ON;d.ownerUid=android.os.Process.myUid();
        float hz=REFRESH_RATE;
        d.supportedModes=new android.view.Display.Mode[]{new android.view.Display.Mode(1,PHYS_WIDTH,PHYS_HEIGHT,hz)};d.modeId=d.defaultModeId=1;
        d.supportedColorModes=new int[]{0};d.colorMode=0;d.appVsyncOffsetNanos=0;d.presentationDeadlineNanos=Math.round(1_000_000_000.0/hz);return d;
    }
    public static final class LocalDisplayManager implements InvocationHandler {
        private final Binder binder=new Binder();private final IDisplayManager service;
        private final IdentityHashMap<IBinder,IDisplayManagerCallback> callbacks=new IdentityHashMap<IBinder,IDisplayManagerCallback>();
        public LocalDisplayManager(){service=(IDisplayManager)Proxy.newProxyInstance(IDisplayManager.class.getClassLoader(),new Class<?>[]{IDisplayManager.class},this);binder.attachInterface(service,"android.hardware.display.IDisplayManager");}
        public IBinder asBinder(){return binder;}public IDisplayManager service(){return service;}
        public void displayChanged() {
            displayEvent(DISPLAY_ID, 2);
        }
        public void displayEvent(int displayId, int event) {
            ArrayList<IDisplayManagerCallback> snapshot;
            synchronized (callbacks) {
                snapshot = new ArrayList<IDisplayManagerCallback>(callbacks.values());
            }
            for (IDisplayManagerCallback callback : snapshot) {
                try {
                    callback.onDisplayEvent(displayId, event);
                } catch (android.os.RemoteException failure) {
                    synchronized (callbacks) {
                        callbacks.remove(callback.asBinder());
                    }
                }
            }
        }
        @Override public Object invoke(Object proxy,Method method,Object[] a){
            String n=method.getName();if(n.equals("asBinder"))return binder;if(n.equals("toString"))return "SailDroid Wayland display";if(n.equals("hashCode"))return System.identityHashCode(proxy);if(n.equals("equals"))return proxy==a[0];
            if(n.equals("getDisplayInfo"))return (Integer)a[0]==DISPLAY_ID?makeDisplayInfo():null;
            if(n.equals("getDisplayIds"))return new int[]{DISPLAY_ID};
            if (n.equals("registerCallback")) {
                IDisplayManagerCallback callback = (IDisplayManagerCallback)a[0];
                synchronized (callbacks) {
                    callbacks.put(callback.asBinder(), callback);
                }
                return null;
            }
            if(n.equals("getStableDisplaySize"))return new android.graphics.Point(PHYS_WIDTH,PHYS_HEIGHT);
            if(n.equals("isUidPresentOnDisplay"))return (Integer)a[0]==android.os.Process.myUid()&&(Integer)a[1]==DISPLAY_ID;
            if(n.equals("getPreferredWideGamutColorSpaceId"))return -1;
            if(n.equals("getWifiDisplayStatus"))return new android.hardware.display.WifiDisplayStatus();
            if(n.equals("startWifiDisplayScan")||n.equals("stopWifiDisplayScan")
                    ||n.equals("connectWifiDisplay")||n.equals("disconnectWifiDisplay"))return null;
            throw SdRuntimeDiagnostics.unsupported("Wayland display",method);
        }
    }
    private static final LocalDisplayManager local=new LocalDisplayManager();
    public static IBinder binder(){return local.asBinder();}
    public static String install()throws Exception{
        Constructor<DisplayManagerGlobal> constructor=DisplayManagerGlobal.class.getDeclaredConstructor(IDisplayManager.class);constructor.setAccessible(true);
        Field instance=DisplayManagerGlobal.class.getDeclaredField("sInstance");instance.setAccessible(true);instance.set(null,constructor.newInstance(local.service()));return "API 28 display connected";
    }
    public static String installWindowManager()throws Exception{Field f=Class.forName("android.view.WindowManagerGlobal").getDeclaredField("sWindowManagerService");f.setAccessible(true);f.set(null,SdWindowManager.service());return "API 28 window service connected";}
    public static String installPackageManager()throws Exception{Field f=Class.forName("android.app.ActivityThread").getDeclaredField("sPackageManager");f.setAccessible(true);f.set(null,SdPackageManagerService.service());return "API 28 package service connected";}
}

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
    static String envValue(String name) {
        try {
            Object raw = Class.forName("android.system.Os")
                    .getMethod("getenv", String.class)
                    .invoke(null, name);
            if (raw instanceof String && !((String) raw).isEmpty()) {
                return (String) raw;
            }
        } catch (Throwable ignored) {}
        return System.getenv(name);
    }
    private static void refreshShellDisplayProjection() {
        try {
            java.lang.reflect.Method m = Class.forName("SdPackageCommand")
                    .getDeclaredMethod("refreshIfBound");
            m.setAccessible(true);
            m.invoke(null);
        } catch (Throwable ignored) {}
    }
    static int density(String name, int fallback) {
        String value = envValue(name);
        if (value == null || value.isEmpty()) return fallback;
        try {
            int dpi = Integer.parseInt(value);
            if (dpi >= 120 && dpi <= 640) return dpi;
        } catch (NumberFormatException ignored) {}
        return fallback;
    }
    static int dimension(String name, int fallback) {
        String value = envValue(name);
        if (value == null) return fallback;
        int pixels = Integer.parseInt(value);
        if (pixels <= 0) throw new IllegalArgumentException("Invalid display dimension: " + name);
        return pixels;
    }
    static float refreshRate(String name, float fallback) {
        String value = envValue(name);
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
        refreshShellDisplayProjection();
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
        refreshShellDisplayProjection();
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
        refreshShellDisplayProjection();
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
        d.type=android.view.Display.TYPE_BUILT_IN;d.state=android.view.Display.STATE_ON;d.ownerUid=0;d.ownerPackageName=null;
        float hz=REFRESH_RATE;
        d.supportedModes=new android.view.Display.Mode[]{new android.view.Display.Mode(1,PHYS_WIDTH,PHYS_HEIGHT,hz)};d.modeId=d.defaultModeId=1;
        d.supportedColorModes=new int[]{0};d.colorMode=0;d.appVsyncOffsetNanos=0;d.presentationDeadlineNanos=Math.round(1_000_000_000.0/hz);return d;
    }
    public static final class LocalDisplayManager {
        private static final String DESCRIPTOR = "android.hardware.display.IDisplayManager";
        private static final boolean USE_BINDER_PROXY = SdPackageManagerService.hasKernelBinderDriver();
        private final DisplayManagerStub stub;
        private final Binder binder;
        private final IDisplayManager service;
        private final IdentityHashMap<IBinder,IDisplayManagerCallback> callbacks=new IdentityHashMap<IBinder,IDisplayManagerCallback>();
        public LocalDisplayManager(){
            this.stub = new DisplayManagerStub();
            this.binder = new Binder() {
                @Override
                public String getInterfaceDescriptor() {
                    return DESCRIPTOR;
                }
                @Override
                public android.os.IInterface queryLocalInterface(String descriptor) {
                    if (USE_BINDER_PROXY) {
                        return null;
                    }
                    return DESCRIPTOR.equals(descriptor) ? stub : null;
                }
                @Override
                protected boolean onTransact(int code, android.os.Parcel data, android.os.Parcel reply, int flags)
                        throws android.os.RemoteException {
                    try {
                        return stub.onTransact(code, data, reply, flags);
                    } catch (SecurityException
                            | android.os.BadParcelableException
                            | IllegalArgumentException
                            | NullPointerException
                            | IllegalStateException
                            | android.os.NetworkOnMainThreadException
                            | UnsupportedOperationException
                            | android.os.ServiceSpecificException e) {
                        if (reply != null && (flags & IBinder.FLAG_ONEWAY) == 0) {
                            reply.setDataPosition(0);
                            reply.setDataSize(0);
                            reply.writeException(e);
                            return true;
                        }
                        throw e;
                    }
                }
            };
            if (!USE_BINDER_PROXY) {
                this.binder.attachInterface(this.stub, DESCRIPTOR);
            }
            this.service = IDisplayManager.Stub.asInterface(this.binder);
        }
        public IBinder asBinder(){return binder;}
        public IDisplayManager service(){return service;}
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
        private final class DisplayManagerStub extends IDisplayManager.Stub {
            @Override public IBinder asBinder() { return binder; }
            @Override public DisplayInfo getDisplayInfo(int displayId) {
                return displayId == DISPLAY_ID ? makeDisplayInfo() : null;
            }
            @Override public int[] getDisplayIds() {
                return new int[]{DISPLAY_ID};
            }
            @Override public void registerCallback(IDisplayManagerCallback callback) {
                if (callback == null) return;
                synchronized (callbacks) {
                    callbacks.put(callback.asBinder(), callback);
                }
            }
            @Override public void startWifiDisplayScan() {}
            @Override public void stopWifiDisplayScan() {}
            @Override public void connectWifiDisplay(String address) {}
            @Override public void disconnectWifiDisplay() {}
            @Override public void renameWifiDisplay(String address, String alias) {}
            @Override public void forgetWifiDisplay(String address) {}
            @Override public void pauseWifiDisplay() {}
            @Override public void resumeWifiDisplay() {}
            @Override public android.hardware.display.WifiDisplayStatus getWifiDisplayStatus() {
                return new android.hardware.display.WifiDisplayStatus();
            }
            @Override public void requestColorMode(int displayId, int colorMode) {}
            @Override public void setSaturationLevel(float level) {}
            @Override public int createVirtualDisplay(
                    android.hardware.display.IVirtualDisplayCallback callback,
                    android.media.projection.IMediaProjection projectionToken,
                    String packageName, String name, int width, int height, int densityDpi,
                    android.view.Surface surface, int flags, String uniqueId) {
                throw new SecurityException("Virtual display creation requires system capture permission");
            }
            @Override public void resizeVirtualDisplay(
                    android.hardware.display.IVirtualDisplayCallback token,
                    int width, int height, int densityDpi) {}
            @Override public void setVirtualDisplaySurface(
                    android.hardware.display.IVirtualDisplayCallback token,
                    android.view.Surface surface) {}
            @Override public void releaseVirtualDisplay(
                    android.hardware.display.IVirtualDisplayCallback token) {}
            @Override public android.graphics.Point getStableDisplaySize() {
                return new android.graphics.Point(PHYS_WIDTH, PHYS_HEIGHT);
            }
            @Override public android.content.pm.ParceledListSlice getBrightnessEvents(String callingPackage) {
                return new android.content.pm.ParceledListSlice(Collections.emptyList());
            }
            @Override public android.content.pm.ParceledListSlice getAmbientBrightnessStats() {
                return new android.content.pm.ParceledListSlice(Collections.emptyList());
            }
            @Override public void setBrightnessConfigurationForUser(
                    android.hardware.display.BrightnessConfiguration c, int userId, String packageName) {}
            @Override public android.hardware.display.BrightnessConfiguration getBrightnessConfigurationForUser(int userId) {
                return null;
            }
            @Override public android.hardware.display.BrightnessConfiguration getDefaultBrightnessConfiguration() {
                return null;
            }
            @Override public void setTemporaryBrightness(int brightness) {}
            @Override public void setTemporaryAutoBrightnessAdjustment(float adj) {}
            @Override public android.hardware.display.Curve getMinimumBrightnessCurve() {
                return new android.hardware.display.Curve(new float[]{0f, 100f}, new float[]{0f, 1f});
            }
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

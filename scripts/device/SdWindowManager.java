import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import android.view.IRotationWatcher;
import android.view.IWindowManager;
import android.graphics.Point;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;

/** Window manager for the process's one Wayland display and local window session. */
public final class SdWindowManager implements InvocationHandler {
    private static final class WatcherEntry {
        final IRotationWatcher watcher;
        final IBinder.DeathRecipient death;
        WatcherEntry(IRotationWatcher watcher, IBinder.DeathRecipient death) {
            this.watcher = watcher;
            this.death = death;
        }
    }
    private static final SdWindowManager instance=new SdWindowManager();
    private static final Map<IBinder, WatcherEntry> rotationWatchers = new IdentityHashMap<IBinder, WatcherEntry>();
    private final Binder binder=new Binder();
    private final IWindowManager service;
    private SdWindowManager(){service=(IWindowManager)Proxy.newProxyInstance(IWindowManager.class.getClassLoader(),new Class<?>[]{IWindowManager.class},this);binder.attachInterface(service,"android.view.IWindowManager");}
    public static IWindowManager service(){return instance.service;}
    public static IBinder binder(){return instance.binder;}
    public static void notifyRotationChanged(int rotation) {
        List<IRotationWatcher> snapshot;
        synchronized (rotationWatchers) {
            if (rotationWatchers.isEmpty()) return;
            snapshot = new ArrayList<IRotationWatcher>(rotationWatchers.size());
            for (WatcherEntry entry : rotationWatchers.values()) snapshot.add(entry.watcher);
        }
        for (IRotationWatcher watcher : snapshot) {
            try { watcher.onRotationChanged(rotation); } catch (Throwable ignored) {}
        }
    }
    @Override public Object invoke(Object p,Method m,Object[] a)throws Throwable{
        String name=m.getName();
        if(name.equals("asBinder"))return binder;
        if(name.equals("toString"))return "SailDroid local WindowManager";
        if(name.equals("hashCode"))return System.identityHashCode(p);
        if(name.equals("equals"))return p==a[0];
        if(name.equals("openSession")){
            SdInputMethods.registerClient((com.android.internal.view.IInputMethodClient)a[1],
                (com.android.internal.view.IInputContext)a[2]);
            ((android.view.IWindowSessionCallback)a[0]).onAnimatorScaleChanged(1.0f);
            return SdWindowSession.service();
        }
        if(name.equals("getInitialDisplaySize")||name.equals("getBaseDisplaySize")){
            if((Integer)a[0]!=SdDisplayShim.DISPLAY_ID)throw new IllegalArgumentException("Unknown display");
            ((Point)a[1]).set(SdDisplayShim.PHYS_WIDTH,SdDisplayShim.PHYS_HEIGHT);return null;
        }
        if(name.equals("getInitialDisplayDensity")||name.equals("getBaseDisplayDensity"))return SdDisplayShim.DENSITY;
        if(name.equals("setInTouchMode")){SdWindowSession.setInTouchMode((Boolean)a[0]);return null;}
        if(name.equals("getCurrentAnimatorScale"))return 1.0f;
        if(name.equals("getAnimationScale"))return 1.0f;
        if(name.equals("getAnimationScales"))return new float[]{1,1,1};
        if(name.equals("hasNavigationBar"))return false; // Host gestures are outside the Android client area.
        if(name.equals("isSafeModeEnabled"))return false;
        if(name.equals("isKeyguardLocked")||name.equals("inKeyguardRestrictedInputMode"))return SdKeyguard.locked();
        if(name.equals("isKeyguardSecure"))return SdKeyguard.secure();
        if(name.equals("dismissKeyguard")){
            Object cb=(a!=null&&a.length>0)?a[0]:null;
            if(cb!=null){
                try{
                    String cbMethod=SdKeyguard.locked()?"onDismissCancelled":"onDismissSucceeded";
                    cb.getClass().getMethod(cbMethod).invoke(cb);
                }catch(Throwable ignored){}
            }
            return null;
        }
        if(name.equals("exitKeyguardSecurely")){
            Object cb=(a!=null&&a.length>0)?a[0]:null;
            if(cb!=null){
                try{
                    cb.getClass().getMethod("onKeyguardExitResult",boolean.class).invoke(cb,!SdKeyguard.locked());
                }catch(Throwable ignored){}
            }
            return null;
        }
        if(name.equals("disableKeyguard")||name.equals("reenableKeyguard"))return null;
        if(name.equals("getRotation")||name.equals("getDefaultDisplayRotation"))return SdDisplayShim.ROTATION;
        if(name.equals("isRotationFrozen"))return false;
        if(name.equals("watchRotation")){
            IRotationWatcher watcher = (a != null && a.length > 0 && a[0] instanceof IRotationWatcher) ? (IRotationWatcher) a[0] : null;
            if (watcher != null) {
                final IBinder token = watcher.asBinder();
                synchronized (rotationWatchers) {
                    if (token != null && !rotationWatchers.containsKey(token)) {
                        IBinder.DeathRecipient death = new IBinder.DeathRecipient() {
                            @Override public void binderDied() {
                                synchronized (rotationWatchers) { rotationWatchers.remove(token); }
                            }
                        };
                        try { token.linkToDeath(death, 0); } catch (RemoteException dead) { return SdDisplayShim.ROTATION; }
                        rotationWatchers.put(token, new WatcherEntry(watcher, death));
                    }
                }
            }
            return SdDisplayShim.ROTATION;
        }
        if(name.equals("removeRotationWatcher")){
            IRotationWatcher watcher = (a != null && a.length > 0 && a[0] instanceof IRotationWatcher) ? (IRotationWatcher) a[0] : null;
            if (watcher != null) {
                IBinder token = watcher.asBinder();
                synchronized (rotationWatchers) {
                    WatcherEntry removed = token == null ? null : rotationWatchers.remove(token);
                    if (removed != null) {
                        try { token.unlinkToDeath(removed.death, 0); } catch (Throwable ignored) {}
                    }
                }
            }
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("Local WindowManager",m);
    }
}

#!/usr/bin/env python3
"""Verify SdWindowSession FLAG_KEEP_SCREEN_ON bridges cleanly to SdPower/MCE across lifecycle transitions."""
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile


HOST = r'''
package org.saildroid.host;
import java.util.HashMap;
import java.util.Map;
public class HostApi {
    private static final Map<String, Boolean> leases = new HashMap<String, Boolean>();
    public static int starts;
    public static boolean screenPaused;
    public static synchronized int acquireWakeLock(String session, boolean screen, boolean renewing) {
        if (!renewing) {
            if (leases.containsKey(session)) throw new AssertionError("Duplicate native lease");
            starts++;
            leases.put(session, screen);
        }
        if (screen) screenPaused = true;
        return 1;
    }
    public static synchronized void releaseWakeLock(String session, boolean cancelScreen) {
        if (leases.remove(session) == null) throw new AssertionError("Unknown native lease released");
        if (cancelScreen) {
            if (leases.containsValue(true)) throw new AssertionError("Cancelled active screen owner");
            screenPaused = false;
        }
    }
    public static synchronized void setProcessFlag(String flag, boolean active) {}
    public static synchronized int owners() { return leases.size(); }
}
'''

STUBS = {
    'android/os/Process.java': 'package android.os; public class Process { public static int myUid() { return 100000; } public static int myPid() { return 42; } public static int myTid() { return 42; } }',
    'android/os/SystemClock.java': 'package android.os; public class SystemClock { public static long uptimeMillis() { return System.nanoTime() / 1_000_000L; } public static long currentThreadTimeMillis() { return 0L; } }',
    'android/os/Looper.java': 'package android.os; public class Looper { private static final Looper MAIN = new Looper(); public static Looper getMainLooper() { return MAIN; } public static Looper myLooper() { return MAIN; } }',
    'android/os/Handler.java': 'package android.os; public class Handler { public Handler(Looper l) {} public boolean post(Runnable r) { r.run(); return true; } public boolean postDelayed(Runnable r, long delay) { return true; } public void removeCallbacks(Runnable r) {} }',
    'android/app/Application.java': 'package android.app; public class Application { private final android.content.res.Resources res = new android.content.res.Resources(); public android.content.res.Resources getResources() { return res; } }',
    'android/app/ActivityThread.java': 'package android.app; public class ActivityThread { private static final Application APP = new Application(); public static Application currentApplication() { return APP; } }',
    'android/content/res/Resources.java': 'package android.content.res; public class Resources { private static final Resources SYS = new Resources(); private final Configuration cfg = new Configuration(); public static Resources getSystem() { return SYS; } public Configuration getConfiguration() { return cfg; } public int getIdentifier(String n, String t, String p) { return 0; } public int getDimensionPixelSize(int id) { return 0; } }',
    'android/graphics/Region.java': 'package android.graphics; public class Region { public void set(Region r) {} }',
    'android/view/Surface.java': 'package android.view; public class Surface {}',
    'android/view/InputChannel.java': 'package android.view; public class InputChannel { public static InputChannel[] openInputChannelPair(String name) { return new InputChannel[]{new InputChannel(), new InputChannel()}; } public void transferTo(InputChannel out) {} public void dispose() {} }',
    'android/view/InputEventSender.java': 'package android.view; public class InputEventSender { public InputEventSender(InputChannel c, android.os.Looper l) {} public boolean sendInputEvent(int seq, InputEvent ev) { return true; } public void onInputEventFinished(int seq, boolean handled) {} public void dispose() {} }',
    'android/view/View.java': 'package android.view; public class View { public static final int VISIBLE = 0, INVISIBLE = 4, GONE = 8; public static final int SYSTEM_UI_FLAG_FULLSCREEN = 4, SYSTEM_UI_FLAG_LIGHT_STATUS_BAR = 0x2000; public View getRootView() { return this; } public ViewTreeObserver getViewTreeObserver() { return new ViewTreeObserver(); } }',
    'android/view/ViewTreeObserver.java': 'package android.view; public class ViewTreeObserver { public interface OnGlobalLayoutListener { void onGlobalLayout(); } public interface OnPreDrawListener { boolean onPreDraw(); } public interface OnDrawListener { void onDraw(); } public boolean isAlive() { return false; } public void addOnGlobalLayoutListener(OnGlobalLayoutListener l) {} public void removeOnGlobalLayoutListener(OnGlobalLayoutListener l) {} public void addOnPreDrawListener(OnPreDrawListener l) {} public void removeOnPreDrawListener(OnPreDrawListener l) {} public void addOnDrawListener(OnDrawListener l) {} }',
    'android/view/DisplayCutout.java': 'package android.view; public class DisplayCutout { public static final DisplayCutout NO_CUTOUT = new DisplayCutout(); public static class ParcelableWrapper { public ParcelableWrapper() {} public ParcelableWrapper(DisplayCutout c) {} public void set(DisplayCutout c) {} } }',
    'android/util/MergedConfiguration.java': 'package android.util; public class MergedConfiguration { public MergedConfiguration() {} public MergedConfiguration(android.content.res.Configuration g, android.content.res.Configuration o) {} public void setConfiguration(android.content.res.Configuration g, android.content.res.Configuration o) {} }',
    'SdApkPackage.java': 'public class SdApkPackage { public static final String APK = "fixture.apk", NAME = "org.example.player"; }',
    'SdAppPermissions.java': 'public class SdAppPermissions { public SdAppPermissions(String apk, String owner) {} public boolean holds(String name) { return false; } }',
    'SdHostState.java': 'public class SdHostState { public static String string(String name) { return "on"; } public static boolean bool(String name) { return false; } }',
    'SdRuntimeDiagnostics.java': 'public class SdRuntimeDiagnostics { public static void write(String msg) {} public static UnsupportedOperationException unsupported(String owner, java.lang.reflect.Method method) { return new UnsupportedOperationException(owner + " " + method); } }',
    'SdDisplayShim.java': 'public class SdDisplayShim { public static final int DISPLAY_ID = 0; public static int WIDTH = 1080, HEIGHT = 2400, DENSITY = 440; public static boolean isLandscape() { return false; } }',
    'SdUiModeManager.java': 'public class SdUiModeManager { public static boolean isCarMode() { return false; } }',
    'SdPermissionController.java': 'public class SdPermissionController { public static boolean isPromptActive() { return false; } }',
    'SdCoverSnapshot.java': 'public class SdCoverSnapshot { public static boolean wasLastCaptureSecure() { return false; } }',
    'SdWindowHost.java': 'public class SdWindowHost { public static boolean activityTimingEnabled() { return false; } public static void markAppWindow(long s) {} public static boolean isEmbeddedActive() { return false; } public static void updateBackIndicator(int s, int y, float p, boolean a) {} public static void updateStatusBar(boolean v, int w, int h, boolean l, int c) {} public static void updateStatusBar(boolean v, int w, int h, boolean l, int c, android.view.View r, float d) {} public static long restoreRetainedCover() { return 0L; } public static void completeCoverLifecycle(long g) {} }',
    'SdSurfaceStore.java': 'public class SdSurfaceStore { private static long seq = 1; public static long create() { return seq++; } public static void z(long id, int z) {} public static void layout(long id, android.graphics.Rect f, boolean v) {} public static void dim(long id, float d) {} public static boolean attach(android.view.Surface s, long id) { return true; } public static void detach(android.view.Surface s) {} public static void remove(long id) {} }',
    'SdSurfaceViews.java': 'public class SdSurfaceViews { public static void syncChildren(long id) {} }',
    'SdViewRepair.java': 'public class SdViewRepair { public static void markDirty() {} }',
    'SdViewDump.java': 'public class SdViewDump { public static void dump() {} public static android.view.View windowView(Object c) { return null; } }',
    'SdInputMethods.java': 'public class SdInputMethods { public static void hostFocus(boolean active) {} public static boolean dismissIfVisible() { return false; } }',
    'SdActivityHost.java': '''
import android.os.IBinder;
import android.content.res.Configuration;
import java.util.*;
public class SdActivityHost {
    public static final List<IBinder> stack = new ArrayList<IBinder>();
    public static int stackIndexOf(IBinder token) { return stack.indexOf(token); }
    public static boolean isActivityUnoccluded(IBinder token) { return true; }
    public static void hostVisibility(boolean v, boolean a) {}
    public static boolean hasPendingOrActiveEmbeddedRemote() { return false; }
    public static void onWindowDrawn(IBinder token) {}
    public static Configuration displayConfiguration() { return new Configuration(); }
}
''',
    'org/saildroid/host/HostApi.java': HOST,
}

PROBE = r'''
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.os.Binder;
import android.os.IBinder;
import android.util.MergedConfiguration;
import android.view.DisplayCutout;
import android.view.IWindow;
import android.view.IWindowSession;
import android.view.Surface;
import android.view.View;
import android.view.WindowManager;
import org.saildroid.host.HostApi;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

public final class KeepScreenOnProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }
    private static IWindow newClient() {
        final Binder b = new Binder();
        return (IWindow) Proxy.newProxyInstance(IWindow.class.getClassLoader(), new Class<?>[]{IWindow.class},
                new InvocationHandler() {
                    @Override public Object invoke(Object proxy, Method method, Object[] args) {
                        String n = method.getName();
                        if ("asBinder".equals(n)) return b;
                        if ("equals".equals(n)) return proxy == args[0];
                        if ("hashCode".equals(n)) return System.identityHashCode(proxy);
                        if ("toString".equals(n)) return "FakeIWindow";
                        return null;
                    }
                });
    }
    private static WindowManager.LayoutParams appParams(IBinder token, int flags, int format) {
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_BASE_APPLICATION,
                flags, format);
        lp.token = token;
        lp.setTitle("TestWindow");
        return lp;
    }
    private static void addWindow(IWindowSession s, IWindow c, WindowManager.LayoutParams lp, int vis) throws Exception {
        s.addToDisplayWithoutInputChannel(c, 1, lp, vis, 0,
                new Rect(), new Rect());
    }
    private static void relayout(IWindowSession s, IWindow c, WindowManager.LayoutParams lp, int vis) throws Exception {
        s.relayout(c, 1, lp, 1080, 2400, vis, 0, -1L,
                new Rect(), new Rect(), new Rect(), new Rect(), new Rect(), new Rect(), new Rect(),
                new DisplayCutout.ParcelableWrapper(), new MergedConfiguration(), new Surface());
    }
    private static void settle() throws Exception {
        SdPower.awaitWindowKeepScreenOnForTest();
    }

    public static void main(String[] args) throws Exception {
        IWindowSession session = SdWindowSession.service();
        SdWindowSession.visibility(1);

        // 1. Visible window without FLAG_KEEP_SCREEN_ON does not acquire screen pause.
        IBinder actA = new Binder();
        SdActivityHost.stack.add(actA);
        IWindow winA = newClient();
        WindowManager.LayoutParams lpA = appParams(actA, 0, PixelFormat.OPAQUE);
        addWindow(session, winA, lpA, View.VISIBLE);
        relayout(session, winA, lpA, View.VISIBLE);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Screen paused without FLAG_KEEP_SCREEN_ON");

        // 2. Enabling FLAG_KEEP_SCREEN_ON activates MCE blanking pause even without WAKE_LOCK permission.
        lpA.flags |= WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON;
        relayout(session, winA, lpA, View.VISIBLE);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "FLAG_KEEP_SCREEN_ON did not activate screen pause");

        // 3. Hiding window (GONE) releases screen pause; showing again re-acquires it.
        relayout(session, winA, lpA, View.GONE);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "GONE window kept screen pause");
        relayout(session, winA, lpA, View.VISIBLE);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "Re-shown window did not re-acquire screen pause");

        // 4. Minimizing host window to Cover releases screen pause; returning foreground re-acquires it.
        SdWindowSession.visibility(SdWindowSession.VISIBILITY_MINIMIZED);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Background Cover kept screen pause");
        SdWindowSession.visibility(1);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "Foreground resume did not re-acquire screen pause");

        // 5. Screen off or locked (without FLAG_SHOW_WHEN_LOCKED) releases screen pause.
        SdWindowSession.hostScreenState(false, true);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Screen off kept screen pause");
        SdWindowSession.hostScreenState(true, true);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Locked screen kept screen pause without SHOW_WHEN_LOCKED");

        // 6. FLAG_SHOW_WHEN_LOCKED + FLAG_KEEP_SCREEN_ON while interactive+locked activates screen pause.
        lpA.flags |= WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED;
        relayout(session, winA, lpA, View.VISIBLE);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "SHOW_WHEN_LOCKED + KEEP_SCREEN_ON failed");
        SdWindowSession.hostScreenState(true, false);
        lpA.flags &= ~WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED;
        relayout(session, winA, lpA, View.VISIBLE);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "Unlocked state lost KEEP_SCREEN_ON");

        // 7. Translucent Activity B above Activity A preserves Activity A's FLAG_KEEP_SCREEN_ON.
        IBinder actB = new Binder();
        SdActivityHost.stack.add(actB);
        IWindow winB = newClient();
        WindowManager.LayoutParams lpB = appParams(actB, 0, PixelFormat.TRANSLUCENT);
        addWindow(session, winB, lpB, View.VISIBLE);
        relayout(session, winB, lpB, View.VISIBLE);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "Translucent overlay killed underlying KEEP_SCREEN_ON");

        // 8. Opaque fullscreen Activity C without FLAG_KEEP_SCREEN_ON occludes Activity A and releases pause.
        IBinder actC = new Binder();
        SdActivityHost.stack.add(actC);
        IWindow winC = newClient();
        WindowManager.LayoutParams lpC = appParams(actC, 0, PixelFormat.OPAQUE);
        addWindow(session, winC, lpC, View.VISIBLE);
        relayout(session, winC, lpC, View.VISIBLE);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Opaque covering Activity did not release KEEP_SCREEN_ON");

        // 9. Marking Activity C exiting uncovers Activity A and restores screen pause.
        SdWindowSession.markActivityExiting(actC);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "Exiting covering Activity did not restore KEEP_SCREEN_ON");
        session.remove(winC);
        session.remove(winB);

        // 10. Media subwindow (TYPE_APPLICATION_MEDIA) on Activity A keeps screen on even when base clears flag.
        IWindow mediaSub = newClient();
        WindowManager.LayoutParams lpSub = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_MEDIA,
                WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON,
                PixelFormat.OPAQUE);
        lpSub.token = winA.asBinder();
        lpSub.setTitle("MediaSub");
        addWindow(session, mediaSub, lpSub, View.VISIBLE);
        relayout(session, mediaSub, lpSub, View.VISIBLE);
        lpA.flags &= ~WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON;
        relayout(session, winA, lpA, View.VISIBLE);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "TYPE_APPLICATION_MEDIA KEEP_SCREEN_ON was ignored");

        // 11. Exiting Activity A releases pause even when held by its subwindow; clearing restores; removing cleans up.
        SdWindowSession.markActivityExiting(actA);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Exiting activity kept subwindow KEEP_SCREEN_ON");
        SdWindowSession.clearActivityExiting(actA);
        settle();
        require(HostApi.screenPaused && HostApi.owners() == 1, "Clearing exiting did not restore KEEP_SCREEN_ON");
        session.remove(mediaSub);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Removing media subwindow leaked screen pause");
        session.remove(winA);
        settle();
        require(!HostApi.screenPaused && HostApi.owners() == 0, "Final cleanup leaked screen pause");

        System.out.println("KEEP_SCREEN_ON=PASS|cases=11|no_wakelock_perm=true|occlusion=true|subwindow=true|lifecycle=true");
    }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', required=True, type=Path)
    parser.add_argument('--classes', required=True, type=Path)
    arguments = parser.parse_args()
    repo = Path(__file__).resolve().parents[3]
    spec = importlib.util.spec_from_file_location('text_fixture', Path(__file__).with_name('check-text-services.py'))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    with tempfile.TemporaryDirectory(prefix='saildroid-keep-screen-on-') as temporary:
        root = Path(temporary)
        sources = []
        definitions = dict(STUBS)
        definitions['android/os/Binder.java'] = fixture.BINDER
        definitions['KeepScreenOnProbe.java'] = PROBE
        for name, code in definitions.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(code, encoding='utf-8', newline='\n')
            sources.append(path)
        classes = root / 'classes'
        classes.mkdir()
        cp = os.pathsep.join(map(str, [arguments.classes, arguments.framework]))
        subprocess.run([
            'javac', '--release', '8', '-nowarn', '-encoding', 'UTF-8',
            '-cp', cp, '-d', str(classes),
            str(repo / 'scripts/device/SdWindowSession.java'),
            str(repo / 'scripts/device/SdPower.java'),
            *map(str, sources),
        ], check=True)
        subprocess.run([
            'java', '-cp', os.pathsep.join(map(str, [classes, arguments.classes, arguments.framework])),
            'KeepScreenOnProbe',
        ], check=True, timeout=30)


if __name__ == '__main__':
    main()

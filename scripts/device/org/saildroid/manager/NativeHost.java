package org.saildroid.manager;

import java.lang.reflect.InvocationTargetException;

/** Installer-only bridge to the runtime's system-loader native API.
 * Android's APK loader keeps its normal boot parent; it must not gain the
 * entire private runtime class path just to open another application. */
final class NativeHost {
    private NativeHost() {}

    private static Class<?> hostApiClass() throws ClassNotFoundException {
        return Class.forName("org.saildroid.host.HostApi", true, ClassLoader.getSystemClassLoader());
    }

    private static Object invoke(String method, String name) throws Exception {
        Class<?> api = hostApiClass();
        try {
            return api.getMethod(method, String.class).invoke(null, name);
        } catch (InvocationTargetException failure) {
            Throwable cause = failure.getCause();
            if (cause instanceof Exception) throw (Exception) cause;
            throw new IllegalStateException("应用管理服务调用失败", cause);
        }
    }

    static void open(String name) throws Exception {
        invoke("openApplication", name);
    }

    static String state(String name) throws Exception {
        return (String) invoke("state", name);
    }

    static String networkSnapshotSafe() {
        try {
            return (String) hostApiClass().getMethod("networkSnapshot").invoke(null);
        } catch (Throwable ignored) {
            return null;
        }
    }

    static String audioSnapshotSafe() {
        try {
            return (String) hostApiClass().getMethod("audioSnapshot").invoke(null);
        } catch (Throwable ignored) {
            return null;
        }
    }

    static int reclaimBackgroundMemorySafe(int targetFreeMb) {
        try {
            Object res = hostApiClass().getMethod("reclaimMemory", int.class).invoke(null, targetFreeMb);
            return res instanceof Integer ? (Integer) res : 0;
        } catch (Throwable ignored) {
            return 0;
        }
    }

    static String kernelCapsSafe() {
        try {
            Object res = hostApiClass().getMethod("kernelCaps").invoke(null);
            return res instanceof String ? (String) res : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    static boolean locationAvailableSafe() {
        try {
            return Boolean.TRUE.equals(hostApiClass().getMethod("locationAvailable").invoke(null));
        } catch (Throwable ignored) {
            return false;
        }
    }

    static String[] sensorsAvailableSafe() {
        try {
            Object res = hostApiClass().getMethod("sensorsAvailable").invoke(null);
            return res instanceof String[] ? (String[]) res : new String[0];
        } catch (Throwable ignored) {
            return new String[0];
        }
    }

    static String bluetoothSnapshotSafe() {
        try {
            Object res = hostApiClass().getMethod("bluetoothSnapshot").invoke(null);
            return res instanceof String ? (String) res : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    static boolean ngfAvailableSafe() {
        try {
            return Boolean.TRUE.equals(hostApiClass().getMethod("ngfAvailable").invoke(null));
        } catch (Throwable ignored) {
            return false;
        }
    }
}

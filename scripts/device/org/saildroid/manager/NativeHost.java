package org.saildroid.manager;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

/** Installer-only bridge to the runtime's system-loader native API.
 * Android's APK loader keeps its normal boot parent; it must not gain the
 * entire private runtime class path just to open another application. */
final class NativeHost {
    private static volatile Class<?> cachedHostApi;
    private static volatile Method mOpenApplication;
    private static volatile Method mState;
    private static volatile Method mNetworkSnapshot;
    private static volatile Method mAudioSnapshot;
    private static volatile Method mReclaimMemory;
    private static volatile Method mKernelCaps;
    private static volatile Method mLocationAvailable;
    private static volatile Method mSensorsAvailable;
    private static volatile Method mBluetoothSnapshot;
    private static volatile Method mNgfAvailable;
    private static volatile Method mFingerprintDetected;
    private static volatile Method mFingerprintEnrolled;
    private static volatile Method mForceStopPackage;
    private static volatile Method mGetApiPolicy;
    private static volatile Method mSetGlobalApiPolicy;
    private static volatile Method mSetAppApiOverride;
    private static volatile Method mControlRuntimeSlot;
    private static volatile Method mContainerControl;

    private NativeHost() {}

    private static Class<?> hostApiClass() throws ClassNotFoundException {
        Class<?> api = cachedHostApi;
        if (api == null) {
            api = Class.forName("org.saildroid.host.HostApi", true, ClassLoader.getSystemClassLoader());
            cachedHostApi = api;
        }
        return api;
    }

    private static Object invokeCached(Method method, Object... args) throws Exception {
        try {
            return method.invoke(null, args);
        } catch (InvocationTargetException failure) {
            Throwable cause = failure.getCause();
            if (cause instanceof Exception) throw (Exception) cause;
            throw new IllegalStateException("应用管理服务调用失败", cause);
        }
    }

    static void open(String name) throws Exception {
        Method m = mOpenApplication;
        if (m == null) {
            m = hostApiClass().getMethod("openApplication", String.class);
            mOpenApplication = m;
        }
        invokeCached(m, name);
    }

    static String state(String name) throws Exception {
        Method m = mState;
        if (m == null) {
            m = hostApiClass().getMethod("state", String.class);
            mState = m;
        }
        return (String) invokeCached(m, name);
    }

    static String networkSnapshotSafe() {
        try {
            Method m = mNetworkSnapshot;
            if (m == null) {
                m = hostApiClass().getMethod("networkSnapshot");
                mNetworkSnapshot = m;
            }
            return (String) m.invoke(null);
        } catch (Throwable ignored) {
            return null;
        }
    }

    static String audioSnapshotSafe() {
        try {
            Method m = mAudioSnapshot;
            if (m == null) {
                m = hostApiClass().getMethod("audioSnapshot");
                mAudioSnapshot = m;
            }
            return (String) m.invoke(null);
        } catch (Throwable ignored) {
            return null;
        }
    }

    static int reclaimBackgroundMemorySafe(int targetFreeMb) {
        try {
            Method m = mReclaimMemory;
            if (m == null) {
                m = hostApiClass().getMethod("reclaimMemory", int.class);
                mReclaimMemory = m;
            }
            Object res = m.invoke(null, targetFreeMb);
            return res instanceof Integer ? (Integer) res : 0;
        } catch (Throwable ignored) {
            return 0;
        }
    }

    static String kernelCapsSafe() {
        try {
            Method m = mKernelCaps;
            if (m == null) {
                m = hostApiClass().getMethod("kernelCaps");
                mKernelCaps = m;
            }
            Object res = m.invoke(null);
            return res instanceof String ? (String) res : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    static boolean locationAvailableSafe() {
        try {
            Method m = mLocationAvailable;
            if (m == null) {
                m = hostApiClass().getMethod("locationAvailable");
                mLocationAvailable = m;
            }
            return Boolean.TRUE.equals(m.invoke(null));
        } catch (Throwable ignored) {
            return false;
        }
    }

    static String[] sensorsAvailableSafe() {
        try {
            Method m = mSensorsAvailable;
            if (m == null) {
                m = hostApiClass().getMethod("sensorsAvailable");
                mSensorsAvailable = m;
            }
            Object res = m.invoke(null);
            return res instanceof String[] ? (String[]) res : new String[0];
        } catch (Throwable ignored) {
            return new String[0];
        }
    }

    static String bluetoothSnapshotSafe() {
        try {
            Method m = mBluetoothSnapshot;
            if (m == null) {
                m = hostApiClass().getMethod("bluetoothSnapshot");
                mBluetoothSnapshot = m;
            }
            Object res = m.invoke(null);
            return res instanceof String ? (String) res : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    static boolean ngfAvailableSafe() {
        try {
            Method m = mNgfAvailable;
            if (m == null) {
                m = hostApiClass().getMethod("ngfAvailable");
                mNgfAvailable = m;
            }
            return Boolean.TRUE.equals(m.invoke(null));
        } catch (Throwable ignored) {
            return false;
        }
    }

    static boolean fingerprintHardwareDetectedSafe() {
        try {
            Method m = mFingerprintDetected;
            if (m == null) {
                m = hostApiClass().getMethod("fingerprintHardwareDetected");
                mFingerprintDetected = m;
            }
            return Boolean.TRUE.equals(m.invoke(null));
        } catch (Throwable ignored) {
            return false;
        }
    }

    static int fingerprintEnrolledCountSafe() {
        try {
            Method m = mFingerprintEnrolled;
            if (m == null) {
                m = hostApiClass().getMethod("fingerprintEnrolledNames");
                mFingerprintEnrolled = m;
            }
            Object res = m.invoke(null);
            return res instanceof String[] ? ((String[]) res).length : 0;
        } catch (Throwable ignored) {
            return 0;
        }
    }

    static int forceStopPackageSafe(String packageName) {
        try {
            Method m = mForceStopPackage;
            if (m == null) {
                m = hostApiClass().getMethod("forceStopPackage", String.class);
                mForceStopPackage = m;
            }
            Object res = m.invoke(null, packageName);
            return res instanceof Integer ? (Integer) res : 0;
        } catch (Throwable ignored) {
            return -1;
        }
    }

    static String apiPolicySafe() {
        try {
            Method m = mGetApiPolicy;
            if (m == null) {
                m = hostApiClass().getMethod("getApiPolicy");
                mGetApiPolicy = m;
            }
            Object res = m.invoke(null);
            return res instanceof String ? (String) res : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    static String setGlobalApiPolicySafe(String mode, int api) {
        try {
            Method m = mSetGlobalApiPolicy;
            if (m == null) {
                m = hostApiClass().getMethod("setGlobalApiPolicy", String.class, int.class);
                mSetGlobalApiPolicy = m;
            }
            Object res = m.invoke(null, mode, api);
            return res instanceof String ? (String) res : null;
        } catch (Throwable t) {
            return "{\"ok\":false,\"detail\":\"" + String.valueOf(t.getMessage()).replace("\"", "'") + "\"}";
        }
    }

    static String setAppApiOverrideSafe(String packageName, String modeOrApi) {
        try {
            Method m = mSetAppApiOverride;
            if (m == null) {
                m = hostApiClass().getMethod("setAppApiOverride", String.class, String.class);
                mSetAppApiOverride = m;
            }
            Object res = m.invoke(null, packageName, modeOrApi);
            return res instanceof String ? (String) res : null;
        } catch (Throwable t) {
            return "{\"ok\":false,\"detail\":\"" + String.valueOf(t.getMessage()).replace("\"", "'") + "\"}";
        }
    }

    static String controlRuntimeSlotSafe(String slotId, String action) {
        try {
            Method m = mControlRuntimeSlot;
            if (m == null) {
                m = hostApiClass().getMethod("controlRuntimeSlot", String.class, String.class);
                mControlRuntimeSlot = m;
            }
            Object res = m.invoke(null, slotId, action);
            return res instanceof String ? (String) res : null;
        } catch (Throwable t) {
            return "{\"ok\":false,\"detail\":\"" + String.valueOf(t.getMessage()).replace("\"", "'") + "\"}";
        }
    }

    static String containerControlSafe(String slotId, String requestJson) {
        try {
            Method m = mContainerControl;
            if (m == null) {
                m = hostApiClass().getMethod("containerControl", String.class, String.class);
                mContainerControl = m;
            }
            Object res = m.invoke(null, slotId, requestJson);
            return res instanceof String ? (String) res : null;
        } catch (Throwable t) {
            return "{\"ok\":false,\"detail\":\"" + String.valueOf(t.getMessage()).replace("\"", "'") + "\"}";
        }
    }
}

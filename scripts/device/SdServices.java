/* SdServices —— 把系统服务换成进程内实现。
 *
 * 单进程运行时没有 system_server，也没有 binder servicemanager。
 * 框架里所有 ServiceManager.getService("xxx") 都会拿不到（甚至在 /dev/binder 上
 * 卡住或 abort）。这里做两件事：
 *
 *   1. 把 ServiceManager.sServiceManager 换成本地实现，它只查一张名字->binder 的表，
 *      查不到就返回 null —— 绝不碰 /dev/binder。
 *   2. 把我们自己的服务桩注册进去：package / window / display / mount。
 *      这些桩都是 Binder 子类，本地调用时 IMountService.Stub.asInterface() 会直接
 *      返回桩本身，不会走一次 IPC。
 *
 * 另外仍然把几个已经缓存过的单例直接注入一遍（兜底）：有些框架代码在第一次访问时
 * 就把 ServiceManager 的结果存到静态字段里了。
 */
import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;

import java.lang.reflect.Array;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Collections;
import java.util.List;

public final class SdServices {

    private SdServices() {
    }

    private static boolean installed = false;
    private static SdActivityManagerService activityManager;

    public static String installAll() throws Exception {
        if (!installed) {
            installServiceManager();
            activityManager = new SdActivityManagerService();
            installed = true;
        }
        activityManager.installFrameworkCache();
        register("activity", activityManager.asBinder());
        register("package", SdPackageManagerService.binder());
        register("window", SdWindowManager.binder());
        register("input", SdInputManager.binder());
        register("input_method", SdInputMethods.binder());
        register("clipboard", SdClipboard.binder());
        register("textservices", SdTextServices.binder());
        register("appwidget", SdAppWidgets.binder());
        register("display", SdDisplayShim.binder());
        register("mount", SdStorageManager.binder());
        register("user", SdUsers.binder());
        register("content", SdContentService.binder());
        register("connectivity", SdConnectivity.binder());
        register("netstats", SdNetworkStats.binder());
        register("wifi", SdWifi.binder());
        register("trust", SdKeyguard.binder());
        register("notification", SdNotificationPolicy.binder());
        register("audio", SdAudio.binder());
        register("media_router", SdMediaRouter.binder());
        if (android.os.Build.VERSION.SDK_INT == 28) register("sip", SdSipService.binder());
        register("power", SdPower.binder());
        register("thermalservice", SdThermal.binder());
        register("deviceidle", SdDeviceIdle.binder());
        register("batterystats", SdBattery.stats());
        register("batteryproperties", SdBattery.properties());
        register("alarm", SdAlarmManager.binder());
        register("jobscheduler", SdJobScheduler.binder());
        register("location", SdLocationManager.binder());
        register("vibrator", SdVibratorService.binder());
        register("bluetooth_manager", SdBluetoothService.binder());
        register("account", SdAccounts.binder());
        register("telephony.registry", SdTelephonyRegistry.binder());
        register("shortcut", SdShortcuts.binder());
        register("device_identifiers", SdDeviceIdentifiers.binder());
        register("webviewupdate", SdWebViewProvider.updateServiceBinder());
        registerOptionalStub("appops", "com.android.internal.app.IAppOpsService");
        registerOptionalStub("android.security.keystore", "android.security.IKeystoreService");
        registerOptionalStub("netpolicy", "android.net.INetworkPolicyManager");
        registerOptionalStub("isub", "com.android.internal.telephony.ISub");
        registerOptionalStub("phone", "com.android.internal.telephony.ITelephony");
        registerOptionalStub("iphonesubinfo", "com.android.internal.telephony.IPhoneSubInfo");

        StringBuilder sb = new StringBuilder("服务表: ");
        sb.append("activity/package/window/display/mount");

        // 兜底注入（这些静态字段可能在服务表生效前就被赋值成 null 了）
        sb.append(" | ").append(SdDisplayShim.install());
        sb.append(" | ").append(SdDisplayShim.installWindowManager());
        sb.append(" | ").append(SdDisplayShim.installPackageManager());
        return sb.toString();
    }

    public static SdActivityManagerService activityManager(){if(!installed)throw new IllegalStateException("Services not installed");return activityManager;}

    static void notifyTimeZoneChanged(String identifier) throws Exception {
        if (!installed) return;
        android.content.Intent intent = new android.content.Intent(android.content.Intent.ACTION_TIMEZONE_CHANGED);
        intent.putExtra("time-zone", identifier);
        activityManager.deliverBroadcast(intent, null, 0, null, null, null,
                android.os.Process.myUid() / 100000, false);
    }

    public static void bindApplication(android.content.pm.ApplicationInfo info) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        android.content.pm.ApplicationInfo current=new android.content.pm.ApplicationInfo(info);current.processName=SdApkPackage.processName();activityManager.bindApplication(current);
    }

    public static void setActivityResumed(boolean resumed) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        activityManager.setActivityResumed(resumed);
    }

    public static void registerActivity(IBinder token, android.content.pm.ActivityInfo info,
                                        android.content.Intent intent, int displayId) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        activityManager.registerActivity(token, info, intent, displayId);
    }

    public static android.app.ActivityManager.TaskDescription getActivityTaskDescription(IBinder token) {
        if (!installed) throw new IllegalStateException("Services are not installed");
        return activityManager.getActivityTaskDescription(token);
    }

    private static Object safeStubDefault(Class<?> rt) {
        if (rt == Void.TYPE) return null;
        if (rt == Boolean.TYPE) return Boolean.FALSE;
        if (rt == Integer.TYPE) return Integer.valueOf(0);
        if (rt == Long.TYPE) return Long.valueOf(0L);
        if (rt == Float.TYPE) return Float.valueOf(0f);
        if (rt == Double.TYPE) return Double.valueOf(0d);
        if (rt == Byte.TYPE) return Byte.valueOf((byte) 0);
        if (rt == Short.TYPE) return Short.valueOf((short) 0);
        if (rt == Character.TYPE) return Character.valueOf((char) 0);
        if (rt.isArray()) return Array.newInstance(rt.getComponentType(), 0);
        if (rt == List.class) return Collections.emptyList();
        return null;
    }

    private static void registerOptionalStub(final String serviceName, final String aidlClassName) {
        try {
            final Class<?> iface = Class.forName(aidlClassName);
            final Binder localBinder = new Binder();
            IInterface proxy = (IInterface) Proxy.newProxyInstance(
                    iface.getClassLoader(),
                    new Class<?>[]{iface},
                    new InvocationHandler() {
                        public Object invoke(Object p, Method m, Object[] a) {
                            String n = m.getName();
                            if ("asBinder".equals(n)) return localBinder;
                            if ("toString".equals(n)) return "SailDroidStub:" + serviceName;
                            if ("hashCode".equals(n)) return Integer.valueOf(System.identityHashCode(p));
                            if ("equals".equals(n)) return Boolean.valueOf(a != null && a.length > 0 && p == a[0]);
                            if ("appops".equals(serviceName)) {
                                if ("permissionToOpCode".equals(n)) return Integer.valueOf(-1);
                                if ("checkOperation".equals(n) || "noteOperation".equals(n)
                                        || "noteProxyOperation".equals(n) || "startOperation".equals(n)
                                        || "checkAudioOperation".equals(n) || "checkPackage".equals(n)) {
                                    return Integer.valueOf(0);
                                }
                            } else if ("android.security.keystore".equals(serviceName)) {
                                if ("state".equals(n) || "isEmpty".equals(n) || "del".equals(n)
                                        || "clear_uid".equals(n)) {
                                    return Integer.valueOf(1);
                                }
                                if ("exist".equals(n)) return Integer.valueOf(7);
                                if ("get".equals(n)) return null;
                                if ("list".equals(n)) return new String[0];
                                if (m.getReturnType() == Integer.TYPE) return Integer.valueOf(4);
                            } else if ("netpolicy".equals(serviceName)) {
                                if ("getRestrictBackgroundByCaller".equals(n)) return Integer.valueOf(1);
                                if ("getRestrictBackground".equals(n) || "isUidNetworkingBlocked".equals(n))
                                    return Boolean.FALSE;
                            } else if ("isub".equals(serviceName)) {
                                if (n.startsWith("getDefault") || "getSubId".equals(n) || "getSlotIndex".equals(n)) {
                                    if (m.getReturnType() == Integer.TYPE) return Integer.valueOf(-1);
                                }
                            } else if ("phone".equals(serviceName) || "iphonesubinfo".equals(serviceName)) {
                                if (n.startsWith("getDeviceId") || n.startsWith("getImei")
                                        || n.startsWith("getMeid") || n.startsWith("getSubscriberId")
                                        || n.startsWith("getIccSerialNumber") || n.startsWith("getNai")) {
                                    throw new SecurityException("UID " + Binder.getCallingUid()
                                            + " has no READ_PHONE_STATE identifier grant");
                                }
                                if ("isIdle".equals(n) || "isIdleForSubscriber".equals(n)) return Boolean.TRUE;
                            }
                            return safeStubDefault(m.getReturnType());
                        }
                    });
            localBinder.attachInterface(proxy, aidlClassName);
            register(serviceName, localBinder);
        } catch (Throwable ignored) {
        }
    }

    private static void installServiceManager() throws Exception {
        Class<?> sm = Class.forName("android.os.ServiceManager");
        Field f = sm.getDeclaredField("sServiceManager");
        f.setAccessible(true);
        f.set(null, SdServiceManagerStub.service());
    }

    private static void register(String name, IBinder binder) {
        SdServiceManagerStub.put(name, binder);
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Field c = sm.getDeclaredField("sCache");
            c.setAccessible(true);
            Object cache = c.get(null);
            if (cache instanceof java.util.HashMap) {
                @SuppressWarnings("unchecked")
                java.util.HashMap<String, IBinder> m = (java.util.HashMap<String, IBinder>) cache;
                m.put(name, binder);
            }
        } catch (Throwable ignored) {
            /* 缓存塞不进也没关系，走 sServiceManager 一样能查到 */
        }
    }
}

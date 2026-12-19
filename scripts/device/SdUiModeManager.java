import android.app.ActivityThread;
import android.app.IUiModeManager;
import android.app.UiModeManager;
import android.content.res.Configuration;
import android.os.Binder;
import android.os.IBinder;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/**
 * API 28 IUiModeManager backed by Sailfish OS Ambience color_scheme
 * (/desktop/jolla/theme/color_scheme: 0=dark, 1=light) plus explicit app overrides.
 */
public final class SdUiModeManager implements InvocationHandler {
    private static final SdUiModeManager INSTANCE = new SdUiModeManager();
    private static final long HOST_TTL_NS = 5_000_000_000L;

    private final Binder binder = new Binder();
    private final IUiModeManager service;
    private volatile int explicitNightMode = -1; // -1 = follow host ambience
    private volatile int cachedHostScheme = -2;  // -2=unprobed, -1=unavailable, 0=dark, 1=light
    private volatile long cachedHostAtNs = 0L;

    private SdUiModeManager() {
        service = (IUiModeManager) Proxy.newProxyInstance(
                IUiModeManager.class.getClassLoader(),
                new Class<?>[]{IUiModeManager.class},
                this);
        binder.attachInterface(service, "android.app.IUiModeManager");
    }

    public static IBinder binder() {
        return INSTANCE.binder;
    }

    private int hostColorScheme() {
        long now = System.nanoTime();
        int cached = cachedHostScheme;
        if (cached != -2 && (now - cachedHostAtNs) < HOST_TTL_NS) {
            return cached;
        }
        int scheme = -1;
        try {
            Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
            Object res = hostApi.getMethod("hostColorScheme").invoke(null);
            if (res instanceof Integer) {
                scheme = ((Integer) res).intValue();
            }
        } catch (Throwable ignored) {
            scheme = -1;
        }
        cachedHostScheme = scheme;
        cachedHostAtNs = now;
        return scheme;
    }

    public static int currentNightMode() {
        int exp = INSTANCE.explicitNightMode;
        if (exp == UiModeManager.MODE_NIGHT_YES || exp == UiModeManager.MODE_NIGHT_NO) {
            return exp;
        }
        int host = INSTANCE.hostColorScheme();
        if (host == 0) return UiModeManager.MODE_NIGHT_YES;
        return UiModeManager.MODE_NIGHT_NO;
    }

    public static boolean isCarMode() {
        return "1".equals(System.getenv("SAILDROID_PROJECTION"));
    }

    public static int effectiveUiMode() {
        int night = currentNightMode() == UiModeManager.MODE_NIGHT_YES
                ? Configuration.UI_MODE_NIGHT_YES
                : Configuration.UI_MODE_NIGHT_NO;
        int type = isCarMode() ? Configuration.UI_MODE_TYPE_CAR : Configuration.UI_MODE_TYPE_NORMAL;
        return type | night;
    }

    public static void refreshFromHost() {
        INSTANCE.cachedHostAtNs = 0L;
        try {
            ActivityThread thread = ActivityThread.currentActivityThread();
            if (thread != null) {
                SdActivityHost.applyDisplayConfiguration(thread);
            }
        } catch (Throwable ignored) {
        }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid UiModeManager";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];

        if ("getCurrentModeType".equals(name)) {
            return Integer.valueOf(Configuration.UI_MODE_TYPE_NORMAL);
        }
        if ("getNightMode".equals(name)) {
            int exp = explicitNightMode;
            return Integer.valueOf(exp >= 0 ? exp : currentNightMode());
        }
        if ("setNightMode".equals(name)) {
            int mode = (args != null && args.length > 0 && args[0] instanceof Integer)
                    ? ((Integer) args[0]).intValue() : UiModeManager.MODE_NIGHT_AUTO;
            if (mode == UiModeManager.MODE_NIGHT_YES || mode == UiModeManager.MODE_NIGHT_NO) {
                explicitNightMode = mode;
            } else {
                explicitNightMode = -1;
            }
            System.err.println("SDUIMODE=set_night_mode|mode=" + mode + "|effective=" + currentNightMode());
            refreshFromHost();
            return null;
        }
        if ("isUiModeLocked".equals(name) || "isNightModeLocked".equals(name)) {
            return Boolean.FALSE;
        }
        if ("enableCarMode".equals(name) || "disableCarMode".equals(name)) {
            return null;
        }
        return method.getReturnType() == Boolean.TYPE ? Boolean.FALSE
                : method.getReturnType() == Integer.TYPE ? Integer.valueOf(0) : null;
    }
}

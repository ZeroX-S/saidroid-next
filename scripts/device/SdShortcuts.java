import android.content.pm.IShortcutService;
import android.content.pm.ParceledListSlice;
import android.content.pm.ShortcutInfo;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;

/** In-memory API 28 ShortcutService reading framework ShortcutService limits. */
public final class SdShortcuts implements InvocationHandler {
    private static final SdShortcuts INSTANCE = new SdShortcuts();
    private final Binder binder = new Binder();
    private final IShortcutService service;
    private final LinkedHashMap<String, ShortcutInfo> dynamic = new LinkedHashMap<String, ShortcutInfo>();

    private SdShortcuts() {
        service = (IShortcutService) Proxy.newProxyInstance(
                IShortcutService.class.getClassLoader(),
                new Class<?>[]{IShortcutService.class}, this);
        binder.attachInterface(service, "android.content.pm.IShortcutService");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static int shortcutServiceInt(String fieldName) {
        try {
            Class<?> cls = Class.forName("com.android.server.pm.ShortcutService");
            Field field = cls.getDeclaredField(fieldName);
            field.setAccessible(true);
            return field.getInt(null);
        } catch (ReflectiveOperationException failure) {
            throw new IllegalStateException("Cannot read ShortcutService." + fieldName, failure);
        }
    }

    private static void verifyCaller(String packageName, int userId) {
        if (!SdApkPackage.NAME.equals(packageName)) {
            throw new SecurityException("Shortcut caller package differs: " + packageName);
        }
        requireLocalUser(userId);
    }

    private static void requireLocalUser(int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user shortcut access unavailable");
        }
    }

    private static ShortcutInfo cloneShortcut(ShortcutInfo info) {
        if (info == null || info.getId() == null || info.getId().isEmpty()) {
            throw new IllegalArgumentException("ShortcutInfo with non-empty ID required");
        }
        if (info.getPackage() != null && !SdApkPackage.NAME.equals(info.getPackage())) {
            throw new SecurityException("ShortcutInfo package differs");
        }
        Parcel p = Parcel.obtain();
        try {
            info.writeToParcel(p, 0);
            p.setDataPosition(0);
            return ShortcutInfo.CREATOR.createFromParcel(p);
        } finally {
            p.recycle();
        }
    }

    @SuppressWarnings("unchecked")
    private static List<ShortcutInfo> unpackSlice(Object arg) {
        if (arg == null) return Collections.emptyList();
        List<ShortcutInfo> list = ((ParceledListSlice<ShortcutInfo>) arg).getList();
        return list == null ? Collections.<ShortcutInfo>emptyList() : list;
    }

    @Override public synchronized Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid in-memory ShortcutService";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];
        if ("getMaxShortcutCountPerActivity".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            return shortcutServiceInt("DEFAULT_MAX_SHORTCUTS_PER_APP");
        }
        if ("getRemainingCallCount".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            return shortcutServiceInt("DEFAULT_MAX_UPDATES_PER_INTERVAL");
        }
        if ("getRateLimitResetTime".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            return 0L;
        }
        if ("getIconMaxDimensions".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            int dp = shortcutServiceInt("DEFAULT_MAX_ICON_DIMENSION_DP");
            return Math.max(1, Math.round(dp * (SdDisplayShim.DENSITY / 160f)));
        }
        if ("isRequestPinItemSupported".equals(name)) {
            requireLocalUser((Integer) args[0]);
            return false;
        }
        if ("requestPinShortcut".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[3]);
            return false;
        }
        if ("setDynamicShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[2]);
            List<ShortcutInfo> incoming = unpackSlice(args[1]);
            int max = shortcutServiceInt("DEFAULT_MAX_SHORTCUTS_PER_APP");
            if (incoming.size() > max) {
                throw new IllegalArgumentException("Max number of dynamic shortcuts exceeded");
            }
            LinkedHashMap<String, ShortcutInfo> next = new LinkedHashMap<String, ShortcutInfo>();
            for (ShortcutInfo item : incoming) {
                ShortcutInfo copy = cloneShortcut(item);
                next.put(copy.getId(), copy);
            }
            dynamic.clear();
            dynamic.putAll(next);
            return true;
        }
        if ("addDynamicShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[2]);
            List<ShortcutInfo> incoming = unpackSlice(args[1]);
            int max = shortcutServiceInt("DEFAULT_MAX_SHORTCUTS_PER_APP");
            LinkedHashMap<String, ShortcutInfo> next = new LinkedHashMap<String, ShortcutInfo>(dynamic);
            for (ShortcutInfo item : incoming) {
                ShortcutInfo copy = cloneShortcut(item);
                next.put(copy.getId(), copy);
            }
            if (next.size() > max) {
                throw new IllegalArgumentException("Max number of dynamic shortcuts exceeded");
            }
            dynamic.clear();
            dynamic.putAll(next);
            return true;
        }
        if ("updateShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[2]);
            for (ShortcutInfo item : unpackSlice(args[1])) {
                ShortcutInfo copy = cloneShortcut(item);
                if (dynamic.containsKey(copy.getId())) {
                    dynamic.put(copy.getId(), copy);
                }
            }
            return true;
        }
        if ("removeDynamicShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[2]);
            List<?> ids = (List<?>) args[1];
            if (ids != null) for (Object id : ids) dynamic.remove(id);
            return null;
        }
        if ("removeAllDynamicShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            dynamic.clear();
            return null;
        }
        if ("disableShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[4]);
            List<?> ids = (List<?>) args[1];
            if (ids != null) for (Object id : ids) dynamic.remove(id);
            return null;
        }
        if ("enableShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[2]);
            return null;
        }
        if ("getDynamicShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            ArrayList<ShortcutInfo> out = new ArrayList<ShortcutInfo>(dynamic.size());
            for (ShortcutInfo item : dynamic.values()) out.add(cloneShortcut(item));
            return new ParceledListSlice<ShortcutInfo>(out);
        }
        if ("getManifestShortcuts".equals(name) || "getPinnedShortcuts".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            return new ParceledListSlice<ShortcutInfo>(Collections.<ShortcutInfo>emptyList());
        }
        if ("reportShortcutUsed".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[2]);
            return null;
        }
        if ("onApplicationActive".equals(name)) {
            verifyCaller((String) args[0], (Integer) args[1]);
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("Shortcut service", method);
    }
}

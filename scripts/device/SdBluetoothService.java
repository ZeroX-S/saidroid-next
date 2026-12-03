import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.IBluetooth;
import android.bluetooth.IBluetoothManager;
import android.os.Binder;
import android.os.IBinder;
import android.os.ParcelUuid;
import java.lang.reflect.Array;
import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import org.json.JSONArray;
import org.json.JSONObject;

/** API 28 BluetoothManager & IBluetooth backend bridged to Sailfish OS BlueZ (org.bluez). */
public final class SdBluetoothService {
    public interface BluetoothBackend {
        String snapshotJson();
    }

    private static final long SNAPSHOT_TTL_NS = 1_500_000_000L;
    private static final String EMPTY_JSON =
            "{\"available\":false,\"powered\":false,\"discovering\":false,\"address\":\"\",\"name\":\"Sailfish\",\"devices\":[]}";

    private static final BluetoothBackend DEFAULT_BACKEND = new BluetoothBackend() {
        @Override public String snapshotJson() {
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                Object res = hostApi.getMethod("bluetoothSnapshot").invoke(null);
                if (res instanceof String && !((String) res).isEmpty()) return (String) res;
            } catch (Throwable ignored) {
            }
            return EMPTY_JSON;
        }
    };

    private static final class DeviceInfo {
        final String address;
        final String name;
        final boolean paired;
        final boolean connected;
        final int deviceClass;

        DeviceInfo(String address, String name, boolean paired, boolean connected, int deviceClass) {
            this.address = address;
            this.name = name;
            this.paired = paired;
            this.connected = connected;
            this.deviceClass = deviceClass;
        }
    }

    private static final class Snapshot {
        final boolean available;
        final boolean powered;
        final boolean discovering;
        final String address;
        final String name;
        final Map<String, DeviceInfo> devices;

        Snapshot(boolean available, boolean powered, boolean discovering,
                 String address, String name, Map<String, DeviceInfo> devices) {
            this.available = available;
            this.powered = powered;
            this.discovering = discovering;
            this.address = address;
            this.name = name;
            this.devices = devices;
        }
    }

    private static final SdBluetoothService INSTANCE = new SdBluetoothService();
    private static volatile Constructor<BluetoothDevice> deviceCtor;

    private final Binder managerBinder = new Binder();
    private final Binder adapterBinder = new Binder();
    private final IBluetoothManager managerProxy;
    private final IBluetooth adapterProxy;

    private volatile BluetoothBackend backend = DEFAULT_BACKEND;
    private volatile Snapshot cachedSnapshot;
    private volatile long cachedAtNs;

    private SdBluetoothService() {
        adapterProxy = (IBluetooth) Proxy.newProxyInstance(
                IBluetooth.class.getClassLoader(),
                new Class<?>[]{IBluetooth.class}, new AdapterHandler());
        adapterBinder.attachInterface(adapterProxy, "android.bluetooth.IBluetooth");

        managerProxy = (IBluetoothManager) Proxy.newProxyInstance(
                IBluetoothManager.class.getClassLoader(),
                new Class<?>[]{IBluetoothManager.class}, new ManagerHandler());
        managerBinder.attachInterface(managerProxy, "android.bluetooth.IBluetoothManager");
    }

    public static IBinder binder() { return INSTANCE.managerBinder; }

    public static String summaryStatus() {
        Snapshot s = INSTANCE.snapshot();
        if (!s.available) return "未检测到 BlueZ";
        int paired = 0, connected = 0;
        for (DeviceInfo d : s.devices.values()) {
            if (d.paired) paired++;
            if (d.connected) connected++;
        }
        return (s.powered ? "已开启" : "已关闭") + " (配对 " + paired + " / 已连 " + connected + ")";
    }

    static void setBackendForTesting(BluetoothBackend testBackend) {
        INSTANCE.backend = testBackend == null ? DEFAULT_BACKEND : testBackend;
        INSTANCE.cachedSnapshot = null;
        INSTANCE.cachedAtNs = 0L;
    }

    private Snapshot snapshot() {
        long now = System.nanoTime();
        Snapshot s = cachedSnapshot;
        if (s != null && (now - cachedAtNs) < SNAPSHOT_TTL_NS) {
            return s;
        }
        String raw = backend.snapshotJson();
        Snapshot parsed = parseSnapshot(raw);
        cachedSnapshot = parsed;
        cachedAtNs = now;
        return parsed;
    }

    private static Snapshot parseSnapshot(String raw) {
        Map<String, DeviceInfo> devices = new LinkedHashMap<String, DeviceInfo>();
        if (raw == null || raw.isEmpty()) {
            return new Snapshot(false, false, false, "", "Sailfish", devices);
        }
        try {
            JSONObject obj = new JSONObject(raw);
            boolean avail = obj.optBoolean("available", false);
            boolean powered = obj.optBoolean("powered", false);
            boolean discovering = obj.optBoolean("discovering", false);
            String address = obj.optString("address", "");
            String name = obj.optString("name", "Sailfish");
            JSONArray arr = obj.optJSONArray("devices");
            if (arr != null) {
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject item = arr.optJSONObject(i);
                    if (item == null) continue;
                    String devAddr = item.optString("address", "").trim().toUpperCase(Locale.US);
                    if (devAddr.isEmpty()) continue;
                    String devName = item.optString("name", devAddr);
                    boolean paired = item.optBoolean("paired", false);
                    boolean connected = item.optBoolean("connected", false);
                    int cls = item.optInt("deviceClass", 0);
                    devices.put(devAddr, new DeviceInfo(devAddr, devName, paired, connected, cls));
                }
            }
            return new Snapshot(avail, powered, discovering, address, name, devices);
        } catch (Throwable ignored) {
            return new Snapshot(false, false, false, "", "Sailfish", devices);
        }
    }

    private BluetoothDevice makeDevice(String address) {
        try {
            try {
                java.lang.reflect.Field svcField = BluetoothDevice.class.getDeclaredField("sService");
                svcField.setAccessible(true);
                if (svcField.get(null) == null) {
                    svcField.set(null, adapterProxy);
                }
            } catch (Throwable ignored) {
            }
            Constructor<BluetoothDevice> ctor = deviceCtor;
            if (ctor == null) {
                ctor = BluetoothDevice.class.getDeclaredConstructor(String.class);
                ctor.setAccessible(true);
                deviceCtor = ctor;
            }
            return ctor.newInstance(address);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Object safeDefault(Class<?> rt) {
        if (rt == Void.TYPE) return null;
        if (rt == Boolean.TYPE) return Boolean.FALSE;
        if (rt == Integer.TYPE) return Integer.valueOf(0);
        if (rt == Long.TYPE) return Long.valueOf(0L);
        if (rt == Float.TYPE) return Float.valueOf(0f);
        if (rt == Double.TYPE) return Double.valueOf(0d);
        if (rt.isArray()) return Array.newInstance(rt.getComponentType(), 0);
        if (rt == List.class) return Collections.emptyList();
        return null;
    }

    private static DeviceInfo findDevice(Snapshot s, Object arg) {
        if (!(arg instanceof BluetoothDevice)) return null;
        String addr = ((BluetoothDevice) arg).getAddress();
        if (addr == null) return null;
        return s.devices.get(addr.toUpperCase(Locale.US));
    }

    private static void enforceBluetoothPermission() {
        try {
            if (SdPackageManagerService.service().checkPermission(
                    "android.permission.BLUETOOTH", SdApkPackage.NAME, android.os.Process.myUid() / 100000)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                throw new SecurityException("Need BLUETOOTH permission");
            }
        } catch (SecurityException denied) {
            throw denied;
        } catch (Throwable ignored) {
        }
    }

    private final class ManagerHandler implements InvocationHandler {
        @Override public Object invoke(Object proxy, Method method, Object[] args) {
            String n = method.getName();
            if ("asBinder".equals(n)) return managerBinder;
            if ("toString".equals(n)) return "SailDroid BlueZ IBluetoothManager";
            if ("hashCode".equals(n)) return System.identityHashCode(proxy);
            if ("equals".equals(n)) return proxy == args[0];

            Snapshot s = snapshot();
            if ("registerAdapter".equals(n)) {
                return s.available ? adapterProxy : null;
            }
            if ("unregisterAdapter".equals(n)
                    || "registerStateChangeCallback".equals(n)
                    || "unregisterStateChangeCallback".equals(n)
                    || "unbindBluetoothProfileService".equals(n)) {
                return null;
            }
            if ("isEnabled".equals(n)) {
                enforceBluetoothPermission();
                return s.available && s.powered;
            }
            if ("getState".equals(n)) {
                enforceBluetoothPermission();
                return (s.available && s.powered) ? BluetoothAdapter.STATE_ON : BluetoothAdapter.STATE_OFF;
            }
            // API 28 restricts BluetoothAdapter.getAddress() to the constant placeholder MAC.
            if ("getAddress".equals(n)) {
                enforceBluetoothPermission();
                return "02:00:00:00:00:00";
            }
            if ("getName".equals(n)) {
                enforceBluetoothPermission();
                return s.name;
            }
            if ("isBleScanAlwaysAvailable".equals(n) || "isBleAppPresent".equals(n)) return false;
            if ("getBluetoothGatt".equals(n)) return null;
            return safeDefault(method.getReturnType());
        }
    }

    private final class AdapterHandler implements InvocationHandler {
        @Override public Object invoke(Object proxy, Method method, Object[] args) {
            String n = method.getName();
            if ("asBinder".equals(n)) return adapterBinder;
            if ("toString".equals(n)) return "SailDroid BlueZ IBluetooth";
            if ("hashCode".equals(n)) return System.identityHashCode(proxy);
            if ("equals".equals(n)) return proxy == args[0];

            Snapshot s = snapshot();
            if ("isEnabled".equals(n)) {
                enforceBluetoothPermission();
                return s.available && s.powered;
            }
            if ("getState".equals(n)) {
                enforceBluetoothPermission();
                return (s.available && s.powered) ? BluetoothAdapter.STATE_ON : BluetoothAdapter.STATE_OFF;
            }
            // API 28 restricts BluetoothAdapter.getAddress() to the constant placeholder MAC.
            if ("getAddress".equals(n)) {
                enforceBluetoothPermission();
                return "02:00:00:00:00:00";
            }
            if ("getName".equals(n)) {
                enforceBluetoothPermission();
                return s.name;
            }
            if ("isDiscovering".equals(n)) {
                enforceBluetoothPermission();
                return s.discovering;
            }
            if ("getScanMode".equals(n)) {
                enforceBluetoothPermission();
                return (s.available && s.powered)
                        ? BluetoothAdapter.SCAN_MODE_CONNECTABLE
                        : BluetoothAdapter.SCAN_MODE_NONE;
            }
            if ("getBondedDevices".equals(n)) {
                enforceBluetoothPermission();
                List<BluetoothDevice> list = new ArrayList<BluetoothDevice>();
                for (DeviceInfo d : s.devices.values()) {
                    if (!d.paired) continue;
                    BluetoothDevice bd = makeDevice(d.address);
                    if (bd != null) list.add(bd);
                }
                return list.toArray(new BluetoothDevice[list.size()]);
            }
            if ("getAdapterConnectionState".equals(n)) {
                enforceBluetoothPermission();
                for (DeviceInfo d : s.devices.values()) {
                    if (d.connected) return BluetoothAdapter.STATE_CONNECTED;
                }
                return BluetoothAdapter.STATE_DISCONNECTED;
            }
            if ("getProfileConnectionState".equals(n)) {
                int profile = args != null && args.length > 0 ? ((Integer) args[0]).intValue() : 0;
                // HEADSET=1, A2DP=2
                if (profile == 1 || profile == 2) {
                    for (DeviceInfo d : s.devices.values()) {
                        if (d.connected) return BluetoothAdapter.STATE_CONNECTED;
                    }
                }
                return BluetoothAdapter.STATE_DISCONNECTED;
            }
            if ("getRemoteName".equals(n) || "getRemoteAlias".equals(n)) {
                DeviceInfo d = findDevice(s, args != null && args.length > 0 ? args[0] : null);
                return d != null ? d.name : null;
            }
            if ("getBondState".equals(n)) {
                DeviceInfo d = findDevice(s, args != null && args.length > 0 ? args[0] : null);
                return (d != null && d.paired) ? BluetoothDevice.BOND_BONDED : BluetoothDevice.BOND_NONE;
            }
            if ("getConnectionState".equals(n)) {
                DeviceInfo d = findDevice(s, args != null && args.length > 0 ? args[0] : null);
                return (d != null && d.connected) ? BluetoothAdapter.STATE_CONNECTED : BluetoothAdapter.STATE_DISCONNECTED;
            }
            if ("getRemoteClass".equals(n)) {
                DeviceInfo d = findDevice(s, args != null && args.length > 0 ? args[0] : null);
                return d != null ? d.deviceClass : 0;
            }
            if ("getRemoteType".equals(n)) {
                DeviceInfo d = findDevice(s, args != null && args.length > 0 ? args[0] : null);
                return d != null ? BluetoothDevice.DEVICE_TYPE_DUAL : BluetoothDevice.DEVICE_TYPE_UNKNOWN;
            }
            if ("getBatteryLevel".equals(n)) return BluetoothDevice.BATTERY_LEVEL_UNKNOWN;
            if ("getUuids".equals(n) || "getRemoteUuids".equals(n)) return new ParcelUuid[0];
            if ("getMaxConnectedAudioDevices".equals(n)) return 1;
            return safeDefault(method.getReturnType());
        }
    }
}

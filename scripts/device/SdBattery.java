import android.content.Intent;
import android.os.*;
import android.os.health.HealthStatsParceler;
import android.os.health.HealthStatsWriter;
import android.os.health.UidHealthStats;
import com.android.internal.app.IBatteryStats;
import java.io.IOException;
import java.lang.reflect.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;

/** Read-only Android battery queries backed by the Linux power-supply device. */
public final class SdBattery implements InvocationHandler {
    private static volatile Path powerSupplyRoot = Paths.get("/sys/class/power_supply");
    private final Binder binder = new Binder();
    private final Object service;
    private static final SdBattery stats = new SdBattery(IBatteryStats.class, "com.android.internal.app.IBatteryStats");
    private static final SdBattery properties = new SdBattery(IBatteryPropertiesRegistrar.class, "android.os.IBatteryPropertiesRegistrar");

    private SdBattery(Class<?> type, String descriptor) {
        service = Proxy.newProxyInstance(type.getClassLoader(), new Class<?>[]{type}, this);
        binder.attachInterface((IInterface) service, descriptor);
    }

    public static IBinder stats() { return stats.binder; }
    public static IBinder properties() { return properties.binder; }
    static void setPowerSupplyRootForTest(Path root) { powerSupplyRoot = root; }

    private static Path uniqueBatteryDir() throws IOException {
        ArrayList<Path> candidates = new ArrayList<Path>();
        try (DirectoryStream<Path> supplies = Files.newDirectoryStream(powerSupplyRoot)) {
            for (Path path : supplies) {
                Path typeFile = path.resolve("type");
                if (!Files.isReadable(typeFile)) continue;
                String kind = new String(Files.readAllBytes(typeFile), StandardCharsets.UTF_8).trim();
                if ("Battery".equals(kind)) candidates.add(path);
            }
        }
        if (candidates.size() != 1) throw new IOException("A unique host battery is unavailable");
        return candidates.get(0);
    }

    private static String read(String property) throws IOException {
        return readFrom(uniqueBatteryDir(), property);
    }

    private static String readFrom(Path dir, String property) throws IOException {
        return new String(Files.readAllBytes(dir.resolve(property)), StandardCharsets.UTF_8).trim();
    }

    private static String readOptional(Path dir, String property, String fallback) {
        try {
            Path p = dir.resolve(property);
            if (!Files.isReadable(p)) return fallback;
            return new String(Files.readAllBytes(p), StandardCharsets.UTF_8).trim();
        } catch (IOException unavailable) {
            return fallback;
        }
    }

    private static int statusFrom(Path batteryDir) throws IOException {
        String state = readFrom(batteryDir, "status");
        if ("Charging".equals(state)) return BatteryManager.BATTERY_STATUS_CHARGING;
        if ("Discharging".equals(state)) return BatteryManager.BATTERY_STATUS_DISCHARGING;
        if ("Full".equals(state)) return BatteryManager.BATTERY_STATUS_FULL;
        if ("Not charging".equals(state)) return BatteryManager.BATTERY_STATUS_NOT_CHARGING;
        return BatteryManager.BATTERY_STATUS_UNKNOWN;
    }

    private static int status() throws IOException {
        return statusFrom(uniqueBatteryDir());
    }

    private static int healthFrom(Path batteryDir) {
        String raw = readOptional(batteryDir, "health", "Unknown");
        if ("Good".equalsIgnoreCase(raw)) return BatteryManager.BATTERY_HEALTH_GOOD;
        if ("Overheat".equalsIgnoreCase(raw)) return BatteryManager.BATTERY_HEALTH_OVERHEAT;
        if ("Dead".equalsIgnoreCase(raw)) return BatteryManager.BATTERY_HEALTH_DEAD;
        if ("Over voltage".equalsIgnoreCase(raw)) return BatteryManager.BATTERY_HEALTH_OVER_VOLTAGE;
        if ("Unspecified failure".equalsIgnoreCase(raw)) return BatteryManager.BATTERY_HEALTH_UNSPECIFIED_FAILURE;
        if ("Cold".equalsIgnoreCase(raw)) return BatteryManager.BATTERY_HEALTH_COLD;
        return BatteryManager.BATTERY_HEALTH_UNKNOWN;
    }

    private static int pluggedState(Path batteryDir) {
        int plugged = 0;
        try (DirectoryStream<Path> supplies = Files.newDirectoryStream(powerSupplyRoot)) {
            for (Path supply : supplies) {
                if (supply.equals(batteryDir)) continue;
                if (!"1".equals(readOptional(supply, "online", "0"))) continue;
                String kind = readOptional(supply, "type", "");
                if ("Mains".equals(kind) || "USB_DCP".equals(kind) || "USB_PD".equals(kind) || "USB_PD_DRP".equals(kind)) {
                    plugged |= BatteryManager.BATTERY_PLUGGED_AC;
                } else if (kind.startsWith("USB")) {
                    plugged |= BatteryManager.BATTERY_PLUGGED_USB;
                } else if ("Wireless".equals(kind)) {
                    plugged |= BatteryManager.BATTERY_PLUGGED_WIRELESS;
                }
            }
        } catch (IOException ignored) {}
        return plugged;
    }

    public static Intent stickyIntent() {
        try {
            Path batteryDir = uniqueBatteryDir();
            int level = Integer.parseInt(readFrom(batteryDir, "capacity"));
            if (level < 0 || level > 100) return null;
            int state = statusFrom(batteryDir);
            boolean present = !"0".equals(readOptional(batteryDir, "present", "1"));
            int health = healthFrom(batteryDir);
            int plugged = pluggedState(batteryDir);
            int voltageMv = 0;
            String rawVoltage = readOptional(batteryDir, "voltage_now", null);
            if (rawVoltage == null) rawVoltage = readOptional(batteryDir, "voltage_avg", null);
            if (rawVoltage != null && !rawVoltage.isEmpty()) {
                long v = Long.parseLong(rawVoltage);
                voltageMv = (int) (v > 100000L ? v / 1000L : v);
            }
            int tempTenthsC = 0;
            String rawTemp = readOptional(batteryDir, "temp", null);
            if (rawTemp != null && !rawTemp.isEmpty()) {
                tempTenthsC = Integer.parseInt(rawTemp);
            }
            String technology = readOptional(batteryDir, "technology", "");
            Intent intent = new Intent(Intent.ACTION_BATTERY_CHANGED);
            intent.addFlags(Intent.FLAG_RECEIVER_REGISTERED_ONLY_BEFORE_BOOT);
            intent.putExtra(BatteryManager.EXTRA_LEVEL, level);
            intent.putExtra(BatteryManager.EXTRA_SCALE, 100);
            intent.putExtra(BatteryManager.EXTRA_STATUS, state);
            intent.putExtra(BatteryManager.EXTRA_PLUGGED, plugged);
            intent.putExtra(BatteryManager.EXTRA_HEALTH, health);
            intent.putExtra(BatteryManager.EXTRA_PRESENT, present);
            intent.putExtra(BatteryManager.EXTRA_VOLTAGE, voltageMv);
            intent.putExtra(BatteryManager.EXTRA_TEMPERATURE, tempTenthsC);
            intent.putExtra(BatteryManager.EXTRA_TECHNOLOGY, technology);
            return intent;
        } catch (IOException | NumberFormatException unavailable) {
            return null;
        }
    }

    public static boolean charging() {
        try {
            int s = status();
            return s == BatteryManager.BATTERY_STATUS_CHARGING || s == BatteryManager.BATTERY_STATUS_FULL;
        } catch (IOException unavailable) {
            return false;
        }
    }

    public static boolean batteryNotLow() {
        try {
            Path dir = uniqueBatteryDir();
            int s = statusFrom(dir);
            if (s == BatteryManager.BATTERY_STATUS_CHARGING || s == BatteryManager.BATTERY_STATUS_FULL) return true;
            int level = Integer.parseInt(readFrom(dir, "capacity"));
            return level > 15;
        } catch (IOException | NumberFormatException unavailable) {
            return true;
        }
    }

    private static HealthStatsParceler emptyUidHealthStats() {
        return new HealthStatsParceler(new HealthStatsWriter(UidHealthStats.CONSTANTS));
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if (name.equals("asBinder")) return binder;
        if (name.equals("toString")) return "Host battery read-only service";
        if (name.equals("hashCode")) return System.identityHashCode(proxy);
        if (name.equals("equals")) return proxy == args[0];
        if (name.equals("getProperty")) {
            int id = (Integer) args[0];
            BatteryProperty result = (BatteryProperty) args[1];
            long value;
            try {
                switch (id) {
                    case BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER: value = Long.parseLong(read("charge_counter")); break;
                    case BatteryManager.BATTERY_PROPERTY_CURRENT_NOW: value = Long.parseLong(read("current_now")); break;
                    case BatteryManager.BATTERY_PROPERTY_CURRENT_AVERAGE: value = Long.parseLong(read("current_avg")); break;
                    case BatteryManager.BATTERY_PROPERTY_CAPACITY:
                        value = Long.parseLong(read("capacity"));
                        if (value < 0 || value > 100) throw new IOException("Host battery capacity outside range");
                        break;
                    case BatteryManager.BATTERY_PROPERTY_ENERGY_COUNTER: value = Math.multiplyExact(Long.parseLong(read("energy_now")), 1000); break;
                    case BatteryManager.BATTERY_PROPERTY_STATUS: value = status(); break;
                    default: return -1;
                }
            } catch (IOException unavailable) { return -1; }
            result.setLong(value);
            System.err.println("SDBATTERY=property|id=" + id + "|source=power_supply");
            return 0;
        }
        if (name.equals("isCharging")) {
            int state = status();
            return state == BatteryManager.BATTERY_STATUS_CHARGING || state == BatteryManager.BATTERY_STATUS_FULL;
        }
        if (name.equals("computeChargeTimeRemaining") || name.equals("computeBatteryTimeRemaining")) {
            try {
                return Math.multiplyExact(Long.parseLong(read(name.equals("computeChargeTimeRemaining") ? "time_to_full_now" : "time_to_empty_now")), 1000);
            } catch (IOException unavailable) { return -1L; }
        }
        if (name.equals("takeUidSnapshot")) {
            if ((Integer) args[0] != android.os.Process.myUid()) {
                throw new SecurityException("Cross-UID battery health snapshot unavailable");
            }
            return emptyUidHealthStats();
        }
        if (name.equals("takeUidSnapshots")) {
            int[] uids = (int[]) args[0];
            if (uids == null) throw new IllegalArgumentException("UID array required");
            HealthStatsParceler[] out = new HealthStatsParceler[uids.length];
            for (int i = 0; i < uids.length; i++) {
                if (uids[i] != android.os.Process.myUid()) {
                    throw new SecurityException("Cross-UID battery health snapshot unavailable");
                }
                out[i] = emptyUidHealthStats();
            }
            return out;
        }
        throw SdRuntimeDiagnostics.unsupported("Host battery service", method);
    }
}

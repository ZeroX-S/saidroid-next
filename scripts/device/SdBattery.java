import android.content.Intent;
import android.os.*;
import android.os.health.HealthStatsParceler;
import android.os.health.HealthStatsWriter;
import android.os.health.UidHealthStats;
import com.android.internal.app.IBatteryStats;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.lang.reflect.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;

/** Read-only Android battery queries backed by the Linux power-supply device. */
public final class SdBattery implements InvocationHandler {
    private static final Path DEFAULT_POWER_SUPPLY_ROOT = Paths.get("/sys/class/power_supply");
    private static volatile Path powerSupplyRoot = DEFAULT_POWER_SUPPLY_ROOT;
    private static volatile Path cachedRoot;
    private static volatile Path cachedBatteryDir;
    private static volatile Path[] cachedOtherSupplies;
    private static final ThreadLocal<byte[]> SMALL_BUF = new ThreadLocal<byte[]>() {
        @Override protected byte[] initialValue() { return new byte[128]; }
    };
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
    static void setPowerSupplyRootForTest(Path root) {
        powerSupplyRoot = root;
        cachedRoot = null;
        cachedBatteryDir = null;
        cachedOtherSupplies = null;
    }

    private static String readSmallFile(Path file) throws IOException {
        File raw = file.toFile();
        byte[] buf = SMALL_BUF.get();
        int total = 0;
        try (FileInputStream in = new FileInputStream(raw)) {
            while (total < buf.length) {
                int n = in.read(buf, total, buf.length - total);
                if (n <= 0) break;
                total += n;
            }
        }
        int start = 0;
        int end = total;
        while (start < end && (buf[start] & 0xff) <= 32) start++;
        while (end > start && (buf[end - 1] & 0xff) <= 32) end--;
        return new String(buf, start, end - start, StandardCharsets.UTF_8);
    }

    private static Path uniqueBatteryDir() throws IOException {
        Path root = powerSupplyRoot;
        Path hit = cachedBatteryDir;
        if (hit != null && root == cachedRoot && Files.isDirectory(hit)) {
            return hit;
        }
        ArrayList<Path> batteries = new ArrayList<Path>();
        ArrayList<Path> others = new ArrayList<Path>();
        try (DirectoryStream<Path> supplies = Files.newDirectoryStream(root)) {
            for (Path path : supplies) {
                Path typeFile = path.resolve("type");
                if (!Files.isReadable(typeFile)) continue;
                String kind = readSmallFile(typeFile);
                if ("Battery".equals(kind)) batteries.add(path);
                else others.add(path);
            }
        }
        if (batteries.isEmpty()) throw new IOException("A unique host battery is unavailable");
        Path resolved = null;
        if (batteries.size() == 1) {
            resolved = batteries.get(0);
        } else {
            for (Path candidate : batteries) {
                if ("battery".equals(candidate.getFileName().toString())) {
                    resolved = candidate;
                    break;
                }
            }
            if (resolved == null) throw new IOException("A unique host battery is unavailable");
        }
        if (root == DEFAULT_POWER_SUPPLY_ROOT) {
            cachedOtherSupplies = others.toArray(new Path[others.size()]);
            cachedBatteryDir = resolved;
            cachedRoot = root;
        }
        return resolved;
    }

    private static String read(String property) throws IOException {
        return readFrom(uniqueBatteryDir(), property);
    }

    private static String readFrom(Path dir, String property) throws IOException {
        return readSmallFile(dir.resolve(property));
    }

    private static String readOptional(Path dir, String property, String fallback) {
        try {
            Path p = dir.resolve(property);
            if (!Files.isReadable(p)) return fallback;
            return readSmallFile(p);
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

    private static int classifyPluggedSupply(Path supply) {
        if (!"1".equals(readOptional(supply, "online", "0"))) return 0;
        String kind = readOptional(supply, "type", "");
        if ("Mains".equals(kind) || "USB_DCP".equals(kind) || "USB_PD".equals(kind) || "USB_PD_DRP".equals(kind)) {
            return BatteryManager.BATTERY_PLUGGED_AC;
        }
        if (kind.startsWith("USB")) {
            return BatteryManager.BATTERY_PLUGGED_USB;
        }
        if ("Wireless".equals(kind)) {
            return BatteryManager.BATTERY_PLUGGED_WIRELESS;
        }
        return 0;
    }

    private static int pluggedState(Path batteryDir) {
        int plugged = 0;
        Path root = powerSupplyRoot;
        Path[] cached = cachedOtherSupplies;
        if (cached != null && root == cachedRoot) {
            for (Path supply : cached) {
                plugged |= classifyPluggedSupply(supply);
            }
            return plugged;
        }
        try (DirectoryStream<Path> supplies = Files.newDirectoryStream(root)) {
            for (Path supply : supplies) {
                if (supply.equals(batteryDir)) continue;
                plugged |= classifyPluggedSupply(supply);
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
        switch (name) {
            case "asBinder": return binder;
            case "toString": return "Host battery read-only service";
            case "hashCode": return System.identityHashCode(proxy);
            case "equals": return proxy == args[0];
            case "getProperty": {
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
            case "isCharging": {
                int state = status();
                return state == BatteryManager.BATTERY_STATUS_CHARGING || state == BatteryManager.BATTERY_STATUS_FULL;
            }
            case "computeChargeTimeRemaining":
            case "computeBatteryTimeRemaining": {
                try {
                    return Math.multiplyExact(Long.parseLong(read("computeChargeTimeRemaining".equals(name) ? "time_to_full_now" : "time_to_empty_now")), 1000);
                } catch (IOException unavailable) { return -1L; }
            }
            case "takeUidSnapshot": {
                if ((Integer) args[0] != android.os.Process.myUid()) {
                    throw new SecurityException("Cross-UID battery health snapshot unavailable");
                }
                return emptyUidHealthStats();
            }
            case "takeUidSnapshots": {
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
            default:
                throw SdRuntimeDiagnostics.unsupported("Host battery service", method);
        }
    }
}

import android.Manifest;
import android.content.pm.PackageManager;
import android.location.Criteria;
import android.location.ILocationListener;
import android.location.ILocationManager;
import android.location.Location;
import android.location.LocationManager;
import android.location.LocationRequest;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.os.SystemClock;
import com.android.internal.location.ProviderProperties;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** API 28 LocationManager backend bridged to Sailfish OS Geoclue (Hybris GPS / Mlsdb). */
public final class SdLocationManager implements InvocationHandler {
    public interface LocationBackend {
        boolean available();
        /** Returns [fields, timestampSec, lat, lon, alt, horizAccuracyMeters] or null. */
        double[] getPosition(boolean fine);
    }

    public interface PermissionChecker {
        boolean hasPermission(String permission);
    }

    private static final List<String> PROVIDERS = Collections.unmodifiableList(
            Arrays.asList(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER, LocationManager.PASSIVE_PROVIDER));
    private static final long AVAILABILITY_TTL_NS = 5_000_000_000L;
    private static final long FIX_CACHE_TTL_NS = 1_500_000_000L;

    private static final LocationBackend DEFAULT_BACKEND = new LocationBackend() {
        private volatile int cachedAvailable = -1;
        private volatile long cachedAtNs = 0L;

        @Override public boolean available() {
            long now = System.nanoTime();
            int state = cachedAvailable;
            if (state >= 0 && (now - cachedAtNs) < AVAILABILITY_TTL_NS) {
                return state == 1;
            }
            boolean ok = false;
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                Object res = hostApi.getMethod("locationAvailable").invoke(null);
                ok = Boolean.TRUE.equals(res);
            } catch (Throwable ignored) {
                ok = false;
            }
            cachedAvailable = ok ? 1 : 0;
            cachedAtNs = now;
            return ok;
        }

        @Override public double[] getPosition(boolean fine) {
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                Object res = hostApi.getMethod("locationGetPosition", boolean.class).invoke(null, Boolean.valueOf(fine));
                if (res instanceof double[]) return (double[]) res;
            } catch (Throwable ignored) {
            }
            return null;
        }
    };

    private static final PermissionChecker DEFAULT_PERMS = new PermissionChecker() {
        @Override public boolean hasPermission(String permission) {
            try {
                return SdPackageManagerService.service().checkPermission(
                        permission, SdApkPackage.NAME, Process.myUid() / 100000)
                        == PackageManager.PERMISSION_GRANTED;
            } catch (Throwable ignored) {
                return false;
            }
        }
    };

    private static final SdLocationManager INSTANCE = new SdLocationManager();

    private final Binder binder = new Binder();
    private final ILocationManager service;
    private final Object pollLock = new Object();
    private final Map<IBinder, ListenerEntry> listeners = new LinkedHashMap<IBinder, ListenerEntry>();

    private volatile LocationBackend backend = DEFAULT_BACKEND;
    private volatile PermissionChecker permissionChecker = DEFAULT_PERMS;
    private volatile boolean hostForeground = true;
    private volatile long minPollIntervalMs = 1000L;
    private volatile Location lastFix;
    private volatile long lastFixNs;
    private Thread pollThread;

    private static final class ListenerEntry {
        final ILocationListener listener;
        final String provider;
        final boolean fine;
        final long intervalMs;
        int remainingUpdates;
        long nextDueMs;

        ListenerEntry(ILocationListener listener, String provider, boolean fine, long intervalMs, int numUpdates) {
            this.listener = listener;
            this.provider = provider;
            this.fine = fine;
            this.intervalMs = intervalMs;
            this.remainingUpdates = numUpdates;
            this.nextDueMs = 0L;
        }
    }

    private SdLocationManager() {
        service = (ILocationManager) Proxy.newProxyInstance(
                ILocationManager.class.getClassLoader(),
                new Class<?>[]{ILocationManager.class}, this);
        binder.attachInterface(service, "android.location.ILocationManager");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    public static boolean isHostLocationAvailable() {
        return INSTANCE.backend.available();
    }

    public static void setHostForeground(boolean foreground) {
        synchronized (INSTANCE.pollLock) {
            if (INSTANCE.hostForeground == foreground) return;
            INSTANCE.hostForeground = foreground;
            if (foreground) INSTANCE.pollLock.notifyAll();
        }
    }

    static void setBackendForTesting(LocationBackend testBackend) {
        synchronized (INSTANCE.pollLock) {
            INSTANCE.listeners.clear();
            INSTANCE.lastFix = null;
            INSTANCE.lastFixNs = 0L;
            INSTANCE.backend = testBackend == null ? DEFAULT_BACKEND : testBackend;
            INSTANCE.pollLock.notifyAll();
        }
    }

    static void setPermissionCheckerForTesting(PermissionChecker checker) {
        INSTANCE.permissionChecker = checker == null ? DEFAULT_PERMS : checker;
    }

    static void setMinPollIntervalForTesting(long ms) {
        INSTANCE.minPollIntervalMs = Math.max(10L, ms);
    }

    private static void requireLocalUser(int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user location query unavailable");
        }
    }

    private boolean isKnownProvider(String provider) {
        return LocationManager.GPS_PROVIDER.equals(provider)
                || LocationManager.NETWORK_PROVIDER.equals(provider)
                || LocationManager.PASSIVE_PROVIDER.equals(provider);
    }

    private boolean hasFinePermission() {
        return permissionChecker.hasPermission(Manifest.permission.ACCESS_FINE_LOCATION);
    }

    private boolean hasCoarsePermission() {
        return permissionChecker.hasPermission(Manifest.permission.ACCESS_COARSE_LOCATION);
    }

    private void requireLocationPermission(boolean requireFine) {
        if (requireFine) {
            if (!hasFinePermission()) {
                throw new SecurityException("Requires ACCESS_FINE_LOCATION permission");
            }
        } else if (!hasFinePermission() && !hasCoarsePermission()) {
            throw new SecurityException("Requires ACCESS_FINE_LOCATION or ACCESS_COARSE_LOCATION permission");
        }
    }

    private Location fetchLocation(String requestedProvider, boolean fine, boolean allowCache) {
        if (!backend.available()) return null;
        long nowNs = System.nanoTime();
        Location cached = lastFix;
        if (allowCache && cached != null && (nowNs - lastFixNs) < FIX_CACHE_TTL_NS) {
            Location copy = new Location(cached);
            if (requestedProvider != null) copy.setProvider(requestedProvider);
            return copy;
        }
        double[] raw = backend.getPosition(fine);
        if (raw == null || raw.length < 6) return null;
        int fields = (int) raw[0];
        if ((fields & 0x3) != 0x3) return null;
        String provider = requestedProvider != null
                ? requestedProvider
                : (fine ? LocationManager.GPS_PROVIDER : LocationManager.NETWORK_PROVIDER);
        Location loc = new Location(provider);
        loc.setLatitude(raw[2]);
        loc.setLongitude(raw[3]);
        if ((fields & 0x4) != 0) loc.setAltitude(raw[4]);
        float acc = (float) raw[5];
        if (acc <= 0f || Float.isNaN(acc)) acc = fine ? 15.0f : 50.0f;
        loc.setAccuracy(acc);
        long tsMs = raw[1] > 1_000_000_000.0 ? (long) (raw[1] * 1000.0) : System.currentTimeMillis();
        loc.setTime(tsMs);
        try {
            loc.setElapsedRealtimeNanos(SystemClock.elapsedRealtimeNanos());
        } catch (Throwable ignored) {
            loc.setElapsedRealtimeNanos(System.nanoTime());
        }
        lastFix = loc;
        lastFixNs = nowNs;
        return new Location(loc);
    }

    private void ensurePollerRunningLocked() {
        if (pollThread != null && pollThread.isAlive()) {
            pollLock.notifyAll();
            return;
        }
        pollThread = new Thread(new Runnable() {
            @Override public void run() {
                pollLoop();
            }
        }, "SailDroid-LocationPoller");
        pollThread.setDaemon(true);
        pollThread.start();
    }

    private void pollLoop() {
        while (true) {
            List<ListenerEntry> due = new ArrayList<ListenerEntry>();
            long waitMs = 1000L;
            synchronized (pollLock) {
                if (listeners.isEmpty()) {
                    pollThread = null;
                    return;
                }
                if (!hostForeground) {
                    try {
                        pollLock.wait(2000L);
                    } catch (InterruptedException ignored) {
                    }
                    continue;
                }
                long nowMs = SystemClock.uptimeMillis();
                long soonest = Long.MAX_VALUE;
                for (ListenerEntry entry : listeners.values()) {
                    if (entry.nextDueMs <= nowMs) {
                        due.add(entry);
                    } else {
                        soonest = Math.min(soonest, entry.nextDueMs - nowMs);
                    }
                }
                if (due.isEmpty()) {
                    waitMs = Math.max(20L, Math.min(2000L, soonest));
                    try {
                        pollLock.wait(waitMs);
                    } catch (InterruptedException ignored) {
                    }
                    continue;
                }
            }

            long deliveredAt = SystemClock.uptimeMillis();
            boolean anyFine = false;
            for (ListenerEntry entry : due) {
                if (entry.fine) { anyFine = true; break; }
            }
            Location fix = fetchLocation(null, anyFine, false);
            synchronized (pollLock) {
                for (ListenerEntry entry : due) {
                    IBinder key = entry.listener.asBinder();
                    if (!listeners.containsKey(key)) continue;
                    entry.nextDueMs = deliveredAt + entry.intervalMs;
                    if (fix == null) continue;
                    Location out = new Location(fix);
                    out.setProvider(entry.provider);
                    try {
                        entry.listener.onLocationChanged(out);
                        if (entry.remainingUpdates > 0 && entry.remainingUpdates < Integer.MAX_VALUE) {
                            entry.remainingUpdates--;
                            if (entry.remainingUpdates <= 0) {
                                listeners.remove(key);
                            }
                        }
                    } catch (Throwable dead) {
                        listeners.remove(key);
                    }
                }
            }
        }
    }

    private ProviderProperties propertiesFor(String provider) {
        if (LocationManager.GPS_PROVIDER.equals(provider)) {
            return new ProviderProperties(false, true, false, false, true, true, true,
                    Criteria.POWER_HIGH, Criteria.ACCURACY_FINE);
        }
        if (LocationManager.NETWORK_PROVIDER.equals(provider)) {
            return new ProviderProperties(true, false, true, false, false, false, false,
                    Criteria.POWER_LOW, Criteria.ACCURACY_COARSE);
        }
        if (LocationManager.PASSIVE_PROVIDER.equals(provider)) {
            return new ProviderProperties(false, false, false, false, false, false, false,
                    Criteria.POWER_LOW, Criteria.ACCURACY_COARSE);
        }
        return null;
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if ("asBinder".equals(name)) return binder;
        if ("toString".equals(name)) return "SailDroid Geoclue LocationManager";
        if ("hashCode".equals(name)) return System.identityHashCode(proxy);
        if ("equals".equals(name)) return proxy == args[0];

        boolean avail = backend.available();

        if ("getAllProviders".equals(name)) {
            return avail ? new ArrayList<String>(PROVIDERS) : Collections.<String>emptyList();
        }
        if ("getProviders".equals(name)) {
            if (!avail) return Collections.<String>emptyList();
            Criteria criteria = (args != null && args.length > 0 && args[0] instanceof Criteria)
                    ? (Criteria) args[0] : null;
            if (criteria != null && criteria.getAccuracy() == Criteria.ACCURACY_FINE) {
                return new ArrayList<String>(Arrays.asList(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER));
            }
            return new ArrayList<String>(PROVIDERS);
        }
        if ("getBestProvider".equals(name)) {
            if (!avail) return null;
            Criteria criteria = (args != null && args.length > 0 && args[0] instanceof Criteria)
                    ? (Criteria) args[0] : null;
            if (criteria != null && criteria.getPowerRequirement() == Criteria.POWER_LOW
                    && criteria.getAccuracy() != Criteria.ACCURACY_FINE) {
                return LocationManager.NETWORK_PROVIDER;
            }
            return LocationManager.GPS_PROVIDER;
        }
        if ("getProviderProperties".equals(name)) {
            if (!avail) return null;
            String provider = args != null && args.length > 0 ? (String) args[0] : null;
            return propertiesFor(provider);
        }
        if ("getLastLocation".equals(name)) {
            if (!avail) return null;
            LocationRequest req = (args != null && args.length > 0 && args[0] instanceof LocationRequest)
                    ? (LocationRequest) args[0] : null;
            String provider = req != null ? req.getProvider() : null;
            boolean wantFine = LocationManager.GPS_PROVIDER.equals(provider);
            requireLocationPermission(wantFine);
            boolean useFine = hasFinePermission() && !LocationManager.NETWORK_PROVIDER.equals(provider);
            return fetchLocation(provider, useFine, true);
        }
        if ("getNetworkProviderPackage".equals(name) || "getGnssHardwareModelName".equals(name)) {
            return null;
        }
        if ("isProviderEnabledForUser".equals(name)) {
            requireLocalUser((Integer) args[1]);
            String provider = (String) args[0];
            return avail && isKnownProvider(provider);
        }
        if ("isLocationEnabledForUser".equals(name)) {
            requireLocalUser((Integer) args[0]);
            return avail;
        }
        if ("requestLocationUpdates".equals(name)) {
            LocationRequest request = (LocationRequest) args[0];
            String provider = request == null ? LocationManager.FUSED_PROVIDER : request.getProvider();
            if (!avail || (!isKnownProvider(provider) && !LocationManager.FUSED_PROVIDER.equals(provider))) {
                throw new IllegalArgumentException("provider doesn't exist: " + provider);
            }
            if (LocationManager.FUSED_PROVIDER.equals(provider)) {
                provider = hasFinePermission() ? LocationManager.GPS_PROVIDER : LocationManager.NETWORK_PROVIDER;
            }
            boolean requireFine = LocationManager.GPS_PROVIDER.equals(provider);
            requireLocationPermission(requireFine);
            ILocationListener listener = (ILocationListener) args[1];
            if (listener != null) {
                long rawInterval = request != null ? request.getInterval() : 5000L;
                long interval = Math.max(minPollIntervalMs, Math.min(60_000L, rawInterval <= 0 ? 5000L : rawInterval));
                int numUpdates = request != null ? request.getNumUpdates() : Integer.MAX_VALUE;
                if (numUpdates <= 0) numUpdates = Integer.MAX_VALUE;
                boolean fine = hasFinePermission() && !LocationManager.NETWORK_PROVIDER.equals(provider);
                synchronized (pollLock) {
                    listeners.put(listener.asBinder(), new ListenerEntry(listener, provider, fine, interval, numUpdates));
                    ensurePollerRunningLocked();
                }
            }
            return null;
        }
        if ("requestGeofence".equals(name)) {
            LocationRequest request = (LocationRequest) args[0];
            String provider = request == null ? null : request.getProvider();
            throw new IllegalArgumentException("provider doesn't exist: " + provider);
        }
        if ("requestSingleUpdate".equals(name)) {
            String provider = args != null && args.length > 0 ? String.valueOf(args[0]) : null;
            if (!avail || !isKnownProvider(provider)) {
                throw new IllegalArgumentException("provider doesn't exist: " + provider);
            }
            return null;
        }
        if ("providerMeetsCriteria".equals(name)) {
            String provider = (String) args[0];
            if (!avail || !isKnownProvider(provider)) {
                throw new IllegalArgumentException("provider doesn't exist: " + provider);
            }
            return true;
        }
        if ("removeUpdates".equals(name)) {
            ILocationListener listener = args != null && args.length > 0 ? (ILocationListener) args[0] : null;
            if (listener != null) {
                synchronized (pollLock) {
                    listeners.remove(listener.asBinder());
                    pollLock.notifyAll();
                }
            }
            return null;
        }
        if ("removeGeofence".equals(name)
                || "unregisterGnssStatusCallback".equals(name)
                || "removeGnssMeasurementsListener".equals(name)
                || "removeGnssNavigationMessageListener".equals(name)
                || "removeGnssBatchingCallback".equals(name)
                || "locationCallbackFinished".equals(name)) {
            return null;
        }
        if ("registerGnssStatusCallback".equals(name)
                || "addGnssMeasurementsListener".equals(name)
                || "addGnssNavigationMessageListener".equals(name)
                || "addGnssBatchingCallback".equals(name)
                || "geocoderIsPresent".equals(name)
                || "sendExtraCommand".equals(name)) {
            return false;
        }
        if ("getGnssYearOfHardware".equals(name) || "getGnssBatchSize".equals(name)) return 0;
        if ("getBackgroundThrottlingWhitelist".equals(name)) return new String[0];
        throw SdRuntimeDiagnostics.unsupported("Location service", method);
    }
}

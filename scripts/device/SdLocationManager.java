import android.Manifest;
import android.app.ActivityThread;
import android.app.PendingIntent;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.location.Criteria;
import android.location.IGnssStatusListener;
import android.location.ILocationListener;
import android.location.ILocationManager;
import android.location.Location;
import android.location.LocationManager;
import android.location.LocationRequest;
import android.os.Binder;
import android.os.Bundle;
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
        /** Returns [fields, timestampSec, lat, lon, alt, horizAccuracyMeters, ...] or null. */
        double[] getPosition(boolean fine);
        default void release() {}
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

        @Override public void release() {
            try {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                hostApi.getMethod("locationRelease").invoke(null);
            } catch (Throwable ignored) {
            }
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
    private final Map<IBinder, GnssEntry> gnssListeners = new LinkedHashMap<IBinder, GnssEntry>();

    private static final class GnssEntry {
        final IGnssStatusListener listener;
        boolean firstFixSent;
        GnssEntry(IGnssStatusListener listener) {
            this.listener = listener;
        }
    }

    private volatile LocationBackend backend = DEFAULT_BACKEND;
    private volatile PermissionChecker permissionChecker = DEFAULT_PERMS;
    private volatile boolean hostForeground = true;
    private volatile boolean foregroundServiceActive = false;
    private volatile long minPollIntervalMs = 1000L;
    private volatile Location lastFix;
    private volatile boolean lastFixIsGps;
    private volatile int lastFixSatellites;
    private volatile long lastFixNs;
    private volatile int lastLoggedSource = -1;
    private Thread pollThread;

    private static final class ListenerEntry {
        final ILocationListener listener;
        final PendingIntent pendingIntent;
        final String provider;
        final boolean fine;
        final long intervalMs;
        int remainingUpdates;
        long nextDueMs;

        ListenerEntry(ILocationListener listener, PendingIntent pendingIntent, String provider,
                      boolean fine, long intervalMs, int numUpdates) {
            this.listener = listener;
            this.pendingIntent = pendingIntent;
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

    public static void setForegroundServiceActive(boolean active) {
        synchronized (INSTANCE.pollLock) {
            if (INSTANCE.foregroundServiceActive == active) return;
            INSTANCE.foregroundServiceActive = active;
            if (active) INSTANCE.pollLock.notifyAll();
        }
    }

    static void setBackendForTesting(LocationBackend testBackend) {
        synchronized (INSTANCE.pollLock) {
            INSTANCE.listeners.clear();
            INSTANCE.lastFix = null;
            INSTANCE.lastFixIsGps = false;
            INSTANCE.lastFixSatellites = 0;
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
        boolean isGpsFix = raw.length >= 10 ? (raw[9] >= 0.5) : fine;
        int satCount = 0;
        if (isGpsFix) {
            satCount = (raw.length >= 11 && raw[10] > 0.0)
                    ? (int) Math.min(32.0, Math.round(raw[10]))
                    : 8;
        }
        String provider = requestedProvider != null
                ? requestedProvider
                : (isGpsFix ? LocationManager.GPS_PROVIDER : LocationManager.NETWORK_PROVIDER);
        Location loc = new Location(provider);
        loc.setLatitude(raw[2]);
        loc.setLongitude(raw[3]);
        loc.setAltitude((fields & 0x4) != 0 ? raw[4] : 0.0);
        float acc = (float) raw[5];
        if (acc <= 0f || Float.isNaN(acc)) acc = isGpsFix ? 15.0f : 50.0f;
        loc.setAccuracy(acc);
        if (raw.length >= 9) {
            int vfields = (int) raw[6];
            if ((vfields & 0x1) != 0 && !Double.isNaN(raw[7]) && raw[7] >= 0.0) {
                loc.setSpeed((float) raw[7]);
            }
            if ((vfields & 0x2) != 0 && !Double.isNaN(raw[8])) {
                float b = (float) (raw[8] % 360.0);
                if (b < 0f) b += 360f;
                loc.setBearing(b);
            }
        }
        if (isGpsFix && satCount > 0) {
            Bundle extras = new Bundle();
            extras.putInt("satellites", satCount);
            loc.setExtras(extras);
        }
        long nowMs = System.currentTimeMillis();
        long tsMs = raw[1] > 1_000_000_000.0 ? (long) (raw[1] * 1000.0) : nowMs;
        // Geoclue Mlsdb caches cell/Wi-Fi timestamps across minutes; navigation SDKs
        // discard live fixes with stale timestamps, so refresh stale or future timestamps.
        if (Math.abs(nowMs - tsMs) > 15_000L) {
            tsMs = nowMs;
        }
        loc.setTime(tsMs);
        try {
            loc.setElapsedRealtimeNanos(SystemClock.elapsedRealtimeNanos());
        } catch (Throwable ignored) {
            loc.setElapsedRealtimeNanos(System.nanoTime());
        }
        int src = isGpsFix ? 1 : 0;
        if (lastLoggedSource != src) {
            lastLoggedSource = src;
            System.err.println("SDLOC=fix|source=" + (src == 1 ? "hybris" : "mlsdb")
                    + "|provider=" + provider + "|lat=" + String.format(java.util.Locale.US, "%.5f", raw[2])
                    + "|lon=" + String.format(java.util.Locale.US, "%.5f", raw[3])
                    + "|acc=" + acc + "|sats=" + satCount);
        }
        lastFix = loc;
        lastFixIsGps = isGpsFix;
        lastFixSatellites = satCount;
        lastFixNs = nowNs;
        return new Location(loc);
    }

    private static String formatGpgga(Location loc, int satCount) {
        java.util.Calendar cal = java.util.Calendar.getInstance(java.util.TimeZone.getTimeZone("UTC"));
        cal.setTimeInMillis(loc.getTime());
        String utc = String.format(java.util.Locale.US, "%02d%02d%02d.00",
                cal.get(java.util.Calendar.HOUR_OF_DAY),
                cal.get(java.util.Calendar.MINUTE),
                cal.get(java.util.Calendar.SECOND));
        double lat = loc.getLatitude();
        char ns = lat >= 0.0 ? 'N' : 'S';
        double absLat = Math.abs(lat);
        int latDeg = (int) absLat;
        double latMin = (absLat - latDeg) * 60.0;
        double lon = loc.getLongitude();
        char ew = lon >= 0.0 ? 'E' : 'W';
        double absLon = Math.abs(lon);
        int lonDeg = (int) absLon;
        double lonMin = (absLon - lonDeg) * 60.0;
        double alt = loc.hasAltitude() ? loc.getAltitude() : 0.0;
        int sats = Math.max(4, Math.min(satCount, 12));
        String body = String.format(java.util.Locale.US,
                "GPGGA,%s,%02d%07.4f,%c,%03d%07.4f,%c,1,%02d,1.0,%.1f,M,0.0,M,,",
                utc, latDeg, latMin, ns, lonDeg, lonMin, ew, sats, alt);
        int csum = 0;
        for (int i = 0; i < body.length(); i++) csum ^= body.charAt(i);
        return String.format(java.util.Locale.US, "$%s*%02X\r\n", body, csum & 0xFF);
    }

    private void notifyGnssFix(Location fix, int satCount) {
        List<GnssEntry> snapshot;
        synchronized (pollLock) {
            if (gnssListeners.isEmpty()) return;
            snapshot = new ArrayList<GnssEntry>(gnssListeners.values());
        }
        final int count = Math.max(4, Math.min(satCount > 0 ? satCount : 8, 16));
        int[] svidWithFlags = new int[count];
        float[] cn0s = new float[count];
        float[] elevations = new float[count];
        float[] azimuths = new float[count];
        float[] carrierFreqs = new float[count];
        for (int i = 0; i < count; i++) {
            int prn = i + 1;
            // constellation=GPS(1), flags=EPHEMERIS(1)|ALMANAC(2)|USED_IN_FIX(4)=7
            svidWithFlags[i] = (prn << 8) | (1 << 4) | 7;
            cn0s[i] = 34.0f - (i % 8);
            elevations[i] = 25.0f + ((i * 7.0f) % 55.0f);
            azimuths[i] = (i * (360.0f / count)) % 360.0f;
            carrierFreqs[i] = 1575420000.0f;
        }
        String gga = formatGpgga(fix, count);
        long tsMs = fix.getTime();
        for (GnssEntry ge : snapshot) {
            try {
                if (!ge.firstFixSent) {
                    ge.firstFixSent = true;
                    ge.listener.onFirstFix(500);
                }
                ge.listener.onSvStatusChanged(count, svidWithFlags, cn0s, elevations, azimuths, carrierFreqs);
                ge.listener.onNmeaReceived(tsMs, gga);
            } catch (Throwable dead) {
                System.err.println("SDLOC=gnss_cb_err|type=" + dead.getClass().getName() + "|msg=" + dead.getMessage());
                synchronized (pollLock) {
                    gnssListeners.remove(ge.listener.asBinder());
                }
            }
        }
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
        boolean releasedWhilePaused = false;
        while (true) {
            List<ListenerEntry> due = new ArrayList<ListenerEntry>();
            long waitMs = 1000L;
            synchronized (pollLock) {
                if (listeners.isEmpty()) {
                    pollThread = null;
                    break;
                }
                if (!hostForeground && !foregroundServiceActive && !SdGmsPolicy.isGmsPackage(SdApkPackage.NAME)) {
                    if (!releasedWhilePaused) {
                        releasedWhilePaused = true;
                        backend.release();
                    }
                    try {
                        pollLock.wait(2000L);
                    } catch (InterruptedException ignored) {
                    }
                    continue;
                }
                releasedWhilePaused = false;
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
            boolean gpsFix = lastFixIsGps;
            int satCount = lastFixSatellites;
            if (fix != null && gpsFix) {
                notifyGnssFix(fix, satCount);
            }
            synchronized (pollLock) {
                boolean hasNetworkListener = false;
                for (ListenerEntry e : listeners.values()) {
                    if (LocationManager.NETWORK_PROVIDER.equals(e.provider)) {
                        hasNetworkListener = true;
                        break;
                    }
                }
                for (ListenerEntry entry : due) {
                    IBinder key = entry.listener != null
                            ? entry.listener.asBinder()
                            : (entry.pendingIntent != null ? entry.pendingIntent.getTarget().asBinder() : null);
                    if (key == null || !listeners.containsKey(key)) continue;
                    entry.nextDueMs = deliveredAt + entry.intervalMs;
                    if (fix == null) continue;
                    // Never contaminate GPS_PROVIDER with coarse Mlsdb cell-tower estimates
                    // (e.g. 25 km radius) or when a NETWORK_PROVIDER listener is already active.
                    if (!gpsFix && LocationManager.GPS_PROVIDER.equals(entry.provider)
                            && (hasNetworkListener || fix.getAccuracy() > 2000f)) {
                        continue;
                    }
                    Location out = new Location(fix);
                    out.setProvider(entry.provider);
                    try {
                        if (entry.listener != null) {
                            entry.listener.onLocationChanged(out);
                        } else if (entry.pendingIntent != null) {
                            Intent fill = new Intent();
                            fill.putExtra(LocationManager.KEY_LOCATION_CHANGED, out);
                            entry.pendingIntent.send(ActivityThread.currentApplication(), 0, fill);
                        }
                        if (entry.remainingUpdates > 0 && entry.remainingUpdates < Integer.MAX_VALUE) {
                            entry.remainingUpdates--;
                            if (entry.remainingUpdates <= 0) {
                                listeners.remove(key);
                            }
                        }
                    } catch (Throwable dead) {
                        System.err.println("SDLOC=deliver_err|provider=" + entry.provider + "|type=" + dead.getClass().getName() + "|msg=" + dead.getMessage());
                        listeners.remove(key);
                    }
                }
            }
        }
        backend.release();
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
        if ("getNetworkProviderPackage".equals(name)) {
            return SdGmsPolicy.isGmsInstalled() ? SdGmsPolicy.GMS_PACKAGE : null;
        }
        if ("getGnssHardwareModelName".equals(name)) {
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
            PendingIntent pendingIntent = (args.length > 2 && args[2] instanceof PendingIntent)
                    ? (PendingIntent) args[2] : null;
            if (listener != null || pendingIntent != null) {
                long rawInterval = request != null ? request.getInterval() : 5000L;
                long interval = Math.max(minPollIntervalMs, Math.min(60_000L, rawInterval <= 0 ? 5000L : rawInterval));
                int numUpdates = request != null ? request.getNumUpdates() : Integer.MAX_VALUE;
                if (numUpdates <= 0) numUpdates = Integer.MAX_VALUE;
                boolean fine = hasFinePermission() && !LocationManager.NETWORK_PROVIDER.equals(provider);
                IBinder key = listener != null ? listener.asBinder() : pendingIntent.getTarget().asBinder();
                synchronized (pollLock) {
                    listeners.put(key, new ListenerEntry(listener, pendingIntent, provider, fine, interval, numUpdates));
                    ensurePollerRunningLocked();
                }
                System.err.println("SDLOC=request_updates|provider=" + provider + "|interval=" + interval + "|fine=" + fine);
            }
            return null;
        }
        if ("requestGeofence".equals(name)) {
            LocationRequest request = (LocationRequest) args[0];
            String provider = request == null ? null : request.getProvider();
            throw new IllegalArgumentException("provider doesn't exist: " + provider);
        }
        if ("requestSingleUpdate".equals(name)) {
            String provider = null;
            ILocationListener listener = null;
            PendingIntent pendingIntent = null;
            if (args != null) {
                if (args.length > 0 && args[0] instanceof String) {
                    provider = (String) args[0];
                } else if (args.length > 0 && args[0] instanceof LocationRequest) {
                    provider = ((LocationRequest) args[0]).getProvider();
                }
                for (Object arg : args) {
                    if (arg instanceof ILocationListener && listener == null) {
                        listener = (ILocationListener) arg;
                    } else if (arg instanceof PendingIntent && pendingIntent == null) {
                        pendingIntent = (PendingIntent) arg;
                    }
                }
            }
            if (provider == null || LocationManager.FUSED_PROVIDER.equals(provider)) {
                provider = hasFinePermission() ? LocationManager.GPS_PROVIDER : LocationManager.NETWORK_PROVIDER;
            }
            if (!avail || !isKnownProvider(provider)) {
                throw new IllegalArgumentException("provider doesn't exist: " + provider);
            }
            requireLocationPermission(LocationManager.GPS_PROVIDER.equals(provider));
            if (listener != null || pendingIntent != null) {
                boolean fine = hasFinePermission() && !LocationManager.NETWORK_PROVIDER.equals(provider);
                IBinder key = listener != null ? listener.asBinder() : pendingIntent.getTarget().asBinder();
                synchronized (pollLock) {
                    listeners.put(key, new ListenerEntry(listener, pendingIntent, provider, fine, minPollIntervalMs, 1));
                    ensurePollerRunningLocked();
                }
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
            PendingIntent pi = (args != null && args.length > 1 && args[1] instanceof PendingIntent)
                    ? (PendingIntent) args[1] : null;
            synchronized (pollLock) {
                if (listener != null) listeners.remove(listener.asBinder());
                if (pi != null && pi.getTarget() != null) listeners.remove(pi.getTarget().asBinder());
                pollLock.notifyAll();
            }
            return null;
        }
        if ("registerGnssStatusCallback".equals(name)) {
            if (!avail) return false;
            requireLocationPermission(true);
            IGnssStatusListener gl = (args != null && args.length > 0 && args[0] instanceof IGnssStatusListener)
                    ? (IGnssStatusListener) args[0] : null;
            if (gl == null) return false;
            synchronized (pollLock) {
                gnssListeners.put(gl.asBinder(), new GnssEntry(gl));
            }
            try {
                gl.onGnssStarted();
            } catch (Throwable ignored) {
            }
            Location cached = lastFix;
            if (cached != null && lastFixIsGps) {
                notifyGnssFix(cached, lastFixSatellites);
            }
            System.err.println("SDLOC=gnss_status_registered|count=" + gnssListeners.size());
            return true;
        }
        if ("unregisterGnssStatusCallback".equals(name)) {
            IGnssStatusListener gl = (args != null && args.length > 0 && args[0] instanceof IGnssStatusListener)
                    ? (IGnssStatusListener) args[0] : null;
            if (gl != null) {
                synchronized (pollLock) {
                    gnssListeners.remove(gl.asBinder());
                }
                try {
                    gl.onGnssStopped();
                } catch (Throwable ignored) {
                }
            }
            return null;
        }
        if ("removeGeofence".equals(name)
                || "removeGnssMeasurementsListener".equals(name)
                || "removeGnssNavigationMessageListener".equals(name)
                || "removeGnssBatchingCallback".equals(name)
                || "locationCallbackFinished".equals(name)) {
            return null;
        }
        if ("addGnssMeasurementsListener".equals(name)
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

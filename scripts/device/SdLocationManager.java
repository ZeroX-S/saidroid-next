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
import android.os.BadParcelableException;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.NetworkOnMainThreadException;
import android.os.Parcel;
import android.os.Process;
import android.os.RemoteException;
import android.os.ServiceSpecificException;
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

    private static final String DESCRIPTOR = "android.location.ILocationManager";
    private static final boolean USE_BINDER_PROXY = hasKernelBinderDriver();

    private static boolean hasKernelBinderDriver() {
        if (!"Dalvik".equalsIgnoreCase(System.getProperty("java.vm.name"))) {
            return false;
        }
        String[] candidates = {"/dev/binder", "/home/art/runtime/binder/binder"};
        for (String path : candidates) {
            try {
                android.system.StructStat st = android.system.Os.stat(path);
                if (st != null && android.system.OsConstants.S_ISCHR(st.st_mode)
                        && android.system.Os.access(path,
                                android.system.OsConstants.R_OK | android.system.OsConstants.W_OK)) {
                    return true;
                }
            } catch (Throwable ignored) {
            }
        }
        return false;
    }
    private static final Method[] STUB_METHODS = new Method[47];
    static {
        try {
            Class<?> c = android.location.ILocationManager.class;
            STUB_METHODS[0] = c.getMethod("requestLocationUpdates", android.location.LocationRequest.class, android.location.ILocationListener.class, android.app.PendingIntent.class, java.lang.String.class);
            STUB_METHODS[1] = c.getMethod("removeUpdates", android.location.ILocationListener.class, android.app.PendingIntent.class, java.lang.String.class);
            STUB_METHODS[2] = c.getMethod("requestGeofence", android.location.LocationRequest.class, android.location.Geofence.class, android.app.PendingIntent.class, java.lang.String.class);
            STUB_METHODS[3] = c.getMethod("removeGeofence", android.location.Geofence.class, android.app.PendingIntent.class, java.lang.String.class);
            STUB_METHODS[4] = c.getMethod("getLastLocation", android.location.LocationRequest.class, java.lang.String.class);
            STUB_METHODS[5] = c.getMethod("registerGnssStatusCallback", android.location.IGnssStatusListener.class, java.lang.String.class);
            STUB_METHODS[6] = c.getMethod("unregisterGnssStatusCallback", android.location.IGnssStatusListener.class);
            STUB_METHODS[7] = c.getMethod("geocoderIsPresent");
            STUB_METHODS[8] = c.getMethod("getFromLocation", double.class, double.class, int.class, android.location.GeocoderParams.class, java.util.List.class);
            STUB_METHODS[9] = c.getMethod("getFromLocationName", java.lang.String.class, double.class, double.class, double.class, double.class, int.class, android.location.GeocoderParams.class, java.util.List.class);
            STUB_METHODS[10] = c.getMethod("sendNiResponse", int.class, int.class);
            STUB_METHODS[11] = c.getMethod("addGnssMeasurementsListener", android.location.IGnssMeasurementsListener.class, java.lang.String.class);
            STUB_METHODS[12] = c.getMethod("removeGnssMeasurementsListener", android.location.IGnssMeasurementsListener.class);
            STUB_METHODS[13] = c.getMethod("addGnssNavigationMessageListener", android.location.IGnssNavigationMessageListener.class, java.lang.String.class);
            STUB_METHODS[14] = c.getMethod("removeGnssNavigationMessageListener", android.location.IGnssNavigationMessageListener.class);
            STUB_METHODS[15] = c.getMethod("getGnssYearOfHardware");
            STUB_METHODS[16] = c.getMethod("getGnssHardwareModelName");
            STUB_METHODS[17] = c.getMethod("getGnssBatchSize", java.lang.String.class);
            STUB_METHODS[18] = c.getMethod("addGnssBatchingCallback", android.location.IBatchedLocationCallback.class, java.lang.String.class);
            STUB_METHODS[19] = c.getMethod("removeGnssBatchingCallback");
            STUB_METHODS[20] = c.getMethod("startGnssBatch", long.class, boolean.class, java.lang.String.class);
            STUB_METHODS[21] = c.getMethod("flushGnssBatch", java.lang.String.class);
            STUB_METHODS[22] = c.getMethod("stopGnssBatch");
            STUB_METHODS[23] = c.getMethod("injectLocation", android.location.Location.class);
            STUB_METHODS[24] = c.getMethod("getAllProviders");
            STUB_METHODS[25] = c.getMethod("getProviders", android.location.Criteria.class, boolean.class);
            STUB_METHODS[26] = c.getMethod("getBestProvider", android.location.Criteria.class, boolean.class);
            STUB_METHODS[27] = c.getMethod("providerMeetsCriteria", java.lang.String.class, android.location.Criteria.class);
            STUB_METHODS[28] = c.getMethod("getProviderProperties", java.lang.String.class);
            STUB_METHODS[29] = c.getMethod("getNetworkProviderPackage");
            STUB_METHODS[30] = c.getMethod("isProviderEnabledForUser", java.lang.String.class, int.class);
            STUB_METHODS[31] = c.getMethod("setProviderEnabledForUser", java.lang.String.class, boolean.class, int.class);
            STUB_METHODS[32] = c.getMethod("isLocationEnabledForUser", int.class);
            STUB_METHODS[33] = c.getMethod("setLocationEnabledForUser", boolean.class, int.class);
            STUB_METHODS[34] = c.getMethod("addTestProvider", java.lang.String.class, com.android.internal.location.ProviderProperties.class, java.lang.String.class);
            STUB_METHODS[35] = c.getMethod("removeTestProvider", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[36] = c.getMethod("setTestProviderLocation", java.lang.String.class, android.location.Location.class, java.lang.String.class);
            STUB_METHODS[37] = c.getMethod("clearTestProviderLocation", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[38] = c.getMethod("setTestProviderEnabled", java.lang.String.class, boolean.class, java.lang.String.class);
            STUB_METHODS[39] = c.getMethod("clearTestProviderEnabled", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[40] = c.getMethod("setTestProviderStatus", java.lang.String.class, int.class, android.os.Bundle.class, long.class, java.lang.String.class);
            STUB_METHODS[41] = c.getMethod("clearTestProviderStatus", java.lang.String.class, java.lang.String.class);
            STUB_METHODS[42] = c.getMethod("sendExtraCommand", java.lang.String.class, java.lang.String.class, android.os.Bundle.class);
            STUB_METHODS[43] = c.getMethod("reportLocation", android.location.Location.class, boolean.class);
            STUB_METHODS[44] = c.getMethod("reportLocationBatch", java.util.List.class);
            STUB_METHODS[45] = c.getMethod("locationCallbackFinished", android.location.ILocationListener.class);
            STUB_METHODS[46] = c.getMethod("getBackgroundThrottlingWhitelist");
        } catch (NoSuchMethodException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    private static final SdLocationManager INSTANCE = new SdLocationManager();

    private final LocationManagerStub stub;
    private final Binder binder;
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
        this.stub = new LocationManagerStub();
        this.binder = new Binder() {
            @Override
            public String getInterfaceDescriptor() {
                return DESCRIPTOR;
            }

            @Override
            public IInterface queryLocalInterface(String descriptor) {
                if (USE_BINDER_PROXY) {
                    return null;
                }
                return DESCRIPTOR.equals(descriptor) ? stub : null;
            }

            @Override
            protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws RemoteException {
                try {
                    return stub.onTransact(code, data, reply, flags);
                } catch (SecurityException
                        | BadParcelableException
                        | IllegalArgumentException
                        | NullPointerException
                        | IllegalStateException
                        | NetworkOnMainThreadException
                        | UnsupportedOperationException
                        | ServiceSpecificException e) {
                    if (reply != null && (flags & IBinder.FLAG_ONEWAY) == 0) {
                        reply.setDataPosition(0);
                        reply.setDataSize(0);
                        reply.writeException(e);
                        return true;
                    }
                    throw e;
                }
            }
        };
        if (!USE_BINDER_PROXY) {
            this.binder.attachInterface(this.stub, DESCRIPTOR);
        }
        this.service = ILocationManager.Stub.asInterface(this.binder);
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

    private final class LocationManagerStub extends android.location.ILocationManager.Stub {
        @Override
        public IBinder asBinder() {
            return binder;
        }

        private Object dispatch(int index, Object[] args) throws RemoteException {
            try {
                return SdLocationManager.this.invoke(this, STUB_METHODS[index], args);
            } catch (RemoteException | RuntimeException | Error e) {
                throw e;
            } catch (Throwable t) {
                RemoteException re = new RemoteException(t.getMessage());
                re.initCause(t);
                throw re;
            }
        }
        @Override
        public void requestLocationUpdates(android.location.LocationRequest p0, android.location.ILocationListener p1, android.app.PendingIntent p2, java.lang.String p3) throws android.os.RemoteException {
            dispatch(0, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public void removeUpdates(android.location.ILocationListener p0, android.app.PendingIntent p1, java.lang.String p2) throws android.os.RemoteException {
            dispatch(1, new Object[]{p0, p1, p2});
        }
        @Override
        public void requestGeofence(android.location.LocationRequest p0, android.location.Geofence p1, android.app.PendingIntent p2, java.lang.String p3) throws android.os.RemoteException {
            dispatch(2, new Object[]{p0, p1, p2, p3});
        }
        @Override
        public void removeGeofence(android.location.Geofence p0, android.app.PendingIntent p1, java.lang.String p2) throws android.os.RemoteException {
            dispatch(3, new Object[]{p0, p1, p2});
        }
        @Override
        public android.location.Location getLastLocation(android.location.LocationRequest p0, java.lang.String p1) throws android.os.RemoteException {
            return (android.location.Location) dispatch(4, new Object[]{p0, p1});
        }
        @Override
        public boolean registerGnssStatusCallback(android.location.IGnssStatusListener p0, java.lang.String p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(5, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void unregisterGnssStatusCallback(android.location.IGnssStatusListener p0) throws android.os.RemoteException {
            dispatch(6, new Object[]{p0});
        }
        @Override
        public boolean geocoderIsPresent() throws android.os.RemoteException {
            return ((Boolean) dispatch(7, null)).booleanValue();
        }
        @Override
        public java.lang.String getFromLocation(double p0, double p1, int p2, android.location.GeocoderParams p3, java.util.List<android.location.Address> p4) throws android.os.RemoteException {
            return (java.lang.String) dispatch(8, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public java.lang.String getFromLocationName(java.lang.String p0, double p1, double p2, double p3, double p4, int p5, android.location.GeocoderParams p6, java.util.List<android.location.Address> p7) throws android.os.RemoteException {
            return (java.lang.String) dispatch(9, new Object[]{p0, p1, p2, p3, p4, p5, p6, p7});
        }
        @Override
        public boolean sendNiResponse(int p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(10, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public boolean addGnssMeasurementsListener(android.location.IGnssMeasurementsListener p0, java.lang.String p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(11, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void removeGnssMeasurementsListener(android.location.IGnssMeasurementsListener p0) throws android.os.RemoteException {
            dispatch(12, new Object[]{p0});
        }
        @Override
        public boolean addGnssNavigationMessageListener(android.location.IGnssNavigationMessageListener p0, java.lang.String p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(13, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void removeGnssNavigationMessageListener(android.location.IGnssNavigationMessageListener p0) throws android.os.RemoteException {
            dispatch(14, new Object[]{p0});
        }
        @Override
        public int getGnssYearOfHardware() throws android.os.RemoteException {
            return ((Integer) dispatch(15, null)).intValue();
        }
        @Override
        public java.lang.String getGnssHardwareModelName() throws android.os.RemoteException {
            return (java.lang.String) dispatch(16, null);
        }
        @Override
        public int getGnssBatchSize(java.lang.String p0) throws android.os.RemoteException {
            return ((Integer) dispatch(17, new Object[]{p0})).intValue();
        }
        @Override
        public boolean addGnssBatchingCallback(android.location.IBatchedLocationCallback p0, java.lang.String p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(18, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public void removeGnssBatchingCallback() throws android.os.RemoteException {
            dispatch(19, null);
        }
        @Override
        public boolean startGnssBatch(long p0, boolean p1, java.lang.String p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(20, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public void flushGnssBatch(java.lang.String p0) throws android.os.RemoteException {
            dispatch(21, new Object[]{p0});
        }
        @Override
        public boolean stopGnssBatch() throws android.os.RemoteException {
            return ((Boolean) dispatch(22, null)).booleanValue();
        }
        @Override
        public boolean injectLocation(android.location.Location p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(23, new Object[]{p0})).booleanValue();
        }
        @SuppressWarnings("unchecked")
        @Override
        public java.util.List<java.lang.String> getAllProviders() throws android.os.RemoteException {
            return (java.util.List<java.lang.String>) dispatch(24, null);
        }
        @SuppressWarnings("unchecked")
        @Override
        public java.util.List<java.lang.String> getProviders(android.location.Criteria p0, boolean p1) throws android.os.RemoteException {
            return (java.util.List<java.lang.String>) dispatch(25, new Object[]{p0, p1});
        }
        @Override
        public java.lang.String getBestProvider(android.location.Criteria p0, boolean p1) throws android.os.RemoteException {
            return (java.lang.String) dispatch(26, new Object[]{p0, p1});
        }
        @Override
        public boolean providerMeetsCriteria(java.lang.String p0, android.location.Criteria p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(27, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public com.android.internal.location.ProviderProperties getProviderProperties(java.lang.String p0) throws android.os.RemoteException {
            return (com.android.internal.location.ProviderProperties) dispatch(28, new Object[]{p0});
        }
        @Override
        public java.lang.String getNetworkProviderPackage() throws android.os.RemoteException {
            return (java.lang.String) dispatch(29, null);
        }
        @Override
        public boolean isProviderEnabledForUser(java.lang.String p0, int p1) throws android.os.RemoteException {
            return ((Boolean) dispatch(30, new Object[]{p0, p1})).booleanValue();
        }
        @Override
        public boolean setProviderEnabledForUser(java.lang.String p0, boolean p1, int p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(31, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public boolean isLocationEnabledForUser(int p0) throws android.os.RemoteException {
            return ((Boolean) dispatch(32, new Object[]{p0})).booleanValue();
        }
        @Override
        public void setLocationEnabledForUser(boolean p0, int p1) throws android.os.RemoteException {
            dispatch(33, new Object[]{p0, p1});
        }
        @Override
        public void addTestProvider(java.lang.String p0, com.android.internal.location.ProviderProperties p1, java.lang.String p2) throws android.os.RemoteException {
            dispatch(34, new Object[]{p0, p1, p2});
        }
        @Override
        public void removeTestProvider(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            dispatch(35, new Object[]{p0, p1});
        }
        @Override
        public void setTestProviderLocation(java.lang.String p0, android.location.Location p1, java.lang.String p2) throws android.os.RemoteException {
            dispatch(36, new Object[]{p0, p1, p2});
        }
        @Override
        public void clearTestProviderLocation(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            dispatch(37, new Object[]{p0, p1});
        }
        @Override
        public void setTestProviderEnabled(java.lang.String p0, boolean p1, java.lang.String p2) throws android.os.RemoteException {
            dispatch(38, new Object[]{p0, p1, p2});
        }
        @Override
        public void clearTestProviderEnabled(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            dispatch(39, new Object[]{p0, p1});
        }
        @Override
        public void setTestProviderStatus(java.lang.String p0, int p1, android.os.Bundle p2, long p3, java.lang.String p4) throws android.os.RemoteException {
            dispatch(40, new Object[]{p0, p1, p2, p3, p4});
        }
        @Override
        public void clearTestProviderStatus(java.lang.String p0, java.lang.String p1) throws android.os.RemoteException {
            dispatch(41, new Object[]{p0, p1});
        }
        @Override
        public boolean sendExtraCommand(java.lang.String p0, java.lang.String p1, android.os.Bundle p2) throws android.os.RemoteException {
            return ((Boolean) dispatch(42, new Object[]{p0, p1, p2})).booleanValue();
        }
        @Override
        public void reportLocation(android.location.Location p0, boolean p1) throws android.os.RemoteException {
            dispatch(43, new Object[]{p0, p1});
        }
        @Override
        public void reportLocationBatch(java.util.List<android.location.Location> p0) throws android.os.RemoteException {
            dispatch(44, new Object[]{p0});
        }
        @Override
        public void locationCallbackFinished(android.location.ILocationListener p0) throws android.os.RemoteException {
            dispatch(45, new Object[]{p0});
        }
        @Override
        public java.lang.String[] getBackgroundThrottlingWhitelist() throws android.os.RemoteException {
            return (java.lang.String[]) dispatch(46, null);
        }
    }
}

package org.saildroid.ime;

import android.content.Context;
import android.location.Location;
import android.location.LocationManager;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.SystemClock;
import android.os.WorkSource;
import com.android.location.provider.LocationProviderBase;
import com.android.location.provider.ProviderPropertiesUnbundled;
import com.android.location.provider.ProviderRequestUnbundled;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import org.json.JSONArray;
import org.json.JSONObject;

/**
 * Official non-mock Android 13 LocationProviderBase implementation backed by:
 *   Tier 1: Sailfish OS Geoclue Hybris (Qualcomm hardware GNSS/AGNSS)
 *   Tier 2: Sailfish OS Geoclue Mlsdb (when installed)
 *   Tier 3: Open MLS-compatible BeaconDB Wi-Fi indoor fallback (only when Tier 1 & 2
 *           have no fix yet, using host scanned BSSIDs pushed over /run/ime/saildroid_location.sock).
 * Zero idle GPS drain: forwards true request interval so 24h background listeners
 * (e.g., TwilightService) do not wake Qualcomm GNSS or block screen-off freeze.
 */
final class SailDroidLocationProvider extends LocationProviderBase {
    private static final String LOC_SOCKET_PATH = "/run/ime/saildroid_location.sock";
    private static final String BEACONDB_URL = "https://api.beacondb.net/v1/geolocate";

    private final String providerName;
    private final boolean requestFine;
    private final Object lock = new Object();
    private volatile boolean running = true;
    private volatile long lastHwFixMs = 0L;
    private volatile long lastFallbackQueryMs = 0L;
    private boolean activeRequest = false;
    private long requestedIntervalMs = 1000L;
    private LocalSocket socket = null;
    private OutputStream outStream = null;
    private Thread ioThread = null;

    SailDroidLocationProvider(Context ctx, String tag, String providerName, boolean requestFine) {
        super(ctx, tag, ProviderPropertiesUnbundled.create(
                /*requiresNetwork=*/ !requestFine,
                /*requiresSatellite=*/ false,
                /*requiresCell=*/ false,
                /*hasMonetaryCost=*/ false,
                /*supportsAltitude=*/ true,
                /*supportsSpeed=*/ true,
                /*supportsBearing=*/ true,
                /*powerRequirement=*/ 1,  // POWER_USAGE_LOW
                /*accuracy=*/ 1           // ACCURACY_FINE
        ));
        this.providerName = providerName;
        this.requestFine = requestFine;
        setAllowed(true);
        startIoLoop();
    }

    @Override
    protected void onSetRequest(ProviderRequestUnbundled request, WorkSource source) {
        boolean want = (request != null && request.getReportLocation());
        long iv = (request != null && request.getInterval() > 0L) ? request.getInterval() : 1000L;
        if (iv < 500L) iv = 500L;
        synchronized (lock) {
            activeRequest = want;
            requestedIntervalMs = iv;
            sendCurrentRequestLocked();
        }
    }

    void shutdown() {
        running = false;
        synchronized (lock) {
            activeRequest = false;
            sendCurrentRequestLocked();
            closeSocketLocked();
        }
        if (ioThread != null) {
            ioThread.interrupt();
        }
    }

    private void startIoLoop() {
        ioThread = new Thread(new Runnable() {
            @Override
            public void run() {
                while (running) {
                    LocalSocket s = null;
                    try {
                        s = new LocalSocket();
                        s.connect(new LocalSocketAddress(
                                LOC_SOCKET_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
                        BufferedReader br = new BufferedReader(
                                new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
                        synchronized (lock) {
                            socket = s;
                            outStream = s.getOutputStream();
                            sendLineLocked("{\"op\":\"hello\",\"role\":\"" + providerName
                                    + "\",\"allow_cached\":true}\n");
                            if (activeRequest) sendCurrentRequestLocked();
                        }
                        String line;
                        while (running && (line = br.readLine()) != null) {
                            if (line.isEmpty()) continue;
                            handleHostLine(line);
                        }
                    } catch (Throwable ignored) {
                    } finally {
                        synchronized (lock) {
                            closeSocketLocked();
                        }
                    }
                    if (running) {
                        try { Thread.sleep(1000L); } catch (InterruptedException ignored) {}
                    }
                }
            }
        }, "sd-loc-" + providerName);
        ioThread.setDaemon(true);
        ioThread.start();
    }

    private void sendLineLocked(String cmd) {
        if (outStream == null) return;
        try {
            outStream.write(cmd.getBytes(StandardCharsets.UTF_8));
            outStream.flush();
        } catch (Throwable ignored) {
            closeSocketLocked();
        }
    }

    private void sendCurrentRequestLocked() {
        if (outStream == null) return;
        String cmd;
        if (activeRequest) {
            cmd = "{\"op\":\"start\",\"role\":\"" + providerName
                    + "\",\"fine\":" + (requestFine ? "true" : "false")
                    + ",\"allow_cached\":true,\"interval_ms\":" + requestedIntervalMs + "}\n";
        } else {
            cmd = "{\"op\":\"stop\"}\n";
        }
        sendLineLocked(cmd);
    }

    private void closeSocketLocked() {
        if (outStream != null) {
            try { outStream.close(); } catch (Throwable ignored) {}
            outStream = null;
        }
        if (socket != null) {
            try { socket.close(); } catch (Throwable ignored) {}
            socket = null;
        }
    }

    private void reportFix(double lat, double lon, float acc, boolean hasAlt, double alt,
                           boolean hasSpeed, float speed, boolean hasBearing, float bearing,
                           long timeMs) {
        Location loc = new Location(providerName);
        loc.setLatitude(lat);
        loc.setLongitude(lon);
        loc.setAccuracy(acc > 0f ? acc : 25f);
        if (hasAlt) loc.setAltitude(alt);
        if (hasSpeed) loc.setSpeed(speed);
        if (hasBearing) loc.setBearing(bearing);
        loc.setTime(timeMs > 1000000000000L ? timeMs : System.currentTimeMillis());
        loc.setElapsedRealtimeNanos(SystemClock.elapsedRealtimeNanos());
        reportLocation(loc);
    }

    private void queryIndoorBeaconDbAsync(final JSONArray hostAps) {
        if (!LocationManager.NETWORK_PROVIDER.equals(providerName)) return;
        long now = SystemClock.elapsedRealtime();
        if (lastHwFixMs > 0L && (now - lastHwFixMs) < 45000L) return;
        if (lastFallbackQueryMs > 0L && (now - lastFallbackQueryMs) < 25000L) return;
        lastFallbackQueryMs = now;

        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                HttpURLConnection conn = null;
                try {
                    JSONArray wifi = new JSONArray();
                    if (hostAps != null) {
                        for (int i = 0; i < hostAps.length() && i < 20; ++i) {
                            JSONObject ap = hostAps.optJSONObject(i);
                            if (ap == null) continue;
                            String mac = ap.optString("mac", "");
                            if (mac.length() != 17) continue;
                            JSONObject item = new JSONObject();
                            item.put("macAddress", mac);
                            item.put("signalStrength", ap.optInt("rssi", -75));
                            wifi.put(item);
                        }
                    }
                    JSONObject body = new JSONObject();
                    if (wifi.length() > 0) {
                        body.put("wifiAccessPoints", wifi);
                    }
                    byte[] payload = body.toString().getBytes(StandardCharsets.UTF_8);

                    conn = (HttpURLConnection) new URL(BEACONDB_URL).openConnection();
                    conn.setRequestMethod("POST");
                    conn.setConnectTimeout(6000);
                    conn.setReadTimeout(6000);
                    conn.setDoOutput(true);
                    conn.setRequestProperty("Content-Type", "application/json");
                    conn.setRequestProperty("User-Agent", "SailDroid/0.4.4");
                    OutputStream os = conn.getOutputStream();
                    os.write(payload);
                    os.close();

                    if (conn.getResponseCode() != 200) return;
                    BufferedReader br = new BufferedReader(
                            new InputStreamReader(conn.getInputStream(), StandardCharsets.UTF_8));
                    StringBuilder sb = new StringBuilder();
                    String ln;
                    while ((ln = br.readLine()) != null) sb.append(ln);
                    br.close();

                    // Do not emit network fallback if hardware GNSS locked during the HTTP call
                    long now2 = SystemClock.elapsedRealtime();
                    if (lastHwFixMs > 0L && (now2 - lastHwFixMs) < 45000L) return;

                    JSONObject res = new JSONObject(sb.toString());
                    JSONObject lobj = res.optJSONObject("location");
                    if (lobj == null) return;
                    double lat = lobj.optDouble("lat", Double.NaN);
                    double lon = lobj.optDouble("lng", Double.NaN);
                    float acc = (float) res.optDouble("accuracy", 500.0);
                    if (Double.isNaN(lat) || Double.isNaN(lon)) return;
                    if (Math.abs(lat) < 1e-6 && Math.abs(lon) < 1e-6) return;

                    reportFix(lat, lon, acc, false, 0.0, false, 0f, false, 0f,
                            System.currentTimeMillis());

                    synchronized (lock) {
                        sendLineLocked("{\"op\":\"net_fix\",\"source\":\"beacondb\",\"lat\":"
                                + lat + ",\"lon\":" + lon + ",\"acc\":" + acc + "}\n");
                    }
                } catch (Throwable ignored) {
                } finally {
                    if (conn != null) conn.disconnect();
                }
            }
        }, "sd-beacondb");
        t.setDaemon(true);
        t.start();
    }

    private void handleHostLine(String line) {
        try {
            JSONObject j = new JSONObject(line);
            String op = j.optString("op", "");
            if ("wifi_scan".equals(op)) {
                queryIndoorBeaconDbAsync(j.optJSONArray("aps"));
                return;
            }
            if (!"fix".equals(op)) return;
            String src = j.optString("source", "");
            if ("hybris".equals(src) || "mlsdb".equals(src)) {
                lastHwFixMs = SystemClock.elapsedRealtime();
            }
            double lat = j.optDouble("lat", Double.NaN);
            double lon = j.optDouble("lon", Double.NaN);
            if (Double.isNaN(lat) || Double.isNaN(lon)) return;
            reportFix(lat, lon, (float) j.optDouble("acc", 25.0),
                    j.optBoolean("has_alt", false), j.optDouble("alt", 0.0),
                    j.optBoolean("has_speed", false), (float) j.optDouble("speed", 0.0),
                    j.optBoolean("has_bearing", false), (float) j.optDouble("bearing", 0.0),
                    j.optLong("time_ms", System.currentTimeMillis()));
        } catch (Throwable ignored) {
        }
    }
}

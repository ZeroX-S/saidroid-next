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
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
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
    private static final String[] WLOC_URLS = {
            "https://gs-loc-cn.apple.com/clls/wloc",
            "https://gs-loc.apple.com/clls/wloc"
    };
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

    private static void writeVarint(ByteArrayOutputStream out, long v) {
        while (true) {
            if ((v & ~0x7FL) == 0L) {
                out.write((int) v);
                return;
            }
            out.write(((int) v & 0x7F) | 0x80);
            v >>>= 7;
        }
    }

    private static long[] readVarint(byte[] buf, int pos, int limit) {
        long val = 0L;
        int shift = 0;
        while (pos < limit && shift < 64) {
            int b = buf[pos++] & 0xFF;
            val |= ((long) (b & 0x7F)) << shift;
            if ((b & 0x80) == 0) {
                return new long[]{val, pos};
            }
            shift += 7;
        }
        return null;
    }

    private static byte[] readAllBounded(InputStream in, int maxBytes) throws Exception {
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        byte[] tmp = new byte[2048];
        int n;
        while ((n = in.read(tmp)) > 0) {
            bos.write(tmp, 0, n);
            if (bos.size() > maxBytes) break;
        }
        return bos.toByteArray();
    }

    // Keyless multi-AP WGS-84 Wi-Fi BSSID indoor triangulation (MicroG UnifiedNlp WLoc wire
    // protocol; covers both Mainland China and global Wi-Fi APs at ~20-50m accuracy).
    private static double[] queryWlocWifiCentroid(Map<String, Integer> rssiMap, String[] macList,
                                                  int macCount) {
        if (macCount <= 0) return null;
        try {
            ByteArrayOutputStream pb = new ByteArrayOutputStream();
            for (int i = 0; i < macCount; ++i) {
                byte[] mb = macList[i].getBytes(StandardCharsets.US_ASCII);
                ByteArrayOutputStream inner = new ByteArrayOutputStream();
                writeVarint(inner, (1L << 3) | 2L);
                writeVarint(inner, mb.length);
                inner.write(mb);
                byte[] ib = inner.toByteArray();
                writeVarint(pb, (2L << 3) | 2L);
                writeVarint(pb, ib.length);
                pb.write(ib);
            }
            writeVarint(pb, (3L << 3));
            writeVarint(pb, 0L);
            writeVarint(pb, (4L << 3));
            writeVarint(pb, 1L);
            byte[] pbBytes = pb.toByteArray();
            if (pbBytes.length > 30000) return null;

            ByteArrayOutputStream reqBos = new ByteArrayOutputStream();
            DataOutputStream dos = new DataOutputStream(reqBos);
            byte[] locBytes = "en_US".getBytes(StandardCharsets.US_ASCII);
            byte[] idBytes = "com.apple.locationd".getBytes(StandardCharsets.US_ASCII);
            byte[] verBytes = "8.4.1.12H321".getBytes(StandardCharsets.US_ASCII);
            dos.writeShort(1);
            dos.writeShort(locBytes.length);
            dos.write(locBytes);
            dos.writeShort(idBytes.length);
            dos.write(idBytes);
            dos.writeShort(verBytes.length);
            dos.write(verBytes);
            dos.writeInt(1);
            dos.writeShort(0);
            dos.writeShort(pbBytes.length);
            dos.write(pbBytes);
            dos.flush();
            byte[] wire = reqBos.toByteArray();

            for (String endpoint : WLOC_URLS) {
                HttpURLConnection conn = null;
                try {
                    conn = (HttpURLConnection) new URL(endpoint).openConnection();
                    conn.setRequestMethod("POST");
                    conn.setConnectTimeout(4500);
                    conn.setReadTimeout(4500);
                    conn.setDoOutput(true);
                    conn.setRequestProperty("Content-Type", "application/x-www-form-urlencoded");
                    conn.setRequestProperty("User-Agent",
                            "locationd/1753.17 CFNetwork/711.1.12 Darwin/14.0.0");
                    OutputStream os = conn.getOutputStream();
                    os.write(wire);
                    os.close();
                    if (conn.getResponseCode() != 200) continue;
                    byte[] body = readAllBounded(conn.getInputStream(), 262144);
                    if (body.length <= 10) continue;

                    double wSum = 0.0, latSum = 0.0, lonSum = 0.0, bestAcc = 5000.0;
                    int hits = 0;
                    int pos = 10, lim = body.length;
                    while (pos < lim) {
                        long[] tv = readVarint(body, pos, lim);
                        if (tv == null) break;
                        int fn = (int) (tv[0] >>> 3);
                        int wt = (int) (tv[0] & 7L);
                        pos = (int) tv[1];
                        if (wt == 0) {
                            long[] vv = readVarint(body, pos, lim);
                            if (vv == null) break;
                            pos = (int) vv[1];
                        } else if (wt == 1) {
                            pos += 8;
                        } else if (wt == 5) {
                            pos += 4;
                        } else if (wt == 2) {
                            long[] lv = readVarint(body, pos, lim);
                            if (lv == null) break;
                            int slen = (int) lv[0];
                            pos = (int) lv[1];
                            if (slen < 0 || pos + slen > lim) break;
                            int subEnd = pos + slen;
                            if (fn == 2) {
                                String bssid = null;
                                long rawLat = Long.MIN_VALUE, rawLon = Long.MIN_VALUE, rawAcc = -1L;
                                int sp = pos;
                                while (sp < subEnd) {
                                    long[] stv = readVarint(body, sp, subEnd);
                                    if (stv == null) break;
                                    int sfn = (int) (stv[0] >>> 3);
                                    int swt = (int) (stv[0] & 7L);
                                    sp = (int) stv[1];
                                    if (swt == 0) {
                                        long[] sv = readVarint(body, sp, subEnd);
                                        if (sv == null) break;
                                        sp = (int) sv[1];
                                    } else if (swt == 1) {
                                        sp += 8;
                                    } else if (swt == 5) {
                                        sp += 4;
                                    } else if (swt == 2) {
                                        long[] slv = readVarint(body, sp, subEnd);
                                        if (slv == null) break;
                                        int ilen = (int) slv[0];
                                        sp = (int) slv[1];
                                        if (ilen < 0 || sp + ilen > subEnd) break;
                                        if (sfn == 1) {
                                            bssid = new String(body, sp, ilen, StandardCharsets.US_ASCII)
                                                    .toLowerCase(Locale.ROOT);
                                        } else if (sfn == 2) {
                                            int lp = sp, lEnd = sp + ilen;
                                            while (lp < lEnd) {
                                                long[] ltv = readVarint(body, lp, lEnd);
                                                if (ltv == null) break;
                                                int lfn = (int) (ltv[0] >>> 3);
                                                int lwt = (int) (ltv[0] & 7L);
                                                lp = (int) ltv[1];
                                                if (lwt == 0) {
                                                    long[] lvv = readVarint(body, lp, lEnd);
                                                    if (lvv == null) break;
                                                    lp = (int) lvv[1];
                                                    if (lfn == 1) rawLat = lvv[0];
                                                    else if (lfn == 2) rawLon = lvv[0];
                                                    else if (lfn == 3) rawAcc = lvv[0];
                                                } else if (lwt == 1) {
                                                    lp += 8;
                                                } else if (lwt == 5) {
                                                    lp += 4;
                                                } else if (lwt == 2) {
                                                    long[] llv = readVarint(body, lp, lEnd);
                                                    if (llv == null) break;
                                                    lp = (int) llv[1] + (int) llv[0];
                                                } else {
                                                    break;
                                                }
                                            }
                                        }
                                        sp += ilen;
                                    } else {
                                        break;
                                    }
                                }
                                if (rawLat != Long.MIN_VALUE && rawLon != Long.MIN_VALUE
                                        && rawLat != -18000000000L && rawAcc > 0L && rawAcc < 3000L) {
                                    double la = rawLat * 1e-8;
                                    double lo = rawLon * 1e-8;
                                    if (la >= -90.0 && la <= 90.0 && lo >= -180.0 && lo <= 180.0
                                            && (Math.abs(la) > 1e-6 || Math.abs(lo) > 1e-6)) {
                                        Integer rssiObj = (bssid != null) ? rssiMap.get(bssid) : null;
                                        int rssi = (rssiObj != null) ? rssiObj : -85;
                                        double sigW = Math.max(2.0, (double) (rssi + 105));
                                        double accClamped = Math.max(20.0, (double) rawAcc);
                                        double w = (sigW * sigW) / (accClamped * accClamped);
                                        wSum += w;
                                        latSum += la * w;
                                        lonSum += lo * w;
                                        if (rawAcc < bestAcc) bestAcc = (double) rawAcc;
                                        ++hits;
                                    }
                                }
                            }
                            pos = subEnd;
                        } else {
                            break;
                        }
                    }
                    if (hits > 0 && wSum > 0.0) {
                        double cLat = latSum / wSum;
                        double cLon = lonSum / wSum;
                        double effAcc = (hits >= 3) ? Math.max(20.0, bestAcc * 0.85) : bestAcc;
                        return new double[]{cLat, cLon, effAcc};
                    }
                } catch (Throwable ignored) {
                } finally {
                    if (conn != null) conn.disconnect();
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private void queryIndoorBeaconDbAsync(final JSONArray hostAps) {
        if (!LocationManager.NETWORK_PROVIDER.equals(providerName)) return;
        long now = SystemClock.elapsedRealtime();
        if (lastHwFixMs > 0L && (now - lastHwFixMs) < 45000L) return;
        if (lastFallbackQueryMs > 0L && (now - lastFallbackQueryMs) < 18000L) return;
        lastFallbackQueryMs = now;

        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                HttpURLConnection conn = null;
                try {
                    JSONArray wifi = new JSONArray();
                    Map<String, Integer> rssiMap = new HashMap<String, Integer>();
                    String[] macList = new String[20];
                    int macCount = 0;
                    if (hostAps != null) {
                        for (int i = 0; i < hostAps.length() && macCount < 20; ++i) {
                            JSONObject ap = hostAps.optJSONObject(i);
                            if (ap == null) continue;
                            String mac = ap.optString("mac", "").toLowerCase(Locale.ROOT);
                            if (mac.length() != 17) continue;
                            int rssi = ap.optInt("rssi", -75);
                            rssiMap.put(mac, rssi);
                            macList[macCount++] = mac;
                            JSONObject item = new JSONObject();
                            item.put("macAddress", mac);
                            item.put("signalStrength", rssi);
                            wifi.put(item);
                        }
                    }
                    // Never query network positioning with an empty Wi-Fi BSSID list (which falls
                    // back to coarse 25km city-level GeoIP and poisons indoor positioning).
                    if (macCount == 0) return;

                    // Tier 3a: WLoc multi-AP WGS-84 indoor Wi-Fi triangulation (China + Global)
                    double[] wlocFix = queryWlocWifiCentroid(rssiMap, macList, macCount);
                    long nowAfterWloc = SystemClock.elapsedRealtime();
                    if (lastHwFixMs > 0L && (nowAfterWloc - lastHwFixMs) < 45000L) return;
                    if (wlocFix != null) {
                        double lat = wlocFix[0];
                        double lon = wlocFix[1];
                        float acc = (float) wlocFix[2];
                        reportFix(lat, lon, acc, false, 0.0, false, 0f, false, 0f,
                                System.currentTimeMillis());
                        synchronized (lock) {
                            sendLineLocked("{\"op\":\"net_fix\",\"source\":\"wloc\",\"lat\":"
                                    + lat + ",\"lon\":" + lon + ",\"acc\":" + acc + "}\n");
                        }
                        return;
                    }

                    // Tier 3b: Open MLS-compatible BeaconDB fallback (reject >=5km GeoIP)
                    JSONObject body = new JSONObject();
                    body.put("wifiAccessPoints", wifi);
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
                    if (Double.isNaN(lat) || Double.isNaN(lon) || acc >= 5000.0f) return;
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

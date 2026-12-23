import android.net.ConnectivityManager;
import android.net.NetworkCapabilities;
import android.os.SystemClock;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;
import org.json.JSONArray;
import org.json.JSONObject;

/** Bounded read-only ConnMan, route and resolver observation. */
final class SdHostNetworkObservation {
    private static final long CACHE_TTL_MS = 2000L;
    private static final long FORCE_REFRESH_MS = 30000L;
    private static final long STALE_FALLBACK_MAX_MS = 30000L;
    private static final boolean LEGACY_HELPER = "1".equals(System.getenv("SAILDROID_LEGACY_NETWORK_HELPER"));
    private static volatile boolean nativeAvailable = !LEGACY_HELPER;
    private final SdConnectivitySnapshot.Identities identities = new SdConnectivitySnapshot.Identities();
    private final Object refreshLock = new Object();
    private final byte[] fingerprintScratch = new byte[4096];
    private volatile SdConnectivitySnapshot cached;
    private volatile long sampledAt;
    private volatile long checkedAt;
    private volatile String lastFingerprint;
    private boolean refreshRunning;

    private void appendSmallFile(StringBuilder out, String path) {
        try (FileInputStream in = new FileInputStream(path)) {
            int n = in.read(fingerprintScratch);
            if (n > 0) out.append(new String(fingerprintScratch, 0, n, StandardCharsets.ISO_8859_1));
        } catch (IOException ignored) {
            out.append("missing");
        }
        out.append('|');
    }

    private String localNetworkFingerprint() {
        StringBuilder sb = new StringBuilder(1024);
        appendSmallFile(sb, "/proc/net/route");
        appendSmallFile(sb, "/proc/net/if_inet6");
        File resolv = new File("/etc/resolv.conf");
        sb.append(resolv.lastModified()).append(':').append(resolv.length());
        for (File file : new File[]{SdConnectivity.appProxyFile(), SdConnectivity.globalProxyFile()}) {
            if (file != null && file.isFile())
                sb.append('|').append(file.getPath()).append(':').append(file.lastModified()).append(':').append(file.length());
        }
        return sb.toString();
    }

    private static boolean isMainThread() {
        try {
            android.os.Looper main = android.os.Looper.getMainLooper();
            return main != null && main == android.os.Looper.myLooper();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private void scheduleBackgroundRefresh() {
        synchronized (refreshLock) {
            if (refreshRunning) return;
            refreshRunning = true;
        }
        Thread worker = new Thread(new Runnable() {
            public void run() {
                try {
                    refreshSync();
                } catch (Throwable ignored) {
                } finally {
                    synchronized (refreshLock) {
                        refreshRunning = false;
                    }
                }
            }
        }, "saildroid-net-obs");
        worker.setDaemon(true);
        worker.start();
    }

    public void invalidate() {
        checkedAt = 0L;
        sampledAt = 0L;
        lastFingerprint = null;
    }

    public SdConnectivitySnapshot read() throws IOException {
        SdConnectivitySnapshot current = cached;
        long now = SystemClock.elapsedRealtime();
        if (current != null) {
            if (now - checkedAt < CACHE_TTL_MS) return current;
            if (isMainThread()) {
                scheduleBackgroundRefresh();
                return current;
            }
        }
        try {
            return refreshSync();
        } catch (IOException failure) {
            SdConnectivitySnapshot fallback = cached;
            if (fallback != null && SystemClock.elapsedRealtime() - sampledAt < STALE_FALLBACK_MAX_MS) {
                return fallback;
            }
            throw failure;
        }
    }

    private synchronized SdConnectivitySnapshot refreshSync() throws IOException {
        long now = SystemClock.elapsedRealtime();
        if (cached != null && now - checkedAt < CACHE_TTL_MS) return cached;
        String fingerprint = localNetworkFingerprint();
        if (cached != null && lastFingerprint != null && lastFingerprint.equals(fingerprint)
                && (now - sampledAt) < FORCE_REFRESH_MS) {
            checkedAt = now;
            return cached;
        }
        String text = snapshot();
        if (text == null || text.length() > 262144) throw new IOException("Host snapshot size limit");
        JSONObject root;
        try {
            root = new JSONObject(text);
        } catch (Exception failure) {
            throw new IOException("Invalid host network snapshot", failure);
        }
        SdConnectivitySnapshot snapshot = SdConnectivitySnapshot.parse(root, identities);
        try {
            JSONObject services = root.getJSONObject("services");
            JSONArray values = services.getJSONArray("values");
            boolean servicesRead = "read".equals(services.getString("status"));
            boolean resolverReady = "configured".equals(snapshot.resolverStatus)
                    || "read".equals(snapshot.resolverStatus);
            for (SdConnectivitySnapshot.Link observed : snapshot.links.values()) {
                // Retain the existing Wi-Fi/ethernet metering policy when
                // ConnMan provides no metering field.
                if (!observed.meteredKnown && observed.type != ConnectivityManager.TYPE_MOBILE)
                    observed.capabilities.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
                if (servicesRead) {
                    int activeServices = 0;
                    boolean online = false;
                    for (int i = 0; i < values.length(); i++) {
                        JSONObject service = values.getJSONObject(i);
                        String state = service.getString("state");
                        if (service.getString("interface").equals(observed.name)
                                && (state.equals("ready") || state.equals("online"))) {
                            activeServices++;
                            online |= state.equals("online");
                        }
                    }
                    boolean validated = (activeServices >= 1 && (online || resolverReady))
                            || (activeServices == 0 && observed.type == ConnectivityManager.TYPE_MOBILE && resolverReady);
                    if (validated && snapshot.active != null && snapshot.active == observed.id)
                        observed.capabilities.addCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                }
            }
            cached = snapshot;
            lastFingerprint = fingerprint;
            long doneAt = SystemClock.elapsedRealtime();
            sampledAt = doneAt;
            checkedAt = doneAt;
            return snapshot;
        }
        catch (Exception failure) { throw new IOException("Invalid host service observation", failure); }
    }

    private static String snapshot() throws IOException {
        if (nativeAvailable) {
            try {
                String text = org.saildroid.host.HostApi.networkSnapshot();
                if (text != null) return text;
            } catch (LinkageError unavailable) {
                nativeAvailable = false;
            }
        }
        return subprocessSnapshot();
    }

    private static String subprocessSnapshot() throws IOException {
        Process child = null;
        long deadline = System.nanoTime() + 1250000000L;
        ProcessBuilder builder = new ProcessBuilder(System.getenv("ANDROID_ROOT") + "/libexec/saildroid-network-snapshot");
        builder.redirectErrorStream(true);
        builder.environment().remove("LD_PRELOAD");
        builder.environment().remove("LD_LIBRARY_PATH");
        try {
            child = builder.start();
            try (InputStream input = child.getInputStream()) {
                ByteArrayOutputStream output = new ByteArrayOutputStream();
                byte[] chunk = new byte[8192];
                while (true) {
                    while (input.available() > 0) {
                        int count = input.read(chunk, 0, Math.min(chunk.length, input.available()));
                        if (count < 0) break;
                        output.write(chunk, 0, count);
                        if (output.size() > 262144) throw new IOException("Host network snapshot output limit");
                    }
                    if (child.waitFor(5, TimeUnit.MILLISECONDS)) {
                        // Drain buffered output after the trusted non-forking helper exits.
                        while (input.available() > 0) {
                            int count = input.read(chunk, 0, Math.min(chunk.length, input.available()));
                            if (count < 0) break;
                            output.write(chunk, 0, count);
                            if (output.size() > 262144) throw new IOException("Host network snapshot output limit");
                        }
                        if (child.exitValue() != 0) throw new IOException("Host network snapshot failed");
                        return output.toString("UTF-8");
                    }
                    if (System.nanoTime() >= deadline) throw new IOException("Host network snapshot deadline");
                }
            }
        } catch (InterruptedException failure) {
            Thread.currentThread().interrupt();
            throw new IOException("Host network snapshot interrupted", failure);
        } finally {
            if (child != null) {
                child.destroyForcibly();
                try { child.waitFor(250, TimeUnit.MILLISECONDS); }
                catch (InterruptedException failure) { Thread.currentThread().interrupt(); }
                try { child.getErrorStream().close(); } catch (IOException ignored) { }
                try { child.getOutputStream().close(); } catch (IOException ignored) { }
            }
        }
    }
}

import android.webkit.CookieManager;
import android.webkit.ValueCallback;
import android.webkit.WebView;
import org.json.JSONArray;
import org.json.JSONObject;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.net.URI;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;

/** URL/domain/path-aware Android cookie mirror, synchronized with real WebKit. */
public final class SdWebCookies extends CookieManager {
    public interface Listener { void changed(JSONObject operation); }

    private static final long PERSIST_DEBOUNCE_MS = 250L;
    private static final Comparator<JSONObject> PATH_LEN_DESC = new Comparator<JSONObject>() {
        @Override public int compare(JSONObject a, JSONObject b) {
            return b.optString("path").length() - a.optString("path").length();
        }
    };

    private static final Object INSTANCES_LOCK = new Object();
    private static final ArrayList<java.lang.ref.WeakReference<SdWebCookies>> INSTANCES =
            new ArrayList<java.lang.ref.WeakReference<SdWebCookies>>();

    public static void flushAllSync() {
        ArrayList<SdWebCookies> live = new ArrayList<SdWebCookies>();
        synchronized (INSTANCES_LOCK) {
            for (int i = INSTANCES.size() - 1; i >= 0; i--) {
                SdWebCookies inst = INSTANCES.get(i).get();
                if (inst == null) INSTANCES.remove(i);
                else live.add(inst);
            }
        }
        for (int i = 0; i < live.size(); i++) {
            try { live.get(i).flushIfDirty(); } catch (Throwable ignored) {}
        }
    }

    private final Map<String, JSONObject> jar = new LinkedHashMap<String, JSONObject>();
    private final Map<String, ArrayList<JSONObject>> domainIndex = new HashMap<String, ArrayList<JSONObject>>();
    private final java.util.HashSet<String> tombstones = new java.util.HashSet<String>();
    private final ArrayList<Listener> listeners = new ArrayList<Listener>();
    private final Object persistLock = new Object();
    private final File file;
    private final File lockFile;
    private long lastLoadedMtime = -1L;
    private long lastLoadedLength = -1L;
    private boolean clearAllSinceSync;
    private long version;
    private long dirtyGeneration;
    private long persistedGeneration;
    private boolean persistWorkerRunning;
    private boolean accepted = true;

    private static String key(JSONObject c) {
        return c.optString("domain") + "\n" + c.optString("path") + "\n" + c.optString("name");
    }

    private static String bareDomain(JSONObject c) {
        String d = c.optString("domain").toLowerCase(Locale.ROOT);
        while (d.startsWith(".")) d = d.substring(1);
        return d;
    }

    private static boolean diagnostics() {
        return System.getenv("SAILDROID_WEBVIEW_DIAGNOSTICS") != null;
    }

    public SdWebCookies() {
        String dataRoot = System.getProperty("saidroid.data");
        if (dataRoot == null || dataRoot.isEmpty()) dataRoot = System.getenv("SAILDROID_DATA_DIR");
        if (dataRoot == null || dataRoot.isEmpty()) dataRoot = "/home/art/data/shared";
        File directory = new File(dataRoot, "saidroid-webview");
        directory.mkdirs();
        file = new File(directory, "cookie-mirror.json");
        lockFile = new File(directory, "cookie-mirror.lock");
        synchronized (this) {
            mergeFromDiskLocked(true);
        }
        synchronized (INSTANCES_LOCK) {
            INSTANCES.add(new java.lang.ref.WeakReference<SdWebCookies>(this));
        }
    }

    private void mergeFromDiskLocked(boolean initialLoad) {
        try {
            if (!file.isFile() || file.length() >= 2 * 1024 * 1024) return;
            long mtime = file.lastModified();
            long len = file.length();
            if (!initialLoad && mtime == lastLoadedMtime && len == lastLoadedLength) return;
            byte[] bytes = java.nio.file.Files.readAllBytes(file.toPath());
            JSONArray entries = new JSONArray(new String(bytes, StandardCharsets.UTF_8));
            long nowSec = System.currentTimeMillis() / 1000L;
            for (int i = 0; i < entries.length(); i++) {
                JSONObject c = entries.getJSONObject(i);
                long exp = c.optLong("expires", 0);
                if (exp == 0 || exp > nowSec) {
                    String k = key(c);
                    if (initialLoad || (!jar.containsKey(k) && !tombstones.contains(k) && !clearAllSinceSync)) {
                        putIndexedLocked(c);
                    }
                }
            }
            lastLoadedMtime = mtime;
            lastLoadedLength = len;
        } catch (Exception failure) {
            if (initialLoad) {
                System.err.println("SDWEBVIEW=cookie_store_read_failed|type=" + failure.getClass().getSimpleName());
            }
        }
    }

    private void putIndexedLocked(JSONObject c) {
        String k = key(c);
        JSONObject prev = jar.put(k, c);
        if (prev != null) {
            removeFromDomainIndexLocked(prev);
        }
        String bare = bareDomain(c);
        if (!bare.isEmpty()) {
            ArrayList<JSONObject> bucket = domainIndex.get(bare);
            if (bucket == null) {
                bucket = new ArrayList<JSONObject>(4);
                domainIndex.put(bare, bucket);
            }
            bucket.add(c);
        }
    }

    private void removeIndexedLocked(String k) {
        JSONObject prev = jar.remove(k);
        if (prev != null) {
            removeFromDomainIndexLocked(prev);
        }
    }

    private void removeFromDomainIndexLocked(JSONObject c) {
        String bare = bareDomain(c);
        ArrayList<JSONObject> bucket = domainIndex.get(bare);
        if (bucket != null) {
            for (int i = bucket.size() - 1; i >= 0; i--) {
                if (bucket.get(i) == c) {
                    bucket.remove(i);
                    break;
                }
            }
            if (bucket.isEmpty()) domainIndex.remove(bare);
        }
    }

    private void rebuildDomainIndexLocked() {
        domainIndex.clear();
        for (JSONObject c : jar.values()) {
            String bare = bareDomain(c);
            if (bare.isEmpty()) continue;
            ArrayList<JSONObject> bucket = domainIndex.get(bare);
            if (bucket == null) {
                bucket = new ArrayList<JSONObject>(4);
                domainIndex.put(bare, bucket);
            }
            bucket.add(c);
        }
    }

    private synchronized byte[] serializeJarBytes(long[] outGen) {
        JSONArray entries = new JSONArray();
        for (JSONObject c : jar.values()) entries.put(c);
        outGen[0] = dirtyGeneration;
        return entries.toString().getBytes(StandardCharsets.UTF_8);
    }

    private void writeSnapshotBytes(byte[] unusedPayload, long gen) {
        synchronized (persistLock) {
            if (gen < persistedGeneration) return;
            java.io.RandomAccessFile raf = null;
            java.nio.channels.FileLock flock = null;
            try {
                try {
                    raf = new java.io.RandomAccessFile(lockFile, "rw");
                    flock = raf.getChannel().lock();
                } catch (java.nio.channels.OverlappingFileLockException sameJvm) {
                    // Already locked in another thread inside this process; persistLock serializes us.
                } catch (Throwable lockUnavailable) {
                }
                byte[] payload;
                long actualGen;
                synchronized (this) {
                    if (!clearAllSinceSync) {
                        mergeFromDiskLocked(false);
                    }
                    long[] outGen = new long[1];
                    payload = serializeJarBytes(outGen);
                    actualGen = Math.max(gen, outGen[0]);
                    tombstones.clear();
                    clearAllSinceSync = false;
                }
                File temp = new File(file.getParentFile(), ".cookie-mirror.tmp." + android.os.Process.myPid());
                try (FileOutputStream out = new FileOutputStream(temp)) {
                    out.write(payload);
                    out.getFD().sync();
                }
                temp.setReadable(false, false);
                temp.setWritable(false, false);
                temp.setReadable(true, true);
                temp.setWritable(true, true);
                if (!temp.renameTo(file)) {
                    temp.delete();
                    throw new java.io.IOException("cookie mirror rename failed");
                }
                synchronized (this) {
                    lastLoadedMtime = file.lastModified();
                    lastLoadedLength = file.length();
                }
                persistedGeneration = actualGen;
            } catch (Exception failure) {
                System.err.println("SDWEBVIEW=cookie_store_write_failed|type=" + failure.getClass().getSimpleName());
            } finally {
                if (flock != null) { try { flock.release(); } catch (Throwable ignored) {} }
                if (raf != null) { try { raf.close(); } catch (Throwable ignored) {} }
            }
        }
    }

    private void schedulePersistLocked() {
        ++dirtyGeneration;
        if (persistWorkerRunning) return;
        persistWorkerRunning = true;
        Thread worker = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    while (true) {
                        try { Thread.sleep(PERSIST_DEBOUNCE_MS); }
                        catch (InterruptedException ignored) { break; }
                        long[] gen = new long[1];
                        byte[] payload;
                        synchronized (SdWebCookies.this) {
                            if (persistedGeneration >= dirtyGeneration) {
                                persistWorkerRunning = false;
                                return;
                            }
                            payload = serializeJarBytes(gen);
                        }
                        writeSnapshotBytes(payload, gen[0]);
                    }
                } finally {
                    synchronized (SdWebCookies.this) {
                        persistWorkerRunning = false;
                    }
                }
            }
        }, "saildroid-cookie-persist");
        worker.setDaemon(true);
        worker.start();
    }

    private void flushIfDirty() {
        long targetGen;
        synchronized (this) {
            if (persistedGeneration >= dirtyGeneration) return;
            targetGen = dirtyGeneration;
        }
        writeSnapshotBytes(null, targetGen);
    }
    private void persistImmediate() {
        long[] gen = new long[1];
        byte[] payload;
        synchronized (this) {
            ++dirtyGeneration;
            payload = serializeJarBytes(gen);
        }
        writeSnapshotBytes(payload, gen[0]);
    }

    public synchronized void attach(Listener listener) { listeners.add(listener); }
    public synchronized void detach(Listener listener) { listeners.remove(listener); }

    public synchronized JSONObject snapshot() {
        JSONObject operation = new JSONObject();
        try {
            JSONArray entries = new JSONArray();
            for (JSONObject c : jar.values()) entries.put(c);
            operation.put("op", "cookies_sync").put("version", version).put("entries", entries);
        } catch (Exception failure) {
            throw new IllegalStateException(failure);
        }
        return operation;
    }

    public synchronized void nativeSnapshot(JSONArray entries, long seenVersion) {
        if (seenVersion < version) return;
        jar.clear();
        domainIndex.clear();
        for (int i = 0; i < entries.length(); i++) {
            JSONObject c = entries.optJSONObject(i);
            if (c != null) putIndexedLocked(c);
        }
        schedulePersistLocked();
        System.err.println("SDWEBVIEW=cookies_synchronized|entries=" + jar.size());
    }

    private void broadcast(JSONObject operation) {
        Listener[] copy;
        synchronized (this) {
            copy = listeners.toArray(new Listener[listeners.size()]);
        }
        for (Listener l : copy) l.changed(operation);
    }

    public synchronized void setAcceptCookie(boolean value) { accepted = value; }
    public synchronized boolean acceptCookie() { return accepted; }
    public void setAcceptThirdPartyCookies(WebView view, boolean value) {} // Engine policy remains explicit in settings.
    public boolean acceptThirdPartyCookies(WebView view) { return true; }
    public void setCookie(String url, String value) { set(url, value); }
    public void setCookie(String url, String value, ValueCallback<Boolean> callback) {
        boolean success = set(url, value);
        if (callback != null) callback.onReceiveValue(success);
    }

    private static URI normalizeUri(String url) throws Exception {
        String trimmed = url.trim();
        if (trimmed.isEmpty()) return null;
        if (!trimmed.contains("://")) {
            while (trimmed.startsWith(".")) trimmed = trimmed.substring(1);
            trimmed = "https://" + trimmed;
        }
        return new URI(trimmed);
    }

    private boolean set(String url, String value) {
        JSONObject operation = null;
        synchronized (this) {
            if (!accepted || url == null || value == null) return false;
            try {
                boolean explicitDotDomain = !url.contains("://") && url.trim().startsWith(".");
                URI uri = normalizeUri(url);
                if (uri == null) return false;
                String host = uri.getHost();
                if (host == null) return false;
                host = host.toLowerCase(Locale.ROOT);
                String path = uri.getPath();
                if (path == null || !path.startsWith("/")) path = "/";
                int slash = path.lastIndexOf('/');
                String defaultPath = slash <= 0 ? "/" : path.substring(0, slash);
                String[] segments = value.split(";");
                if (segments.length == 0) return false;
                String nameVal = segments[0].trim();
                int equals = nameVal.indexOf('=');
                if (equals <= 0) return false;
                String name = nameVal.substring(0, equals).trim();
                String cookieVal = nameVal.substring(equals + 1).trim();
                if (cookieVal.length() >= 2 && cookieVal.startsWith("\"") && cookieVal.endsWith("\"")) {
                    cookieVal = cookieVal.substring(1, cookieVal.length() - 1);
                }
                for (int i = 0; i < name.length(); i++) {
                    char ch = name.charAt(i);
                    if (ch <= 32 || ch >= 127 || "()<>@,;:\\\"/[]?={}".indexOf(ch) >= 0) return false;
                }
                if (name.isEmpty()) return false;
                String domainAttr = explicitDotDomain ? host : null;
                String cookiePath = null;
                boolean secure = false, httpOnly = false, hasMaxAge = false, hasExpires = false;
                long maxAge = -1L, expiresEpoch = 0L;
                for (int i = 1; i < segments.length; i++) {
                    String attr = segments[i].trim();
                    if (attr.isEmpty()) continue;
                    int aeq = attr.indexOf('=');
                    String aname = (aeq < 0 ? attr : attr.substring(0, aeq)).trim().toLowerCase(Locale.ROOT);
                    String aval = aeq < 0 ? "" : attr.substring(aeq + 1).trim();
                    if ("secure".equals(aname)) secure = true;
                    else if ("httponly".equals(aname)) httpOnly = true;
                    else if ("domain".equals(aname) && !aval.isEmpty()) domainAttr = aval;
                    else if ("path".equals(aname) && !aval.isEmpty()) cookiePath = aval;
                    else if ("max-age".equals(aname) && !aval.isEmpty()) {
                        try { maxAge = Long.parseLong(aval); hasMaxAge = true; } catch (NumberFormatException ignored) {}
                    } else if ("expires".equals(aname) && !aval.isEmpty()) {
                        try {
                            java.util.Date parsed = java.text.DateFormat.getDateTimeInstance().parse(aval);
                            if (parsed != null) { expiresEpoch = parsed.getTime() / 1000L; hasExpires = true; }
                        } catch (Exception ignored) {
                            try {
                                java.time.ZonedDateTime zdt = java.time.ZonedDateTime.parse(aval, java.time.format.DateTimeFormatter.RFC_1123_DATE_TIME);
                                expiresEpoch = zdt.toEpochSecond(); hasExpires = true;
                            } catch (Exception ignored2) {}
                        }
                    }
                }
                boolean hostOnly = (domainAttr == null);
                String domain;
                if (hostOnly) domain = host;
                else {
                    domain = domainAttr.toLowerCase(Locale.ROOT);
                    while (domain.startsWith(".")) domain = domain.substring(1);
                    if (!host.equals(domain) && !host.endsWith("." + domain)) return false;
                }
                if (cookiePath == null || !cookiePath.startsWith("/")) cookiePath = defaultPath;
                long nowSec = System.currentTimeMillis() / 1000L;
                long expires = 0L;
                boolean expiredNow = false;
                if (hasMaxAge) {
                    if (maxAge <= 0) expiredNow = true;
                    else expires = nowSec + maxAge;
                } else if (hasExpires) {
                    if (expiresEpoch <= nowSec) expiredNow = true;
                    else expires = expiresEpoch;
                }
                boolean session = (!hasMaxAge && !hasExpires);
                JSONObject item = new JSONObject()
                        .put("name", name)
                        .put("value", cookieVal)
                        .put("domain", hostOnly ? domain : "." + domain)
                        .put("path", cookiePath)
                        .put("secure", secure)
                        .put("httpOnly", httpOnly)
                        .put("expires", expires)
                        .put("session", session);
                String itemKey = key(item);
                if (expiredNow) {
                    removeIndexedLocked(itemKey);
                    tombstones.add(itemKey);
                } else {
                    tombstones.remove(itemKey);
                    putIndexedLocked(item);
                }
                version++;
                operation = new JSONObject().put("op", "cookie_set").put("version", version).put("cookie", item);
                schedulePersistLocked();
            } catch (Exception failure) {
                System.err.println("SDWEBVIEW=cookie_rejected|type=" + failure.getClass().getSimpleName());
                return false;
            }
        }
        broadcast(operation);
        return true;
    }

    public synchronized String getCookie(String url) {
        if (url == null) return null;
        if (!clearAllSinceSync) {
            mergeFromDiskLocked(false);
        }
        try {
            URI uri = normalizeUri(url);
            if (uri == null) return null;
            String host = uri.getHost();
            if (host == null) return null;
            host = host.toLowerCase(Locale.ROOT);
            String path = uri.getPath();
            if (path == null || path.isEmpty()) path = "/";
            boolean https = "https".equalsIgnoreCase(uri.getScheme());
            long now = System.currentTimeMillis() / 1000L;

            ArrayList<JSONObject> found = new ArrayList<JSONObject>();
            String probe = host;
            boolean exactHost = true;
            while (true) {
                ArrayList<JSONObject> bucket = domainIndex.get(probe);
                if (bucket != null) {
                    for (int i = 0; i < bucket.size(); i++) {
                        JSONObject c = bucket.get(i);
                        String domain = c.optString("domain");
                        if (!exactHost && !domain.startsWith(".")) continue;
                        if (c.optBoolean("secure") && !https) continue;
                        long exp = c.optLong("expires");
                        if (exp > 0 && exp <= now) continue;
                        String cp = c.optString("path", "/");
                        if (!path.equals(cp) && !(path.startsWith(cp) && (cp.endsWith("/") || path.charAt(cp.length()) == '/'))) {
                            continue;
                        }
                        found.add(c);
                    }
                }
                int dot = probe.indexOf('.');
                if (dot < 0 || dot + 1 >= probe.length()) break;
                probe = probe.substring(dot + 1);
                exactHost = false;
            }
            if (found.size() > 1) {
                Collections.sort(found, PATH_LEN_DESC);
            }
            StringBuilder text = new StringBuilder();
            for (int i = 0; i < found.size(); i++) {
                JSONObject c = found.get(i);
                if (text.length() > 0) text.append("; ");
                text.append(c.optString("name")).append('=').append(c.optString("value"));
            }
            if (diagnostics()) System.err.println("SDWEBVIEW=cookie_get|matches=" + found.size());
            return text.length() == 0 ? null : text.toString();
        } catch (Exception failure) {
            return null;
        }
    }

    public String getCookie(String url, boolean privateBrowsing) { return getCookie(url); }

    private boolean clear(boolean sessions) {
        boolean changed = false;
        JSONObject op = null;
        synchronized (this) {
            if (!sessions) {
                clearAllSinceSync = true;
                tombstones.clear();
            }
            Iterator<JSONObject> it = jar.values().iterator();
            while (it.hasNext()) {
                JSONObject c = it.next();
                if (!sessions || c.optLong("expires") == 0) {
                    if (sessions) tombstones.add(key(c));
                    it.remove();
                    changed = true;
                }
            }
            if (changed) rebuildDomainIndexLocked();
            version++;
            schedulePersistLocked();
            try {
                op = new JSONObject().put("op", "cookies_clear").put("sessions", sessions).put("version", version);
            } catch (Exception ignored) {}
        }
        if (op != null) broadcast(op);
        return changed;
    }

    public void removeSessionCookie() { clear(true); }
    public void removeSessionCookies(ValueCallback<Boolean> callback) {
        boolean changed = clear(true);
        if (callback != null) callback.onReceiveValue(changed);
    }
    public void removeAllCookie() { clear(false); }
    public void removeAllCookies(ValueCallback<Boolean> callback) {
        boolean changed = clear(false);
        if (callback != null) callback.onReceiveValue(changed);
    }
    public synchronized boolean hasCookies() { return !jar.isEmpty(); }
    public boolean hasCookies(boolean privateBrowsing) { return hasCookies(); }

    public synchronized void removeExpiredCookie() {
        long now = System.currentTimeMillis() / 1000L;
        boolean changed = false;
        Iterator<JSONObject> it = jar.values().iterator();
        while (it.hasNext()) {
            long expiry = it.next().optLong("expires");
            if (expiry > 0 && expiry <= now) {
                it.remove();
                changed = true;
            }
        }
        if (changed) {
            rebuildDomainIndexLocked();
            schedulePersistLocked();
        }
    }

    public void flush() {
        persistImmediate();
        if (diagnostics()) {
            synchronized (this) {
                System.err.println("SDWEBVIEW=cookie_flush|entries=" + jar.size());
            }
        }
    }

    protected boolean allowFileSchemeCookiesImpl() { return false; }
    protected void setAcceptFileSchemeCookiesImpl(boolean value) {}
}

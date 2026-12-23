import android.net.*;
import android.os.*;
import java.io.*;
import java.lang.reflect.*;
import java.util.*;
import java.util.concurrent.*;

/** Read-only view of host Linux links and routes. */
public final class SdConnectivity implements InvocationHandler {
    interface HostProvider { List<Link> read() throws IOException; }
    interface BroadcastDispatcher { void send(android.content.Intent intent); }

    private static final SdConnectivity INSTANCE = new SdConnectivity();
    private static final long POLL_MS = 1000;
    private static final int MAX_REGISTRATIONS = 100;
    private static final Object PUBLISH_LOCK = new Object();
    private static final Object IPV6_PROBE_LOCK = new Object();
    private static final long IPV6_OK_TTL_MS = 60_000L;
    private static final long IPV6_FAIL_TTL_MS = 30_000L;
    private static final int IPV6_PROBE_TIMEOUT_MS = 350;
    private static volatile int[] publishedIds = new int[0];
    private static volatile String lastPublishedDns1 = "";
    private static volatile String lastPublishedDns2 = "";
    private static volatile String lastPublishedProxySpec = "";
    private static final String DEFAULT_PROXY_EXCLUDES = "localhost,127.0.0.1,::1";
    private static final ProxyFile appProxy = new ProxyFile();
    private static final ProxyFile globalProxy = new ProxyFile();
    private static volatile Method cachedSysPropSetMethod;
    private static volatile boolean sysPropSetResolved;
    private static volatile long ipv6ProbeAtMs;
    private static volatile int ipv6ProbeNetId = -1;
    private static volatile int ipv6ProbeState; // 0 = unknown, 1 = reachable, -1 = unreachable
    private static volatile Field cachedAiFamilyField;
    private static volatile Method cachedNotifyConnMethod;
    private static volatile boolean notifyConnResolved;
    private static boolean resolverInstalled;
    private final Binder binder = new Binder();
    private final IConnectivityManager service;
    private final HostProvider provider;
    private final Object state = new Object();
    private final Map<Integer, Subscription> registrations = new LinkedHashMap<Integer, Subscription>();
    private volatile List<Link> lastObservedLinks = Collections.emptyList();
    volatile BroadcastDispatcher broadcastDispatcher;
    private ScheduledThreadPoolExecutor worker;
    private ScheduledFuture<?> nextPoll;
    private boolean broadcastListening;
    private boolean hasBroadcastBaseline;
    private String lastActiveIdentity;
    private int lastActiveType = ConnectivityManager.TYPE_NONE;
    private boolean lastActiveConnected;
    private LinkProperties lastActiveProps;
    private String lastActiveProxySpec = "";
    private int nextRequest = 1;

    private static final class ProxySpec {
        final String host;
        final int port;
        final String excludes;

        ProxySpec(String host, int port, String excludes) {
            this.host = host;
            this.port = port;
            this.excludes = (excludes == null || excludes.isEmpty()) ? DEFAULT_PROXY_EXCLUDES : excludes;
        }

        ProxyInfo toProxyInfo() {
            return new ProxyInfo(host, port, excludes);
        }

        String hostPort() {
            return host.indexOf(':') >= 0 ? ("[" + host + "]:" + port) : (host + ":" + port);
        }

        String httpUrl() {
            return "http://" + hostPort();
        }

        String identity() {
            return host + ":" + port + "|" + excludes;
        }
    }

    private static ProxySpec parseProxySpec(String raw) {
        if (raw == null) return null;
        String trimmed = raw.trim();
        if (trimmed.isEmpty() || "none".equalsIgnoreCase(trimmed) || "direct".equalsIgnoreCase(trimmed)) {
            return null;
        }
        String excludes = DEFAULT_PROXY_EXCLUDES;
        int nl = trimmed.indexOf('\n');
        if (nl >= 0) {
            String second = trimmed.substring(nl + 1).trim();
            trimmed = trimmed.substring(0, nl).trim();
            if (!second.isEmpty()) excludes = second;
        }
        int bar = trimmed.indexOf('|');
        if (bar >= 0) {
            String rest = trimmed.substring(bar + 1).trim();
            trimmed = trimmed.substring(0, bar).trim();
            if (rest.startsWith("excludes=")) rest = rest.substring("excludes=".length()).trim();
            if (!rest.isEmpty()) excludes = rest;
        }
        int scheme = trimmed.indexOf("://");
        if (scheme >= 0) {
            String proto = trimmed.substring(0, scheme).toLowerCase(Locale.US);
            if (!"http".equals(proto) && !"https".equals(proto)) return null;
            trimmed = trimmed.substring(scheme + 3);
        }
        int slash = trimmed.indexOf('/');
        if (slash >= 0) trimmed = trimmed.substring(0, slash);
        String host = null;
        String portText = null;
        if (trimmed.startsWith("[")) {
            int rb = trimmed.indexOf(']');
            if (rb > 1 && rb + 2 < trimmed.length() && trimmed.charAt(rb + 1) == ':') {
                host = trimmed.substring(1, rb).trim();
                portText = trimmed.substring(rb + 2).trim();
            }
        } else {
            int colon = trimmed.lastIndexOf(':');
            if (colon > 0 && colon + 1 < trimmed.length()) {
                host = trimmed.substring(0, colon).trim();
                portText = trimmed.substring(colon + 1).trim();
            }
        }
        if (host == null || host.isEmpty() || portText == null || portText.isEmpty()) return null;
        for (int i = 0; i < host.length(); i++) {
            char c = host.charAt(i);
            if (c <= 0x20 || c >= 0x7f || c == '/' || c == '\\' || c == '@') return null;
        }
        int port;
        try {
            port = Integer.parseInt(portText);
        } catch (NumberFormatException bad) {
            return null;
        }
        if (port <= 0 || port > 65535) return null;
        return new ProxySpec(host, port, excludes);
    }

    // A selection with a null spec is an explicit app opt-out. It must also
    // suppress a proxy learned from the host's LinkProperties.
    private static final class ProxySelection {
        final ProxySpec spec;
        final boolean app;
        ProxySelection(ProxySpec spec, boolean app) {
            this.spec = spec;
            this.app = app;
        }
    }

    static File appProxyFile() {
        String data = System.getProperty("saidroid.data");
        if (data == null || data.isEmpty()) data = System.getenv("SAILDROID_DATA_DIR");
        return data != null && data.startsWith("/") ? new File(data, ".saildroid/http-proxy") : null;
    }

    static File globalProxyFile() {
        return new File(System.getProperty("saidroid.settings.directory", "/home/art/data/settings"), "http-proxy");
    }

    private static final class ProxyFile {
        private File path;
        private long mtime, length;
        private ProxySelection cached;

        synchronized ProxySelection read(File file, boolean app) {
            if (file == null || !file.isFile()) {
                path = null;
                return null;
            }
            long time = file.lastModified(), len = file.length();
            if (file.equals(path) && time == mtime && len == length) return cached;
            ProxySelection result = null;
            if (len > 0 && len <= 4096) {
                try (java.io.DataInputStream in = new java.io.DataInputStream(new FileInputStream(file))) {
                    byte[] bytes = new byte[(int)len];
                    in.readFully(bytes);
                    String raw = new String(bytes, "UTF-8").trim();
                    String first = raw.split("[\r\n]", 2)[0].trim();
                    boolean direct = app && ("direct".equalsIgnoreCase(first) ||
                            "none".equalsIgnoreCase(first) || "off".equalsIgnoreCase(first));
                    ProxySpec spec = direct ? null : parseProxySpec(raw);
                    if (direct || spec != null) result = new ProxySelection(spec, app);
                } catch (IOException ignored) {
                    path = null;
                    return null;
                }
            }
            path = file;
            mtime = time;
            length = len;
            return cached = result;
        }
    }

    private static ProxySelection readConfiguredProxySpec() {
        ProxySelection local = appProxy.read(appProxyFile(), true);
        if (local != null) return local;
        String override = System.getProperty("saidroid.http.proxy");
        if (override == null || override.trim().isEmpty()) override = System.getenv("SAILDROID_HTTP_PROXY");
        if (override != null && !override.trim().isEmpty()) {
            ProxySpec parsed = parseProxySpec(override);
            return parsed != null ? new ProxySelection(parsed, false) : null;
        }
        return globalProxy.read(globalProxyFile(), false);
    }

    private static ProxySelection proxySelection(LinkProperties observed) {
        ProxySelection configured = readConfiguredProxySpec();
        if (configured != null) return configured;
        ProxyInfo lp = observed != null ? observed.getHttpProxy() : null;
        ProxySpec spec = lp != null && lp.getHost() != null && !lp.getHost().isEmpty() && lp.getPort() > 0
                ? new ProxySpec(lp.getHost(), lp.getPort(), lp.getExclusionListAsString()) : null;
        return new ProxySelection(spec, false);
    }

    private static ProxySpec resolveEffectiveProxySpec(LinkProperties observed) {
        return proxySelection(observed).spec;
    }

    private static ProxyInfo resolveEffectiveProxy(LinkProperties observed) {
        ProxySpec spec = resolveEffectiveProxySpec(observed);
        return spec != null ? spec.toProxyInfo() : null;
    }

    public static ProxyInfo currentHttpProxyInfo() {
        Link selected = active(INSTANCE.lastObservedLinks);
        return resolveEffectiveProxy(selected != null ? selected.observedProperties : null);
    }

    public static String currentHttpProxyHostPort() {
        Link selected = active(INSTANCE.lastObservedLinks);
        ProxySpec spec = resolveEffectiveProxySpec(selected != null ? selected.observedProperties : null);
        return spec != null ? spec.hostPort() : "";
    }

    public static String currentHttpProxyUrl() {
        Link selected = active(INSTANCE.lastObservedLinks);
        ProxySpec spec = resolveEffectiveProxySpec(selected != null ? selected.observedProperties : null);
        return spec != null ? spec.httpUrl() : "";
    }

    public static String currentHttpProxyExcludes() {
        Link selected = active(INSTANCE.lastObservedLinks);
        ProxySpec spec = resolveEffectiveProxySpec(selected != null ? selected.observedProperties : null);
        return spec != null ? spec.excludes : DEFAULT_PROXY_EXCLUDES;
    }

    private static final class LinuxLinks implements HostProvider {
        private final SdHostNetworkObservation host = new SdHostNetworkObservation();
        private SdConnectivitySnapshot cachedSnapshot;
        private List<Link> cachedLinks;
        void invalidate() { host.invalidate(); }
        public synchronized List<Link> read() throws IOException {
            SdConnectivitySnapshot snapshot = host.read();
            if (snapshot == cachedSnapshot && cachedLinks != null) {
                return cachedLinks;
            }
            List<Link> links = new ArrayList<Link>();
            for (SdConnectivitySnapshot.Link observed : snapshot.links.values()) {
                Link link = new Link();
                link.iface = java.net.NetworkInterface.getByName(observed.name);
                if (link.iface == null || link.iface.getIndex() != observed.index)
                    throw new IOException("Host interface changed during observation");
                link.type = observed.type;
                link.defaultRoute = snapshot.active != null && snapshot.active == observed.id;
                link.networkId = observed.id;
                link.observedProperties = observed.properties;
                link.observedCapabilities = observed.capabilities;
                links.add(link);
            }
            publishNativeNetworks(links);
            cachedSnapshot = snapshot;
            cachedLinks = Collections.unmodifiableList(links);
            return cachedLinks;
        }
    }

    private static final class NetworkThreads implements ThreadFactory {
        public Thread newThread(Runnable task) {
            Thread thread = new Thread(task, "saildroid-connectivity");
            thread.setDaemon(true);
            return thread;
        }
    }

    private final class Sample implements Runnable {
        final ScheduledThreadPoolExecutor owner;
        Sample(ScheduledThreadPoolExecutor owner) { this.owner = owner; }
        public void run() { tick(owner); }
    }

    private SdConnectivity() {
        this(new LinuxLinks());
    }

    SdConnectivity(HostProvider provider) {
        this.provider = provider;
        service = (IConnectivityManager) java.lang.reflect.Proxy.newProxyInstance(IConnectivityManager.class.getClassLoader(),
                new Class<?>[]{IConnectivityManager.class}, this);
        binder.attachInterface(service, "android.net.IConnectivityManager");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    public static void setBroadcastListening(boolean active) {
        INSTANCE.updateBroadcastListening(active);
    }

    public static void refreshNow() {
        INSTANCE.triggerRefresh();
    }

    void updateBroadcastListening(boolean active) {
        synchronized (state) {
            if (broadcastListening == active) return;
            broadcastListening = active;
            if (active) {
                if (worker == null) {
                    worker = new ScheduledThreadPoolExecutor(1, new NetworkThreads());
                    worker.setRemoveOnCancelPolicy(true);
                    hasBroadcastBaseline = false;
                }
                scheduleLocked(0);
            } else if (registrations.isEmpty() && worker != null) {
                if (nextPoll != null) nextPoll.cancel(false);
                nextPoll = null;
                worker.shutdown();
                worker = null;
                hasBroadcastBaseline = false;
            }
        }
    }

    void triggerRefresh() {
        if (provider instanceof LinuxLinks) {
            ((LinuxLinks) provider).invalidate();
        }
        synchronized (state) {
            if (worker != null && (!registrations.isEmpty() || broadcastListening)) {
                scheduleLocked(0);
            }
        }
    }

    private static boolean linkAddressesEqual(LinkProperties a, LinkProperties b) {
        if (a == b) return true;
        if (a == null || b == null) return false;
        return a.getLinkAddresses().equals(b.getLinkAddresses());
    }

    private void dispatchConnectivityBroadcast(android.content.Intent intent) {
        if (intent == null) return;
        BroadcastDispatcher custom = broadcastDispatcher;
        if (custom != null) {
            custom.send(intent);
            return;
        }
        try {
            Method m = cachedNotifyConnMethod;
            if (!notifyConnResolved) {
                notifyConnResolved = true;
                m = Class.forName("SdServices").getMethod("notifyConnectivityChanged", android.content.Intent.class);
                cachedNotifyConnMethod = m;
            }
            if (m != null) m.invoke(null, intent);
        } catch (Throwable ignored) {
        }
    }

    public static Network activeNetwork() {
        try {
            Link selected = active(INSTANCE.provider.read());
            return selected == null ? null : selected.network();
        } catch (IOException ignored) {
            return null;
        }
    }

    public static NetworkCapabilities activeCapabilities() {
        try {
            Link selected = active(INSTANCE.provider.read());
            return selected == null ? null : selected.capabilities();
        } catch (IOException ignored) {
            return null;
        }
    }

    private static void publishNativeNetworks(List<Link> links) {
        Link selected = active(links);
        int defaultId = selected != null && selected.networkId > 0 ? selected.networkId : 0;
        TreeSet<Integer> others = new TreeSet<Integer>();
        if (links != null) {
            for (Link link : links) {
                if (link.networkId > 0 && link.networkId != defaultId) others.add(link.networkId);
            }
        }
        int[] next;
        if (defaultId == 0 && others.isEmpty()) {
            next = new int[0];
        } else {
            next = new int[1 + others.size()];
            next[0] = defaultId;
            int idx = 1;
            for (Integer id : others) next[idx++] = id;
        }
        synchronized (PUBLISH_LOCK) {
            syncDnsSystemPropertiesLocked(selected);
            syncJvmProxyPropertiesLocked(selected);
            if (Arrays.equals(publishedIds, next)) return;
            publishedIds = next;
            ipv6ProbeState = 0;
            try {
                Class<?> bridge = Class.forName("SdBridge");
                bridge.getMethod("publishNetworkIds", int[].class).invoke(null, (Object) next.clone());
            } catch (Throwable ignored) {
                // Isolated unit tests without SdBridge native library retain Java-side tracking.
            }
        }
    }

    private static void setSysPropSafe(String key, String value) {
        if (!sysPropSetResolved) {
            try {
                Class<?> sp = Class.forName("android.os.SystemProperties");
                cachedSysPropSetMethod = sp.getMethod("set", String.class, String.class);
            } catch (Throwable ignored) {
                cachedSysPropSetMethod = null;
            }
            sysPropSetResolved = true;
        }
        Method setMethod = cachedSysPropSetMethod;
        if (setMethod == null) return;
        try {
            setMethod.invoke(null, key, value);
        } catch (Throwable ignored) {
        }
    }

    private static void syncDnsSystemPropertiesLocked(Link selected) {
        String dns1 = "";
        String dns2 = "";
        if (selected != null) {
            LinkProperties lp = selected.properties();
            List<java.net.InetAddress> servers = lp != null ? lp.getDnsServers() : null;
            if (servers != null && !servers.isEmpty()) {
                List<String> v4 = new ArrayList<String>();
                List<String> v6 = new ArrayList<String>();
                for (java.net.InetAddress addr : servers) {
                    if (addr == null || addr.isAnyLocalAddress() || addr.isLoopbackAddress()) continue;
                    String host = addr.getHostAddress();
                    if (host == null || host.isEmpty()) continue;
                    int zone = host.indexOf('%');
                    if (zone > 0) host = host.substring(0, zone);
                    if (addr instanceof java.net.Inet4Address) {
                        if (!v4.contains(host)) v4.add(host);
                    } else if (!v6.contains(host)) {
                        v6.add(host);
                    }
                }
                List<String> ordered = new ArrayList<String>(v4.size() + v6.size());
                ordered.addAll(v4);
                ordered.addAll(v6);
                if (ordered.size() > 0) dns1 = ordered.get(0);
                if (ordered.size() > 1) dns2 = ordered.get(1);
            }
        }
        if (!dns1.equals(lastPublishedDns1)) {
            lastPublishedDns1 = dns1;
            setSysPropSafe("net.dns1", dns1);
        }
        if (!dns2.equals(lastPublishedDns2)) {
            lastPublishedDns2 = dns2;
            setSysPropSafe("net.dns2", dns2);
        }
    }

    private static void syncJvmProxyPropertiesLocked(Link selected) {
        ProxySelection chosen = proxySelection(selected != null ? selected.observedProperties : null);
        ProxySpec spec = chosen.spec;
        String source = chosen.app ? "|source=app-override" : "";
        String nextSpec = source + (spec != null ? spec.identity() : "");
        if (nextSpec.equals(lastPublishedProxySpec)) return;
        lastPublishedProxySpec = nextSpec;
        try {
            if (spec != null) {
                String portStr = Integer.toString(spec.port);
                String nonProxy = spec.excludes.replace(',', '|');
                System.setProperty("http.proxyHost", spec.host);
                System.setProperty("http.proxyPort", portStr);
                System.setProperty("https.proxyHost", spec.host);
                System.setProperty("https.proxyPort", portStr);
                System.setProperty("http.nonProxyHosts", nonProxy);
                setSysPropSafe("net.gprs.http-proxy", spec.httpUrl());
                System.err.println("SDCONNECTIVITY=http_proxy|active=true" + source + "|endpoint=" + spec.hostPort());
            } else {
                System.clearProperty("http.proxyHost");
                System.clearProperty("http.proxyPort");
                System.clearProperty("https.proxyHost");
                System.clearProperty("https.proxyPort");
                System.clearProperty("http.nonProxyHosts");
                setSysPropSafe("net.gprs.http-proxy", "");
                System.err.println("SDCONNECTIVITY=http_proxy|active=false" + source);
            }
        } catch (Throwable ignored) {
        }
    }

    private static int resolverNetworkId(int netId) {
        if (netId <= 0 || netId > 65535) return netId;
        int[] current = publishedIds;
        for (int attempt = 0; attempt < 2; attempt++) {
            // Slot zero is the active default (possibly zero). Use one publication
            // for both checks so a handover cannot turn a secondary into a wildcard.
            if (current.length > 0 && current[0] == netId) return 0;
            for (int i = 1; i < current.length; i++) {
                if (current[i] == netId)
                    throw new android.system.GaiException("android_getaddrinfo", android.system.OsConstants.EAI_FAIL);
            }
            if (attempt == 0) {
                try { INSTANCE.provider.read(); } catch (IOException ignored) { break; }
                current = publishedIds;
            }
        }
        return netId; // Preserve the delegate's handling of unknown network IDs.
    }

    private static int hintFamily(Object hints) {
        if (hints == null) return 0;
        try {
            Field f = cachedAiFamilyField;
            if (f == null || f.getDeclaringClass() != hints.getClass()) {
                f = hints.getClass().getField("ai_family");
                f.setAccessible(true);
                cachedAiFamilyField = f;
            }
            return f.getInt(hints);
        } catch (Throwable ignored) {
            return 0;
        }
    }

    private static boolean isGlobalIpv6(java.net.InetAddress addr) {
        if (!(addr instanceof java.net.Inet6Address)) return false;
        if (addr.isAnyLocalAddress() || addr.isLoopbackAddress() || addr.isLinkLocalAddress()
                || addr.isSiteLocalAddress() || addr.isMulticastAddress()) {
            return false;
        }
        byte[] b = addr.getAddress();
        if (b == null || b.length != 16) return false;
        // Skip IPv6 ULA (fc00::/7) and RFC 3849 documentation prefix (2001:db8::/32).
        if ((b[0] & 0xfe) == 0xfc) return false;
        if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == (byte) 0xb8) return false;
        return true;
    }

    private static boolean isGlobalIpv6Reachable(java.net.InetAddress sampleV6) {
        int[] ids = publishedIds;
        int activeId = ids.length > 0 ? ids[0] : 0;
        long now = System.nanoTime() / 1000000L;
        int state = ipv6ProbeState;
        if (state != 0 && ipv6ProbeNetId == activeId) {
            long ttl = state > 0 ? IPV6_OK_TTL_MS : IPV6_FAIL_TTL_MS;
            if (now - ipv6ProbeAtMs < ttl) return state > 0;
        }
        synchronized (IPV6_PROBE_LOCK) {
            ids = publishedIds;
            activeId = ids.length > 0 ? ids[0] : 0;
            now = System.nanoTime() / 1000000L;
            state = ipv6ProbeState;
            if (state != 0 && ipv6ProbeNetId == activeId) {
                long ttl = state > 0 ? IPV6_OK_TTL_MS : IPV6_FAIL_TTL_MS;
                if (now - ipv6ProbeAtMs < ttl) return state > 0;
            }
            long start = now;
            boolean reachable = false;
            java.net.Socket probe = new java.net.Socket();
            try {
                probe.connect(new java.net.InetSocketAddress(sampleV6, 443), IPV6_PROBE_TIMEOUT_MS);
                reachable = true;
            } catch (java.net.ConnectException refused) {
                // Active TCP RST from remote host proves IPv6 path is reachable.
                reachable = true;
            } catch (Throwable ignored) {
                reachable = false;
            } finally {
                try { probe.close(); } catch (Throwable ignored) { }
            }
            long end = System.nanoTime() / 1000000L;
            int nextState = reachable ? 1 : -1;
            if (nextState != ipv6ProbeState || activeId != ipv6ProbeNetId) {
                System.err.println("SDCONNECTIVITY=ipv6_probe|reachable=" + reachable
                        + "|probe_ms=" + Math.max(0L, end - start)
                        + "|target=" + sampleV6.getHostAddress());
            }
            ipv6ProbeNetId = activeId;
            ipv6ProbeAtMs = end;
            ipv6ProbeState = nextState;
            return reachable;
        }
    }

    static Object maybePreferIpv4(Object hints, Object resolved) {
        if (!(resolved instanceof java.net.InetAddress[])) return resolved;
        java.net.InetAddress[] addrs = (java.net.InetAddress[]) resolved;
        if (addrs.length < 2) return resolved;
        if (hintFamily(hints) != 0) return resolved;
        if (addrs[0] instanceof java.net.Inet4Address) return resolved;
        boolean hasV4 = false;
        java.net.InetAddress firstGlobalV6 = null;
        for (java.net.InetAddress addr : addrs) {
            if (addr instanceof java.net.Inet4Address) {
                hasV4 = true;
            } else if (firstGlobalV6 == null && isGlobalIpv6(addr)) {
                firstGlobalV6 = addr;
            }
        }
        if (!hasV4 || firstGlobalV6 == null) return resolved;
        if (isGlobalIpv6Reachable(firstGlobalV6)) return resolved;
        java.net.InetAddress[] reordered = new java.net.InetAddress[addrs.length];
        int out = 0;
        for (java.net.InetAddress addr : addrs) {
            if (addr instanceof java.net.Inet4Address) reordered[out++] = addr;
        }
        for (java.net.InetAddress addr : addrs) {
            if (!(addr instanceof java.net.Inet4Address)) reordered[out++] = addr;
        }
        return reordered;
    }

    public static void installResolver() {
        synchronized (PUBLISH_LOCK) {
            if (resolverInstalled) return;
            try {
                Class<?> libcoreClass = Class.forName("libcore.io.Libcore");
                Field osField = libcoreClass.getDeclaredField("os");
                osField.setAccessible(true);
                final Object delegate = osField.get(null);
                Class<?> osInterface = osField.getType();
                if (delegate != null && osInterface.isInterface()) {
                    Object wrapped = java.lang.reflect.Proxy.newProxyInstance(osInterface.getClassLoader(), new Class<?>[]{osInterface},
                            new InvocationHandler() {
                                public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
                                    boolean isGetAddrInfo = "android_getaddrinfo".equals(method.getName())
                                            && args != null && args.length == 3 && args[2] instanceof Integer;
                                    if (isGetAddrInfo) {
                                        int netId = (Integer) args[2];
                                        if (netId != 0 && resolverNetworkId(netId) == 0) {
                                            args = new Object[]{args[0], args[1], Integer.valueOf(0)};
                                        }
                                    }
                                    try {
                                        Object result = method.invoke(delegate, args);
                                        return isGetAddrInfo ? maybePreferIpv4(args[1], result) : result;
                                    } catch (InvocationTargetException failure) {
                                        throw failure.getTargetException();
                                    }
                                }
                            });
                    osField.set(null, wrapped);
                    resolverInstalled = true;
                    if (publishedIds.length == 0) {
                        Thread prime = new Thread(new Runnable() {
                            public void run() {
                                try {
                                    List<Link> initial = INSTANCE.provider.read();
                                    INSTANCE.lastObservedLinks = initial;
                                    publishNativeNetworks(initial);
                                } catch (Throwable ignored) {
                                }
                            }
                        }, "saildroid-net-prime");
                        prime.setDaemon(true);
                        prime.start();
                    }
                }
            } catch (Throwable ignored) { }
        }
    }

    private static final class Link {
        java.net.NetworkInterface iface;
        int type;
        boolean defaultRoute;
        int networkId;
        LinkProperties observedProperties;
        NetworkCapabilities observedCapabilities;

        Network network() { return new Network(networkId); }

        NetworkInfo info() {
            int subtype = type == ConnectivityManager.TYPE_MOBILE ? 13 : 0;
            String subtypeName = type == ConnectivityManager.TYPE_MOBILE ? "LTE" : "";
            NetworkInfo result = new NetworkInfo(type, subtype,
                    type == ConnectivityManager.TYPE_WIFI ? "WIFI" : type == ConnectivityManager.TYPE_MOBILE ? "MOBILE" : "ETHERNET", subtypeName);
            result.setIsAvailable(true);
            result.setDetailedState(NetworkInfo.DetailedState.CONNECTED, null, iface.getName());
            return result;
        }

        LinkProperties properties() {
            LinkProperties value;
            if (observedProperties != null) {
                value = new LinkProperties(observedProperties);
            } else {
                value = new LinkProperties();
                value.setInterfaceName(iface.getName());
                for (java.net.InterfaceAddress address : iface.getInterfaceAddresses()) {
                    if (address.getAddress() != null)
                        value.addLinkAddress(new LinkAddress(address.getAddress(), address.getNetworkPrefixLength()));
                }
            }
            ProxySelection chosen = proxySelection(value);
            if (chosen.app || defaultRoute || value.getHttpProxy() == null)
                value.setHttpProxy(chosen.spec == null ? null : chosen.spec.toProxyInfo());
            return value;
        }

        NetworkCapabilities capabilities() {
            if (observedCapabilities != null) return new NetworkCapabilities(observedCapabilities);
            NetworkCapabilities value = new NetworkCapabilities();
            value.addTransportType(type == ConnectivityManager.TYPE_WIFI ? NetworkCapabilities.TRANSPORT_WIFI
                    : type == ConnectivityManager.TYPE_MOBILE ? NetworkCapabilities.TRANSPORT_CELLULAR : NetworkCapabilities.TRANSPORT_ETHERNET);
            value.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_RESTRICTED);
            value.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED);
            if (defaultRoute) value.addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
            if (type != ConnectivityManager.TYPE_MOBILE) value.addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
            return value;
        }

        String identity() { return iface.getIndex() + "/" + iface.getName() + "/" + networkId; }
    }

    private static List<Link> links() throws IOException {
        Set<String> defaults = new HashSet<String>();
        String preferred = null;
        long bestMetric = Long.MAX_VALUE;
        try (BufferedReader input = new BufferedReader(new FileReader("/proc/net/route"))) {
            String line;
            while ((line = input.readLine()) != null) {
                String[] fields = line.trim().split("\\s+");
                if (fields.length < 8 || !fields[1].equals("00000000") || !fields[7].equals("00000000")) continue;
                if ((Integer.parseInt(fields[3], 16) & 1) == 0) continue;
                defaults.add(fields[0]);
                long metric = Long.parseLong(fields[6]);
                if (metric < bestMetric) { bestMetric = metric; preferred = fields[0]; }
            }
        }
        List<Link> result = new ArrayList<Link>();
        Enumeration<java.net.NetworkInterface> all = java.net.NetworkInterface.getNetworkInterfaces();
        if (all != null) while (all.hasMoreElements()) {
            java.net.NetworkInterface iface = all.nextElement();
            String name = iface.getName();
            if (!iface.isUp() || iface.isLoopback() || !iface.getInetAddresses().hasMoreElements() || !defaults.contains(name)) continue;
            Link link = new Link();
            link.iface = iface;
            link.networkId = Math.min(65535, Math.max(100, 100 + Math.max(0, iface.getIndex())));
            link.type = name.startsWith("wlan") || name.startsWith("wl") ? ConnectivityManager.TYPE_WIFI
                    : name.startsWith("rmnet") || name.startsWith("wwan") ? ConnectivityManager.TYPE_MOBILE : ConnectivityManager.TYPE_ETHERNET;
            link.defaultRoute = true;
            link.observedProperties = link.properties();
            link.observedCapabilities = link.capabilities();
            if (name.equals(preferred)) result.add(0, link);
            else result.add(link);
        }
        publishNativeNetworks(result);
        return result;
    }

    private static Link active(List<Link> links) {
        for (Link link : links) if (link.defaultRoute) return link;
        return null;
    }

    private static NetworkInfo disconnectedInfo(int type) {
        String typeName;
        if (type == ConnectivityManager.TYPE_WIFI) {
            typeName = "WIFI";
        } else if (type == ConnectivityManager.TYPE_MOBILE) {
            typeName = "MOBILE";
        } else if (type == ConnectivityManager.TYPE_ETHERNET) {
            typeName = "ETHERNET";
        } else {
            return null;
        }
        NetworkInfo result = new NetworkInfo(type, 0, typeName, "");
        result.setIsAvailable(false);
        result.setDetailedState(NetworkInfo.DetailedState.DISCONNECTED, null, null);
        return result;
    }

    private final class Subscription implements IBinder.DeathRecipient {
        final NetworkRequest request;
        final Messenger messenger;
        final IBinder token;
        final long deadline;
        Map<String, Link> matched = new LinkedHashMap<String, Link>();
        boolean linked;
        boolean available;

        Subscription(NetworkRequest request, Messenger messenger, IBinder token, int timeout) {
            this.request = request;
            this.messenger = messenger;
            this.token = token;
            deadline = timeout == 0 ? Long.MAX_VALUE : SystemClock.elapsedRealtime() + timeout;
        }

        public void binderDied() { remove(this); }
    }

    private static void validateCapabilities(NetworkCapabilities caps) {
        if (caps.getNetworkSpecifier() != null)
            throw new UnsupportedOperationException("Host network specifiers unavailable");
        Set<UidRange> uids = caps.getUids();
        if (uids != null) for (UidRange range : uids) {
            if (range.start != android.os.Process.myUid() || range.stop != android.os.Process.myUid())
                throw new SecurityException("Cross-UID network requests unavailable");
        }
    }

    private NetworkRequest register(NetworkCapabilities caps, Messenger messenger, IBinder token,
            NetworkRequest.Type type, int timeout, int legacyType) throws RemoteException {
        if (messenger == null || token == null) throw new NullPointerException("Network callback transport missing");
        if (timeout < 0) throw new IllegalArgumentException("Negative network request timeout");
        NetworkCapabilities copy = caps == null ? new NetworkCapabilities() : new NetworkCapabilities(caps);
        validateCapabilities(copy);
        copy.setSingleUid(android.os.Process.myUid());
        synchronized (state) {
            if (registrations.size() >= MAX_REGISTRATIONS)
                throw new ServiceSpecificException(ConnectivityManager.Errors.TOO_MANY_REQUESTS);
            if (nextRequest == Integer.MAX_VALUE) throw new IllegalStateException("Network request identity exhausted");
            NetworkRequest request = new NetworkRequest(copy, legacyType, nextRequest++, type);
            Subscription registration = new Subscription(request, messenger, token, timeout);
            registrations.put(request.requestId, registration);
            try { token.linkToDeath(registration, 0); registration.linked = true; }
            catch (RemoteException failure) { remove(registration); throw failure; }
            if (registrations.get(request.requestId) != registration)
                throw new RemoteException("Network callback token died during registration");
            if (worker == null) {
                worker = new ScheduledThreadPoolExecutor(1, new NetworkThreads());
                worker.setRemoveOnCancelPolicy(true);
            }
            System.err.println("SDCONNECTIVITY=registered|request=" + request.requestId + "|type=" + type + "|caps=" + copy);
            scheduleLocked(0);
            // ConnectivityManager holds its callbacks-map lock across this call.
            // Its handler cannot consume the initial event before registering this copy.
            return new NetworkRequest(request);
        }
    }

    private void scheduleLocked(long delay) {
        if (worker == null || (registrations.isEmpty() && !broadcastListening)) return;
        if (nextPoll != null) {
            if (delay != 0) return;
            nextPoll.cancel(false);
        }
        final ScheduledThreadPoolExecutor owner = worker;
        nextPoll = owner.schedule(new Sample(owner), delay, TimeUnit.MILLISECONDS);
    }

    private void remove(Subscription registration) {
        synchronized (state) {
            if (registrations.get(registration.request.requestId) != registration) return;
            registrations.remove(registration.request.requestId);
            registration.matched.clear();
            if (registration.linked) {
                registration.linked = false;
                try { registration.token.unlinkToDeath(registration, 0); } catch (NoSuchElementException ignored) { }
            }
            if (registrations.isEmpty() && !broadcastListening && worker != null) {
                if (nextPoll != null) nextPoll.cancel(false);
                nextPoll = null;
                worker.shutdown();
                worker = null;
                hasBroadcastBaseline = false;
            }
        }
    }

    private void release(NetworkRequest request) {
        if (request == null) throw new NullPointerException("NetworkRequest missing");
        synchronized (state) {
            Subscription registration = registrations.get(request.requestId);
            if (registration == null) return;
            if (!registration.request.equals(request)) throw new SecurityException("Network request identity mismatch");
            remove(registration);
        }
    }

    private Map<String, Link> matching(Subscription registration, List<Link> observed) {
        Map<String, Link> result = new LinkedHashMap<String, Link>();
        Link selected = active(observed);
        if (registration.request.type == NetworkRequest.Type.TRACK_DEFAULT) {
            if (selected != null) result.put(selected.identity(), selected);
            return result;
        }
        NetworkCapabilities caps = registration.request.networkCapabilities;
        if (registration.request.type == NetworkRequest.Type.REQUEST && selected != null
                && caps.satisfiedByNetworkCapabilities(selected.capabilities())) {
            result.put(selected.identity(), selected);
            return result;
        }
        for (Link link : observed) if (caps.satisfiedByNetworkCapabilities(link.capabilities())) {
            result.put(link.identity(), link);
            if (registration.request.type == NetworkRequest.Type.REQUEST) break;
        }
        return result;
    }

    private void tick(ScheduledThreadPoolExecutor owner) {
        synchronized (state) {
            if (worker != owner || (registrations.isEmpty() && !broadcastListening)) return;
            nextPoll = null;
        }
        List<Link> observed = null;
        try { observed = provider.read(); lastObservedLinks = observed; publishNativeNetworks(observed); }
        catch (IOException failure) { System.err.println("SDCONNECTIVITY=sample_failed|error=" + failure); }
        android.content.Intent pendingBroadcast = null;
        android.content.Intent pendingProxyBroadcast = null;
        boolean broadcastConnected = false;
        int broadcastType = ConnectivityManager.TYPE_NONE;
        String broadcastNetwork = "none";
        synchronized (state) {
            if (worker != owner) return;
            if (observed != null) {
                Link selected = active(observed);
                boolean nextConnected = selected != null;
                String nextIdentity = selected == null ? null : selected.identity();
                int nextType = selected == null ? ConnectivityManager.TYPE_NONE : selected.type;
                LinkProperties nextProps = selected == null ? null : selected.properties();
                ProxySpec nextProxy = resolveEffectiveProxySpec(selected != null ? selected.observedProperties : null);
                String nextProxySpec = nextProxy != null ? nextProxy.identity() : "";
                if (!hasBroadcastBaseline) {
                    hasBroadcastBaseline = true;
                } else {
                    if (lastActiveConnected != nextConnected
                            || !Objects.equals(lastActiveIdentity, nextIdentity)
                            || lastActiveType != nextType
                            || !linkAddressesEqual(lastActiveProps, nextProps)) {
                        if (broadcastListening) {
                            int reportedType = nextConnected ? nextType : lastActiveType;
                            NetworkInfo info = nextConnected ? selected.info() : disconnectedInfo(reportedType);
                            pendingBroadcast = new android.content.Intent(ConnectivityManager.CONNECTIVITY_ACTION);
                            if (info != null) {
                                pendingBroadcast.putExtra(ConnectivityManager.EXTRA_NETWORK_INFO, info);
                            }
                            if (reportedType != ConnectivityManager.TYPE_NONE) {
                                pendingBroadcast.putExtra(ConnectivityManager.EXTRA_NETWORK_TYPE, reportedType);
                            }
                            pendingBroadcast.putExtra(ConnectivityManager.EXTRA_NO_CONNECTIVITY, !nextConnected);
                            broadcastConnected = nextConnected;
                            broadcastType = reportedType;
                            broadcastNetwork = selected == null ? "none" : String.valueOf(selected.networkId);
                        }
                    }
                    if (!Objects.equals(lastActiveProxySpec, nextProxySpec) && broadcastListening) {
                        pendingProxyBroadcast = new android.content.Intent(android.net.Proxy.PROXY_CHANGE_ACTION);
                        if (nextProxy != null) {
                            pendingProxyBroadcast.putExtra("android.intent.extra.PROXY_INFO", nextProxy.toProxyInfo());
                        }
                    }
                }
                lastActiveConnected = nextConnected;
                lastActiveIdentity = nextIdentity;
                lastActiveType = nextType;
                lastActiveProps = nextProps;
                lastActiveProxySpec = nextProxySpec;
            }
            long delay = POLL_MS;
            for (Subscription registration : new ArrayList<Subscription>(registrations.values())) {
                if (observed != null) {
                    Map<String, Link> matched = matching(registration, observed);
                    for (Map.Entry<String, Link> old : new LinkedHashMap<String, Link>(registration.matched).entrySet()) {
                        if (!matched.containsKey(old.getKey())) send(registration, ConnectivityManager.CALLBACK_LOST, old.getValue());
                    }
                    for (Map.Entry<String, Link> entry : matched.entrySet()) {
                        Link link = entry.getValue();
                        Link old = registration.matched.get(entry.getKey());
                        if (old == null) send(registration, ConnectivityManager.CALLBACK_AVAILABLE, link);
                        else {
                            if (!old.capabilities().equals(link.capabilities())) send(registration, ConnectivityManager.CALLBACK_CAP_CHANGED, link);
                            LinkProperties before = old.properties(), after = link.properties();
                            if (!before.equals(after) || !before.getLinkAddresses().equals(after.getLinkAddresses()))
                                send(registration, ConnectivityManager.CALLBACK_IP_CHANGED, link);
                        }
                    }
                    registration.matched = matched;
                    registration.available |= !matched.isEmpty();
                }
                if (!registration.available && registration.deadline != Long.MAX_VALUE) {
                    long remaining = registration.deadline - SystemClock.elapsedRealtime();
                    if (remaining <= 0) {
                        send(registration, ConnectivityManager.CALLBACK_UNAVAIL, null);
                        remove(registration);
                    } else delay = Math.min(delay, remaining);
                }
            }
            scheduleLocked(delay);
        }
        if (pendingBroadcast != null) {
            System.err.println("SDCONNECTIVITY=broadcast|connected=" + broadcastConnected
                    + "|type=" + broadcastType + "|network=" + broadcastNetwork);
            dispatchConnectivityBroadcast(pendingBroadcast);
        }
        if (pendingProxyBroadcast != null) {
            dispatchConnectivityBroadcast(pendingProxyBroadcast);
        }
    }

    // Called under state so release/death cannot race a queued notification.
    private void send(Subscription registration, int type, Link link) {
        if (registrations.get(registration.request.requestId) != registration) return;
        Bundle bundle = new Bundle();
        bundle.putParcelable("NetworkRequest", new NetworkRequest(registration.request));
        if (link != null) {
            bundle.putParcelable("Network", link.network());
            if (type == ConnectivityManager.CALLBACK_AVAILABLE || type == ConnectivityManager.CALLBACK_CAP_CHANGED)
                bundle.putParcelable("NetworkCapabilities", link.capabilities());
            if (type == ConnectivityManager.CALLBACK_AVAILABLE || type == ConnectivityManager.CALLBACK_IP_CHANGED)
                bundle.putParcelable("LinkProperties", link.properties());
        }
        Message message = Message.obtain();
        message.what = type;
        message.setData(bundle);
        try {
            registration.messenger.send(message);
            System.err.println("SDCONNECTIVITY=event|request=" + registration.request.requestId + "|what=" + type
                    + "|network=" + (link == null ? "none" : link.network()));
        } catch (RemoteException dead) { remove(registration); }
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        if (name.equals("asBinder")) return binder;
        if (name.equals("toString")) return "SailDroid host connectivity";
        if (name.equals("hashCode")) return System.identityHashCode(proxy);
        if (name.equals("equals")) return proxy == args[0];
        if (name.equals("requestNetwork")) return register((NetworkCapabilities) args[0], (Messenger) args[1], (IBinder) args[3],
                args[0] == null ? NetworkRequest.Type.TRACK_DEFAULT : NetworkRequest.Type.REQUEST, (Integer) args[2], (Integer) args[4]);
        if (name.equals("listenForNetwork")) {
            if (args[0] == null) throw new NullPointerException("NetworkCapabilities missing");
            return register((NetworkCapabilities) args[0], (Messenger) args[1], (IBinder) args[2], NetworkRequest.Type.LISTEN, 0, ConnectivityManager.TYPE_NONE);
        }
        if (name.equals("releaseNetworkRequest")) { release((NetworkRequest) args[0]); return null; }
        if (name.equals("isTetheringSupported")) return false;
        if (name.equals("isNetworkSupported")) {
            int type = (Integer) args[0];
            return type == ConnectivityManager.TYPE_WIFI || type == ConnectivityManager.TYPE_MOBILE || type == ConnectivityManager.TYPE_ETHERNET;
        }
        List<Link> links;
        try {
            links = provider.read();
            lastObservedLinks = links;
            publishNativeNetworks(links);
        } catch (IOException failure) {
            System.err.println("SDCONNECTIVITY=query_fallback|error=" + failure);
            links = lastObservedLinks;
        }
        Link selected = active(links);
        if (name.equals("getGlobalProxy") || name.equals("getProxyForNetwork")) {
            return resolveEffectiveProxy(selected != null ? selected.observedProperties : null);
        }
        if (name.equals("getNetworkInfoForUid")) {
            if ((Integer) args[1] != android.os.Process.myUid()) throw new SecurityException("Cross-user network query unavailable");
            for (Link link : links) if (link.network().equals(args[0])) return link.info();
            return null;
        }
        if (name.equals("getActiveNetworkForUid") || name.equals("getActiveNetworkInfoForUid")) {
            if ((Integer) args[0] != android.os.Process.myUid()) throw new SecurityException("Cross-user network query unavailable");
            if (selected == null) return null;
            return name.equals("getActiveNetworkForUid") ? selected.network() : selected.info();
        }
        if (name.equals("getActiveNetwork")) return selected == null ? null : selected.network();
        if (name.equals("getActiveNetworkInfo")) return selected == null ? null : selected.info();
        if (name.equals("getActiveLinkProperties")) return selected == null ? null : selected.properties();
        if (name.equals("isActiveNetworkMetered")) return selected == null
                || !selected.capabilities().hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
        if (name.equals("getAllNetworks")) {
            Network[] result = new Network[links.size()];
            for (int i = 0; i < links.size(); i++) result[i] = links.get(i).network();
            return result;
        }
        if (name.equals("getAllNetworkInfo")) {
            NetworkInfo[] result = new NetworkInfo[links.size()];
            for (int i = 0; i < links.size(); i++) result[i] = links.get(i).info();
            return result;
        }
        if (name.equals("getNetworkInfo") || name.equals("getNetworkForType") || name.equals("getLinkPropertiesForType")) {
            int requestedType = (Integer) args[0];
            for (Link link : links) if (link.type == requestedType)
                return name.equals("getNetworkInfo") ? link.info() : name.equals("getNetworkForType") ? link.network() : link.properties();
            return name.equals("getNetworkInfo") ? disconnectedInfo(requestedType) : null;
        }
        if (name.equals("getNetworkInfoForNetwork") || name.equals("getLinkProperties") || name.equals("getNetworkCapabilities")) {
            for (Link link : links) if (link.network().equals(args[0]))
                return name.equals("getNetworkInfoForNetwork") ? link.info() : name.equals("getLinkProperties") ? link.properties() : link.capabilities();
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("Host connectivity", method);
    }
}

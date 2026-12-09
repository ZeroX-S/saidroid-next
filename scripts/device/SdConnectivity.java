import android.net.*;
import android.os.*;
import java.io.*;
import java.lang.reflect.*;
import java.util.*;
import java.util.concurrent.*;

/** Read-only view of host Linux links and routes. */
public final class SdConnectivity implements InvocationHandler {
    interface HostProvider { List<Link> read() throws IOException; }

    private static final SdConnectivity INSTANCE = new SdConnectivity();
    private static final long POLL_MS = 1000;
    private static final int MAX_REGISTRATIONS = 100;
    private static final Object PUBLISH_LOCK = new Object();
    private static final Object IPV6_PROBE_LOCK = new Object();
    private static final long IPV6_OK_TTL_MS = 60_000L;
    private static final long IPV6_FAIL_TTL_MS = 30_000L;
    private static final int IPV6_PROBE_TIMEOUT_MS = 350;
    private static volatile int[] publishedIds = new int[0];
    private static volatile long ipv6ProbeAtMs;
    private static volatile int ipv6ProbeNetId = -1;
    private static volatile int ipv6ProbeState; // 0 = unknown, 1 = reachable, -1 = unreachable
    private static volatile Field cachedAiFamilyField;
    private static boolean resolverInstalled;
    private final Binder binder = new Binder();
    private final IConnectivityManager service;
    private final HostProvider provider;
    private final Object state = new Object();
    private final Map<Integer, Subscription> registrations = new LinkedHashMap<Integer, Subscription>();
    private volatile List<Link> lastObservedLinks = Collections.emptyList();
    private ScheduledThreadPoolExecutor worker;
    private ScheduledFuture<?> nextPoll;
    private int nextRequest = 1;

    private static final class LinuxLinks implements HostProvider {
        private final SdHostNetworkObservation host = new SdHostNetworkObservation();
        private SdConnectivitySnapshot cachedSnapshot;
        private List<Link> cachedLinks;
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

    static boolean isKnownNetworkId(int netId) {
        if (netId == 0) return true;
        if (netId < 0 || netId > 65535) return false;
        int[] current = publishedIds;
        for (int id : current) {
            if (id > 0 && id == netId) return true;
        }
        try {
            INSTANCE.provider.read();
            current = publishedIds;
            for (int id : current) {
                if (id > 0 && id == netId) return true;
            }
        } catch (IOException ignored) { }
        return false;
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
                                        if (netId != 0 && isKnownNetworkId(netId)) {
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
            NetworkInfo result = new NetworkInfo(type, 0,
                    type == ConnectivityManager.TYPE_WIFI ? "WIFI" : type == ConnectivityManager.TYPE_MOBILE ? "MOBILE" : "ETHERNET", "");
            result.setIsAvailable(true);
            result.setDetailedState(NetworkInfo.DetailedState.CONNECTED, null, iface.getName());
            return result;
        }

        LinkProperties properties() {
            if (observedProperties != null) return new LinkProperties(observedProperties);
            LinkProperties value = new LinkProperties();
            value.setInterfaceName(iface.getName());
            for (java.net.InterfaceAddress address : iface.getInterfaceAddresses()) {
                if (address.getAddress() != null)
                    value.addLinkAddress(new LinkAddress(address.getAddress(), address.getNetworkPrefixLength()));
            }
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
        if (worker == null || registrations.isEmpty()) return;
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
            if (registrations.isEmpty() && worker != null) {
                if (nextPoll != null) nextPoll.cancel(false);
                nextPoll = null;
                worker.shutdown();
                worker = null;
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
            if (worker != owner || registrations.isEmpty()) return;
            nextPoll = null;
        }
        List<Link> observed = null;
        try { observed = provider.read(); publishNativeNetworks(observed); }
        catch (IOException failure) { System.err.println("SDCONNECTIVITY=sample_failed|error=" + failure); }
        synchronized (state) {
            if (worker != owner) return;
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
        if (name.equals("getGlobalProxy") || name.equals("getProxyForNetwork")) return null;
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
            for (Link link : links) if (link.type == (Integer) args[0])
                return name.equals("getNetworkInfo") ? link.info() : name.equals("getNetworkForType") ? link.network() : link.properties();
            return null;
        }
        if (name.equals("getNetworkInfoForNetwork") || name.equals("getLinkProperties") || name.equals("getNetworkCapabilities")) {
            for (Link link : links) if (link.network().equals(args[0]))
                return name.equals("getNetworkInfoForNetwork") ? link.info() : name.equals("getLinkProperties") ? link.properties() : link.capabilities();
            return null;
        }
        throw SdRuntimeDiagnostics.unsupported("Host connectivity", method);
    }
}

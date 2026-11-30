import android.net.INetworkStatsService;
import android.net.INetworkStatsSession;
import android.net.NetworkStats;
import android.net.NetworkStatsHistory;
import android.os.Binder;
import android.os.IBinder;
import android.os.SystemClock;
import java.io.*;
import java.lang.reflect.*;
import java.util.*;

/** Read-only Linux interface counters. No invented per-application accounting. */
public final class SdNetworkStats implements InvocationHandler {
    private static final int[] EMPTY_UIDS = new int[0];
    private static final INetworkStatsSession EMPTY_SESSION = createEmptySession();
    private static final SdNetworkStats INSTANCE = new SdNetworkStats(new File("/proc/net/dev"), new File("/sys/class/net"));
    private final File counters, links;
    private final Binder binder = new Binder();
    private final INetworkStatsService service;

    private static INetworkStatsSession createEmptySession() {
        final Binder sessionBinder = new Binder();
        InvocationHandler handler = new InvocationHandler() {
            public Object invoke(Object proxy, Method method, Object[] args) {
                String n = method.getName();
                switch (n) {
                    case "asBinder": return sessionBinder;
                    case "toString": return "SailDroid empty NetworkStatsSession";
                    case "hashCode": return System.identityHashCode(proxy);
                    case "equals": return proxy == args[0];
                    case "close": return null;
                    case "getRelevantUids": return EMPTY_UIDS;
                    case "getDeviceSummaryForNetwork":
                    case "getSummaryForNetwork":
                    case "getSummaryForAllUid":
                        return new NetworkStats(SystemClock.elapsedRealtime(), 0);
                    case "getHistoryForNetwork":
                    case "getHistoryForUid":
                    case "getHistoryIntervalForUid":
                        return new NetworkStatsHistory(3600000L, 0);
                    default:
                        throw SdRuntimeDiagnostics.unsupported("Network stats session", method);
                }
            }
        };
        INetworkStatsSession session = (INetworkStatsSession) Proxy.newProxyInstance(
                INetworkStatsSession.class.getClassLoader(),
                new Class<?>[]{INetworkStatsSession.class}, handler);
        sessionBinder.attachInterface(session, "android.net.INetworkStatsSession");
        return session;
    }

    SdNetworkStats(File counters, File links) {
        this.counters = counters;
        this.links = links;
        service = (INetworkStatsService) Proxy.newProxyInstance(
                INetworkStatsService.class.getClassLoader(),
                new Class<?>[]{INetworkStatsService.class}, this);
        binder.attachInterface(service, "android.net.INetworkStatsService");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static long[] parseCountersAfterColon(String line, int start) throws IOException {
        final int len = line.length();
        int idx = start;
        int fieldCount = 0;
        long rxBytes = 0, rxPackets = 0, txBytes = 0, txPackets = 0;
        while (idx < len) {
            while (idx < len && line.charAt(idx) <= ' ') idx++;
            if (idx >= len) break;
            if (fieldCount >= 16) throw new IOException("Malformed interface counters");
            long acc = 0;
            int digits = 0;
            while (idx < len) {
                char ch = line.charAt(idx);
                if (ch <= ' ') break;
                if (ch < '0' || ch > '9') throw new IOException("Invalid interface counter");
                int d = ch - '0';
                if (acc > (Long.MAX_VALUE - d) / 10L) throw new IOException("Interface counter overflow");
                acc = acc * 10L + d;
                digits++;
                idx++;
            }
            if (digits == 0) throw new IOException("Invalid interface counter");
            if (fieldCount == 0) rxBytes = acc;
            else if (fieldCount == 1) rxPackets = acc;
            else if (fieldCount == 8) txBytes = acc;
            else if (fieldCount == 9) txPackets = acc;
            fieldCount++;
        }
        if (fieldCount != 16) throw new IOException("Malformed interface counters");
        return new long[]{rxBytes, rxPackets, txBytes, txPackets};
    }

    private static boolean hasDigitsSuffix(String name, int prefixLen) {
        if (name.length() <= prefixLen) return false;
        for (int i = prefixLen; i < name.length(); i++) {
            char c = name.charAt(i);
            if (c < '0' || c > '9') return false;
        }
        return true;
    }

    private static boolean isLogicalModemLink(String name) {
        if (name.startsWith("rmnet_data")) return hasDigitsSuffix(name, 10);
        if (name.startsWith("rmnet")) return hasDigitsSuffix(name, 5);
        if (name.startsWith("wwan")) return hasDigitsSuffix(name, 4);
        return false;
    }

    private Map<String, long[]> snapshot() throws IOException {
        Map<String, long[]> result = new TreeMap<>();
        try (BufferedReader in = new BufferedReader(new FileReader(counters), 4096)) {
            String line;
            while ((line = in.readLine()) != null) {
                int colon = line.indexOf(':');
                if (colon < 0) continue;
                String name = line.substring(0, colon).trim();
                result.put(name, parseCountersAfterColon(line, colon + 1));
            }
        }
        if (result.isEmpty()) throw new IOException("Host interface counters unavailable");
        return result;
    }

    private String[] mobile(Map<String, long[]> rows) throws IOException {
        List<String> result = new ArrayList<>();
        for (String name : rows.keySet()) {
            // Logical modem data links, not their aggregate rmnet_ipa parent or
            // reverse tether/offload links (which would count traffic twice).
            if (!isLogicalModemLink(name)) continue;
            try (BufferedReader in = new BufferedReader(new FileReader(new File(new File(links, name), "type")), 64)) {
                String type = in.readLine();
                // Qualcomm pre-4.14 kernels use 530 for ARPHRD_RAWIP; mainline uses 519.
                if ("519".equals(type) || "530".equals(type)) result.add(name);
                else throw new IOException("Unsupported modem link type: " + type);
            }
        }
        return result.toArray(new String[0]);
    }

    private static long counter(long[] row, int type) {
        return row == null || type < 0 || type >= 4 ? -1L : row[type];
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String name = method.getName();
        switch (name) {
            case "asBinder": return binder;
            case "toString": return "Sailfish Linux interface statistics";
            case "hashCode": return System.identityHashCode(proxy);
            case "equals": return proxy == args[0];
            case "openSession": return EMPTY_SESSION;
            case "openSessionForUsageStats": {
                if (args[1] != null && !SdApkPackage.NAME.equals(args[1])) {
                    throw new SecurityException("NetworkStats caller package differs: " + args[1]);
                }
                return EMPTY_SESSION;
            }
            case "getUidStats": return -1L; // Shared host UID cannot identify an Android application's traffic.
            case "getMobileIfaces": return mobile(snapshot());
            case "getIfaceStats": return counter(snapshot().get((String) args[0]), (Integer) args[1]);
            case "getTotalStats": {
                int type = (Integer) args[0];
                if (type < 0 || type >= 4) return -1L;
                long total = 0;
                for (Map.Entry<String, long[]> row : snapshot().entrySet()) {
                    if ("lo".equals(row.getKey())) continue;
                    total = Math.addExact(total, counter(row.getValue(), type));
                }
                return total;
            }
            default:
                throw SdRuntimeDiagnostics.unsupported("Host network statistics", method);
        }
    }
}

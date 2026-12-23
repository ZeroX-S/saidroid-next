#!/usr/bin/env python3
"""Verify S11 SdConnectivitySnapshot cellular ARPHRD_RAWIP, IF_OPER_UNKNOWN, default-route exposure, and netIds >= 100."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


PROBE = r'''
import android.net.*;
import java.util.*;

public class ConnectivitySnapshotProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        SdConnectivitySnapshot.Identities ids = new SdConnectivitySnapshot.Identities();

        // 1. Qualcomm msm ARPHRD_RAWIP (530) with IF_OPER_UNKNOWN (0) + IFF_UP|IFF_RUNNING|IFF_LOWER_UP (0x10041),
        //    empty ConnMan services, plus rndis0 (tethering, no default route) and rmnet_data2 (IMS, no default route).
        String rmnetOnlyJson = "{"
            + "\"schema\":1,\"complete\":true,\"netns\":\"net:[4026531992]\","
            + "\"links\":["
            + "  {\"index\":5,\"name\":\"rmnet_data0\",\"flags\":65601,\"operstate\":0,\"carrier\":1,\"mtu\":1400,\"type\":530,\"tunnel\":false,\"wireless\":false,\"physical\":true},"
            + "  {\"index\":6,\"name\":\"rmnet_data2\",\"flags\":65601,\"operstate\":0,\"carrier\":1,\"mtu\":1500,\"type\":530,\"tunnel\":false,\"wireless\":false,\"physical\":true},"
            + "  {\"index\":9,\"name\":\"rndis0\",\"flags\":69699,\"operstate\":6,\"carrier\":1,\"mtu\":1500,\"type\":1,\"tunnel\":false,\"wireless\":false,\"physical\":false}"
            + "],"
            + "\"addresses\":["
            + "  {\"index\":5,\"flags\":0,\"address\":\"10.42.1.8\",\"prefix\":24},"
            + "  {\"index\":6,\"flags\":0,\"address\":\"10.99.0.2\",\"prefix\":30},"
            + "  {\"index\":9,\"flags\":0,\"address\":\"192.168.42.1\",\"prefix\":24}"
            + "],"
            + "\"routes\":["
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":5,\"prefix\":0,\"destination\":\"\",\"gateway\":\"10.42.1.1\",\"metric\":100,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0},"
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":9,\"prefix\":24,\"destination\":\"192.168.42.0\",\"gateway\":\"\",\"metric\":0,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0},"
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":6,\"prefix\":30,\"destination\":\"10.99.0.0\",\"gateway\":\"\",\"metric\":0,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0}"
            + "],"
            + "\"rules\":["
            + "  {\"family\":2,\"table\":255,\"priority\":0,\"action\":1,\"selectors\":false},"
            + "  {\"family\":2,\"table\":254,\"priority\":32766,\"action\":1,\"selectors\":false}"
            + "],"
            + "\"services\":{\"status\":\"read\",\"values\":[]},"
            + "\"resolver\":{\"status\":\"configured\"}"
            + "}";

        SdConnectivitySnapshot snap1 = SdConnectivitySnapshot.parse(rmnetOnlyJson, ids);
        require(snap1.links.size() == 1, "Expected only default-route rmnet_data0 exposed, got " + snap1.links.size());
        SdConnectivitySnapshot.Link rmnet = snap1.activeLink();
        require(rmnet != null, "rmnet_data0 must be active default");
        require("rmnet_data0".equals(rmnet.name), "Unexpected active link " + rmnet.name);
        require(rmnet.id >= 100 && rmnet.id <= 65535, "netId out of range: " + rmnet.id);
        require(rmnet.type == ConnectivityManager.TYPE_MOBILE, "Expected TYPE_MOBILE, got " + rmnet.type);
        require(rmnet.capabilities.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR), "Missing TRANSPORT_CELLULAR");
        require(rmnet.capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET), "Missing INTERNET");
        require(rmnet.capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED), "Missing NOT_SUSPENDED");
        require(rmnet.info().getDetailedState() == NetworkInfo.DetailedState.CONNECTED, "Expected DetailedState.CONNECTED");
        require(Network.fromNetworkHandle(rmnet.network.getNetworkHandle()).equals(rmnet.network), "Network handle round-trip failed");
        int initialRmnetId = rmnet.id;

        // 2. Wi-Fi (wlan0, metric 50) + mainline ARPHRD_RAWIP 519 cellular (rmnet_data0, metric 200) + rndis0 (no default route).
        //    wlan0 becomes active default, rmnet_data0 stays exposed with stable netId, rndis0 remains excluded.
        String dualDefaultJson = "{"
            + "\"schema\":1,\"complete\":true,\"netns\":\"net:[4026531992]\","
            + "\"links\":["
            + "  {\"index\":3,\"name\":\"wlan0\",\"flags\":69699,\"operstate\":6,\"carrier\":1,\"mtu\":1500,\"type\":1,\"tunnel\":false,\"wireless\":true,\"physical\":true},"
            + "  {\"index\":5,\"name\":\"rmnet_data0\",\"flags\":65,\"operstate\":0,\"carrier\":-1,\"mtu\":1400,\"type\":519,\"tunnel\":false,\"wireless\":false,\"physical\":true},"
            + "  {\"index\":9,\"name\":\"rndis0\",\"flags\":69699,\"operstate\":6,\"carrier\":1,\"mtu\":1500,\"type\":1,\"tunnel\":false,\"wireless\":false,\"physical\":false}"
            + "],"
            + "\"addresses\":["
            + "  {\"index\":3,\"flags\":0,\"address\":\"192.168.1.20\",\"prefix\":24},"
            + "  {\"index\":5,\"flags\":0,\"address\":\"10.42.1.8\",\"prefix\":24},"
            + "  {\"index\":9,\"flags\":0,\"address\":\"192.168.42.1\",\"prefix\":24}"
            + "],"
            + "\"routes\":["
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":3,\"prefix\":0,\"destination\":\"\",\"gateway\":\"192.168.1.1\",\"metric\":50,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0},"
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":5,\"prefix\":0,\"destination\":\"\",\"gateway\":\"10.42.1.1\",\"metric\":200,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0},"
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":9,\"prefix\":24,\"destination\":\"192.168.42.0\",\"gateway\":\"\",\"metric\":0,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0}"
            + "],"
            + "\"rules\":["
            + "  {\"family\":2,\"table\":255,\"priority\":0,\"action\":1,\"selectors\":false},"
            + "  {\"family\":2,\"table\":254,\"priority\":32766,\"action\":1,\"selectors\":false}"
            + "],"
            + "\"services\":{\"status\":\"read\",\"values\":[]},"
            + "\"resolver\":{\"status\":\"configured\"}"
            + "}";

        SdConnectivitySnapshot snap2 = SdConnectivitySnapshot.parse(dualDefaultJson, ids);
        require(snap2.links.size() == 2, "Expected wlan0 + rmnet_data0 exposed, got " + snap2.links.size());
        require(snap2.activeLink() != null && "wlan0".equals(snap2.activeLink().name), "wlan0 should be active default");
        SdConnectivitySnapshot.Link rmnet2 = snap2.links.get(initialRmnetId);
        require(rmnet2 != null && "rmnet_data0".equals(rmnet2.name), "rmnet_data0 netId was not preserved across snapshots");
        require(rmnet2.capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED), "type=519 IFF_RUNNING should be NOT_SUSPENDED");
        for (SdConnectivitySnapshot.Link l : snap2.links.values()) {
            boolean mirrored = false;
            for (RouteInfo r : l.properties.getRoutes()) {
                if (l.name.equals(r.getInterface()) && r.getType() == 1
                        && r.getDestination().getPrefixLength() == 0) mirrored = true;
            }
            require(mirrored, "Published network lacks a usable default in LinkProperties");
            require(l.capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    == (l == snap2.activeLink()), "Only the selected default can advertise INTERNET");
            require(!"rndis0".equals(l.name), "rndis0 must never be exposed");
            require(l.id >= 100 && l.id <= 65535, "netId out of [100,65535]: " + l.id);
            require(Network.fromNetworkHandle(l.network.getNetworkHandle()).equals(l.network), "Network handle failed for " + l.id);
        }

        org.json.JSONObject routes = new org.json.JSONObject(dualDefaultJson);
        org.json.JSONArray entries = routes.getJSONArray("routes");
        entries.getJSONObject(1).put("table", 101);
        entries.getJSONObject(2).put("oif", 5); // A main-table subnet does not supply a default.
        SdConnectivitySnapshot filtered = SdConnectivitySnapshot.parse(routes, ids);
        require(filtered.links.size() == 1 && filtered.activeLink().id == snap2.activeLink().id,
                "Auxiliary-only default must not create a secondary Network");
        entries.getJSONObject(0).put("table", 102);
        SdConnectivitySnapshot none = SdConnectivitySnapshot.parse(routes, ids);
        require(none.links.isEmpty() && none.activeLink() == null, "Auxiliary routes cannot create INTERNET");
        entries.getJSONObject(1).put("table", 253);
        require(SdConnectivitySnapshot.parse(routes, ids).activeLink().index == 5, "Supported fallback lost");
        entries.getJSONObject(1).put("multipath", true);
        try {
            SdConnectivitySnapshot.parse(routes, ids);
            throw new AssertionError("Unsupported multipath accepted");
        } catch (java.io.IOException expected) {
            require(expected.getMessage().contains("Unsupported host route selection"), "Unexpected rejection");
        }
        System.out.println("ROUTE_COHERENCE=PASS|secondary=mirrored|auxiliary=hidden|multipath=rejected");

        // 3. Same-interface Wi-Fi switch (e.g. while frozen) with identical IP/gateway must rotate netId
        //    when ConnMan's opaque serviceId changes, and preserve netId when serviceId stays unchanged.
        String wifiBasePrefix = "{"
            + "\"schema\":1,\"complete\":true,\"netns\":\"net:[4026531992]\","
            + "\"links\":[{\"index\":3,\"name\":\"wlan0\",\"flags\":69699,\"operstate\":6,\"carrier\":1,\"mtu\":1500,\"type\":1,\"tunnel\":false,\"wireless\":true,\"physical\":true}],"
            + "\"addresses\":[{\"index\":3,\"flags\":0,\"address\":\"192.168.1.20\",\"prefix\":24}],"
            + "\"routes\":[{\"family\":2,\"table\":254,\"type\":1,\"oif\":3,\"prefix\":0,\"destination\":\"\",\"gateway\":\"192.168.1.1\",\"metric\":50,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0}],"
            + "\"rules\":[{\"family\":2,\"table\":255,\"priority\":0,\"action\":1,\"selectors\":false},{\"family\":2,\"table\":254,\"priority\":32766,\"action\":1,\"selectors\":false}],"
            + "\"services\":{\"status\":\"read\",\"values\":[{\"serviceId\":\"";
        String wifiBaseSuffix = "\",\"type\":\"wifi\",\"state\":\"online\",\"interface\":\"wlan0\",\"meteredKnown\":true,\"metered\":false,\"strength\":80,\"nameservers\":[\"192.168.1.1\"],\"domains\":[]}]},"
            + "\"resolver\":{\"status\":\"configured\"}}";
        SdConnectivitySnapshot wifiA1 = SdConnectivitySnapshot.parse(wifiBasePrefix + "aaaa111122223333" + wifiBaseSuffix, ids);
        SdConnectivitySnapshot wifiA2 = SdConnectivitySnapshot.parse(wifiBasePrefix + "aaaa111122223333" + wifiBaseSuffix, ids);
        SdConnectivitySnapshot wifiB = SdConnectivitySnapshot.parse(wifiBasePrefix + "bbbb444455556666" + wifiBaseSuffix, ids);
        require(wifiA1.activeLink() != null && wifiA2.activeLink() != null && wifiB.activeLink() != null, "Wi-Fi snapshots missing active link");
        require(wifiA1.activeLink().id == wifiA2.activeLink().id, "Same Wi-Fi serviceId must preserve netId");
        require(wifiA1.activeLink().id != wifiB.activeLink().id, "Distinct Wi-Fi serviceId on same interface/IP must rotate netId");

        System.out.println("CONNECTIVITY_SNAPSHOT=PASS|rawip_530_519=true|oper_unknown_up=true|default_route_filter=true|netid_range=true|service_id_rotation=true");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='saildroid-conn-snap-') as tmp:
        root = Path(tmp)
        (root / 'android/net').mkdir(parents=True)
        (root / 'android/net/NetworkUtils.java').write_text(
            'package android.net;\n'
            'import java.net.InetAddress;\n'
            'public class NetworkUtils {\n'
            '    public static InetAddress numericToInetAddress(String addr) {\n'
            '        try { return InetAddress.getByName(addr); }\n'
            '        catch (Exception e) { throw new IllegalArgumentException(e); }\n'
            '    }\n'
            '    public static void maskRawAddress(byte[] array, int prefixLength) {\n'
            '        for (int i = 0; i < array.length; i++) {\n'
            '            int rem = prefixLength - (i * 8);\n'
            '            if (rem <= 0) array[i] = 0;\n'
            '            else if (rem < 8) array[i] &= (byte) (0xff << (8 - rem));\n'
            '        }\n'
            '    }\n'
            '}\n',
            encoding='utf-8',
        )
        (root / 'android/net/RouteInfo.java').write_text(
            'package android.net;\n'
            'import java.net.InetAddress;\n'
            'public class RouteInfo implements android.os.Parcelable {\n'
            '    private final IpPrefix destination;\n'
            '    private final InetAddress gateway;\n'
            '    private final String iface;\n'
            '    private final int type;\n'
            '    public RouteInfo(IpPrefix dest, InetAddress gw, String iface, int type) {\n'
            '        this.destination = dest; this.gateway = gw; this.iface = iface; this.type = type;\n'
            '    }\n'
            '    public IpPrefix getDestination() { return destination; }\n'
            '    public InetAddress getGateway() { return gateway; }\n'
            '    public String getInterface() { return iface; }\n'
            '    public int getType() { return type; }\n'
            '    public int describeContents() { return 0; }\n'
            '    public void writeToParcel(android.os.Parcel p, int f) {}\n'
            '}\n',
            encoding='utf-8',
        )
        (root / 'android/system').mkdir(parents=True)
        (root / 'android/system/OsConstants.java').write_text(
            'package android.system;\n'
            'public class OsConstants {\n'
            '    public static final int RT_SCOPE_UNIVERSE = 0, IFA_F_DADFAILED = 8, IFA_F_DEPRECATED = 32, IFA_F_TENTATIVE = 64;\n'
            '}\n',
            encoding='utf-8',
        )
        (root / 'android/os').mkdir(parents=True)
        (root / 'android/os/Process.java').write_text(
            'package android.os;\npublic class Process { public static int myUid() { return 10000; } }\n',
            encoding='utf-8',
        )
        (root / 'android/os/SystemProperties.java').write_text(
            'package android.os;\npublic class SystemProperties { public static boolean getBoolean(String k, boolean d) { return d; } public static int getInt(String k, int d) { return d; } public static String get(String k, String d) { return d; } }\n',
            encoding='utf-8',
        )
        (root / 'dalvik/system').mkdir(parents=True)
        (root / 'dalvik/system/VMRuntime.java').write_text(
            'package dalvik.system;\n'
            'public class VMRuntime {\n'
            '    private static final VMRuntime INSTANCE = new VMRuntime();\n'
            '    public static VMRuntime getRuntime() { return INSTANCE; }\n'
            '    public Object newUnpaddedArray(Class<?> c, int len) { return java.lang.reflect.Array.newInstance(c, len); }\n'
            '    public int getTargetSdkVersion() { return 28; }\n'
            '}\n',
            encoding='utf-8',
        )
        probe_path = root / 'ConnectivitySnapshotProbe.java'
        probe_path.write_text(PROBE, encoding='utf-8')
        out = root / 'classes'
        out.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8',
            '-classpath', cp, '-d', str(out),
            str(root / 'android/net/NetworkUtils.java'),
            str(root / 'android/net/RouteInfo.java'),
            str(root / 'android/system/OsConstants.java'),
            str(root / 'android/os/Process.java'),
            str(root / 'android/os/SystemProperties.java'),
            str(root / 'dalvik/system/VMRuntime.java'),
            str(probe_path),
        ], check=True)
        subprocess.run([
            'java', '-classpath', str(out) + os.pathsep + cp,
            'ConnectivitySnapshotProbe',
        ], check=True, timeout=30)


if __name__ == '__main__':
    main()

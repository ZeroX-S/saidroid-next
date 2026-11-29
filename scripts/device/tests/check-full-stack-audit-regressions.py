#!/usr/bin/env python3
"""Verify full-stack audit Wave 1-4 fixes across Bionic C ABI, fdsan recycling, network snapshot, cookies, and services."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[3]


C_ABI_HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv) {
    assert(argc == 3);
    const char *so_path = argv[1];
    const char *work_dir = argv[2];

    void *lib = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 2;
    }

    /* 1. bionic___isfinite(double) must inspect IEEE-754 binary64, NOT lower 32-bit float!
     * 0x3ff000007ff80000ULL is ~1.000000119 in binary64, whose low 32 bits (0x7ff80000) are float NaN. */
    int (*isfin)(double) = dlsym(lib, "bionic___isfinite");
    int (*isfinf)(float) = dlsym(lib, "bionic___isfinitef");
    int (*isnan_d)(double) = dlsym(lib, "bionic___isnan");
    int *(*get_herr)(void) = dlsym(lib, "bionic___get_h_errno");
    char *(*gnu_strerr)(int, char *, size_t) = dlsym(lib, "bionic___gnu_strerror_r");
    assert(isfin && isfinf && isnan_d && get_herr && gnu_strerr);

    union { uint64_t u; double d; } tricky = { 0x3ff000007ff80000ULL };
    assert(isfin(tricky.d) != 0);
    assert(isnan_d(tricky.d) == 0);
    union { uint64_t u; double d; } inf64 = { 0x7ff0000000000000ULL };
    assert(isfin(inf64.d) == 0);

    /* 2. bionic___get_h_errno() must return a dereferenceable int* */
    int *herr = get_herr();
    assert(herr != NULL);
    *herr = 42;
    assert(*get_herr() == 42);

    char ebuf[64] = {0};
    char *emsg = gnu_strerr(ENOENT, ebuf, sizeof(ebuf));
    assert(emsg != NULL && strlen(emsg) > 0);

    /* 3. 8-byte Bionic sigset64 wrappers (sigpending / ppoll) must not smash 128-byte Glibc sigset_t */
    int (*sigpend64)(uint64_t *) = dlsym(lib, "bionic_sigpending64");
    int (*ppoll64_fn)(struct pollfd *, nfds_t, const struct timespec *, const uint64_t *) =
        dlsym(lib, "bionic_ppoll64");
    assert(sigpend64 && ppoll64_fn);
    uint64_t canary_before = 0xdeadbeefcafebabeULL;
    uint64_t mask = 0;
    uint64_t canary_after = 0x0123456789abcdefULL;
    assert(sigpend64(&mask) == 0);
    assert(canary_before == 0xdeadbeefcafebabeULL && canary_after == 0x0123456789abcdefULL);

    struct timespec zero_ts = {0, 0};
    assert(ppoll64_fn(NULL, 0, &zero_ts, &mask) == 0);

    /* 4. fdsan (st_dev, st_ino) recycled-FD safety */
    uint64_t (*create_tag)(int, uint64_t) = dlsym(lib, "bionic_android_fdsan_create_owner_tag");
    void (*exchange_tag)(int, uint64_t, uint64_t) = dlsym(lib, "bionic_android_fdsan_exchange_owner_tag");
    int (*close_tag)(int, uint64_t) = dlsym(lib, "bionic_android_fdsan_close_with_tag");
    int (*set_level)(int) = dlsym(lib, "bionic_android_fdsan_set_error_level");
    assert(create_tag && exchange_tag && close_tag && set_level);

    char p1[512], p2[512];
    snprintf(p1, sizeof(p1), "%s/f1.txt", work_dir);
    snprintf(p2, sizeof(p2), "%s/f2.txt", work_dir);
    int fd1 = open(p1, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(fd1 >= 0);
    uint64_t tag1 = create_tag(5, 0x1111ULL);
    uint64_t tag2 = create_tag(6, 0x2222ULL);
    set_level(3); /* Fatal abort if false mismatch occurs! */
    exchange_tag(fd1, 0, tag1);

    /* Simulate unintercepted internal glibc close via raw SYS_close, then recycle fd1 on a new inode */
    assert(syscall(SYS_close, fd1) == 0);
    int fd2 = open(p2, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(fd2 >= 0);
    if (fd2 != fd1) {
        assert(dup2(fd2, fd1) == fd1);
        syscall(SYS_close, fd2);
    }
    /* Must detect different (st_dev, st_ino), retire stale tag1, and NOT abort! */
    exchange_tag(fd1, 0, tag2);
    assert(close_tag(fd1, tag2) == 0);
    set_level(1);

    puts("AUDIT_NATIVE_ABI=PASS|isfinite64=true|h_errno_ptr=true|sigset64=true|fdsan_recycled_fd=true");
    return 0;
}
'''


JAVA_PROBE = r'''
import android.content.pm.FeatureInfo;
import android.content.pm.IPackageManager;
import android.hardware.display.IDisplayManager;
import android.hardware.display.WifiDisplayStatus;
import android.media.AudioRoutesInfo;
import android.media.IAudioRoutesObserver;
import android.media.IAudioService;
import android.media.IMediaRouterClient;
import android.media.IMediaRouterService;
import android.media.MediaRouterClientState;
import android.net.ConnectivityManager;
import android.net.NetworkCapabilities;
import android.os.Binder;
import android.os.IDeviceIdentifiersPolicyService;
import java.io.File;
import java.lang.reflect.Proxy;
import java.util.List;
import org.json.JSONObject;

public final class AuditJavaRegressionProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        File work = new File(args[0]);
        System.setProperty("saidroid.data", work.getAbsolutePath());
        System.setProperty("saidroid.settings.directory", new File(work, "settings").getAbsolutePath());

        // 1. SdDeviceIdentifiers throws SecurityException cleanly instead of NPE
        IDeviceIdentifiersPolicyService idSvc =
                IDeviceIdentifiersPolicyService.Stub.asInterface(SdDeviceIdentifiers.binder());
        try {
            idSvc.getSerial();
            throw new AssertionError("Expected SecurityException from getSerial()");
        } catch (SecurityException expected) {
            require(expected.getMessage().contains("getSerial"), "Unexpected message: " + expected.getMessage());
        }

        // 2. SdConnectivitySnapshot tolerates ConnMan selector policy rules AND split-family defaults (Wi-Fi IPv4 + cellular IPv6)
        String splitAndSelectorJson = "{"
            + "\"schema\":1,\"complete\":true,\"netns\":\"net:[4026531992]\","
            + "\"links\":["
            + "  {\"index\":3,\"name\":\"wlan0\",\"flags\":69699,\"operstate\":6,\"carrier\":1,\"mtu\":1500,\"type\":1,\"tunnel\":false,\"wireless\":true,\"physical\":true},"
            + "  {\"index\":5,\"name\":\"rmnet_data0\",\"flags\":65601,\"operstate\":0,\"carrier\":1,\"mtu\":1400,\"type\":530,\"tunnel\":false,\"wireless\":false,\"physical\":true}"
            + "],"
            + "\"addresses\":["
            + "  {\"index\":3,\"flags\":0,\"address\":\"192.168.1.20\",\"prefix\":24},"
            + "  {\"index\":5,\"flags\":0,\"address\":\"2001:db8::8\",\"prefix\":64}"
            + "],"
            + "\"routes\":["
            + "  {\"family\":2,\"table\":254,\"type\":1,\"oif\":3,\"prefix\":0,\"destination\":\"\",\"gateway\":\"192.168.1.1\",\"metric\":50,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0},"
            + "  {\"family\":10,\"table\":254,\"type\":1,\"oif\":5,\"prefix\":0,\"destination\":\"\",\"gateway\":\"fe80::1\",\"metric\":100,\"multipath\":false,\"sourcePrefix\":0,\"tos\":0}"
            + "],"
            + "\"rules\":["
            + "  {\"family\":2,\"table\":255,\"priority\":0,\"action\":1,\"selectors\":false},"
            + "  {\"family\":2,\"table\":1001,\"priority\":10000,\"action\":1,\"selectors\":true},"
            + "  {\"family\":2,\"table\":254,\"priority\":32766,\"action\":1,\"selectors\":false},"
            + "  {\"family\":10,\"table\":255,\"priority\":0,\"action\":1,\"selectors\":false},"
            + "  {\"family\":10,\"table\":254,\"priority\":32766,\"action\":1,\"selectors\":false}"
            + "],"
            + "\"services\":{\"status\":\"read\",\"values\":[{\"interface\":\"wlan0\",\"state\":\"ready\",\"type\":\"wifi\",\"meteredKnown\":false,\"metered\":false,\"nameservers\":[\"192.168.1.1\"],\"domains\":[]}]},"
            + "\"resolver\":{\"status\":\"configured\"}"
            + "}";

        SdConnectivitySnapshot snap = SdConnectivitySnapshot.parse(
                splitAndSelectorJson, new SdConnectivitySnapshot.Identities());
        require(snap.activeLink() != null && "wlan0".equals(snap.activeLink().name),
                "Expected IPv4 default wlan0 selected on split-family routes");
        require(snap.links.size() == 2, "Expected both wlan0 and rmnet_data0 exposed");

        // 3. SdWebCookies handles bare-domain URLs, commas inside values, and RFC1123 Expires= attributes
        SdWebCookies cookies = new SdWebCookies();
        cookies.setCookie(".example.com",
                "session_meta=a,b,c; Expires=Wed, 21 Oct 2037 07:28:00 GMT; Path=/; Secure; HttpOnly");
        cookies.setCookie("login.example.com", "uid=10086; Path=/");
        String header = cookies.getCookie("https://login.example.com/auth");
        require(header != null && header.contains("session_meta=a,b,c") && header.contains("uid=10086"),
                "Unexpected cookie header: " + header);
        String bareLookup = cookies.getCookie("login.example.com");
        require(bareLookup != null && bareLookup.contains("uid=10086"),
                "Bare-domain getCookie failed: " + bareLookup);

        // 4. PackageManager advertises touchscreen & webview features
        IPackageManager pm = SdPackageManagerService.service();
        require(pm.hasSystemFeature("android.hardware.touchscreen", 0), "Missing touchscreen feature");
        require(pm.hasSystemFeature("android.software.webview", 0), "Missing webview feature");
        List<FeatureInfo> features = pm.getSystemAvailableFeatures().getList();
        require(features != null && features.size() >= 8, "Expected core available features");

        // 5. MediaRouter + WiFi display status + audio route watching (API 28 video player readiness)
        IDisplayManager displayMgr = IDisplayManager.Stub.asInterface(SdDisplayShim.binder());
        WifiDisplayStatus wfd = displayMgr.getWifiDisplayStatus();
        require(wfd != null && wfd.getFeatureState() == WifiDisplayStatus.FEATURE_STATE_UNAVAILABLE,
                "Expected default unavailable WifiDisplayStatus");
        displayMgr.startWifiDisplayScan();
        displayMgr.stopWifiDisplayScan();

        IMediaRouterService router = IMediaRouterService.Stub.asInterface(SdMediaRouter.binder());
        final Binder routerClientBinder = new Binder();
        IMediaRouterClient routerClient = (IMediaRouterClient) Proxy.newProxyInstance(
                IMediaRouterClient.class.getClassLoader(),
                new Class<?>[]{IMediaRouterClient.class},
                (proxy, method, methodArgs) -> method.getName().equals("asBinder") ? routerClientBinder : null);
        router.registerClientAsUser(routerClient, "org.example.audit", 0);
        MediaRouterClientState routerState = router.getState(routerClient);
        require(routerState != null, "Expected non-null MediaRouterClientState");
        router.setDiscoveryRequest(routerClient, 0, false);
        router.setSelectedRoute(routerClient, null, false);
        router.requestSetVolume(routerClient, "route-0", 10);
        router.requestUpdateVolume(routerClient, "route-0", 1);
        router.unregisterClient(routerClient);

        IAudioService audioSvc = IAudioService.Stub.asInterface(SdAudio.binder());
        final Binder routeObserverBinder = new Binder();
        IAudioRoutesObserver routeObserver = (IAudioRoutesObserver) Proxy.newProxyInstance(
                IAudioRoutesObserver.class.getClassLoader(),
                new Class<?>[]{IAudioRoutesObserver.class},
                (proxy, method, methodArgs) -> method.getName().equals("asBinder") ? routeObserverBinder : null);
        AudioRoutesInfo routes = audioSvc.startWatchingRoutes(routeObserver);
        require(routes != null && routes.mainType == AudioRoutesInfo.MAIN_SPEAKER && routes.bluetoothName == null,
                "Expected default speaker AudioRoutesInfo");
        require(!audioSvc.isBluetoothA2dpOn(), "Expected A2DP off on speaker sink");
        audioSvc.setBluetoothA2dpOn(false);
        require(SdAudio.bluetoothA2dpRoute(new JSONObject(
                "{\"device_api\":\"bluez5\",\"bluez5_profile\":\"a2dp_sink\",\"bluetooth_protocol\":\"\"}")),
                "Expected bluez5 a2dp_sink to match bluetoothA2dpRoute");

        System.out.println("AUDIT_JAVA_REGRESSIONS=PASS|device_id=true|split_net=true|rfc6265_cookies=true|features=true|media_router=true");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    java_home = Path(os.environ.get('JAVA_HOME') or Path(shutil.which('javac')).resolve().parents[1])
    jni_flags = [f'-I{java_home / "include"}', f'-I{java_home / "include/linux"}']

    with tempfile.TemporaryDirectory(prefix='sd-audit-reg-') as tmp:
        work = Path(tmp)

        # Part A: Native C ABI & recycled-FD fdsan regression test
        compat_so = work / 'libsdcompat_audit.so'
        subprocess.run([
            'gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra',
            '-o', str(compat_so),
            str(REPO / 'native/compat/runtime-host.c'),
            str(REPO / 'native/compat/runtime-signal.c'),
            str(REPO / 'native/compat/runtime-fdsan.c'),
            str(REPO / 'native/compat/runtime-thread.c'),
            *jni_flags, '-ldl', '-pthread',
        ], check=True)
        c_src = work / 'c_abi_harness.c'
        c_bin = work / 'c_abi_harness'
        c_src.write_text(C_ABI_HARNESS, encoding='utf-8')
        subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-o', str(c_bin), str(c_src), '-ldl'], check=True)
        subprocess.run([str(c_bin), str(compat_so), str(work)], check=True, timeout=15)

        # Part B: Java regressions
        import importlib.util
        spec = importlib.util.spec_from_file_location('fixture', Path(__file__).with_name('check-text-services.py'))
        fixture = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixture)

        stubs = work / 'stubs'
        (stubs / 'android/os').mkdir(parents=True)
        (stubs / 'android/os/Binder.java').write_text(
            fixture.BINDER.replace(
                'public void linkToDeath(DeathRecipient recipient, int flags)',
                'public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException',
            ).replace('\n}\n', '\n    public static int getCallingUid() { return 100000; }\n}\n'),
            encoding='utf-8',
        )
        (stubs / 'android/os/Process.java').write_text(
            'package android.os;\npublic class Process { public static final int SYSTEM_UID = 1000; public static int myUid() { return 100000; } public static int myPid() { return 4321; } }\n',
            encoding='utf-8',
        )
        (stubs / 'android/os/SystemProperties.java').write_text(
            'package android.os;\npublic class SystemProperties { public static String get(String k) { return ""; } public static String get(String k, String d) { return d; } public static boolean getBoolean(String k, boolean d) { return d; } public static int getInt(String k, int d) { return d; } public static long getLong(String k, long d) { return d; } }\n',
            encoding='utf-8',
        )
        (stubs / 'android/net').mkdir(parents=True)
        (stubs / 'android/net/NetworkUtils.java').write_text(
            'package android.net;\nimport java.net.InetAddress;\n'
            'public class NetworkUtils {\n'
            '    public static InetAddress numericToInetAddress(String addr) {\n'
            '        try { return InetAddress.getByName(addr); } catch (Exception e) { throw new IllegalArgumentException(e); }\n'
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
        (stubs / 'android/net/RouteInfo.java').write_text(
            'package android.net;\nimport java.net.InetAddress;\n'
            'public class RouteInfo implements android.os.Parcelable {\n'
            '    private final IpPrefix destination; private final InetAddress gateway; private final String iface; private final int type;\n'
            '    public RouteInfo(IpPrefix d, InetAddress g, String i, int t) { destination = d; gateway = g; iface = i; type = t; }\n'
            '    public IpPrefix getDestination() { return destination; }\n'
            '    public InetAddress getGateway() { return gateway; }\n'
            '    public String getInterface() { return iface; }\n'
            '    public int getType() { return type; }\n'
            '    public int describeContents() { return 0; }\n'
            '    public void writeToParcel(android.os.Parcel p, int f) {}\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs / 'android/system').mkdir(parents=True)
        (stubs / 'android/system/OsConstants.java').write_text(
            'package android.system;\npublic class OsConstants { public static final int RT_SCOPE_UNIVERSE = 0, IFA_F_DADFAILED = 8, IFA_F_DEPRECATED = 32, IFA_F_TENTATIVE = 64; }\n',
            encoding='utf-8',
        )
        (stubs / 'dalvik/system').mkdir(parents=True)
        (stubs / 'dalvik/system/VMRuntime.java').write_text(
            'package dalvik.system;\n'
            'public class VMRuntime {\n'
            '    private static final VMRuntime INSTANCE = new VMRuntime();\n'
            '    public static VMRuntime getRuntime() { return INSTANCE; }\n'
            '    public Object newUnpaddedArray(Class<?> c, int len) { return java.lang.reflect.Array.newInstance(c, len); }\n'
            '    public int getTargetSdkVersion() { return 28; }\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs / 'org/saildroid/host').mkdir(parents=True)
        (stubs / 'org/saildroid/host/HostApi.java').write_text(
            'package org.saildroid.host;\n'
            'public final class HostApi {\n'
            '    public static String audioSnapshot() {\n'
            '        return "{\\"outputs\\":[{\\"id\\":1,\\"name\\":\\"sink.primary\\",\\"description\\":\\"Built-in Speaker\\",'
            '\\"default\\":true,\\"active\\":false,\\"muted\\":false,\\"volume\\":0.5,\\"rate\\":48000,\\"channels\\":2,'
            '\\"device_api\\":\\"alsa\\",\\"bluetooth_protocol\\":\\"\\",\\"bluez5_profile\\":\\"\\"}],\\"inputs\\":[]}";\n'
            '    }\n'
            '}\n',
            encoding='utf-8',
        )

        probe_java = work / 'AuditJavaRegressionProbe.java'
        probe_java.write_text(JAVA_PROBE, encoding='utf-8')
        out_classes = work / 'classes'
        out_classes.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            str(java_home / 'bin/javac'), '--release', '8', '-encoding', 'UTF-8', '-nowarn',
            '-cp', cp, '-d', str(out_classes),
            *[str(p) for p in sorted(stubs.rglob('*.java'))],
            str(probe_java),
        ], check=True)
        subprocess.run([
            str(java_home / 'bin/java'),
            '-Dsaidroid.package=org.example.audit',
            '-cp', str(out_classes) + os.pathsep + cp,
            'AuditJavaRegressionProbe', str(work),
        ], check=True, timeout=30)


if __name__ == '__main__':
    main()

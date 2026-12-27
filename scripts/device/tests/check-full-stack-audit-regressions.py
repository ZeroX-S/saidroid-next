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
    int (*xsi_strerr)(int, char *, size_t) = dlsym(lib, "bionic_strerror_r");
    assert(isfin && isfinf && isnan_d && get_herr && gnu_strerr && xsi_strerr);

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
    memset(ebuf, 0, sizeof(ebuf));
    errno = 1234;
    assert(xsi_strerr(ENOENT, ebuf, sizeof(ebuf)) == 0);
    assert(strlen(ebuf) > 0 && errno == 1234);
    assert(xsi_strerr(ENOENT, ebuf, 0) == ERANGE);
    assert(xsi_strerr(ENOENT, ebuf, 2) == ERANGE);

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
        require(!Proxy.isProxyClass(displayMgr.getClass()),
                "Expected non-Proxy IDisplayManager.Stub instance");
        android.view.DisplayInfo disp0 = displayMgr.getDisplayInfo(0);
        require(disp0 != null && disp0.ownerUid == 0 && disp0.ownerPackageName == null,
                "Built-in display 0 must have ownerUid=0 and ownerPackageName=null");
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
        audioSvc.setBluetoothScoOn(false);
        audioSvc.setSpeakerphoneOn(true);
        require(audioSvc.isSpeakerphoneOn(), "Expected speakerphone override on");
        audioSvc.setSpeakerphoneOn(false);
        require(!audioSvc.isSpeakerphoneOn(), "Expected speakerphone override off");
        audioSvc.forceVolumeControlStream(android.media.AudioManager.STREAM_VOICE_CALL, new Binder());
        audioSvc.setMicrophoneMute(false, "org.example.audit", 0);
        audioSvc.unregisterAudioFocusClient("missing-client");
        require(audioSvc.isAudioServerRunning(), "Expected isAudioServerRunning=true");
        require(audioSvc.getCurrentAudioFocus() == 0, "Expected AUDIOFOCUS_NONE");
        require(SdAudio.bluetoothA2dpRoute(new JSONObject(
                "{\"device_api\":\"bluez5\",\"bluez5_profile\":\"a2dp_sink\",\"bluetooth_protocol\":\"\"}")),
                "Expected bluez5 a2dp_sink to match bluetoothA2dpRoute");

        // 6. SdSettingsProvider derives deterministic per-app Android 8+ SSAIDs from device seed
        SdSettingsProvider settingsProvider = new SdSettingsProvider();
        System.setProperty("saidroid.package", "com.phoenix.read");
        String ssaidA1 = settingsProvider.call("GET_secure", "android_id", null).getString("value");
        String ssaidA2 = settingsProvider.call("GET_secure", "android_id", null).getString("value");
        System.setProperty("saidroid.package", "com.ss.android.ugc.aweme");
        String ssaidB = settingsProvider.call("GET_secure", "android_id", null).getString("value");
        System.clearProperty("saidroid.package");
        String rawSeed = settingsProvider.call("GET_secure", "android_id", null).getString("value");
        require(ssaidA1 != null && ssaidA1.matches("[0-9a-f]{16}"), "Invalid SSAID format: " + ssaidA1);
        require(ssaidA1.equals(ssaidA2), "Per-app SSAID must be deterministic");
        require(ssaidB != null && ssaidB.matches("[0-9a-f]{16}") && !ssaidA1.equals(ssaidB),
                "Distinct packages must get distinct SSAIDs: " + ssaidA1 + " vs " + ssaidB);
        require(rawSeed != null && rawSeed.matches("[0-9a-f]{16}") && !rawSeed.equals(ssaidA1),
                "Scoped SSAID must differ from raw device seed");
        require("0".equals(settingsProvider.call("GET_global", "adb_enabled", null).getString("value")),
                "Expected default global/adb_enabled=0");
        require("0".equals(settingsProvider.call("GET_global", "development_settings_enabled", null).getString("value")),
                "Expected default global/development_settings_enabled=0");
        require("1".equals(settingsProvider.call("GET_global", "device_provisioned", null).getString("value")),
                "Expected default global/device_provisioned=1");
        require("1".equals(settingsProvider.call("GET_secure", "user_setup_complete", null).getString("value")),
                "Expected default secure/user_setup_complete=1");
        require("60000".equals(settingsProvider.call("GET_system", "screen_off_timeout", null).getString("value")),
                "Expected default system/screen_off_timeout=60000");

        System.out.println("AUDIT_JAVA_REGRESSIONS=PASS|device_id=true|split_net=true|rfc6265_cookies=true|features=true|media_router=true|per_app_ssaid=true|default_settings=true");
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

        # Part C: Sailfish libresource-glib audio group wildcard (prevents othermedia self-mute/cork)
        host_audio_src = (REPO / 'native/host/host-audio.cpp').read_text(encoding='utf-8')
        assert 'self->fn_audio(self->rset, cls.c_str(), static_cast<uint32_t>(getpid()), "*")' in host_audio_src, (
            'host-audio.cpp must configure resource_set_configure_audio with "*" so streams join the granted group'
        )
        assert 'fn_audio(self->rset, cls.c_str(), static_cast<uint32_t>(getpid()), nullptr)' not in host_audio_src, (
            'host-audio.cpp must not pass nullptr to resource_set_configure_audio (matches only empty media.name)'
        )

        # Part D: Hardware decode parser caps & viewporter source-size shm invariants
        codec_src = (REPO / 'native/media/codec-host/codec-host.cpp').read_text(encoding='utf-8')
        assert 'video/x-h265,stream-format=hvc1,alignment=au' in codec_src, (
            'codec-host.cpp must negotiate hvc1+au after h265parse for droidvdec'
        )
        assert 'video/x-h264,stream-format=avc,alignment=au' in codec_src, (
            'codec-host.cpp must negotiate avc+au after h264parse for droidvdec'
        )
        assert 'video/x-raw(memory:DroidMediaQueueBuffer)' in codec_src, (
            'codec-host.cpp must request DroidMediaQueueBuffer zero-copy caps on libhybris droidvdec'
        )
        assert 'struct NdkAsyncDispatcher' in codec_src and 'enqueue_ndk_async' in codec_src, (
            'codec-host.cpp must dispatch NDK AMediaCodec async callbacks on a dedicated JVM-detached thread'
        )
        assert 'discover_vendor_hw_codecs(true)' in codec_src and 'droid_media_codec_create_encoder' in codec_src, (
            'codec-host.cpp must discover vendor hardware encoders dynamically and wire libdroidmedia encoder path'
        )
        assert 'struct SdDroidEglBlitter' in codec_src and 'sd_droid_egl_render_buffer' in codec_src, (
            'codec-host.cpp must export internal SdDroidEglBlitter helpers for MediaPlayer zero-copy'
        )
        player_src = (REPO / 'native/media/gstreamer-player/player-host.cpp').read_text(encoding='utf-8')
        assert 'video/x-raw(memory:DroidMediaQueueBuffer)' in player_src and 'want_zc?0x63:0x23' in player_src, (
            'player-host.cpp must request DroidMediaQueueBuffer with GST_PLAY_FLAG_NATIVE_VIDEO (0x63) when available'
        )
        assert 'sd_convert_yuv420_to_rgba_direct' in player_src, (
            'player-host.cpp must reuse direct NEON 4:2:0->RGBA fallback when zero-copy is inactive'
        )
        window_src = (REPO / 'native/window/sdwindow.c').read_text(encoding='utf-8')
        assert 'cpu_dmb_egl' in window_src and 'cpu_tex_egl' in window_src, (
            'sdwindow.c must provide both DroidMediaBuffer EGLImage and universal GLES2 SurfaceView paths'
        )
        assert 'sd_egl_host_create_native_image' in window_src and 'sd_egl_host_swap' in window_src, (
            'sdwindow.c CPU-SurfaceView GPU path must route through sd_egl_host_* serialization hooks'
        )
        assert 'sd_window_gpu_wl_surface_acquire' in window_src and 'sd_window_gpu_wl_surface_release' in window_src, (
            'sdwindow.c must provide wl_surface acquire/release hooks for Vulkan WSI'
        )
        assert 'class DroidEncBlitter' in codec_src and 'GL_EXT_YUV_target' in codec_src, (
            'codec-host.cpp must implement zero-copy GL_EXT_YUV_target input-surface encoding'
        )
        assert 'sd_AMediaCodec_createInputSurface' in codec_src and 'sd_AMediaCodec_signalEndOfInputStream' in codec_src, (
            'codec-host.cpp must export NDK AMediaCodec input-surface and EOS hooks'
        )
        assert 'reset_droid_media_codec_if_valid' in codec_src, (
            'codec-host.cpp must validate and reset MediaCodec before metadata-mode stop'
        )
        cam_sink_src = (REPO / 'native/media/droid-camera/hwui-sink.h').read_text(encoding='utf-8')
        assert 'bionic_eglMakeCurrent' in cam_sink_src and 'bionic_eglQuerySurface' in cam_sink_src, (
            'hwui-sink.h must route EGL calls through runtime-egl-host bionic_egl* for TextureView/rotation'
        )
        cam_host_src = (REPO / 'native/media/droid-camera/camera-host.cpp').read_text(encoding='utf-8')
        assert 'SAILDROID_CAMERA_TEXTUREVIEW_CPU' in cam_host_src and 'gpu_nv21_tex' in cam_host_src, (
            'camera-host.cpp must enable TextureView GPU NV21 path with CPU fallback and kill switch'
        )
        vk_src = (REPO / 'native/compat/runtime-vulkan-host.c').read_text(encoding='utf-8')
        vk_inc = (REPO / 'native/compat/runtime-vulkan-dispatch.inc').read_text(encoding='utf-8')
        assert 'bionic_vkGetDeviceProcAddr' in vk_src and 'bionic_vkCreateSwapchainKHR' in vk_src, (
            'runtime-vulkan-host.c must intercept device proc lookup and swapchain creation'
        )
        assert 'SD_VK_AHB_EXT' in vk_src and vk_inc.count('bionic_vk') >= 160, (
            'runtime-vulkan-host.c must strip AHB extension and forward all remaining libvulkan exports'
        )
        webview_src = (REPO / 'native/webview/qt-helper/sdwebviewd.cpp').read_text(encoding='utf-8')
        assert 'readbackGpuFlipped' in webview_src and 'SAILDROID_WEBVIEW_NO_GPU_FLIP' in webview_src, (
            'sdwebviewd.cpp must provide GPU flip/unpremultiply direct-SHM readback with kill switch'
        )
        assert 's->out_color_format = 21' in codec_src and 'frame.stride = frame.width;' in codec_src, (
            'codec-host.cpp must report YUV420SemiPlanar (21) and luma stride in Surface mode output format'
        )
        assert 's->out_color_format = s->window ? 0x7F000789' not in codec_src, (
            'codec-host.cpp must not report COLOR_FormatSurface as decoder output color-format'
        )
        gralloc_src = (
            REPO / 'native/graphics/surface-texture-owned-release/gralloc-host.c'
        ).read_text(encoding='utf-8')
        assert 'hybris_gralloc_lock_ycbcr' in gralloc_src and '0x32315659' in gralloc_src, (
            'gralloc-host.c must probe hybris_gralloc_lock_ycbcr and support YV12 lockYCbCr fallback'
        )
        assert 'SDTEXTURE=gralloc_allocate_rejected' in gralloc_src, (
            'gralloc-host.c must log rejected gralloc allocations (e.g. upper 32-bit usage)'
        )
        sv_src = (REPO / 'native/media/droid-camera/SdSurfaceViews.java').read_text(encoding='utf-8')
        assert 'SdRuntimeDiagnostics.write(' in sv_src and 'System.err.println(' not in sv_src, (
            'SdSurfaceViews.java must emit diagnostics via SdRuntimeDiagnostics.write (raw fd 2)'
        )
        egl_src = (REPO / 'native/compat/runtime-egl-host.c').read_text(encoding='utf-8')
        assert 'SDEGL=create_image_failed' in egl_src and 'SDANW=lock_failed' in egl_src, (
            'runtime-egl-host.c must log native EGLImage and ANativeWindow_lock failures'
        )
        assert 'if (err != 0x3000) unsupported(err);' in egl_src, (
            'runtime-egl-host.c must preserve vendor eglGetError state after logging create_image_failed'
        )
        ext_src = (REPO / 'scripts/device/SdExternalIntents.java').read_text(encoding='utf-8')
        assert 'serializeBundle(' in ext_src and 'consumeEarlyCrossAppIntents()' in ext_src and '"expectResult"' in ext_src, (
            'SdExternalIntents.java must preserve byte[]/Bundle extras, gate expectResult, and buffer cold-start cross intents'
        )
        hm_src = (REPO / 'native/host/host-manager.cpp').read_text(encoding='utf-8')
        assert 'is_activity_only_host_event' in hm_src and 'SDHOST_MANAGER=exited|' in hm_src, (
            'host-manager.cpp must keep cross_intent/cross_result/notif_click off service processes and log process exits'
        )
        rt_src = (REPO / 'scripts/device/SdRuntime.java').read_text(encoding='utf-8')
        assert 'SdExternalIntents.consumeEarlyCrossAppIntents()' in rt_src, (
            'SdRuntime.java must launch buffered cold-start cross-app intents instead of double-launching MAIN'
        )
        diag_c = (REPO / 'native/compat/runtime-diagnostics.c').read_text(encoding='utf-8')
        assert 'SDNATIVE_TERMINATION=signal|' in diag_c and 'self&&(signal==SIGKILL||signal==SIGABRT)' in diag_c, (
            'runtime-diagnostics.c must always log self-directed SIGKILL/SIGABRT'
        )
        ams_src = (REPO / 'scripts/device/SdActivityManagerService.java').read_text(encoding='utf-8')
        assert 'if (current == null) return null;' in ams_src and 'activities.remove(token) == null' in ams_src, (
            'SdActivityManagerService.java must ignore stale/destroyed tokens on async lifecycle callbacks'
        )
        host_src = (REPO / 'scripts/device/SdActivityHost.java').read_text(encoding='utf-8')
        assert 'prepareHostForegroundForLaunch();' in host_src and 'if(entry==null)return;' in host_src, (
            'SdActivityHost.java must foreground-prep cross-app launches and guard relaunch lookup'
        )
        assert 'SdIntentRegistry.refreshIfStaleAsync();' in rt_src, (
            'SdRuntime.java must trigger async stale intent registry refresh for the manager'
        )
        assert 'display_status_ind' in hm_src and 'tklock_mode_ind' in hm_src and 'dispatch_family_resume_event' in hm_src, (
            'host-manager.cpp must subscribe to MCE display/lock signals and fan out host_resume on foreground thaw'
        )
        diag_j = (REPO / 'scripts/device/SdRuntimeDiagnostics.java').read_text(encoding='utf-8')
        assert '"host_power:"' in diag_j and '"host_resume:"' in diag_j, (
            'SdRuntimeDiagnostics.java must dispatch host_power and host_resume events to SdServices'
        )
        alarm_j = (REPO / 'scripts/device/SdAlarmManager.java').read_text(encoding='utf-8')
        assert 'public static void resync()' in alarm_j and 'SystemClock.elapsedRealtime()' in alarm_j, (
            'SdAlarmManager.java must resync pending alarms against elapsedRealtime on resume/thaw'
        )
        assert '"x-nemo.system-update"' not in hm_src.split('post_host_notification(')[1].split('static void cancel_host_notification')[0], (
            'post_host_notification must not assign x-nemo.system-update (unremovable in Sailfish Events View)'
        )
        assert '"x-nemo-user-removable"' in hm_src and 'reap_idle_headless_entries' in hm_src and 'proc_environ_matches_launch' in hm_src, (
            'host-manager.cpp must mark notifications user-removable, idle-reap non-GMS headless processes, and reap setsid descendants'
        )
        win_c = (REPO / 'native/window/sdwindow.c').read_text(encoding='utf-8')
        assert 'host_window_event("closing",1)' in win_c and 'arm_close_watchdog()' in win_c, (
            'sdwindow.c must report closing state to host-manager and arm a hard close watchdog'
        )
        assert 'SDACTIVITY=close_watchdog_halt|' in host_src, (
            'SdActivityHost.java must arm a closeTask watchdog so HWUI/onDestroy deadlocks cannot leave zombie apps'
        )
        notif_j = (REPO / 'scripts/device/SdNotificationPolicy.java').read_text(encoding='utf-8')
        assert 'onHostNotificationDismissed' in notif_j and '"notif_dismissed:"' in diag_j, (
            'SdNotificationPolicy/SdRuntimeDiagnostics must sync host notification dismissals and fire deleteIntent'
        )
        assert 'device-protected/notification-policy' in notif_j, (
            'SdNotificationPolicy must keep policy directory outside Context.getFilesDir() on clean installs'
        )
        hb_src = (REPO / 'native/host/host-bootstrap.c').read_text(encoding='utf-8')
        aot_src = (REPO / 'scripts/device/org/saildroid/manager/InstallAot.java').read_text(encoding='utf-8')
        probe_src = (REPO / 'scripts/device/org/saildroid/manager/CompatStatusProbe.java').read_text(encoding='utf-8')
        svc_src = (REPO / 'scripts/device/SdServices.java').read_text(encoding='utf-8')
        assert 'oat_has_legacy_host_dex_location' in hb_src, (
            'host-bootstrap.c must skip legacy OAT files carrying host /home/art/apps/ dex_location'
        )
        assert '"/data/app/" + pkg.packageName + "-1/base.apk"' in aot_src and 'startsWith("/home/art/")' in probe_src, (
            'InstallAot and CompatStatusProbe must enforce canonical /data/app/<pkg>-1/base.apk dex_location'
        )
        assert 'seedHardwarePowerProfile(' in rt_src and 'charge_full_design' in rt_src, (
            'SdRuntime.java must seed PowerProfile battery.capacity from sysfs power_supply when available'
        )
        assert 'registerAccessibilityService()' in svc_src and 'SailDroidStub:' not in svc_src, (
            'SdServices.java must expose real IAccessibilityManager.Stub and omit SailDroidStub toString markers'
        )


if __name__ == '__main__':
    main()

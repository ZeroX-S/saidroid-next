#!/usr/bin/env python3
"""Verify Track B contracts: S8 binders, S9 component state & stats, S10 battery sticky intent, S11 native netIds, S12 CLC parity, and S13 DexClassLoader listener."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


REPO = Path(__file__).resolve().parents[3]


JAVA_PROBE = r'''
import android.accounts.Account;
import android.accounts.IAccountManager;
import android.accounts.IAccountManagerResponse;
import android.app.IAlarmManager;
import android.app.job.IJobScheduler;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.IShortcutService;
import android.content.pm.PackageManager;
import android.location.ILocationManager;
import android.net.INetworkStatsService;
import android.net.INetworkStatsSession;
import android.os.BatteryManager;
import android.os.Bundle;
import android.os.health.HealthStatsParceler;
import com.android.internal.app.IBatteryStats;
import com.android.internal.telephony.ITelephonyRegistry;
import java.io.File;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.concurrent.atomic.AtomicReference;

public class TrackBJavaProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        File work = new File(args[0]);
        File appData = new File(work, "appdata");
        appData.mkdirs();

        // 1. S8 Binders: alarm, jobscheduler, location, account, telephony.registry, shortcut
        IAlarmManager alarm = IAlarmManager.Stub.asInterface(SdAlarmManager.binder());
        require(alarm.getNextAlarmClock(0) == null, "Alarm getNextAlarmClock");
        require(alarm.getNextWakeFromIdleTime() == Long.MAX_VALUE, "Alarm getNextWakeFromIdleTime");

        IJobScheduler jobs = IJobScheduler.Stub.asInterface(SdJobScheduler.binder());
        require(jobs.getAllPendingJobs().isEmpty(), "Jobs initially empty");

        ILocationManager loc = ILocationManager.Stub.asInterface(SdLocationManager.binder());
        require(loc.getAllProviders().isEmpty(), "Location providers empty");
        require(!loc.isProviderEnabledForUser("gps", 0), "GPS disabled");
        require(loc.getLastLocation(null, "com.example.test") == null, "Last location null");

        IAccountManager acct = IAccountManager.Stub.asInterface(SdAccounts.binder());
        require(acct.getAccountsAsUser(null, 0, "com.example.test").length == 0, "Accounts empty");
        require(acct.getAuthenticatorTypes(0).length == 0, "Authenticators empty");
        final AtomicReference<Bundle> acctReply = new AtomicReference<Bundle>();
        acct.getAccountsByFeatures(new IAccountManagerResponse.Stub() {
            public void onResult(Bundle value) { acctReply.set(value); }
            public void onError(int code, String message) { throw new AssertionError(message); }
        }, "com.example", new String[]{"f1"}, "com.example.test");
        require(acctReply.get() != null && acctReply.get().getParcelableArray("accounts").length == 0, "getAccountsByFeatures reply");
        try {
            acct.getPassword(new Account("u", "com.example"));
            throw new AssertionError("Expected SecurityException from getPassword");
        } catch (SecurityException expected) { }

        ITelephonyRegistry tel = ITelephonyRegistry.Stub.asInterface(SdTelephonyRegistry.binder());
        final android.os.Binder phoneToken = new android.os.Binder();
        com.android.internal.telephony.IPhoneStateListener phoneListener =
                (com.android.internal.telephony.IPhoneStateListener) java.lang.reflect.Proxy.newProxyInstance(
                        com.android.internal.telephony.IPhoneStateListener.class.getClassLoader(),
                        new Class<?>[]{com.android.internal.telephony.IPhoneStateListener.class},
                        new java.lang.reflect.InvocationHandler() {
                            public Object invoke(Object proxy, java.lang.reflect.Method method, Object[] margs) {
                                if ("asBinder".equals(method.getName())) return phoneToken;
                                return null;
                            }
                        });
        tel.listenForSubscriber(0, "com.example.test", phoneListener, 1, false);
        tel.listenForSubscriber(0, "com.example.test", phoneListener, 0, false);

        IShortcutService shortcuts = IShortcutService.Stub.asInterface(SdShortcuts.binder());
        require(!shortcuts.isRequestPinItemSupported(0, 1), "Pin shortcuts unsupported");
        require(shortcuts.getMaxShortcutCountPerActivity(SdApkPackage.NAME, 0) > 0, "Shortcut max count read from framework");
        require(shortcuts.getDynamicShortcuts(SdApkPackage.NAME, 0).getList().isEmpty(), "Dynamic shortcuts initially empty");

        // 2. S9 SdComponentState: own-package check + atomic persistence across reloads
        ComponentName ownComp = new ComponentName(SdApkPackage.NAME, SdDocumentPicker.class.getName());
        String ownClass = ownComp.getClassName();
        SdComponentState.Snapshot beforeChange = new SdComponentState.Snapshot();
        require(beforeChange.enabled(ownClass, true), "Query snapshot starts at manifest default");
        require(SdComponentState.enabled(ownComp, true), "Default manifest enabled");
        SdComponentState.set(ownComp, PackageManager.COMPONENT_ENABLED_STATE_DISABLED, PackageManager.DONT_KILL_APP, 0);
        require(!SdComponentState.enabled(ownComp, true), "Disabled state applied");
        require(SdComponentState.get(ownComp, 0) == PackageManager.COMPONENT_ENABLED_STATE_DISABLED, "Stored disabled setting");
        require(beforeChange.enabled(ownClass, true), "Mid-query update changed the captured snapshot");
        SdComponentState.Snapshot disabled = new SdComponentState.Snapshot();
        require(!disabled.enabled(ownClass, true), "New query sees disabled state");
        // Replace the inode without calling set(), as a separate app process would.
        Path file = appData.toPath().resolve(".saildroid/component-state");
        Path replacement = Files.createTempFile(file.getParent(), "component-state-test-", ".tmp");
        Files.write(replacement,
                (ownClass + "=" + PackageManager.COMPONENT_ENABLED_STATE_ENABLED + "\n")
                        .getBytes(StandardCharsets.UTF_8));
        Files.move(replacement, file, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        require(!disabled.enabled(ownClass, true), "An inode replacement changed an in-flight query");
        require(new SdComponentState.Snapshot().enabled(ownClass, false), "Next query ignored a replaced state file");
        // AOSP parity: get() returns COMPONENT_ENABLED_STATE_DEFAULT for undeclared/foreign
        // components (e.g. CoolApk probing removed DownloadService), while set() still rejects
        // foreign packages (and undeclared components when an APK manifest is bound).
        ComponentName undeclared = new ComponentName(SdApkPackage.NAME, SdApkPackage.NAME + ".UndeclaredLegacyService");
        require(SdComponentState.get(undeclared, 0) == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT,
                "Undeclared component get() must return DEFAULT");
        require(SdComponentState.get(new ComponentName("other.foreign.pkg", "X"), 0)
                == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT,
                "Foreign package get() must return DEFAULT");
        try {
            SdComponentState.set(new ComponentName("other.foreign.pkg", "X"),
                    PackageManager.COMPONENT_ENABLED_STATE_ENABLED, 0, 0);
            throw new AssertionError("Foreign package accepted by SdComponentState");
        } catch (SecurityException expected) { }

        // S9 NetworkStats & BatteryStats
        INetworkStatsService netStats = INetworkStatsService.Stub.asInterface(SdNetworkStats.binder());
        INetworkStatsSession session = netStats.openSessionForUsageStats(0, SdApkPackage.NAME);
        require(session != null && session.getRelevantUids().length == 0, "Empty NetworkStatsSession");
        session.close();

        IBatteryStats batteryStats = IBatteryStats.Stub.asInterface(SdBattery.stats());
        HealthStatsParceler uidSnap = batteryStats.takeUidSnapshot(10000);
        require(uidSnap != null, "takeUidSnapshot non-null");

        // 3. S10 Sticky ACTION_BATTERY_CHANGED from sysfs fixture
        File emptySysfs = new File(work, "sysfs-empty");
        emptySysfs.mkdirs();
        Field rootField = SdBattery.class.getDeclaredField("powerSupplyRoot");
        rootField.setAccessible(true);
        java.nio.file.Path origRoot = (java.nio.file.Path) rootField.get(null);
        try {
            SdBattery.setPowerSupplyRootForTest(emptySysfs.toPath());
            require(SdBattery.stickyIntent() == null, "Expected null stickyIntent when no battery exists");

            File sysfs = new File(work, "sysfs-live");
            File bat = new File(sysfs, "battery");
            File usb = new File(sysfs, "usb");
            bat.mkdirs();
            usb.mkdirs();
            Files.write(new File(bat, "type").toPath(), "Battery\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "capacity").toPath(), "83\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "status").toPath(), "Charging\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "health").toPath(), "Good\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "present").toPath(), "1\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "voltage_now").toPath(), "4128651\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "temp").toPath(), "295\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(bat, "technology").toPath(), "Li-poly\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(usb, "type").toPath(), "USB_PD\n".getBytes(StandardCharsets.UTF_8));
            Files.write(new File(usb, "online").toPath(), "1\n".getBytes(StandardCharsets.UTF_8));

            SdBattery.setPowerSupplyRootForTest(sysfs.toPath());
            Intent sticky = SdBattery.stickyIntent();
            require(sticky != null && Intent.ACTION_BATTERY_CHANGED.equals(sticky.getAction()), "Sticky action mismatch");
            require(sticky.getIntExtra(BatteryManager.EXTRA_LEVEL, -1) == 83, "Battery level mismatch");
            require(sticky.getIntExtra(BatteryManager.EXTRA_SCALE, -1) == 100, "Battery scale mismatch");
            require(sticky.getIntExtra(BatteryManager.EXTRA_STATUS, -1) == BatteryManager.BATTERY_STATUS_CHARGING, "Battery status mismatch");
            require(sticky.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1) == BatteryManager.BATTERY_PLUGGED_AC, "USB_PD plugged mismatch");
            require(sticky.getIntExtra(BatteryManager.EXTRA_VOLTAGE, -1) == 4128, "Microvolt -> mV conversion mismatch");
            require(sticky.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1) == 295, "Battery temperature mismatch");
            require("Li-poly".equals(sticky.getStringExtra(BatteryManager.EXTRA_TECHNOLOGY)), "Battery technology mismatch");
        } finally {
            SdBattery.setPowerSupplyRootForTest(origRoot);
        }

        // 4. S13 SdClassLoaderNamespaces canonicalizeAllowedPaths
        File allowedPlugin = new File(appData, "files/pangle_p/plugin/lib");
        allowedPlugin.mkdirs();
        File dpDir = new File(appData, "device-protected");
        File dpLib = new File(dpDir, "lib");
        dpLib.mkdirs();
        File outside = new File(work, "outside-libs");
        outside.mkdirs();
        Files.createSymbolicLink(new File(appData, "escape-link").toPath(), outside.toPath());

        SdClassLoaderNamespaces.allowApplicationPaths(
                appData.getPath(), dpDir.getPath(), new File(work, "app-native").getPath(), null, null);
        java.util.List<String> okPaths = SdClassLoaderNamespaces.canonicalizeAllowedPaths(
                java.util.Arrays.asList(allowedPlugin.getPath() + "/.", dpLib.getPath()));
        require(okPaths.size() == 2 && okPaths.get(0).equals(allowedPlugin.getCanonicalPath()), "Canonical plugin path mismatch");

        java.util.List<String> filteredPlatformPaths = SdClassLoaderNamespaces.canonicalizeAllowedPaths(
                java.util.Arrays.asList(
                        "/vendor/lib64",
                        "/odm/lib64",
                        "/product/lib64",
                        "/oem/lib64",
                        "/system/lib64",
                        "/system/fake-libs64",
                        "/apex/com.android.runtime/lib64",
                        "/home/art/current/lib",
                        "/home/art/lib",
                        allowedPlugin.getPath()));
        require(filteredPlatformPaths.equals(java.util.Collections.singletonList(allowedPlugin.getCanonicalPath())),
                "Platform library paths were not filtered cleanly: " + filteredPlatformPaths);

        for (String bad : new String[]{
                "/usr/lib64",
                "/vendor/lib64/../../usr/lib64",
                outside.getPath(),
                new File(appData, "escape-link").getPath(),
                "relative/lib"}) {
            try {
                SdClassLoaderNamespaces.canonicalizeAllowedPaths(java.util.Collections.singletonList(bad));
                throw new AssertionError("Accepted escaped native path: " + bad);
            } catch (SecurityException expected) { }
        }

        System.out.println("TRACK_B_JAVA_CONTRACTS=PASS|s8_binders=6|s9_component_state=true|s10_battery_sticky=true|s13_namespace_bounds=true");
    }
}
'''


BDCL_PROBE = r'''
import dalvik.system.BaseDexClassLoader;
import java.io.File;
import java.util.*;

public class BaseDexClassLoaderListenerProbe {
    public static void main(String[] args) {
        final List<List<String>> captured = new ArrayList<List<String>>();
        BaseDexClassLoader.setNativeLibraryPathListener(new BaseDexClassLoader.NativeLibraryPathListener() {
            public void pathsAdded(ClassLoader loader, Collection<String> paths) {
                for (String p : paths) {
                    if (p.startsWith("/forbidden")) throw new SecurityException("Blocked " + p);
                }
                captured.add(new ArrayList<String>(paths));
            }
        });

        new BaseDexClassLoader("", (File) null, null, ClassLoader.getSystemClassLoader());
        new BaseDexClassLoader("", (File) null, "", ClassLoader.getSystemClassLoader());
        if (!captured.isEmpty()) throw new AssertionError("Empty librarySearchPath notified listener");

        new BaseDexClassLoader("", (File) null, "/data/app/p1:/data/app/p2", ClassLoader.getSystemClassLoader());
        new BaseDexClassLoader("", (File) null, "/data/app/p3", ClassLoader.getSystemClassLoader(), false);
        if (captured.size() != 2
                || !captured.get(0).equals(Arrays.asList("/data/app/p1", "/data/app/p2"))
                || !captured.get(1).equals(Collections.singletonList("/data/app/p3"))) {
            throw new AssertionError("Unexpected listener notifications: " + captured);
        }

        try {
            new BaseDexClassLoader("", (File) null, "/forbidden/path", ClassLoader.getSystemClassLoader());
            throw new AssertionError("SecurityException from listener was swallowed");
        } catch (SecurityException expected) { }

        System.out.println("BDCL_CONSTRUCTOR_LISTENER=PASS|constructors=3|security_rejection=true");
    }
}
'''


NATIVE_HOST_NET_TEST = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

struct bionic_addrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    char *ai_canonname;
    struct sockaddr *ai_addr;
    struct bionic_addrinfo *ai_next;
};

int bionic_getaddrinfo(const char *host, const char *service,
                       const struct bionic_addrinfo *hints,
                       struct bionic_addrinfo **result) {
    (void)host; (void)service; (void)hints;
    static struct bionic_addrinfo dummy;
    *result = &dummy;
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    assert(lib != NULL);

    void (*publish)(const int *, size_t) = dlsym(lib, "sd_network_publish_ids");
    int (*known)(unsigned) = dlsym(lib, "sd_network_id_known");
    int (*set_sock)(unsigned, int) = dlsym(lib, "bionic_setNetworkForSocket");
    int (*ndk_setsock)(uint64_t, int) = dlsym(lib, "bionic_android_setsocknetwork");
    int (*gai_net)(const char *, const char *, const struct bionic_addrinfo *,
                   unsigned, unsigned, struct bionic_addrinfo **) =
        dlsym(lib, "bionic_android_getaddrinfofornet");
    assert(publish && known && set_sock && ndk_setsock && gai_net);

    struct bionic_addrinfo *res = NULL;
    assert(gai_net("127.0.0.1", NULL, NULL, 0, 0, &res) == 0 && res != NULL);
    errno = 0;
    assert(gai_net("127.0.0.1", NULL, NULL, 100, 0, &res) == EAI_SYSTEM && errno == ENONET);

    int ids[2] = {100, 101};
    publish(ids, 2);
    assert(known(0) == 1 && known(100) == 1 && known(101) == 1 && known(999) == 0);
    assert(gai_net("127.0.0.1", NULL, NULL, 100, 0, &res) == 0 && res != NULL);
    assert(gai_net("127.0.0.1", NULL, NULL, 101, 0, &res) == 0 && res != NULL);
    errno = 0;
    assert(gai_net("127.0.0.1", NULL, NULL, 999, 0, &res) == EAI_SYSTEM && errno == ENONET);
    errno = 0;
    assert(gai_net("127.0.0.1", NULL, NULL, 100, 1, &res) == EAI_SYSTEM && errno == ENONET);

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    assert(set_sock(0, -1) == -EBADF);
    assert(set_sock(0, fd) == 0);
    assert(set_sock(100, fd) == 0);
    assert(set_sock(101, fd) == -ENONET);
    assert(set_sock(999, fd) == -ENONET);
    assert(ndk_setsock(0ULL, fd) == 0);
    assert(ndk_setsock((100ULL << 32) | 0xcafed00dULL, fd) == 0);
    errno = 0;
    assert(ndk_setsock((101ULL << 32) | 0xcafed00dULL, fd) == -1 && errno == ENONET);
    errno = 0;
    assert(ndk_setsock((100ULL << 32) | 0xcafed00dULL, -1) == -1 && errno == EBADF);
    close(fd);

    int no_default[2] = {0, 101};
    publish(no_default, 2);
    assert(known(101) == 1);
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    assert(set_sock(101, fd) == -ENONET);
    close(fd);

    publish(NULL, 0);
    printf("NATIVE_HOST_NET_CONTRACT=PASS|live_netid_dns=true|socket_bind=true|mark_rejected=true\n");
    return 0;
}
'''


def verify_cpp_resolver_contracts(work: Path) -> None:
    priv_bin = work / 'private-hosts-contract'
    canon_bin = work / 'canonical-numeric-contract'
    subprocess.run([
        'g++', '-std=c++17', '-O2', '-Wall',
        '-o', str(priv_bin),
        str(REPO / 'native/compat/tests/private-hosts/resolver-contract.cpp'),
        '-ldl',
    ], check=True)
    subprocess.run([
        'g++', '-std=c++17', '-O2', '-Wall',
        '-o', str(canon_bin),
        str(REPO / 'native/compat/tests/canonical-numeric-hosts/resolver-contract.cpp'),
        '-ldl',
    ], check=True)
    if os.geteuid() != 0:
        print('CPP_RESOLVER_CONTRACTS=COMPILED (uid!=0; skipping setuid(65534) execution)')
        return
    comp_root = work / 'comp-root'
    (comp_root / 'system/etc').mkdir(parents=True, mode=0o755)
    (comp_root / 'etc').symlink_to('system/etc')
    hosts_file = comp_root / 'system/etc/hosts'
    hosts_file.write_text(
        '127.0.0.1 localhost\n'
        '::1 ip6-localhost\n'
        '192.0.2.1 canonical.invalid private.invalid\n'
        '192.0.2.2 canonical.invalid private.invalid\n'
        '2001:db8::1 canonical.invalid private.invalid\n'
        '192.0.2.3 v4only.invalid\n'
        '198.51.100.12 numeric-alias.invalid 1 0x7f.0.0.1 normal-alias.invalid\n',
        encoding='utf-8',
    )
    for p in (work, comp_root, comp_root / 'system', comp_root / 'system/etc', hosts_file, priv_bin, canon_bin):
        os.chown(p, 0, 0)
    work.chmod(0o755)
    hosts_file.chmod(0o644)
    for binary, mode in ((priv_bin, 'valid'), (canon_bin, 'valid')):
        subprocess.run(
            [str(binary), str(comp_root), mode],
            check=True,
            timeout=15,
            user=65534,
            group=65534,
        )
    hosts_file.chmod(0o666)
    for binary in (priv_bin, canon_bin):
        subprocess.run(
            [str(binary), str(comp_root), 'rejected'],
            check=True,
            timeout=15,
            user=65534,
            group=65534,
        )
    hosts_file.chmod(0o644)


def verify_s12_scripts() -> None:
    for script in ('prepare_api28_boot_image.sh', 'rebuild_app_oat_caches.sh'):
        path = REPO / 'scripts/api28' / script
        subprocess.run(['sh', '-n', str(path)], check=True)
    oat_text = (REPO / 'scripts/api28/rebuild_app_oat_caches.sh').read_text(encoding='utf-8')
    namespace: dict = {}
    start = oat_text.index('def resolve_manifest_shared_libraries(')
    end = oat_text.index('def parse_apk_manifest_libs(')
    exec(oat_text[start:end], namespace)
    resolve_fn = namespace['resolve_manifest_shared_libraries']
    registry = {
        'org.apache.http.legacy': ('/rel/system/framework/org.apache.http.legacy.jar', 'system/framework/org.apache.http.legacy.jar', []),
        'android.test.base': ('/rel/system/framework/android.test.base.jar', 'system/framework/android.test.base.jar', []),
        'android.test.mock': ('/rel/system/framework/android.test.mock.jar', 'system/framework/android.test.mock.jar', []),
        'android.test.runner': ('/rel/system/framework/android.test.runner.jar', 'system/framework/android.test.runner.jar', ['android.test.base', 'android.test.mock']),
    }
    # TargetSdk 34 app with optional org.apache.http.legacy + android.test.base (no runner):
    # - Without AndroidTestBaseUpdater: 1 entry (org.apache.http.legacy)
    # - With AndroidTestBaseUpdater: 2 entries (org.apache.http.legacy, android.test.base)
    without_atb = resolve_fn(34, [], ['org.apache.http.legacy', 'android.test.base'], registry, False)
    with_atb = resolve_fn(34, [], ['org.apache.http.legacy', 'android.test.base'], registry, True)
    with_runner = resolve_fn(30, [], ['android.test.runner', 'org.apache.http.legacy'], registry, False)
    assert [r[1] for r in without_atb] == ['system/framework/org.apache.http.legacy.jar'], without_atb
    assert [r[1] for r in with_atb] == [
        'system/framework/org.apache.http.legacy.jar',
        'system/framework/android.test.base.jar',
    ], with_atb
    assert [r[1] for r in with_runner] == [
        'system/framework/android.test.base.jar',
        'system/framework/android.test.mock.jar',
        'system/framework/android.test.runner.jar',
        'system/framework/org.apache.http.legacy.jar',
    ], with_runner
    print('S12_CLC_PARITY=PASS|without_atb=1|with_atb=2|runner_preserved=true')


def verify_native_s11(work: Path) -> None:
    java_home = Path(os.environ.get('JAVA_HOME') or Path(shutil.which('javac')).resolve().parents[1])
    jni_flags = [f'-I{java_home / "include"}', f'-I{java_home / "include/linux"}']
    host_so = work / 'libsdhost_test.so'
    subprocess.run([
        'gcc', '-shared', '-fPIC', '-O2', '-Wall',
        '-o', str(host_so),
        str(REPO / 'native/compat/runtime-host.c'),
        *jni_flags, '-ldl', '-pthread',
    ], check=True)
    harness_c = work / 'host_net_test.c'
    harness_bin = work / 'host_net_test'
    harness_c.write_text(NATIVE_HOST_NET_TEST, encoding='utf-8')
    subprocess.run([
        'gcc', '-O2', '-Wall', '-rdynamic',
        '-o', str(harness_bin), str(harness_c), '-ldl',
    ], check=True)
    subprocess.run([str(harness_bin), str(host_so)], check=True, timeout=15)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--framework', type=Path, required=True)
    parser.add_argument('--classes', type=Path, required=True, action='append')
    args = parser.parse_args()

    verify_s12_scripts()

    with tempfile.TemporaryDirectory(prefix='saildroid-track-b-') as tmp:
        work = Path(tmp)
        verify_native_s11(work)
        verify_cpp_resolver_contracts(work)

        # 1. Java S8 + S9 + S10 + S13 probe
        import importlib.util
        spec = importlib.util.spec_from_file_location('fixture', Path(__file__).with_name('check-text-services.py'))
        fixture = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixture)
        stubs_src = work / 'stubs-src'
        (stubs_src / 'android/os').mkdir(parents=True)
        (stubs_src / 'android/os/Binder.java').write_text(
            fixture.BINDER.replace(
                'public void linkToDeath(DeathRecipient recipient, int flags)',
                'public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException',
            )
            .replace('\n}\n', '\n    public static int getCallingUid() { return 10000; }\n    public static int getCallingPid() { return 1234; }\n}\n'),
            encoding='utf-8',
        )
        (stubs_src / 'android/os/Process.java').write_text(
            'package android.os;\npublic class Process { public static int myUid() { return 10000; } public static int myPid() { return 1234; } }\n',
            encoding='utf-8',
        )
        (stubs_src / 'android/os/SystemClock.java').write_text(
            'package android.os;\npublic class SystemClock { public static long elapsedRealtime() { return System.nanoTime() / 1000000L; } public static long uptimeMillis() { return elapsedRealtime(); } }\n',
            encoding='utf-8',
        )
        (stubs_src / 'android/os/SystemProperties.java').write_text(
            'package android.os;\npublic class SystemProperties { public static boolean getBoolean(String k, boolean d) { return d; } public static int getInt(String k, int d) { return d; } public static String get(String k, String d) { return d; } }\n',
            encoding='utf-8',
        )
        (stubs_src / 'dalvik/system').mkdir(parents=True)
        (stubs_src / 'dalvik/system/VMRuntime.java').write_text(
            'package dalvik.system;\n'
            'public class VMRuntime {\n'
            '    private static final VMRuntime INSTANCE = new VMRuntime();\n'
            '    public static VMRuntime getRuntime() { return INSTANCE; }\n'
            '    public Object newUnpaddedArray(Class<?> c, int len) { return java.lang.reflect.Array.newInstance(c, len); }\n'
            '    public int getTargetSdkVersion() { return 28; }\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs_src / 'android/os/Bundle.java').write_text(
            'package android.os;\nimport java.util.*;\n'
            'public class Bundle {\n'
            '    private final Map<String, Object> m = new HashMap<String, Object>();\n'
            '    public void putParcelableArray(String k, Parcelable[] v) { m.put(k, v); }\n'
            '    public Parcelable[] getParcelableArray(String k) { return (Parcelable[]) m.get(k); }\n'
            '    public void putInt(String k, int v) { m.put(k, Integer.valueOf(v)); }\n'
            '    public int getInt(String k, int d) { Object v = m.get(k); return v instanceof Integer ? (Integer) v : d; }\n'
            '    public void putBoolean(String k, boolean v) { m.put(k, Boolean.valueOf(v)); }\n'
            '    public boolean getBoolean(String k, boolean d) { Object v = m.get(k); return v instanceof Boolean ? (Boolean) v : d; }\n'
            '    public void putString(String k, String v) { m.put(k, v); }\n'
            '    public String getString(String k) { Object v = m.get(k); return v instanceof String ? (String) v : null; }\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs_src / 'android/content').mkdir(parents=True)
        (stubs_src / 'android/content/Intent.java').write_text(
            'package android.content;\nimport android.os.Bundle;\n'
            'public class Intent {\n'
            '    public static final String ACTION_BATTERY_CHANGED = "android.intent.action.BATTERY_CHANGED";\n'
            '    public static final int FLAG_RECEIVER_REGISTERED_ONLY_BEFORE_BOOT = 0x04000000;\n'
            '    private final String action;\n'
            '    private final Bundle extras = new Bundle();\n'
            '    private int flags;\n'
            '    public Intent(String action) { this.action = action; }\n'
            '    public String getAction() { return action; }\n'
            '    public Intent addFlags(int f) { flags |= f; return this; }\n'
            '    public Intent putExtra(String k, int v) { extras.putInt(k, v); return this; }\n'
            '    public Intent putExtra(String k, boolean v) { extras.putBoolean(k, v); return this; }\n'
            '    public Intent putExtra(String k, String v) { extras.putString(k, v); return this; }\n'
            '    public int getIntExtra(String k, int d) { return extras.getInt(k, d); }\n'
            '    public boolean getBooleanExtra(String k, boolean d) { return extras.getBoolean(k, d); }\n'
            '    public String getStringExtra(String k) { return extras.getString(k); }\n'
            '}\n',
            encoding='utf-8',
        )
        probe_src = work / 'TrackBJavaProbe.java'
        probe_src.write_text(JAVA_PROBE, encoding='utf-8')
        probe_out = work / 'probe-classes'
        probe_out.mkdir()
        cp = os.pathsep.join(map(str, [*args.classes, args.framework]))
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8',
            '-classpath', cp, '-d', str(probe_out),
            *[str(p) for p in sorted(stubs_src.rglob('*.java'))],
            str(probe_src),
        ], check=True)
        app_data = work / 'appdata'
        app_data.mkdir(exist_ok=True)
        subprocess.run([
            'java',
            f'-Dsaidroid.package=org.example.trackb',
            f'-Dsaidroid.data={app_data}',
            '-classpath', str(probe_out) + os.pathsep + cp,
            'TrackBJavaProbe', str(work),
        ], check=True, timeout=30)

        # 2. S13 BaseDexClassLoader constructor listener test (compiled from scripts/runtime/core/BaseDexClassLoader.java)
        bdcl_out = work / 'bdcl-classes'
        (bdcl_out / 'src/dalvik/system').mkdir(parents=True)
        (bdcl_out / 'src/sun/misc').mkdir(parents=True)
        (bdcl_out / 'src/dalvik/system/DexPathList.java').write_text(
            'package dalvik.system;\n'
            'import java.io.File; import java.net.URL; import java.nio.ByteBuffer; import java.util.*;\n'
            'final class DexPathList {\n'
            '  DexPathList(ClassLoader c, ByteBuffer[] b) {}\n'
            '  DexPathList(ClassLoader c, ByteBuffer[] b, String l) {}\n'
            '  DexPathList(ClassLoader c, String d, String l, File o) {}\n'
            '  void addNativePath(Collection<String> p) {}\n'
            '  void markTrusted() {}\n'
            '  List<String> getDexPaths() { return Collections.emptyList(); }\n'
            '  Class<?> findClass(String n, List<Throwable> s) { return null; }\n'
            '  void addDexPath(String d, File o) {}\n'
            '  void addDexPath(String d, File o, boolean t) {}\n'
            '  URL findResource(String n) { return null; }\n'
            '  Enumeration<URL> findResources(String n) { return Collections.emptyEnumeration(); }\n'
            '  String findLibrary(String n) { return null; }\n'
            '  List<File> getNativeLibraryDirectories() { return Collections.emptyList(); }\n'
            '}\n',
            encoding='utf-8',
        )
        (bdcl_out / 'src/sun/misc/CompoundEnumeration.java').write_text(
            'package sun.misc; import java.util.Enumeration;\n'
            'public class CompoundEnumeration<E> implements Enumeration<E> {\n'
            '  public CompoundEnumeration(Enumeration<E>[] e) {}\n'
            '  public boolean hasMoreElements() { return false; }\n'
            '  public E nextElement() { return null; }\n'
            '}\n',
            encoding='utf-8',
        )
        bdcl_probe = bdcl_out / 'src/BaseDexClassLoaderListenerProbe.java'
        bdcl_probe.write_text(BDCL_PROBE, encoding='utf-8')
        bdcl_classes = bdcl_out / 'classes'
        bdcl_classes.mkdir()
        subprocess.run([
            'javac', '--release', '8', '-encoding', 'UTF-8', '-nowarn',
            '-d', str(bdcl_classes),
            str(REPO / 'scripts/runtime/core/BaseDexClassLoader.java'),
            str(bdcl_out / 'src/dalvik/system/DexPathList.java'),
            str(bdcl_out / 'src/sun/misc/CompoundEnumeration.java'),
            str(bdcl_probe),
        ], check=True)
        subprocess.run([
            'java', '-classpath', str(bdcl_classes),
            'BaseDexClassLoaderListenerProbe',
        ], check=True, timeout=15)


if __name__ == '__main__':
    main()

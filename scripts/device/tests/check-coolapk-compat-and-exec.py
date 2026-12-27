#!/usr/bin/env python3
"""Verify CoolApk compatibility & mechanism fixes:
1. Subprocess execve/bionic_execve strips LD_PRELOAD and SailDroid LD_LIBRARY_PATH while preserving custom paths.
2. bionic_pthread_exit executes registered C++11 thread_local destructors cleanly.
3. Lazy WebViewFactory allows WebView.setDataDirectorySuffix(...) before post-bind provider installation.
4. Cross-app PackageManager resolves signatures, ApplicationInfo, and com.android.permission.GET_INSTALLED_APPS.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


REPO = Path(__file__).resolve().parents[3]


C_EXEC_AND_TLS_HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int g_dtor_called = 0;
static void sample_tls_dtor(void *arg) {
    int *p = (int *)arg;
    g_dtor_called = *p;
}

struct worker_ctx {
    int (*reg_atexit)(void (*)(void *), void *, void *);
    void (*p_exit)(void *);
    int token;
};

static void *worker_fn(void *raw) {
    struct worker_ctx *ctx = (struct worker_ctx *)raw;
    assert(ctx->reg_atexit(sample_tls_dtor, &ctx->token, (void *)0x1234) == 0);
    ctx->p_exit((void *)0x42);
    return NULL;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *so_path = argv[1];
    void *lib = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 2;
    }

    int (*b_execve)(const char *, char *const[], char *const[]) = dlsym(lib, "bionic_execve");
    int (*reg_atexit)(void (*)(void *), void *, void *) = dlsym(lib, "bionic___cxa_thread_atexit_impl");
    void (*b_pthread_exit)(void *) = dlsym(lib, "bionic_pthread_exit");
    assert(b_execve && reg_atexit && b_pthread_exit);

    /* 1. Verify bionic_pthread_exit triggers registered thread_local destructor */
    struct worker_ctx ctx = { reg_atexit, b_pthread_exit, 777 };
    pthread_t th;
    assert(pthread_create(&th, NULL, worker_fn, &ctx) == 0);
    void *ret = NULL;
    assert(pthread_join(th, &ret) == 0);
    assert(ret == (void *)0x42);
    assert(g_dtor_called == 777);

    /* 2. Verify bionic_execve rewrites /system/bin/sh -> /bin/sh and strips SailDroid LD_PRELOAD + LD_LIBRARY_PATH */
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        char *child_argv[] = {
            "sh", "-c",
            "printf 'PRE=%s|LLP=%s\\n' \"${LD_PRELOAD:-}\" \"${LD_LIBRARY_PATH:-}\"",
            NULL
        };
        char *child_env[] = {
            "PATH=/usr/bin:/bin",
            "ANDROID_ROOT=/opt/saildroid/releases/0.4.3",
            "LD_PRELOAD=/opt/saildroid/releases/0.4.3/lib/libsdcompat.so",
            "LD_LIBRARY_PATH=/opt/saildroid/releases/0.4.3/lib:/home/art/lib:/tmp/custom-keep",
            NULL
        };
        b_execve("/system/bin/sh", child_argv, child_env);
        _exit(127);
    }
    close(pipefd[1]);
    char buf[512] = {0};
    ssize_t n = read(pipefd[0], buf, sizeof(buf) - 1);
    close(pipefd[0]);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(n > 0);
    if (strcmp(buf, "PRE=|LLP=/tmp/custom-keep\n") != 0) {
        fprintf(stderr, "Unexpected child env output: %s\n", buf);
        return 3;
    }

    puts("COOLAPK_NATIVE_EXEC_TLS=PASS|exec_env_sanitized=true|pthread_exit_tls=true");
    return 0;
}
'''


JAVA_PROBE = r'''
import android.content.pm.ApplicationInfo;
import android.content.pm.IPackageManager;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PermissionInfo;
import android.webkit.WebView;
import android.webkit.WebViewFactory;
import android.webkit.WebViewFactoryProvider;
import com.android.webview.chromium.WebViewChromiumFactoryProviderForP;
import java.lang.reflect.Field;

public class CoolApkCompatProbe {
    public static void main(String[] args) throws Exception {
        /* 1. Lazy WebViewFactory + setDataDirectorySuffix before post-bind provider installation */
        Field provField = WebViewFactory.class.getDeclaredField("sProviderInstance");
        provField.setAccessible(true);
        provField.set(null, null);

        SdWebViewProvider.installLazy();
        if (provField.get(null) != null) {
            throw new AssertionError("installLazy must leave sProviderInstance null before Application.onCreate()");
        }

        /* Must succeed without IllegalStateException: WebView already initialized */
        WebView.setDataDirectorySuffix("coolapk_main");

        SdWebViewProvider.installAfterApplicationBind();
        if (provField.get(null) == null) {
            throw new AssertionError("installAfterApplicationBind must populate sProviderInstance");
        }
        PackageInfo wvPkg = WebViewFactory.getLoadedPackageInfo();
        if (wvPkg == null || !"android".equals(wvPkg.packageName)) {
            throw new AssertionError("Expected loaded WebView PackageInfo for android");
        }
        WebViewFactoryProvider viaChromium = WebViewChromiumFactoryProviderForP.create(null);
        if (viaChromium == null) {
            throw new AssertionError("WebViewChromiumFactoryProviderForP.create returned null");
        }

        /* 2. Cross-app PackageInfo, Signature[], ApplicationInfo, and GET_INSTALLED_APPS permission */
        IPackageManager pm = SdPackageManagerService.service();
        PermissionInfo getAppsPerm = pm.getPermissionInfo("com.android.permission.GET_INSTALLED_APPS", "com.coolapk.market", 0);
        if (getAppsPerm == null || !"com.android.permission.GET_INSTALLED_APPS".equals(getAppsPerm.name)) {
            throw new AssertionError("Missing synthesized GET_INSTALLED_APPS PermissionInfo");
        }
        if ((getAppsPerm.protectionLevel & PermissionInfo.PROTECTION_MASK_BASE) != PermissionInfo.PROTECTION_NORMAL) {
            throw new AssertionError("GET_INSTALLED_APPS should report PROTECTION_NORMAL");
        }

        PermissionInfo postNotif = pm.getPermissionInfo("android.permission.POST_NOTIFICATIONS", "com.coolapk.market", 0);
        if (postNotif == null) {
            throw new AssertionError("Missing synthesized POST_NOTIFICATIONS PermissionInfo");
        }

        ApplicationInfo wxApp = pm.getApplicationInfo("com.tencent.mm", 0, 0);
        if (wxApp == null || !"com.tencent.mm".equals(wxApp.packageName) || wxApp.uid != 100000) {
            throw new AssertionError("Cross-app getApplicationInfo failed for com.tencent.mm");
        }

        PackageInfo wxPkg = pm.getPackageInfo("com.tencent.mm",
                PackageManager.GET_SIGNATURES | PackageManager.GET_PERMISSIONS, 0);
        if (wxPkg == null || wxPkg.versionCode != 2800) {
            throw new AssertionError("Cross-app getPackageInfo failed for com.tencent.mm");
        }
        if (wxPkg.signatures == null || wxPkg.signatures.length != 1) {
            throw new AssertionError("Cross-app getPackageInfo missing signatures");
        }
        if (wxPkg.requestedPermissions == null || wxPkg.requestedPermissions.length != 1) {
            throw new AssertionError("Cross-app getPackageInfo missing requestedPermissions");
        }
        if (!pm.isPackageAvailable("com.tencent.mm", 0) || pm.getPackageUid("com.tencent.mm", 0, 0) != 100000) {
            throw new AssertionError("Cross-app availability/UID check failed");
        }
        if (java.lang.reflect.Proxy.isProxyClass(pm.getClass())) {
            throw new AssertionError("IPackageManager exposed java.lang.reflect.Proxy");
        }
        android.content.pm.PackageInfo verPkg = pm.getPackageInfoVersioned(
                new android.content.pm.VersionedPackage("com.tencent.mm", android.content.pm.PackageManager.VERSION_CODE_HIGHEST),
                android.content.pm.PackageManager.GET_SIGNATURES, 0);
        if (verPkg == null || verPkg.versionCode != 2800) {
            throw new AssertionError("getPackageInfoVersioned failed");
        }
        byte[] rawCert = java.util.Base64.getDecoder().decode("MIIB");
        byte[] sha256Cert = java.security.MessageDigest.getInstance("SHA-256").digest(rawCert);
        if (!pm.hasSigningCertificate("com.tencent.mm", rawCert, android.content.pm.PackageManager.CERT_INPUT_RAW_X509)
                || !pm.hasSigningCertificate("com.tencent.mm", sha256Cert, android.content.pm.PackageManager.CERT_INPUT_SHA256)
                || pm.hasSigningCertificate("com.tencent.mm", new byte[]{1, 2, 3}, android.content.pm.PackageManager.CERT_INPUT_SHA256)) {
            throw new AssertionError("hasSigningCertificate raw/SHA-256 parity check failed");
        }

        System.out.println("COOLAPK_JAVA_COMPAT=PASS|lazy_webview_suffix=true|cross_app_sigs=true|get_installed_apps_perm=true");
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

    with tempfile.TemporaryDirectory(prefix='sd-coolapk-compat-') as tmp:
        work = Path(tmp)

        # Part A: Native execve env isolation & bionic_pthread_exit TLS destructor check
        compat_so = work / 'libsdcompat_test.so'
        subprocess.run([
            'gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra',
            '-o', str(compat_so),
            str(REPO / 'native/compat/runtime-host.c'),
            str(REPO / 'native/compat/runtime-signal.c'),
            str(REPO / 'native/compat/runtime-fdsan.c'),
            str(REPO / 'native/compat/runtime-thread.c'),
            *jni_flags, '-ldl', '-pthread',
        ], check=True)
        c_src = work / 'c_exec_tls_harness.c'
        c_bin = work / 'c_exec_tls_harness'
        c_src.write_text(C_EXEC_AND_TLS_HARNESS, encoding='utf-8')
        subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-o', str(c_bin), str(c_src), '-ldl', '-pthread'], check=True)
        subprocess.run([str(c_bin), str(compat_so)], check=True, timeout=15)

        # Part B: Java lazy WebViewFactory + Cross-app PackageManager checks
        apps_dir = work / 'apps'
        wx_dir = apps_dir / 'com.tencent.mm'
        wx_dir.mkdir(parents=True)
        (wx_dir / 'record.json').write_text(json.dumps({
            'package': 'com.tencent.mm',
            'label': '微信',
            'versionName': '8.0.50',
            'versionCode': 2800,
            'apk': str(wx_dir / 'base.apk'),
            'native': str(wx_dir / 'lib'),
            'data': str(wx_dir / 'data'),
            'debuggable': False,
            'certificates': ['MIIB'],
            'requestedPermissions': ['android.permission.INTERNET'],
        }), encoding='utf-8')

        fw_dir = work / 'android-root/framework'
        fw_dir.mkdir(parents=True)
        # Copy minimal valid APK or create stub SdApkPackage/Binder/Base64 for pure JVM execution
        spec = importlib.util.spec_from_file_location('fixture', Path(__file__).with_name('check-text-services.py'))
        fixture = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fixture)

        stubs = work / 'stubs'
        (stubs / 'android/os').mkdir(parents=True)
        (stubs / 'android/os/Binder.java').write_text(
            fixture.BINDER.replace(
                'public void linkToDeath(DeathRecipient recipient, int flags)',
                'public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException',
            ),
            encoding='utf-8',
        )
        (stubs / 'android/os/Process.java').write_text(
            'package android.os;\npublic class Process { public static final int SYSTEM_UID = 1000; public static int myUid() { return 100000; } public static int myPid() { return 4321; } }\n',
            encoding='utf-8',
        )
        (stubs / 'android/os/Bundle.java').write_text(
            'package android.os;\nimport java.util.*;\n'
            'public final class Bundle {\n'
            '    private final Map<String, Object> m = new HashMap<String, Object>();\n'
            '    public Bundle() {}\n'
            '    public Bundle(Bundle b) { if (b != null) m.putAll(b.m); }\n'
            '    public void putString(String k, String v) { m.put(k, v); }\n'
            '    public String getString(String k) { Object v = m.get(k); return v instanceof String ? (String) v : null; }\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs / 'android/util').mkdir(parents=True)
        (stubs / 'android/util/Base64.java').write_text(
            'package android.util;\n'
            'public class Base64 {\n'
            '    public static final int DEFAULT = 0, NO_WRAP = 2;\n'
            '    public static byte[] decode(String s, int f) { return java.util.Base64.getDecoder().decode(s); }\n'
            '    public static String encodeToString(byte[] b, int f) { return java.util.Base64.getEncoder().encodeToString(b); }\n'
            '}\n',
            encoding='utf-8',
        )
        (stubs / 'SdApkPackage.java').write_text(
            'import android.content.pm.*;\nimport java.util.*;\n'
            'public final class SdApkPackage {\n'
            '    public static final String NAME = "com.coolapk.market";\n'
            '    public static final String APK = "/tmp/coolapk.apk";\n'
            '    private static PackageParser.Package pkg;\n'
            '    public static synchronized PackageParser.Package parsed() {\n'
            '        if (pkg == null) {\n'
            '            pkg = new PackageParser.Package(NAME);\n'
            '            pkg.requestedPermissions.add("com.android.permission.GET_INSTALLED_APPS");\n'
            '            pkg.requestedPermissions.add("android.permission.QUERY_ALL_PACKAGES");\n'
            '        }\n'
            '        return pkg;\n'
            '    }\n'
            '    public static ApplicationInfo applicationInfo() {\n'
            '        ApplicationInfo ai = new ApplicationInfo();\n'
            '        ai.packageName = NAME; ai.uid = 100000; ai.enabled = true; ai.targetSdkVersion = 28;\n'
            '        return ai;\n'
            '    }\n'
            '    public static PackageInfo packageInfo(int flags) {\n'
            '        PackageInfo pi = new PackageInfo(); pi.packageName = NAME; pi.applicationInfo = applicationInfo();\n'
            '        return pi;\n'
            '    }\n'
            '}\n',
            encoding='utf-8',
        )
        # Provide minimal platform PackageParser.parsePackage stub for permissionInfo("GET_INSTALLED_APPS")
        (stubs / 'android/content/pm').mkdir(parents=True)
        (stubs / 'android/content/pm/PackageParser.java').write_text(
            'package android.content.pm;\nimport android.os.Bundle;\nimport java.io.File;\nimport java.util.*;\n'
            'public class PackageParser {\n'
            '    public static class SigningDetails {\n'
            '        public static final SigningDetails UNKNOWN = new SigningDetails(null, 0);\n'
            '        public final Signature[] signatures;\n'
            '        public SigningDetails(Signature[] s, int v) { signatures = s; }\n'
            '        public SigningDetails(Signature[] s, int v, Object k, Signature[] p, int[] pf) { signatures = s; }\n'
            '    }\n'
            '    public static class Permission { public final PermissionInfo info = new PermissionInfo(); public Bundle metaData; }\n'
            '    public static class Provider { public final ProviderInfo info = new ProviderInfo(); public Bundle metaData; }\n'
            '    public static class ActivityIntentInfo extends android.content.IntentFilter {}\n'
            '    public static class Activity { public final ActivityInfo info = new ActivityInfo(); public final ArrayList<ActivityIntentInfo> intents = new ArrayList<ActivityIntentInfo>(); }\n'
            '    public static class Package {\n'
            '        public String packageName;\n'
            '        public String mVersionName = "1.0";\n'
            '        public int mVersionCode = 1;\n'
            '        public ApplicationInfo applicationInfo = new ApplicationInfo();\n'
            '        public Bundle mAppMetaData;\n'
            '        public SigningDetails mSigningDetails = SigningDetails.UNKNOWN;\n'
            '        public final ArrayList<Permission> permissions = new ArrayList<Permission>();\n'
            '        public final ArrayList<Provider> providers = new ArrayList<Provider>();\n'
            '        public final ArrayList<Activity> activities = new ArrayList<Activity>();\n'
            '        public final ArrayList<String> requestedPermissions = new ArrayList<String>();\n'
            '        public Package(String n) { packageName = n; applicationInfo.packageName = n; }\n'
            '    }\n'
            '    public Package parsePackage(File f, int flags) { return new Package("android"); }\n'
            '}\n',
            encoding='utf-8',
        )

        probe_java = work / 'CoolApkCompatProbe.java'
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
        run_env = dict(os.environ, ANDROID_ROOT=str(work / 'android-root'))
        subprocess.run([
            str(java_home / 'bin/java'),
            f'-Dsaidroid.apps.directory={apps_dir}',
            f'-Dsaildroid.intent.registry={work / "intents.json"}',
            '-cp', str(out_classes) + os.pathsep + cp,
            'CoolApkCompatProbe',
        ], check=True, env=run_env, timeout=30)


if __name__ == '__main__':
    main()

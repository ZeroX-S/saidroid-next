package org.saildroid.manager;

import org.json.JSONObject;

/** Headless batch entry point so the installer APK can compile/refresh AOT caches for installed apps. */
public final class InstallAotCli {
    private InstallAotCli() {}

    private static void ensureStandaloneRuntime() throws Exception {
        String root = System.getenv("ANDROID_ROOT");
        if (root == null || root.isEmpty()) return;
        try {
            android.os.SystemProperties.get("ro.build.version.sdk", "28");
            return;
        } catch (UnsatisfiedLinkError ignored) {
        }
        dalvik.system.VMRuntime.getRuntime().setTargetSdkVersion(28);
        System.load(root + "/lib/libsdbridge.so");
        Class<?> bridge = Class.forName("SdBridge");
        boolean loaded = (Boolean) bridge.getMethod("loadBionicLibrary", String.class, String.class)
                .invoke(null, root + "/android-libs/libandroid_runtime.so", root + "/android-libs");
        if (!loaded) throw new IllegalStateException("Android native bootstrap failed");
        int count = (Integer) bridge.getMethod("registerFrameworkNatives").invoke(null);
        if (count <= 0) throw new IllegalStateException("Framework native registration failed");
        bridge.getMethod("installClassLoaderNamespaces").invoke(null);
        try {
            Class.forName("SdCryptoProvider").getMethod("install").invoke(null);
        } catch (ClassNotFoundException ignored) {
        }
    }

    public static void main(String[] args) throws Exception {
        System.setProperty("saidroid.cli.offline", "true");
        ensureStandaloneRuntime();
        SdAppRegistry.Progress progress = new SdAppRegistry.Progress() {
            @Override
            public void update(String message) {
                System.err.println("INSTALLER_AOT_PROGRESS=" + message);
            }

            @Override
            public void update(SdAppRegistry.ProgressInfo info) {
                if (info == null) return;
                String pct = info.indeterminate ? "..." : (info.percent + "%");
                String meta = (info.meta != null && !info.meta.isEmpty()) ? (" (" + info.meta + ")") : "";
                System.err.println("INSTALLER_AOT_PROGRESS=[" + pct + "] " + info.detail + meta);
            }
        };
        if (args != null && args.length >= 2 && "--install".equals(args[0])) {
            int failed = 0;
            for (int i = 1; i < args.length; i++) {
                java.io.File apkFile = new java.io.File(args[i]);
                try {
                    JSONObject rec = SdAppRegistry.install(apkFile, progress);
                    System.out.println(rec.toString(2));
                } catch (Throwable err) {
                    System.err.println("INSTALLER_CLI_FAILED=" + args[i] + "|error=" + err);
                    err.printStackTrace(System.err);
                    failed++;
                }
            }
            if (failed > 0) System.exit(1);
            return;
        }
        if (args == null || args.length == 0 || "--all".equals(args[0])) {
            boolean onlyMissing = args != null && args.length > 1 && "--only-missing".equals(args[1]);
            JSONObject summary = SdAppRegistry.compileAllInstalledAot(onlyMissing, progress);
            System.out.println(summary.toString(2));
            if (summary.optInt("failed") > 0) System.exit(1);
            return;
        }
        int failed = 0;
        for (String pkg : args) {
            JSONObject res = SdAppRegistry.compileAppAot(pkg, progress);
            System.out.println(pkg + ": " + res.toString());
            if (!"ready".equals(res.optString("status"))) failed++;
        }
        if (failed > 0) System.exit(1);
    }
}

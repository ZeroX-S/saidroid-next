package org.saildroid.manager;

import android.content.pm.ApplicationInfo;
import android.content.pm.PackageParser;
import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.TreeSet;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import org.json.JSONArray;
import org.json.JSONObject;

/** Build and verify a local ART cache via the SailDroid installer at install or rebuild time. */
final class InstallAot {
    private static final long MIB = 1024L * 1024L;
    private static final long SPEED_DEX_LIMIT = 16 * MIB;
    private static final long SUPER_APP_QUICKEN_DEX_LIMIT = 240 * MIB;
    private static final long MIN_START_AVAILABLE = 128 * MIB;
    private static final long MIN_ABORT_AVAILABLE = 64 * MIB;
    private static final String STABLE_RUNTIME = "/home/art/current";

    private InstallAot() {}

    static JSONObject build(PackageParser.Package pkg, File version, JSONObject record,
                            SdAppRegistry.Progress progress) throws Exception {
        long buildStartNs = System.nanoTime();
        File root = new File(System.getenv("ANDROID_ROOT")).getCanonicalFile();
        JSONObject runtime = readJson(runtimeFile(root, "runtime.json"));
        int runtimeApi = runtime.optInt("api", 28);
        int effectiveApi = resolveEffectiveApiForPackage(pkg.packageName, runtimeApi);
        if (effectiveApi != 28) {
            SdAppRegistry.emitProgress(progress, "container", "由 Android 13 容器托管运行",
                    "无需 API 28 本地 AOT", 100, false, 0);
            return new JSONObject()
                    .put("status", "container-managed")
                    .put("apiLevel", effectiveApi)
                    .put("reason", "container-artd");
        }

        SdAppRegistry.emitProgress(progress, "aot", "正在准备 API 28 本机 AOT 编译环境…",
                "arm64 · 回收后台内存", 2, false, 0);
        NativeHost.reclaimBackgroundMemorySafe(320);
        System.gc();

        File apk = new File(version, "base.apk").getCanonicalFile();
        long dexSize = dexBytes(apk);
        if (dexSize == 0) return outcome(pkg.packageName, "skipped", "no-dex");
        if (version.getUsableSpace() < Math.max(256 * MIB, 3 * dexSize)) {
            return outcome(pkg.packageName, "skipped", "storage");
        }

        File compiler = new File(root, "compiler/bin/dex2oat").getCanonicalFile();
        runtimeRelative(root, compiler);
        if (!compiler.isFile() || !compiler.canExecute()) {
            return outcome(pkg.packageName, "skipped", "compiler-unavailable");
        }
        JSONObject image = runtime.optJSONObject("boot_image");
        if (runtimeApi != 28 || image == null) {
            return outcome(pkg.packageName, "skipped", "boot-image-unavailable");
        }

        long memory = availableMemory();
        if (memory < MIN_START_AVAILABLE) {
            NativeHost.reclaimBackgroundMemorySafe(240);
            memory = availableMemory();
            if (memory < MIN_START_AVAILABLE) {
                return outcome(pkg.packageName, "skipped", "memory");
            }
        }

        File profileFile = findAppProfile(pkg.packageName, record);
        String preferredFilter;
        if (dexSize < SPEED_DEX_LIMIT && memory >= 240 * MIB) {
            preferredFilter = "speed";
        } else if (profileFile != null && memory >= 380 * MIB
                && (dexSize < SUPER_APP_QUICKEN_DEX_LIMIT || memory >= 2560 * MIB)) {
            preferredFilter = "speed-profile";
        } else {
            preferredFilter = "quicken";
        }

        JSONObject result = runCompileAttempt(pkg, version, apk, dexSize, root, compiler, runtime, image,
                record, preferredFilter, "speed-profile".equals(preferredFilter) ? profileFile : null,
                false, buildStartNs, progress);
        if (!"ready".equals(result.optString("status")) && !"quicken".equals(preferredFilter)) {
            System.err.println("INSTALLER_AOT=fallback_quicken|package=" + pkg.packageName
                    + "|from=" + preferredFilter);
            long elapsedFallback = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - buildStartNs);
            SdAppRegistry.emitProgress(progress, "aot",
                    "自动切换至 quicken 模式继续编译 AOT…",
                    "arm64 · quicken 回退 · 已耗时 " + SdAppRegistry.formatElapsed(elapsedFallback),
                    10, false, elapsedFallback);
            boolean lowMem = availableMemory() < 360 * MIB;
            result = runCompileAttempt(pkg, version, apk, dexSize, root, compiler, runtime, image,
                    record, "quicken", null, lowMem, buildStartNs, progress);
        }
        return result;
    }

    private static JSONObject runCompileAttempt(
            PackageParser.Package pkg, File version, File apk, long dexSize,
            File root, File compiler, JSONObject runtime, JSONObject image,
            JSONObject record, String filter, File profileFile, boolean conservative,
            long buildStartNs, SdAppRegistry.Progress progress) throws Exception {
        File scratch = null;
        Process child = null;
        try {
            File bootImage = new File(root, image.getString("path"));
            runtimeRelative(root, bootImage.getCanonicalFile());
            File bootImageDirectory = new File(bootImage.getParentFile(), "arm64").getCanonicalFile();
            File installedBootImage = new File(bootImageDirectory, bootImage.getName()).getCanonicalFile();
            File installedImage = runtimeFile(root, runtimeRelative(root, installedBootImage));
            List<String> bootOrder = strings(runtime.getJSONArray("boot_jars"));
            JSONObject hidden = runtime.optJSONObject("hidden_api");
            if (hidden != null && hidden.optBoolean("platform_runtime_boot")
                    && !bootOrder.contains("lib/runtime.jar")) {
                bootOrder.add("lib/runtime.jar");
            }

            long memory = availableMemory();
            long dexMiB = (dexSize + MIB - 1) / MIB;
            int cpus = Runtime.getRuntime().availableProcessors();
            int maxHeapCap = memory >= 4096 * MIB ? 1024
                    : (memory >= 2048 * MIB ? 768
                    : (memory >= 800 * MIB ? 384 : (memory >= 520 * MIB ? 256 : 192)));
            int heapMb;
            if (conservative || memory < 220 * MIB) {
                heapMb = (int) Math.min(160, Math.max(96, 64 + dexMiB / 3));
            } else if (memory < 340 * MIB) {
                heapMb = (int) Math.min(192, Math.max(128, 80 + dexMiB / 2));
            } else if ("speed".equals(filter) || "speed-profile".equals(filter)) {
                heapMb = (int) Math.min(maxHeapCap, Math.max(128, 96 + 2 * dexMiB));
            } else {
                heapMb = (int) Math.min(maxHeapCap, Math.max(128, 96 + dexMiB));
            }
            int maxThreads = (memory >= 3072 * MIB && cpus >= 8) ? 6
                    : ((memory >= 2048 * MIB && cpus >= 6) ? 4 : 3);
            int threads = conservative ? 1
                    : Math.max(1, Math.min(maxThreads, Math.max(2, cpus - 2)));
            if (memory < 240 * MIB) threads = Math.min(threads, 2);

            List<String> boot = new ArrayList<String>();
            List<String> locations = new ArrayList<String>();
            for (String name : bootOrder) {
                boot.add(runtimeFile(root, name).getPath());
                locations.add(STABLE_RUNTIME + "/" + name);
            }

            ApplicationInfo app = new ApplicationInfo(pkg.applicationInfo);
            app.sharedLibraryFiles = null;
            Class.forName("SdSharedLibraries").getMethod("apply", ApplicationInfo.class, PackageParser.Package.class)
                    .invoke(null, app, pkg);
            String[] libraries = app.sharedLibraryFiles == null ? new String[0] : app.sharedLibraryFiles;
            JSONArray libraryInfo = new JSONArray();
            List<String> libraryPaths = new ArrayList<String>();
            List<String> storedLibraryPaths = new ArrayList<String>();
            File sealManifest = new File(root, "share/packaging/activation-manifest.json");
            JSONObject sealedInputs = sealManifest.isFile()
                    ? readJson(runtimeFile(root, "share/packaging/activation-manifest.json")).optJSONObject("files")
                    : null;
            for (String path : libraries) {
                File lib = (path != null && path.startsWith("/system/framework/"))
                        ? new File(root, path.substring(1)).getCanonicalFile()
                        : new File(path).getCanonicalFile();
                String relative = runtimeRelative(root, lib);
                String storedPath = relative.startsWith("system/framework/")
                        ? ("/" + relative)
                        : (STABLE_RUNTIME + "/" + relative);
                libraryPaths.add(lib.getPath());
                storedLibraryPaths.add(storedPath);
                JSONArray dex = new JSONArray();
                try (ZipFile zip = new ZipFile(lib)) {
                    for (ZipEntry entry : Collections.list(zip.entries())) {
                        if (entry.getName().endsWith(".dex")) {
                            dex.put(new JSONObject().put("name", entry.getName())
                                    .put("bytes", entry.getSize()).put("crc32", entry.getCrc()));
                        }
                    }
                }
                if (dex.length() == 0) throw new IOException("Shared library has no DEX");
                libraryInfo.put(new JSONObject().put("relative", relative).put("stored_path", storedPath)
                        .put("sha256", inputHash(sealedInputs, root, relative))
                        .put("bytes", lib.length()).put("dex", dex));
            }
            String hostContext = "PCL[" + String.join(":", libraryPaths) + "]";
            String context = "PCL[" + String.join(":", storedLibraryPaths) + "]";
            scratch = Files.createTempDirectory(version.toPath(), ".install-aot-").toFile();
            File data = new File(scratch, "data");
            File cache = new File(scratch, "arm64");
            if (!data.mkdir() || !cache.mkdir()) throw new IOException("Could not create compiler directories");
            File odex = new File(cache, "base.odex");
            File vdex = new File(cache, "base.vdex");
            File log = new File(scratch, "compiler.log");

            String guestDexLocation = "/data/app/" + pkg.packageName + "-1/base.apk";
            List<String> command = new ArrayList<String>();
            if (new File("/usr/bin/nice").canExecute()) {
                command.addAll(Arrays.asList("/usr/bin/nice", "-n", "12"));
            }
            command.addAll(Arrays.asList(
                    compiler.getPath(),
                    "--host", "--instruction-set=arm64",
                    "--compiler-filter=" + filter,
                    "-j" + threads,
                    "--runtime-arg", "-Xmx" + heapMb + "m",
                    "--boot-image=" + bootImage.getPath(),
                    "--runtime-arg", "-Xbootclasspath:" + String.join(":", boot),
                    "--runtime-arg", "-Xbootclasspath-locations:" + String.join(":", locations),
                    "--dex-file=" + apk.getPath(),
                    "--dex-location=" + guestDexLocation,
                    "--oat-file=" + odex.getPath(),
                    "--class-loader-context=" + hostContext,
                    "--stored-class-loader-context=" + context));
            if (profileFile != null) {
                command.add("--profile-file=" + profileFile.getAbsolutePath());
            }
            if (record.optBoolean("debuggable")) {
                command.add("--debuggable");
            } else {
                command.add("--no-generate-debug-info");
            }

            ProcessBuilder builder = new ProcessBuilder(command).redirectErrorStream(true).redirectOutput(log);
            Map<String, String> env = builder.environment();
            env.clear();
            env.put("PATH", "/usr/bin:/bin");
            env.put("ANDROID_ROOT", root.getPath());
            env.put("ANDROID_DATA", data.getPath());
            env.put("SD_BUILD_PROP", runtimeFile(root, "build.prop").getPath());

            String compileTitle = "speed".equals(filter)
                    ? "正在在本机全量预编译 AOT (speed)…"
                    : ("speed-profile".equals(filter)
                        ? "正在按热点配置预编译 AOT (speed-profile)…"
                        : "正在由安装器编译本机 AOT 缓存 (quicken)…");
            long started = System.nanoTime();
            long estMs = "speed".equals(filter)
                    ? Math.max(12_000L, dexMiB * 2200L)
                    : ("speed-profile".equals(filter)
                        ? Math.max(10_000L, dexMiB * 1400L)
                        : Math.max(6_000L, dexMiB * 650L));
            double expectedOutBytes = Math.max(dexSize * ("quicken".equals(filter) ? 1.1 : 1.8), 256.0 * 1024.0);
            int lastPct = 8;
            long initElapsed = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - buildStartNs);
            SdAppRegistry.emitProgress(progress, "aot", compileTitle,
                    "arm64 · " + filter + " · " + threads + " 线程 · DEX " + dexMiB + " MB · 已耗时 "
                            + SdAppRegistry.formatElapsed(initElapsed),
                    lastPct, false, initElapsed);

            child = builder.start();
            long deadline = started + TimeUnit.MINUTES.toNanos(6);
            while (!child.waitFor(1, TimeUnit.SECONDS)) {
                long attemptElapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - started);
                long totalElapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - buildStartNs);
                long outBytes = odex.length() + vdex.length();
                double timeFrac = 1.0 - Math.exp(-(double) attemptElapsedMs / (double) estMs);
                double ioFrac = Math.min(1.0, (double) outBytes / expectedOutBytes);
                double blended = Math.min(0.96, 0.55 * timeFrac + 0.45 * ioFrac);
                int pct = Math.max(lastPct, Math.min(88, 8 + (int) Math.round(blended * 80.0)));
                lastPct = pct;
                SdAppRegistry.emitProgress(progress, "aot", compileTitle,
                        "arm64 · " + filter + " · " + threads + " 线程 · DEX " + dexMiB + " MB · 已耗时 "
                                + SdAppRegistry.formatElapsed(totalElapsedMs),
                        pct, false, totalElapsedMs);

                if (availableMemory() < MIN_ABORT_AVAILABLE) {
                    NativeHost.reclaimBackgroundMemorySafe(160);
                    if (availableMemory() < MIN_ABORT_AVAILABLE) {
                        return outcome(pkg.packageName, "skipped", "memory-pressure");
                    }
                }
                if (log.length() > 4 * MIB) return outcome(pkg.packageName, "failed", "compiler-log-limit");
                if (System.nanoTime() >= deadline) return outcome(pkg.packageName, "skipped", "timeout");
            }
            if (child.exitValue() != 0) {
                System.err.println("INSTALLER_AOT_COMPILER=failed|package=" + pkg.packageName
                        + "|filter=" + filter + "|exit=" + child.exitValue());
                return outcome(pkg.packageName, "failed", "compiler");
            }

            long verifyElapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - buildStartNs);
            SdAppRegistry.emitProgress(progress, "verify-aot", "正在校验 ODEX/VDEX 头部与类加载上下文…",
                    "arm64 · " + filter + " · 已耗时 " + SdAppRegistry.formatElapsed(verifyElapsedMs),
                    91, false, verifyElapsedMs);
            String emitted = verifyCache(odex, vdex, context, libraryInfo);
            String vdexSha = writeManifest(cache, root, installedImage, bootOrder, locations, sealedInputs,
                    libraryInfo, context, emitted, filter, apk, record);
            for (File entry : new File[]{odex, vdex, new File(cache, "saidroid-cache-manifest.json")}) {
                try (RandomAccessFile output = new RandomAccessFile(entry, "rw")) {
                    output.getFD().sync();
                }
            }

            long pubElapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - buildStartNs);
            SdAppRegistry.emitProgress(progress, "publish-aot", "正在原子写入 AOT 缓存清单…",
                    "arm64 · " + filter + " · 已耗时 " + SdAppRegistry.formatElapsed(pubElapsedMs),
                    96, false, pubElapsedMs);
            publishCacheAtomically(version, cache);

            long elapsed = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - started);
            long totalDoneMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - buildStartNs);
            SdAppRegistry.emitProgress(progress, "aot-done", "本机 AOT 缓存编译完成 (" + filter + ")",
                    "arm64 · " + filter + " · " + threads + " 线程 · 耗时 " + SdAppRegistry.formatElapsed(totalDoneMs),
                    100, false, totalDoneMs);
            System.err.println("INSTALLER_AOT=ready|package=" + pkg.packageName + "|isa=arm64|filter="
                    + filter + "|threads=" + threads + "|elapsed_ms=" + elapsed
                    + "|heap_mb=" + heapMb + "|compiler=saildroid-installer");
            return new JSONObject()
                    .put("status", "ready")
                    .put("apiLevel", 28)
                    .put("filter", filter)
                    .put("threads", threads)
                    .put("heapMb", heapMb)
                    .put("elapsedMs", elapsed)
                    .put("generator", "saildroid-installer");
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            return outcome(pkg.packageName, "skipped", "interrupted");
        } catch (Exception | LinkageError failure) {
            System.err.println("INSTALLER_AOT_ERROR=" + pkg.packageName + "|" + failure);
            return outcome(pkg.packageName, "failed", failure.getClass().getSimpleName());
        } finally {
            if (child != null && child.isAlive()) {
                child.destroyForcibly();
                try {
                    child.waitFor(5, TimeUnit.SECONDS);
                } catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                }
            }
            if (scratch != null && (child == null || !child.isAlive())) {
                try {
                    SdAppRegistry.deleteTree(scratch);
                } catch (IOException cleanup) {
                    System.err.println("INSTALLER_AOT_CLEANUP=failed|package=" + pkg.packageName);
                }
            }
        }
    }

    private static int resolveEffectiveApiForPackage(String packageName, int fallbackApi) {
        try {
            String raw = NativeHost.apiPolicySafe();
            if (raw == null || raw.isEmpty()) return fallbackApi;
            JSONObject pol = new JSONObject(raw);
            int eff = pol.optInt("effective_global_api", fallbackApi);
            return (eff == 28 || eff == 33) ? eff : fallbackApi;
        } catch (Throwable ignored) {
            return fallbackApi;
        }
    }

    private static void publishCacheAtomically(File version, File stagedArm64) throws IOException {
        File oat = new File(version, "oat");
        if (Files.isSymbolicLink(oat.toPath())) throw new IOException("OAT directory is a symlink");
        if (!oat.isDirectory() && !oat.mkdirs()) throw new IOException("Could not create OAT directory");
        File target = new File(oat, "arm64");
        if (Files.isSymbolicLink(target.toPath())) throw new IOException("OAT arm64 target is a symlink");
        File backup = null;
        if (target.exists()) {
            backup = new File(oat, ".arm64-prev-" + Long.toHexString(System.nanoTime()));
            Files.move(target.toPath(), backup.toPath(), StandardCopyOption.ATOMIC_MOVE);
        }
        boolean published = false;
        try {
            Files.move(stagedArm64.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
            published = true;
        } finally {
            if (!published && backup != null && backup.exists() && !target.exists()) {
                try {
                    Files.move(backup.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
                } catch (IOException ignored) {
                }
            }
        }
        if (backup != null && backup.exists()) {
            SdAppRegistry.deleteTree(backup);
        }
    }

    static boolean canUpgradeToProfile(JSONObject record) {
        if (record == null) return false;
        JSONObject aot = record.optJSONObject("installAot");
        if (aot == null || !"quicken".equals(aot.optString("filter"))) return false;
        String pkg = record.optString("package", "");
        if (pkg.isEmpty()) return false;
        File prof = findAppProfile(pkg, record);
        if (prof == null || prof.length() < 4096L) return false;
        try {
            return availableMemory() >= 1024L * MIB;
        } catch (IOException ignored) {
            return false;
        }
    }

    private static File findAppProfile(String pkg, JSONObject record) {
        File[] candidates = new File[]{
                new File("/home/art/data/cur_profile/" + pkg, "primary.prof"),
                new File(record.optString("data", ""), "cur_profile/primary.prof")
        };
        for (File f : candidates) {
            if (f.isFile() && f.canRead() && f.length() >= 128 && !Files.isSymbolicLink(f.toPath())) {
                return f;
            }
        }
        return null;
    }

    private static JSONObject outcome(String pkg, String status, String reason) throws Exception {
        System.err.println("INSTALLER_AOT=" + status + "|package=" + pkg + "|reason=" + reason);
        return new JSONObject().put("status", status).put("reason", reason);
    }

    private static long dexBytes(File apk) throws IOException {
        long bytes = 0;
        try (ZipFile zip = new ZipFile(apk)) {
            for (ZipEntry entry : Collections.list(zip.entries())) {
                if (entry.getName().matches("classes[0-9]*\\.dex")) {
                    bytes = Math.addExact(bytes, entry.getSize());
                }
            }
        }
        return bytes;
    }

    private static long availableMemory() throws IOException {
        try (BufferedReader input = Files.newBufferedReader(
                new File("/proc/meminfo").toPath(), StandardCharsets.US_ASCII)) {
            String line;
            while ((line = input.readLine()) != null) {
                if (line.startsWith("MemAvailable:")) {
                    return Long.parseLong(line.substring(13).trim().split("\\s+")[0]) * 1024L;
                }
            }
        }
        throw new IOException("Available memory is unknown");
    }

    private static File runtimeFile(File root, String name) throws IOException {
        File file = new File(root, name).getCanonicalFile();
        runtimeRelative(root, file);
        if (!file.isFile()) throw new IOException("Runtime input missing: " + name);
        return file;
    }

    private static String runtimeRelative(File root, File file) throws IOException {
        if (!file.toPath().startsWith(root.toPath()) || file.equals(root)) {
            throw new IOException("Runtime input escaped");
        }
        return root.toPath().relativize(file.toPath()).toString();
    }

    private static JSONObject readJson(File file) throws Exception {
        return new JSONObject(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8));
    }

    private static List<String> strings(JSONArray input) throws Exception {
        List<String> entries = new ArrayList<String>();
        for (int index = 0; index < input.length(); index++) entries.add(input.getString(index));
        return entries;
    }

    private static byte[] header(File file, int maxBytes) throws IOException {
        try (RandomAccessFile input = new RandomAccessFile(file, "r")) {
            byte[] bytes = new byte[(int) Math.min(input.length(), maxBytes)];
            input.readFully(bytes);
            return bytes;
        }
    }

    private static String verifyCache(File odex, File vdex, String context, JSONArray libraries) throws Exception {
        String bytes = new String(header(odex, 1024 * 1024), StandardCharsets.ISO_8859_1);
        if ((!bytes.startsWith("\177ELF") && !bytes.startsWith("oat\n"))
                || !new String(header(vdex, 4), StandardCharsets.US_ASCII).equals("vdex")) {
            throw new IOException("Compiler did not create an ODEX/VDEX pair");
        }
        String key = "\0classpath\0";
        int start = bytes.indexOf(key);
        if (start < 0 || bytes.indexOf(key, start + key.length()) >= 0) {
            throw new IOException("OAT classpath missing");
        }
        start += key.length();
        int end = bytes.indexOf('\0', start);
        if (end < 0) throw new IOException("Incomplete OAT classpath");
        String emitted = bytes.substring(start, end);
        String plain = emitted.replaceAll("\\*[0-9]+", "");
        if (!plain.equals(context) && !plain.equals(context.substring(4, context.length() - 1))) {
            throw new IOException("OAT classpath differs from runtime");
        }
        for (int i = 0; i < libraries.length(); i++) {
            JSONObject library = libraries.getJSONObject(i);
            JSONArray dex = library.getJSONArray("dex");
            if (dex.length() == 1 && !emitted.contains(
                    library.getString("stored_path") + "*" + dex.getJSONObject(0).getLong("crc32"))) {
                throw new IOException("OAT shared library checksum differs");
            }
        }
        return emitted;
    }

    private static String inputHash(JSONObject inputs, File root, String file) throws Exception {
        File live = runtimeFile(root, file);
        if (live.isFile()) {
            return SdAppRegistry.sha(live);
        }
        if (inputs != null && inputs.has(file)) {
            return inputs.getJSONObject(file).getString("sha256");
        }
        return SdAppRegistry.sha(live);
    }

    private static String writeManifest(
            File cache, File root, File bootImage, List<String> bootOrder,
            List<String> locations, JSONObject inputs, JSONArray libraries,
            String context, String emitted, String filter, File apk, JSONObject record) throws Exception {
        JSONObject hashes = new JSONObject();
        for (String input : bootOrder) hashes.put(input, inputHash(inputs, root, input));
        String runtimeHash = inputHash(inputs, root, "lib/runtime.jar");
        hashes.put("lib/runtime.jar", runtimeHash);
        File[] images = bootImage.getCanonicalFile().getParentFile().listFiles();
        if (images == null) throw new IOException("Boot image files are unavailable");
        for (File image : images) {
            if (image.isFile() && image.getName().matches(".*\\.(art|oat|vdex)")) {
                String relative = runtimeRelative(root, image.getCanonicalFile());
                hashes.put(relative, inputHash(inputs, root, relative));
            }
        }
        String packageName = record.getString("package");
        String apkHash = record.getString("apkSha256");
        String guestDexLocation = "/data/app/" + packageName + "-1/base.apk";
        String compilerBinRel = new File(root, "compiler/libexec/dex2oat").isFile()
                ? "compiler/libexec/dex2oat" : "compiler/bin/dex2oat";
        JSONObject identity = new JSONObject()
                .put("schema", "saildroid-app-aot-key-v1")
                .put("package", packageName)
                .put("apk_sha256", apkHash)
                .put("dex_location", guestDexLocation)
                .put("boot_order", new JSONArray(bootOrder))
                .put("logical_boot_locations", new JSONArray(locations))
                .put("inputs", hashes)
                .put("compiler_sha256", inputHash(inputs, root, compilerBinRel))
                .put("isa", "arm64")
                .put("compiler_filter", filter)
                .put("class_loader_context", context)
                .put("shared_libraries", libraries)
                .put("debuggable", record.optBoolean("debuggable"));
        byte[] key = MessageDigest.getInstance("SHA-256")
                .digest(canonicalJson(identity).getBytes(StandardCharsets.UTF_8));
        JSONObject files = new JSONObject();
        String vdexSha = null;
        for (String name : Arrays.asList("base.odex", "base.vdex")) {
            File path = new File(cache, name);
            String sha = SdAppRegistry.sha(path);
            if ("base.vdex".equals(name)) vdexSha = sha;
            files.put(name, new JSONObject().put("bytes", path.length()).put("sha256", sha));
        }
        JSONObject preconditions = new JSONObject()
                .put("package", packageName)
                .put("apk", apk.getPath())
                .put("signers", record.getJSONArray("signers"))
                .put("apk_sha256", apkHash)
                .put("runtime_sha256", runtimeHash)
                .put("runtime_inputs", hashes)
                .put("shared_library_context", context)
                .put("shared_libraries", libraries);
        JSONObject manifest = new JSONObject()
                .put("schema", "saidroid-app-aot-cache-v2")
                .put("cache_key", SdAppRegistry.hex(key))
                .put("identity", identity)
                .put("files", files)
                .put("install_preconditions", preconditions)
                .put("emitted_context", emitted)
                .put("target_acceptance", "verified-header")
                .put("built_on_device", true)
                .put("generator", "saildroid-installer");
        Files.write(new File(cache, "saidroid-cache-manifest.json").toPath(),
                (manifest.toString(2) + "\n").getBytes(StandardCharsets.UTF_8));
        return vdexSha;
    }

    /** Match the sorted compact identity used by the cache tooling. */
    private static String canonicalJson(Object value) throws Exception {
        if (value instanceof JSONObject) {
            JSONObject object = (JSONObject) value;
            TreeSet<String> names = new TreeSet<String>();
            object.keys().forEachRemaining(names::add);
            List<String> elements = new ArrayList<String>();
            for (String name : names) {
                elements.add(canonicalJson(name) + ":" + canonicalJson(object.get(name)));
            }
            return "{" + String.join(",", elements) + "}";
        }
        if (value instanceof JSONArray) {
            JSONArray array = (JSONArray) value;
            List<String> elements = new ArrayList<String>();
            for (int i = 0; i < array.length(); i++) elements.add(canonicalJson(array.get(i)));
            return "[" + String.join(",", elements) + "]";
        }
        return value instanceof String ? JSONObject.quote((String) value).replace("\\/", "/") : value.toString();
    }
}

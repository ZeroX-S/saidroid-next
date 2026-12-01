package org.saildroid.manager;

import android.content.pm.ApplicationInfo;
import android.content.pm.PackageParser;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.TreeSet;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/** Build a local ART cache before publishing a new installed APK version. */
final class InstallAot {
    private static final long MIB = 1024L * 1024L;
    private static final long SPEED_DEX_LIMIT = 12 * MIB;
    private static final long MIN_AVAILABLE = 192 * MIB;
    private static final String STABLE_RUNTIME = "/home/art/current";

    private InstallAot() {}

    static JSONObject build(PackageParser.Package pkg, File version, JSONObject record,
                            SdAppRegistry.Progress progress) throws Exception {
        File scratch = null;
        Process child = null;
        try {
            File apk = new File(version, "base.apk").getCanonicalFile();
            long dexSize = dexBytes(apk);
            if (dexSize == 0) return outcome(pkg.packageName, "skipped", "no-dex");
            if (version.getUsableSpace() < Math.max(350 * MIB, 4 * dexSize)) {
                return outcome(pkg.packageName, "skipped", "storage");
            }

            File root = new File(System.getenv("ANDROID_ROOT")).getCanonicalFile();
            File compiler = new File(root, "compiler/bin/dex2oat").getCanonicalFile();
            runtimeRelative(root, compiler);
            if (!compiler.isFile() || !compiler.canExecute()) {
                return outcome(pkg.packageName, "skipped", "compiler-unavailable");
            }
            JSONObject runtime = readJson(runtimeFile(root, "runtime.json"));
            JSONObject image = runtime.optJSONObject("boot_image");
            if (runtime.getInt("api") != 28 || image == null) {
                return outcome(pkg.packageName, "skipped", "boot-image-unavailable");
            }
            // dex2oat receives the logical boot image name and selects its arm64 sibling.
            File bootImage = new File(root, image.getString("path"));
            runtimeRelative(root, bootImage.getCanonicalFile());
            File bootImageDirectory = new File(bootImage.getParentFile(), "arm64").getCanonicalFile();
            File installedBootImage = new File(bootImageDirectory, bootImage.getName()).getCanonicalFile();
            File installedImage = runtimeFile(root, runtimeRelative(root, installedBootImage));
            List<String> bootOrder = strings(runtime.getJSONArray("boot_jars"));
            JSONObject hidden = runtime.optJSONObject("hidden_api");
            if (hidden != null && hidden.optBoolean("platform_runtime_boot") &&
                    !bootOrder.contains("lib/runtime.jar")) {
                bootOrder.add("lib/runtime.jar");
            }

            long memory = availableMemory();
            long dexMiB = (dexSize + MIB - 1) / MIB;
            long reserve = 224 * MIB + Math.min(256 * MIB, dexSize * 2);
            // Small APKs can compile within a smaller heap while other apps stay resident.
            int speedHeapMb = (int)Math.min(256, Math.max(96, 64 + 12 * dexMiB));
            int quickenHeapMb = (int)Math.min(384, Math.max(96, 64 + 3 * dexMiB));
            boolean speed = dexSize < SPEED_DEX_LIMIT && memory >= reserve + speedHeapMb * MIB;
            int heapMb = speed ? speedHeapMb : quickenHeapMb;
            if (memory < reserve + heapMb * MIB) {
                return outcome(pkg.packageName, "skipped", "memory");
            }
            String filter = speed ? "speed" : "quicken";

            List<String> boot = new ArrayList<>();
            List<String> locations = new ArrayList<>();
            for (String name : bootOrder) {
                boot.add(runtimeFile(root, name).getPath());
                locations.add(STABLE_RUNTIME + "/" + name);
            }

            ApplicationInfo app = new ApplicationInfo(pkg.applicationInfo);
            app.sharedLibraryFiles = null;
            // Use exactly the library ordering used by the runtime's app class loader.
            Class.forName("SdSharedLibraries").getMethod("apply", ApplicationInfo.class, PackageParser.Package.class)
                    .invoke(null, app, pkg);
            String[] libraries = app.sharedLibraryFiles == null ? new String[0] : app.sharedLibraryFiles;
            JSONArray libraryInfo = new JSONArray();
            List<String> libraryPaths = new ArrayList<>();
            JSONObject sealedInputs = readJson(runtimeFile(root, "share/packaging/activation-manifest.json"))
                    .getJSONObject("files");
            for (String path : libraries) {
                File lib = new File(path).getCanonicalFile();
                String relative = runtimeRelative(root, lib);
                libraryPaths.add(lib.getPath());
                JSONArray dex = new JSONArray();
                try (ZipFile zip = new ZipFile(lib)) {
                    for (ZipEntry entry : java.util.Collections.list(zip.entries())) {
                        if (entry.getName().endsWith(".dex")) {
                            dex.put(new JSONObject().put("name", entry.getName())
                                    .put("bytes", entry.getSize()).put("crc32", entry.getCrc()));
                        }
                    }
                }
                if (dex.length() == 0) throw new IOException("Shared library has no DEX");
                libraryInfo.put(new JSONObject().put("relative", relative).put("stored_path", lib.getPath())
                        .put("sha256", inputHash(sealedInputs, relative)).put("bytes", lib.length()).put("dex", dex));
            }
            String context = "PCL[" + String.join(":", libraryPaths) + "]";
            scratch = Files.createTempDirectory(version.toPath(), ".install-aot-").toFile();
            File data = new File(scratch, "data");
            File cache = new File(scratch, "arm64");
            if (!data.mkdir() || !cache.mkdir()) throw new IOException("Could not create compiler directories");
            File odex = new File(cache, "base.odex");
            File vdex = new File(cache, "base.vdex");
            File log = new File(scratch, "compiler.log");

            List<String> command = new ArrayList<>();
            if (new File("/usr/bin/nice").canExecute()) {
                command.addAll(Arrays.asList("/usr/bin/nice", "-n", "12"));
            }
            command.addAll(Arrays.asList(compiler.getPath(),
                    "--host", "--instruction-set=arm64", "--compiler-filter=" + filter, "-j1",
                    "--runtime-arg", "-Xmx" + heapMb + "m", "--boot-image=" + bootImage.getPath(),
                    "--runtime-arg", "-Xbootclasspath:" + String.join(":", boot),
                    "--runtime-arg", "-Xbootclasspath-locations:" + String.join(":", locations),
                    "--dex-file=" + apk.getPath(), "--dex-location=" + apk.getPath(),
                    "--oat-file=" + odex.getPath(), "--class-loader-context=" + context,
                    "--stored-class-loader-context=" + context));
            if (record.optBoolean("debuggable")) command.add("--debuggable");
            ProcessBuilder builder = new ProcessBuilder(command).redirectErrorStream(true).redirectOutput(log);
            Map<String, String> env = builder.environment();
            env.clear();
            env.put("PATH", "/usr/bin:/bin");
            env.put("ANDROID_ROOT", root.getPath());
            env.put("ANDROID_DATA", data.getPath());
            env.put("SD_BUILD_PROP", runtimeFile(root, "build.prop").getPath());

            progress.update(speed ? "正在在本机预编译应用…" : "正在生成本机启动缓存…");
            long started = System.nanoTime();
            child = builder.start();
            long deadline = started + TimeUnit.MINUTES.toNanos(3);
            while (!child.waitFor(1, TimeUnit.SECONDS)) {
                if (availableMemory() < MIN_AVAILABLE) return outcome(pkg.packageName, "skipped", "memory-pressure");
                if (log.length() > 2 * MIB) return outcome(pkg.packageName, "failed", "compiler-log-limit");
                if (System.nanoTime() >= deadline) return outcome(pkg.packageName, "skipped", "timeout");
            }
            if (child.exitValue() != 0) {
                System.err.println("INSTALLER_AOT_COMPILER=failed|package=" + pkg.packageName
                        + "|exit=" + child.exitValue());
                return outcome(pkg.packageName, "failed", "compiler");
            }

            String emitted = verifyCache(odex, vdex, context, libraryInfo);
            writeManifest(cache, root, installedImage, bootOrder, locations, sealedInputs, libraryInfo,
                    context, emitted, filter, apk, record);
            for (File entry : new File[]{odex, vdex, new File(cache, "saidroid-cache-manifest.json")}) {
                try (RandomAccessFile output = new RandomAccessFile(entry, "rw")) {
                    output.getFD().sync();
                }
            }

            File oat = new File(version, "oat");
            if (!oat.mkdir()) throw new IOException("Unexpected installed OAT directory");
            Files.move(cache.toPath(), new File(oat, "arm64").toPath(), StandardCopyOption.ATOMIC_MOVE);
            long elapsed = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - started);
            System.err.println("INSTALLER_AOT=ready|package=" + pkg.packageName + "|isa=arm64|filter="
                    + filter + "|elapsed_ms=" + elapsed + "|heap_mb=" + heapMb + "|compiler=on-device");
            return new JSONObject().put("status", "ready").put("filter", filter).put("elapsedMs", elapsed);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            return outcome(pkg.packageName, "skipped", "interrupted");
        } catch (Exception | LinkageError failure) {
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

    private static JSONObject outcome(String pkg, String status, String reason) throws Exception {
        System.err.println("INSTALLER_AOT=" + status + "|package=" + pkg + "|reason=" + reason);
        return new JSONObject().put("status", status).put("reason", reason);
    }

    private static long dexBytes(File apk) throws IOException {
        long bytes = 0;
        try (ZipFile zip = new ZipFile(apk)) {
            for (ZipEntry entry : java.util.Collections.list(zip.entries())) {
                if (entry.getName().matches("classes[0-9]*\\.dex")) bytes = Math.addExact(bytes, entry.getSize());
            }
        }
        return bytes;
    }

    private static long availableMemory() throws IOException {
        try (java.io.BufferedReader input = Files.newBufferedReader(new File("/proc/meminfo").toPath(), StandardCharsets.US_ASCII)) {
            String line;
            while ((line = input.readLine()) != null) {
                if (line.startsWith("MemAvailable:")) return Long.parseLong(line.substring(13).trim().split("\\s+")[0]) * 1024L;
            }
        }
        throw new IOException("Available memory is unknown");
    }

    private static File runtimeFile(File root, String name) throws IOException {
        File file = new File(root, name).getCanonicalFile();
        runtimeRelative(root, file);
        if (!file.isFile()) throw new IOException("Runtime input missing");
        return file;
    }

    private static String runtimeRelative(File root, File file) throws IOException {
        if (!file.toPath().startsWith(root.toPath()) || file.equals(root)) throw new IOException("Runtime input escaped");
        return root.toPath().relativize(file.toPath()).toString();
    }

    private static JSONObject readJson(File file) throws Exception {
        return new JSONObject(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8));
    }

    private static List<String> strings(JSONArray input) throws Exception {
        List<String> entries = new ArrayList<>();
        for (int index = 0; index < input.length(); index++) entries.add(input.getString(index));
        return entries;
    }

    private static byte[] header(File file, int maxBytes) throws IOException {
        try (RandomAccessFile input = new RandomAccessFile(file, "r")) {
            byte[] bytes = new byte[(int)Math.min(input.length(), maxBytes)];
            input.readFully(bytes);
            return bytes;
        }
    }

    private static String verifyCache(File odex, File vdex, String context, JSONArray libraries) throws Exception {
        String bytes = new String(header(odex, 1024 * 1024), StandardCharsets.ISO_8859_1);
        if ((!bytes.startsWith("\177ELF") && !bytes.startsWith("oat\n")) ||
                !new String(header(vdex, 4), StandardCharsets.US_ASCII).equals("vdex")) {
            throw new IOException("Compiler did not create an ODEX/VDEX pair");
        }
        String key = "\0classpath\0";
        int start = bytes.indexOf(key);
        if (start < 0 || bytes.indexOf(key, start + key.length()) >= 0) throw new IOException("OAT classpath missing");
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
            if (dex.length() == 1 &&
                    !emitted.contains(library.getString("stored_path") + "*" + dex.getJSONObject(0).getLong("crc32"))) {
                throw new IOException("OAT shared library checksum differs");
            }
        }
        return emitted;
    }

    private static String inputHash(JSONObject inputs, String file) throws Exception {
        return inputs.getJSONObject(file).getString("sha256");
    }

    private static void writeManifest(File cache, File root, File bootImage, List<String> bootOrder,
            List<String> locations, JSONObject inputs, JSONArray libraries, String context, String emitted,
            String filter, File apk, JSONObject record) throws Exception {
        JSONObject hashes = new JSONObject();
        for (String input : bootOrder) hashes.put(input, inputHash(inputs, input));
        String runtimeHash = inputHash(inputs, "lib/runtime.jar");
        hashes.put("lib/runtime.jar", runtimeHash);
        File[] images = bootImage.getCanonicalFile().getParentFile().listFiles();
        if (images == null) throw new IOException("Boot image files are unavailable");
        for (File image : images) {
            if (image.isFile() && image.getName().matches(".*\\.(art|oat|vdex)")) {
                String relative = runtimeRelative(root, image.getCanonicalFile());
                hashes.put(relative, inputHash(inputs, relative));
            }
        }
        String packageName = record.getString("package");
        String apkHash = record.getString("apkSha256");
        JSONObject identity = new JSONObject().put("schema", "saildroid-app-aot-key-v1")
                .put("package", packageName).put("apk_sha256", apkHash).put("dex_location", apk.getPath())
                .put("boot_order", new JSONArray(bootOrder)).put("logical_boot_locations", new JSONArray(locations))
                .put("inputs", hashes).put("compiler_sha256", inputHash(inputs, "compiler/libexec/dex2oat"))
                .put("isa", "arm64").put("compiler_filter", filter).put("class_loader_context", context)
                .put("shared_libraries", libraries).put("debuggable", record.optBoolean("debuggable"));
        byte[] key = MessageDigest.getInstance("SHA-256").digest(canonicalJson(identity).getBytes(StandardCharsets.UTF_8));
        JSONObject files = new JSONObject();
        for (String name : Arrays.asList("base.odex", "base.vdex")) {
            File path = new File(cache, name);
            files.put(name, new JSONObject().put("bytes", path.length()).put("sha256", SdAppRegistry.sha(path)));
        }
        JSONObject preconditions = new JSONObject().put("package", packageName).put("apk", apk.getPath())
                .put("signers", record.getJSONArray("signers")).put("apk_sha256", apkHash)
                .put("runtime_sha256", runtimeHash).put("runtime_inputs", hashes)
                .put("shared_library_context", context).put("shared_libraries", libraries);
        JSONObject manifest = new JSONObject().put("schema", "saidroid-app-aot-cache-v2")
                .put("cache_key", SdAppRegistry.hex(key)).put("identity", identity).put("files", files)
                .put("install_preconditions", preconditions).put("emitted_context", emitted)
                .put("target_acceptance", "verified-header").put("built_on_device", true);
        Files.write(new File(cache, "saidroid-cache-manifest.json").toPath(),
                (manifest.toString(2) + "\n").getBytes(StandardCharsets.UTF_8));
    }

    /** Match the sorted compact identity used by the cache tooling. */
    private static String canonicalJson(Object value) throws Exception {
        if (value instanceof JSONObject) {
            JSONObject object = (JSONObject)value;
            TreeSet<String> names = new TreeSet<>();
            object.keys().forEachRemaining(names::add);
            List<String> elements = new ArrayList<>();
            for (String name : names) elements.add(canonicalJson(name) + ":" + canonicalJson(object.get(name)));
            return "{" + String.join(",", elements) + "}";
        }
        if (value instanceof JSONArray) {
            JSONArray array = (JSONArray)value;
            List<String> elements = new ArrayList<>();
            for (int i = 0; i < array.length(); i++) elements.add(canonicalJson(array.get(i)));
            return "[" + String.join(",", elements) + "]";
        }
        return value instanceof String ? JSONObject.quote((String)value).replace("\\/", "/") : value.toString();
    }
}

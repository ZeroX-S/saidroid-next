import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.system.StructStatVfs;
import android.system.StructUtsname;
import java.io.ByteArrayOutputStream;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/** Run on the packaged ART boot class path, with Bionic as the reference. */
public final class JavacoreViews {
    private static native String nativeContents(String path);
    private static native long[] nativeMetadata(String path, boolean noFollow);
    private static native String fdPath(FileDescriptor fd, String expected);

    private static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError(label);
    }

    private static String read(String path, boolean stream) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        if (stream) {
            try (FileInputStream in = new FileInputStream(path)) {
                for (int n; (n = in.read(buf)) > 0;) out.write(buf, 0, n);
            }
        } else {
            FileDescriptor fd = Os.open(path, OsConstants.O_RDONLY | OsConstants.O_CLOEXEC, 0);
            try {
                for (int n; (n = Os.read(fd, buf, 0, buf.length)) > 0;) out.write(buf, 0, n);
            } finally {
                Os.close(fd);
            }
        }
        return new String(out.toByteArray(), StandardCharsets.UTF_8);
    }

    private static void verify(String path, boolean snapshot) throws Exception {
        String expected = nativeContents(path);
        check(!expected.isEmpty() && !expected.contains("host-only"), "native fixture " + path);
        check(expected.equals(read(path, true)), "FileInputStream " + path);
        check(expected.equals(read(path, false)), "Os.open " + path);
        check(Os.access(path, OsConstants.R_OK), "Os.access " + path);
        for (boolean noFollow : new boolean[] {false, true}) {
            StructStat st = noFollow ? Os.lstat(path) : Os.stat(path);
            long[] actual = {st.st_dev, st.st_ino, st.st_size, st.st_mode};
            check(Arrays.equals(actual, nativeMetadata(path, noFollow)), "stat/lstat " + path);
        }
        if (snapshot) {
            try (FileInputStream in = new FileInputStream(path)) {
                check(path.equals(Os.readlink(fdPath(in.getFD(), path))), "fd readlink " + path);
            }
        }
    }

    private static String capacity(String path) throws Exception {
        try {
            StructStatVfs fs = Os.statvfs(path);
            return fs.f_blocks + "/" + fs.f_bsize;
        } catch (ErrnoException e) {
            return "error " + e.errno;
        }
    }

    static void run(boolean guest, boolean sanitized, String release, String version, String node)
            throws Exception {
        check(System.getenv("LD_LIBRARY_PATH") == null && System.getenv("LD_PRELOAD") == null &&
                System.getenv("BIONIC_TRANSLATION_CONFIG_DIR") != null, "ART loader environment");
        String locale = System.getenv("TEST_LOCALE");
        check(java.util.Locale.getDefault().toString().equals(locale),
                "Locale.getDefault " + java.util.Locale.getDefault() + " expected " + locale);
        check(locale.equals(System.getProperty("user.language") + "_" + System.getProperty("user.region")),
                "locale system properties");
        // Read the original cached value before loading the bridge or binding an app.
        check(release.equals(System.getProperty("os.version")), "System.os.version at VM startup");
        StructUtsname u = Os.uname();
        check(release.equals(u.release) && version.equals(u.version) && node.equals(u.nodename),
                "Os.uname vs bionic_uname");
        String mounts = "/proc/self/mounts";
        check(read(mounts, true).contains("host-only"), "framework paths before binding");
        System.load(System.getProperty("saidroid.bridge.library"));
        Method install = Class.forName("SdRuntime").getDeclaredMethod("installJavaPathSandbox");
        install.setAccessible(true);
        java.lang.reflect.Field os = Class.forName("libcore.io.Libcore").getField("os");
        Object original = os.get(null);
        String[] unchanged = {"/", "/system", "/proc", "/data", "/data/data", "/sdcard"};
        String[] before = new String[unchanged.length];
        for (int i = 0; i < before.length; ++i) before[i] = capacity(unchanged[i]);
        install.invoke(null);
        String[] rootFiles = new java.io.File("list-root").list();
        check(guest ? Arrays.equals(rootFiles, new String[]{"visible"}) : rootFiles.length == 3,
                "guest File.list " + Arrays.toString(rootFiles));
        check(new java.io.File("app-files").list().length == 3, "app File.list");
        for (int i = 0; i < (guest ? 3 : before.length); ++i)
            check(before[i].equals(capacity(unchanged[i])), "unchanged statvfs " + unchanged[i]);
        check((os.get(null) != original) == guest, "Java path sandbox role");
        String jar = System.getProperty("test.boot.jar");
        try (FileInputStream in = new FileInputStream(jar)) {
            check(in.read() >= 0, "boot jar after binding");
        }
        if (!guest) {
            check(read(mounts, true).contains("host-only"), "exempt role");
            return;
        }
        String data = capacity(System.getenv("ANDROID_DATA"));
        String shared = capacity(System.getenv("EXTERNAL_STORAGE"));
        check(!data.startsWith("error") && !shared.startsWith("error") && !data.equals(shared),
                "distinct storage fixtures");
        for (String path : new String[]{"/data", "/data/data", "/data/user", "/data/user/0",
                "/data/app", "/data/media", "/data/media/0", "/data/data/fixture"}) {
            check(data.equals(capacity(path)) && data.equals(capacity(path + "/")), "statvfs " + path);
        }
        for (String path : new String[]{"/sdcard", "/storage/emulated", "/storage/emulated/0"})
            check(shared.equals(capacity(path)) && shared.equals(capacity(path + "/")), "statvfs " + path);
        for (String path : new String[]{"/data/data/other", "/data/user/0/other", "/proc/cmdline"})
            check(capacity(path).equals("error " + OsConstants.EACCES), "statvfs denied " + path);
        for (String path : new String[] {"/proc/self/maps", "/proc/self/smaps", mounts,
                "/proc/self/mountinfo", "/proc/self/cgroup", "/proc/misc", "/proc/cpuinfo",
                "/system/build.prop", "/vendor/build.prop"}) {
            verify(path, true);
        }
        check(read("/proc/cpuinfo", false).contains("Fixture Machine"), "CPU augmentation");
        check(!read("/proc/misc", false).contains("kvm"), "misc filtering");
        String cgroups = read("/proc/self/cgroup", false);
        java.util.Set<String> controllers = new java.util.HashSet<>();
        for (String group : cgroups.split("\n")) {
            check(group.matches("[1-7]:[a-z]+(,[a-z]+)*:/"), "cgroup v1");
            for (String name : group.split(":")[1].split(","))
                check(controllers.add(name), "duplicate controller " + name);
        }
        check(controllers.size() == 8 && cgroups.contains("7:schedtune:/\n") &&
                cgroups.contains("2:cpu,cpuacct:/\n"), "cgroup membership");
        for (String path : new String[]{"/proc/self/maps", "/proc/self/smaps"}) {
            String text = read(path, true);
            check(text.contains(" /system/fonts/test.ttf\n") && text.contains(" /system/usr/icu/test.dat (deleted)\n")
                    && !text.contains("/opt/saildroid/releases/"), "component assets " + path);
            check(text.contains("6000-7000 r-xp 00000000 00:00 8\n") && !text.contains("7000-8000") &&
                    !text.contains("libsdwindow.so"), "bridge ranges " + path);
        }
        boolean modern = !System.getenv("TEST_KERNEL").startsWith("4.");
        verify("/proc/filesystems", modern);
        check(read("/proc/filesystems", true).equals(modern ? "\text4\nnodev\tproc\nnodev\tsdcardfs\n"
                : "nodev\toverlay\n\text4\nnodev\tproc\n"), "filesystem table");
        String battery = "/sys/class/power_supply/battery/temp";
        verify(battery, false);
        check(Os.stat(battery).st_ino != Os.lstat(battery).st_ino, "symlink metadata");
        check("temperature".equals(Os.readlink(battery)), "battery remap");
        for (String path : new String[] {"/proc/version", "/proc/sys/kernel/osrelease",
                "/proc/sys/kernel/version", "/proc/sys/kernel/hostname"}) {
            verify(path, sanitized);
        }
        check(read("/proc/sys/kernel/osrelease", false).trim().equals(u.release), "osrelease");
        check(read("/proc/sys/kernel/version", false).trim().equals(u.version), "version");
        check(read("/proc/sys/kernel/hostname", false).trim().equals(u.nodename), "hostname");
        String tools = !sanitized ? " (fixture)" : u.version.startsWith("#1 ") ?
                " (android-build@abfarm-0001) (Android (4691093 based on r316199) clang version 6.0.2)" : "";
        String banner = "Linux version " + u.release + tools + " " + u.version + "\n";
        check(read("/proc/version", false).equals(banner), "kernel banner");
        check(read(mounts, false).contains("proc /proc proc "), "canonical proc mount");
        String properties = read("/system/build.prop", true);
        check(properties.contains("ro.product.model=fixture"), "live property");
        check(properties.contains("ro.build.user=android-build\n") &&
              properties.contains("ro.build.host=abfarm-0001\n"), "guest property provenance");
        try {
            Os.access("/system/build.prop", OsConstants.W_OK);
            throw new AssertionError("writable build.prop");
        } catch (ErrnoException e) {
            check(e.errno == OsConstants.EACCES, "access errno");
        }
        try {
            Os.open("/proc/cmdline", OsConstants.O_RDONLY, 0);
            throw new AssertionError("denied path opened");
        } catch (ErrnoException e) {
            check(e.errno == OsConstants.EACCES, "sandbox errno");
        }
        for (String name : new String[] {"binder", "hwbinder", "vndbinder"}) {
            try (FileInputStream in = new FileInputStream("binderfs/" + name)) {
                String expected = "/dev/" + name;
                check(expected.equals(Os.readlink(fdPath(in.getFD(), expected))), "binderfs " + name);
            }
        }
    }
}

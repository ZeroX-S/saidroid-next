import android.content.ComponentName;
import android.content.pm.PackageManager;
import android.os.Process;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.channels.FileLock;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.Objects;
import java.util.Properties;

/** Persistent own-package component enabled state shared across app processes. */
public final class SdComponentState {
    private static final Object LOCK = new Object();
    private static String cachedDataRoot;
    private static Object cachedFileKey;
    private static long cachedMtimeNanos = -1L;
    private static long cachedSize = -1L;
    private static Map<String, Integer> cachedStates = Collections.emptyMap();

    private SdComponentState() {}

    private static Path stateDir() {
        return new File(SdApkPackage.DATA, ".saildroid").toPath();
    }

    private static Path stateFile() {
        return stateDir().resolve("component-state");
    }

    private static Path lockFile() {
        return stateDir().resolve("component-state.lock");
    }

    private static boolean validState(int state) {
        return state == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT
                || state == PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                || state == PackageManager.COMPONENT_ENABLED_STATE_DISABLED
                || state == PackageManager.COMPONENT_ENABLED_STATE_DISABLED_USER
                || state == PackageManager.COMPONENT_ENABLED_STATE_DISABLED_UNTIL_USED;
    }

    private static Map<String, Integer> readCurrentStates() {
        synchronized (LOCK) {
            String root = SdApkPackage.DATA;
            Path path = stateFile();
            try {
                if (!Files.exists(path, LinkOption.NOFOLLOW_LINKS)) {
                    cachedDataRoot = root;
                    cachedFileKey = null;
                    cachedMtimeNanos = -1L;
                    cachedSize = -1L;
                    cachedStates = Collections.emptyMap();
                    return cachedStates;
                }
                BasicFileAttributes attrs = Files.readAttributes(path, BasicFileAttributes.class, LinkOption.NOFOLLOW_LINKS);
                if (!attrs.isRegularFile()) {
                    throw new SecurityException("Component state file is not a regular file");
                }
                long mtime = attrs.lastModifiedTime().to(java.util.concurrent.TimeUnit.NANOSECONDS);
                long size = attrs.size();
                Object key = attrs.fileKey();
                if (Objects.equals(root, cachedDataRoot)
                        && mtime == cachedMtimeNanos
                        && size == cachedSize
                        && Objects.equals(key, cachedFileKey)) {
                    return cachedStates;
                }
                Properties props = new Properties();
                try (FileInputStream in = new FileInputStream(path.toFile())) {
                    props.load(in);
                }
                HashMap<String, Integer> parsed = new HashMap<String, Integer>();
                for (String name : props.stringPropertyNames()) {
                    try {
                        int val = Integer.parseInt(props.getProperty(name).trim());
                        if (validState(val) && val != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                            parsed.put(name, val);
                        }
                    } catch (NumberFormatException ignored) {}
                }
                cachedDataRoot = root;
                cachedFileKey = key;
                cachedMtimeNanos = mtime;
                cachedSize = size;
                cachedStates = Collections.unmodifiableMap(parsed);
                return cachedStates;
            } catch (IOException failure) {
                throw new IllegalStateException("Cannot read persisted component state", failure);
            }
        }
    }

    public static boolean enabled(ComponentName component, boolean manifestEnabled) {
        if (component == null || !SdApkPackage.NAME.equals(component.getPackageName())) {
            return manifestEnabled;
        }
        return applyOverride(readCurrentStates().get(component.getClassName()), manifestEnabled);
    }

    /** One immutable view of local overrides, taken when a query first needs it. */
    static final class Snapshot {
        private Map<String, Integer> states;

        boolean enabled(String className, boolean manifestEnabled) {
            if (states == null) states = readCurrentStates();
            return applyOverride(states.get(className), manifestEnabled);
        }
    }

    private static boolean applyOverride(Integer override, boolean manifestEnabled) {
        if (override == null || override == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
            return manifestEnabled;
        }
        return override == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
    }

    public static int get(ComponentName component, int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user component state unavailable");
        }
        if (component == null) throw new IllegalArgumentException("ComponentName is required");
        if (!SdApkPackage.NAME.equals(component.getPackageName())) {
            // AOSP PackageManagerService.getComponentEnabledSetting allows read queries
            // across packages and returns COMPONENT_ENABLED_STATE_DEFAULT when no override
            // exists; only setComponentEnabledSetting enforces own-package ownership.
            System.err.println("SDPACKAGE=component_state|package=" + component.getPackageName()
                    + "|class=" + component.getClassName() + "|state=0|foreign=true");
            return PackageManager.COMPONENT_ENABLED_STATE_DEFAULT;
        }
        // AOSP Settings.getComponentEnabledSettingLPr returns the persisted override if any,
        // otherwise COMPONENT_ENABLED_STATE_DEFAULT (including for undeclared/legacy component
        // names such as CoolApk probing its removed com.coolapk.market.service.DownloadService).
        // Only set() requires the component to be declared in the manifest.
        Integer stored = readCurrentStates().get(component.getClassName());
        int result = stored == null ? PackageManager.COMPONENT_ENABLED_STATE_DEFAULT : stored;
        System.err.println("SDPACKAGE=component_state|class=" + component.getClassName() + "|state=" + result);
        return result;
    }

    public static void set(ComponentName component, int newState, int flags, int userId) {
        if (userId != Process.myUid() / 100000) {
            throw new SecurityException("Cross-user component state modification unavailable");
        }
        if (component == null) throw new IllegalArgumentException("ComponentName is required");
        if (!SdApkPackage.NAME.equals(component.getPackageName())) {
            throw new SecurityException("Cannot change component state outside own package: " + component);
        }
        if (!validState(newState)) {
            throw new IllegalArgumentException("Invalid component enabled state: " + newState);
        }
        if ((flags & ~PackageManager.DONT_KILL_APP) != 0) {
            throw new IllegalArgumentException("Unsupported component enabled flags: " + flags);
        }
        if (!SdApkPackage.hasDeclaredComponent(component)) {
            throw new IllegalArgumentException("Component class " + component.getClassName() + " does not exist in " + SdApkPackage.NAME);
        }
        synchronized (LOCK) {
            Path dir = stateDir();
            try {
                if (Files.isSymbolicLink(dir)) throw new SecurityException("Component state directory is a symbolic link");
                Files.createDirectories(dir);
                Path lockPath = lockFile();
                if (Files.isSymbolicLink(lockPath)) throw new SecurityException("Component state lock is a symbolic link");
                Path dst = stateFile();
                if (Files.isSymbolicLink(dst)) throw new SecurityException("Component state file is a symbolic link");
                Path tmp = null;
                try (FileOutputStream lockOut = new FileOutputStream(lockPath.toFile(), true);
                     FileLock held = lockOut.getChannel().lock()) {
                    Properties props = new Properties();
                    if (Files.exists(dst, LinkOption.NOFOLLOW_LINKS)) {
                        try (FileInputStream in = new FileInputStream(dst.toFile())) {
                            props.load(in);
                        }
                    }
                    if (newState == PackageManager.COMPONENT_ENABLED_STATE_DEFAULT) {
                        props.remove(component.getClassName());
                    } else {
                        props.setProperty(component.getClassName(), Integer.toString(newState));
                    }
                    tmp = Files.createTempFile(dir, ".component-state-", ".tmp");
                    try (FileOutputStream out = new FileOutputStream(tmp.toFile())) {
                        props.store(out, "SailDroid per-package component enabled state");
                        out.getFD().sync();
                    }
                    try {
                        Files.move(tmp, dst, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                    } catch (IOException fallback) {
                        Files.move(tmp, dst, StandardCopyOption.REPLACE_EXISTING);
                    }
                    cachedFileKey = null;
                    cachedMtimeNanos = -1L;
                    cachedSize = -1L;
                } finally {
                    if (tmp != null) {
                        try { Files.deleteIfExists(tmp); } catch (IOException ignored) {}
                    }
                }
            } catch (IOException failure) {
                throw new IllegalStateException("Cannot persist component enabled state", failure);
            }
        }
        System.err.println("SDPACKAGE=component_state_set|class=" + component.getClassName()
                + "|state=" + newState + "|flags=" + flags);
    }
}

import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.pm.ProviderInfo;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermission;
import java.security.SecureRandom;
import java.util.EnumSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * Read-only ContentProvider exposing host/Android clipboard media via unguessable
 * single-session UUID tokens (content://org.saildroid.clipboard/item/<token>).
 *
 * Security invariants:
 * - Only allowlisted image MIME types (image/png, image/jpeg, image/webp) are exposed.
 * - Backing files must reside canonically inside $XDG_RUNTIME_DIR/saildroid/clip/
 *   (or the configured test root), mode 0600, with symlinks rejected.
 * - Rolling retention keeps at most 4 recent entries and unlinks evicted files.
 * - openFile() allows read-only ("r") access only; expired/unknown tokens fail closed.
 */
public final class SdClipboardProvider extends ContentProvider {
    public static final String AUTHORITY = "org.saildroid.clipboard";
    static final int MAX_RETAINED_ITEMS = 4;
    static final int DEFAULT_MAX_MEDIA_BYTES = 16 * 1024 * 1024;
    private static final String[] DEFAULT_COLUMNS = new String[] {
        OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE, "mime_type"
    };
    private static final SecureRandom RNG = new SecureRandom();
    private static final Object LOCK = new Object();
    private static final LinkedHashMap<String, Entry> ENTRIES = new LinkedHashMap<String, Entry>();
    private static volatile File baseDirOverride;

    static final class Entry {
        final String token;
        final File canonicalFile;
        final String mime;
        final long size;

        Entry(String token, File canonicalFile, String mime, long size) {
            this.token = token;
            this.canonicalFile = canonicalFile;
            this.mime = mime;
            this.size = size;
        }
    }

    public static int maxMediaBytes() {
        String env = System.getenv("SAILDROID_MAX_CLIP_MEDIA_BYTES");
        if (env != null && !env.isEmpty()) {
            try {
                long parsed = Long.parseLong(env.trim());
                if (parsed >= 65536L && parsed <= 64L * 1024L * 1024L) {
                    return (int) parsed;
                }
            } catch (NumberFormatException ignored) {
            }
        }
        return DEFAULT_MAX_MEDIA_BYTES;
    }

    public static String normalizeImageMime(String raw) {
        if (raw == null) return null;
        String lower = raw.trim().toLowerCase(Locale.US);
        int semi = lower.indexOf(';');
        if (semi >= 0) lower = lower.substring(0, semi).trim();
        if ("image/png".equals(lower)) return "image/png";
        if ("image/jpeg".equals(lower) || "image/jpg".equals(lower)) return "image/jpeg";
        if ("image/webp".equals(lower)) return "image/webp";
        return null;
    }

    public static String extensionForMime(String mime) {
        String norm = normalizeImageMime(mime);
        if ("image/png".equals(norm)) return ".png";
        if ("image/jpeg".equals(norm)) return ".jpg";
        if ("image/webp".equals(norm)) return ".webp";
        return null;
    }

    public static String inferImageMimeFromUri(Uri uri) {
        if (uri == null) return null;
        String path = uri.getPath();
        if (path == null) return null;
        String lower = path.toLowerCase(Locale.US);
        if (lower.endsWith(".png")) return "image/png";
        if (lower.endsWith(".jpg") || lower.endsWith(".jpeg")) return "image/jpeg";
        if (lower.endsWith(".webp")) return "image/webp";
        return null;
    }

    static void setBaseDirForTesting(File dir) {
        synchronized (LOCK) {
            clearAllLocked();
            baseDirOverride = dir;
        }
    }

    public static File clipDirectory() throws IOException {
        File override = baseDirOverride;
        File dir;
        if (override != null) {
            dir = override;
        } else {
            String xdg = System.getenv("XDG_RUNTIME_DIR");
            if (xdg != null && xdg.startsWith("/")) {
                dir = new File(new File(xdg, "saildroid"), "clip");
            } else {
                String data = SdApkPackage.DATA;
                if (data != null && !data.isEmpty()) {
                    dir = new File(new File(data, "cache"), "clip");
                } else {
                    dir = new File(System.getProperty("java.io.tmpdir", "/tmp"), "saildroid-clip");
                }
            }
        }
        if (!dir.exists() && !dir.mkdirs() && !dir.isDirectory()) {
            throw new IOException("Cannot create clipboard media directory: " + dir);
        }
        setPosixPermissionsQuiet(dir.toPath(), EnumSet.of(
                PosixFilePermission.OWNER_READ,
                PosixFilePermission.OWNER_WRITE,
                PosixFilePermission.OWNER_EXECUTE));
        return dir.getCanonicalFile();
    }

    private static void setPosixPermissionsQuiet(Path path, Set<PosixFilePermission> perms) {
        try {
            Files.setPosixFilePermissions(path, perms);
        } catch (Throwable ignored) {
        }
    }

    private static String generateToken() {
        byte[] raw = new byte[16];
        RNG.nextBytes(raw);
        StringBuilder sb = new StringBuilder(32);
        for (byte b : raw) {
            sb.append(Character.forDigit((b >> 4) & 0xF, 16));
            sb.append(Character.forDigit(b & 0xF, 16));
        }
        return sb.toString();
    }

    private static void evictOverflowLocked() {
        while (ENTRIES.size() > MAX_RETAINED_ITEMS) {
            Iterator<Map.Entry<String, Entry>> it = ENTRIES.entrySet().iterator();
            if (!it.hasNext()) break;
            Entry oldest = it.next().getValue();
            it.remove();
            try {
                oldest.canonicalFile.delete();
            } catch (Throwable ignored) {
            }
        }
    }

    private static void clearAllLocked() {
        for (Entry e : ENTRIES.values()) {
            try {
                e.canonicalFile.delete();
            } catch (Throwable ignored) {
            }
        }
        ENTRIES.clear();
    }

    public static void clearAll() {
        synchronized (LOCK) {
            clearAllLocked();
        }
    }

    public static Uri uriForToken(String token) {
        return new Uri.Builder()
                .scheme("content")
                .authority(AUTHORITY)
                .appendPath("item")
                .appendPath(token)
                .build();
    }

    public static Uri registerFile(File file, String rawMime) throws IOException {
        String mime = normalizeImageMime(rawMime);
        if (mime == null) {
            throw new IllegalArgumentException("Unsupported clipboard image MIME: " + rawMime);
        }
        if (file == null || !file.exists() || !file.isFile()) {
            throw new FileNotFoundException("Clipboard media file missing");
        }
        if (Files.isSymbolicLink(file.toPath())) {
            throw new SecurityException("Clipboard media symlink rejected");
        }
        File root = clipDirectory();
        File canon = file.getCanonicalFile();
        Path rootPath = root.toPath();
        Path canonPath = canon.toPath();
        if (!canonPath.startsWith(rootPath) || canonPath.equals(rootPath)) {
            throw new SecurityException("Clipboard media path escapes clip directory");
        }
        long len = canon.length();
        int maxBytes = maxMediaBytes();
        if (len <= 0L || len > maxBytes) {
            throw new IllegalArgumentException("Clipboard media size out of bounds: " + len);
        }
        setPosixPermissionsQuiet(canonPath, EnumSet.of(
                PosixFilePermission.OWNER_READ,
                PosixFilePermission.OWNER_WRITE));

        String token = generateToken();
        synchronized (LOCK) {
            ENTRIES.put(token, new Entry(token, canon, mime, len));
            evictOverflowLocked();
        }
        return uriForToken(token);
    }

    public static Uri registerBytes(byte[] bytes, String rawMime) throws IOException {
        String mime = normalizeImageMime(rawMime);
        String ext = extensionForMime(mime);
        if (mime == null || ext == null) {
            throw new IllegalArgumentException("Unsupported clipboard image MIME: " + rawMime);
        }
        int maxBytes = maxMediaBytes();
        if (bytes == null || bytes.length == 0 || bytes.length > maxBytes) {
            throw new IllegalArgumentException("Clipboard media size out of bounds: "
                    + (bytes == null ? 0 : bytes.length));
        }
        File root = clipDirectory();
        String token = generateToken();
        File target = new File(root, token + ext);
        if (!target.createNewFile()) {
            throw new IOException("Clipboard media file collision");
        }
        setPosixPermissionsQuiet(target.toPath(), EnumSet.of(
                PosixFilePermission.OWNER_READ,
                PosixFilePermission.OWNER_WRITE));
        try (FileOutputStream fos = new FileOutputStream(target)) {
            fos.write(bytes);
            fos.flush();
        } catch (IOException failure) {
            target.delete();
            throw failure;
        }
        File canon = target.getCanonicalFile();
        synchronized (LOCK) {
            ENTRIES.put(token, new Entry(token, canon, mime, bytes.length));
            evictOverflowLocked();
        }
        return uriForToken(token);
    }

    static Entry lookup(Uri uri) throws FileNotFoundException {
        if (uri == null || !"content".equals(uri.getScheme()) || !AUTHORITY.equals(uri.getAuthority())) {
            throw new SecurityException("Invalid clipboard provider URI");
        }
        List<String> segments = uri.getPathSegments();
        if (segments == null || segments.size() != 2 || !"item".equals(segments.get(0))) {
            throw new SecurityException("Malformed clipboard item URI");
        }
        String token = segments.get(1);
        if (token == null || token.length() != 32) {
            throw new SecurityException("Invalid clipboard token format");
        }
        for (int i = 0; i < token.length(); i++) {
            char c = token.charAt(i);
            boolean hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            if (!hex) throw new SecurityException("Invalid clipboard token characters");
        }
        Entry entry;
        synchronized (LOCK) {
            entry = ENTRIES.get(token);
        }
        if (entry == null) {
            throw new FileNotFoundException("Clipboard item expired or unknown");
        }
        try {
            File root = clipDirectory();
            Path p = entry.canonicalFile.toPath();
            if (Files.isSymbolicLink(p)) {
                throw new SecurityException("Clipboard item symlink rejected");
            }
            File canon = entry.canonicalFile.getCanonicalFile();
            if (!canon.toPath().startsWith(root.toPath()) || !canon.isFile()) {
                throw new FileNotFoundException("Clipboard item backing file unavailable");
            }
        } catch (FileNotFoundException e) {
            throw e;
        } catch (SecurityException e) {
            throw e;
        } catch (IOException e) {
            throw new FileNotFoundException("Clipboard item I/O failure");
        }
        return entry;
    }

    public static ProviderInfo info() {
        ProviderInfo info = new ProviderInfo();
        info.authority = AUTHORITY;
        info.name = SdClipboardProvider.class.getName();
        info.packageName = SdApkPackage.NAME;
        info.applicationInfo = SdApkPackage.applicationInfo();
        info.exported = false;
        info.grantUriPermissions = true;
        return info;
    }

    @Override public boolean onCreate() {
        return true;
    }

    @Override public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        try {
            Entry entry = lookup(uri);
            String[] cols = projection == null ? DEFAULT_COLUMNS : projection;
            MatrixCursor cursor = new MatrixCursor(cols, 1);
            Object[] row = new Object[cols.length];
            for (int i = 0; i < cols.length; i++) {
                String col = cols[i];
                if (OpenableColumns.DISPLAY_NAME.equals(col)) {
                    row[i] = entry.canonicalFile.getName();
                } else if (OpenableColumns.SIZE.equals(col)) {
                    row[i] = entry.size;
                } else if ("mime_type".equals(col)) {
                    row[i] = entry.mime;
                }
            }
            cursor.addRow(row);
            return cursor;
        } catch (FileNotFoundException missing) {
            throw new IllegalArgumentException("Clipboard item unavailable", missing);
        }
    }

    @Override public String getType(Uri uri) {
        try {
            return lookup(uri).mime;
        } catch (FileNotFoundException | SecurityException missing) {
            return null;
        }
    }

    @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (mode == null || !"r".equals(mode)) {
            throw new SecurityException("Clipboard provider is read-only");
        }
        Entry entry = lookup(uri);
        return ParcelFileDescriptor.open(entry.canonicalFile, ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException("Clipboard provider is read-only");
    }

    @Override public int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("Clipboard provider is read-only");
    }

    @Override public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException("Clipboard provider is read-only");
    }
}

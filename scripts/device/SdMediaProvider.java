import android.content.*;
import android.database.Cursor;
import android.database.sqlite.*;
import android.graphics.BitmapFactory;
import android.media.MediaMetadataRetriever;
import android.net.Uri;
import android.os.*;
import android.webkit.MimeTypeMap;
import java.io.*;
import java.lang.reflect.Method;
import java.util.*;

/** Read/write MediaStore inventory backed by real Sailfish Pictures/Videos and shared folders + Tracker3 refresh. */
public final class SdMediaProvider extends ContentProvider {
    private SQLiteDatabase db;
    private final HashMap<String, Stamp> indexed = new HashMap<String, Stamp>();
    private static final long SCAN_TTL_NS = 3_000_000_000L;
    private long lastRefreshNs;
    private static final class Stamp {
        final long size, modified;
        Stamp(File file) { size = file.length(); modified = file.lastModified(); }
        boolean matches(Stamp other) { return size == other.size && modified == other.modified; }
    }
    private final HashMap<String, String> projection = new HashMap<String, String>();
    private final ArrayList<File> roots = new ArrayList<File>();
    private File homePicturesRoot;
    private File homeVideosRoot;
    private File sharedRoot;
    private static final String[] COLUMNS = {
            "_id", "_data", "_display_name", "_size", "mime_type", "title",
            "date_added", "date_modified", "datetaken", "width", "height",
            "orientation", "duration", "bucket_id", "bucket_display_name",
            "media_type", "is_pending", "is_favorite", "relative_path", "volume_name"
    };

    private static volatile boolean notifierResolved;
    private static Method notifyMediaMethod;

    private static void notifyHostMediaChanged(File file) {
        if (file == null) return;
        try {
            File parent = file.getParentFile();
            if (parent != null && parent.isDirectory()) {
                parent.setLastModified(System.currentTimeMillis());
            }
        } catch (Throwable ignored) {
        }
        try {
            if (!notifierResolved) {
                notifierResolved = true;
                Class<?> api = Class.forName("org.saildroid.host.HostApi");
                notifyMediaMethod = api.getMethod("notifyMediaFile", String.class);
            }
            if (notifyMediaMethod != null) {
                notifyMediaMethod.invoke(null, file.getCanonicalPath());
            }
        } catch (Throwable ignored) {
        }
    }

    @Override public boolean onCreate() {
        db = SQLiteDatabase.create(null);
        db.execSQL("CREATE TABLE media (_id INTEGER PRIMARY KEY,_data TEXT UNIQUE,_display_name TEXT,_size INTEGER,mime_type TEXT,title TEXT,date_added INTEGER,date_modified INTEGER,datetaken INTEGER,width INTEGER,height INTEGER,orientation INTEGER,duration INTEGER,bucket_id INTEGER,bucket_display_name TEXT,media_type INTEGER,is_pending INTEGER DEFAULT 0,is_favorite INTEGER DEFAULT 0,relative_path TEXT,volume_name TEXT)");
        for (String name : COLUMNS) projection.put(name, name);
        // API 28 location columns are redacted without ACCESS_MEDIA_LOCATION.
        projection.put("latitude", "NULL AS latitude");
        projection.put("longitude", "NULL AS longitude");
        projection.put("COUNT(*)", "COUNT(*)");
        projection.put("count(*)", "count(*)");
        try {
            String home = System.getProperty("saildroid.test.home", System.getenv("HOME"));
            String shared = System.getProperty("saildroid.test.external", System.getenv("EXTERNAL_STORAGE"));
            if (home == null || shared == null) throw new IllegalStateException("Media roots are not configured");
            homePicturesRoot = new File(home, "Pictures");
            homeVideosRoot = new File(home, "Videos");
            sharedRoot = new File(shared);
            for (File root : new File[]{
                    homePicturesRoot, homeVideosRoot,
                    new File(shared, "Pictures"), new File(shared, "DCIM"), new File(shared, "Movies")}) {
                if (root.getAbsoluteFile().equals(root.getCanonicalFile()) && !roots.contains(root)) roots.add(root);
            }
            refresh();
            return true;
        } catch (IOException failure) {
            throw new IllegalStateException("Cannot index host media", failure);
        }
    }

    private void refresh() throws IOException {
        HashMap<String, Stamp> next = new HashMap<String, Stamp>();
        HashSet<String> seen = new HashSet<String>();
        db.beginTransaction();
        try {
            for (File root : roots) {
                if (root.isDirectory() && root.getAbsoluteFile().equals(root.getCanonicalFile())) {
                    scan(root, root, seen, next, 0);
                }
            }
            int removed = 0;
            for (String path : indexed.keySet()) {
                if (!next.containsKey(path)) {
                    db.delete("media", "_data=?", new String[]{path});
                    removed++;
                }
            }
            db.setTransactionSuccessful();
            System.err.println("SDMEDIASTORE=refreshed|files=" + next.size()
                    + "|removed=" + removed + "|roots=" + roots.size() + "|mode=read-write");
        } finally {
            db.endTransaction();
        }
        indexed.clear();
        indexed.putAll(next);
        lastRefreshNs = System.nanoTime();
    }

    private long allocateIdLocked(String canonicalPath) {
        try (Cursor existing = db.query("media", new String[]{"_id"}, "_data=?",
                new String[]{canonicalPath}, null, null, null)) {
            if (existing.moveToFirst()) return existing.getLong(0);
        }
        long id = Math.max(1L, canonicalPath.hashCode() & 0x7fffffff);
        while (true) {
            try (Cursor collision = db.query("media", new String[]{"_data"}, "_id=?",
                    new String[]{Long.toString(id)}, null, null, null)) {
                if (!collision.moveToFirst()) return id;
            }
            id = (id + 1) & 0x7fffffff;
            if (id == 0) id = 1;
        }
    }

    private ContentValues buildRowForFile(File root, File file, long id, String mime, int kind, int isPending) throws IOException {
        String name = file.getName();
        int dot = name.lastIndexOf('.');
        String title = dot > 0 ? name.substring(0, dot) : name;
        String canonical = file.getCanonicalPath();
        ContentValues row = new ContentValues();
        row.put("_id", id);
        row.put("_data", canonical);
        row.put("_display_name", name);
        row.put("_size", file.length());
        row.put("mime_type", mime);
        row.put("title", title);
        row.put("date_added", file.lastModified() / 1000);
        row.put("date_modified", file.lastModified() / 1000);
        row.put("datetaken", file.lastModified());
        int w = 0, h = 0;
        if (kind == 1 && file.length() > 0) {
            try {
                BitmapFactory.Options size = new BitmapFactory.Options();
                size.inJustDecodeBounds = true;
                BitmapFactory.decodeFile(canonical, size);
                w = Math.max(0, size.outWidth);
                h = Math.max(0, size.outHeight);
            } catch (Throwable ignored) {
            }
        }
        row.put("width", w);
        row.put("height", h);
        row.put("orientation", 0);
        row.put("duration", 0);
        row.put("bucket_id", file.getParent().toLowerCase(Locale.ROOT).hashCode());
        row.put("bucket_display_name", file.getParentFile().getName());
        row.put("media_type", kind);
        row.put("is_pending", isPending);
        row.put("relative_path", (root != null ? root.getName() : file.getParentFile().getName()) + "/");
        row.put("volume_name", "external_primary");
        if (kind == 3 && file.length() > 0) videoMetadata(file, row);
        return row;
    }

    private int scan(File root, File folder, Set<String> seen, Map<String, Stamp> next, int depth) throws IOException {
        if (depth > 16 || seen.size() >= 10000) return 0;
        File[] children = folder.listFiles();
        if (children == null) return 0;
        int count = 0;
        Arrays.sort(children, Comparator.comparing(File::getName));
        for (File file : children) {
            if (file.getName().startsWith(".")
                    || !file.getAbsoluteFile().equals(file.getCanonicalFile())
                    || !file.getCanonicalPath().startsWith(root.getCanonicalPath() + File.separator)) continue;
            if (file.isDirectory()) {
                count += scan(root, file, seen, next, depth + 1);
                continue;
            }
            if (!file.isFile() || !file.canRead() || !seen.add(file.getCanonicalPath()) || seen.size() > 10000) continue;
            String name = file.getName();
            int dot = name.lastIndexOf('.');
            if (dot < 0) continue;
            String extension = name.substring(dot + 1).toLowerCase(Locale.ROOT);
            String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension);
            if (mime == null) {
                if ("heic".equals(extension) || "heif".equals(extension)) mime = "image/heic";
                else if ("avif".equals(extension)) mime = "image/avif";
                else if ("webp".equals(extension)) mime = "image/webp";
                else if ("dng".equals(extension)) mime = "image/x-adobe-dng";
            }
            int kind = mime != null && mime.startsWith("image/") ? 1
                    : mime != null && mime.startsWith("video/") ? 3 : 0;
            if (kind == 0) continue;
            String path = file.getCanonicalPath();
            Stamp stamp = new Stamp(file);
            next.put(path, stamp);
            Stamp previous = indexed.get(path);
            if (previous != null && previous.matches(stamp)) {
                count++;
                continue;
            }
            long id = allocateIdLocked(path);
            ContentValues row = buildRowForFile(root, file, id, mime, kind, 0);
            // Preserve user-set metadata (is_pending, is_favorite, title) on incremental rescan.
            if (db.insertWithOnConflict("media", null, row, SQLiteDatabase.CONFLICT_IGNORE) < 0) {
                ContentValues updateRow = new ContentValues(row);
                updateRow.remove("_id");
                updateRow.remove("is_pending");
                updateRow.remove("is_favorite");
                updateRow.remove("title");
                db.update("media", updateRow, "_id=?", new String[]{Long.toString(id)});
            }
            count++;
        }
        return count;
    }

    private static long metadataNumber(MediaMetadataRetriever retriever, int key) {
        String value = retriever.extractMetadata(key);
        return value == null ? 0 : Math.max(0, Long.parseLong(value));
    }

    private void videoMetadata(File file, ContentValues row) {
        MediaMetadataRetriever retriever = new MediaMetadataRetriever();
        try {
            retriever.setDataSource(file.getAbsolutePath());
            long width = metadataNumber(retriever, MediaMetadataRetriever.METADATA_KEY_VIDEO_WIDTH);
            long height = metadataNumber(retriever, MediaMetadataRetriever.METADATA_KEY_VIDEO_HEIGHT);
            long duration = metadataNumber(retriever, MediaMetadataRetriever.METADATA_KEY_DURATION);
            long rotation = metadataNumber(retriever, MediaMetadataRetriever.METADATA_KEY_VIDEO_ROTATION);
            row.put("width", width);
            row.put("height", height);
            row.put("duration", duration);
            row.put("orientation", rotation);
            System.err.println("SDMEDIASTORE=video_metadata|width=" + width + "|height=" + height
                    + "|duration_ms=" + duration + "|rotation=" + rotation);
        } catch (RuntimeException failure) {
            System.err.println("SDMEDIASTORE=video_metadata_unavailable|type=" + failure.getClass().getName());
        } finally {
            retriever.release();
        }
    }

    private void readPermission() {
        getContext().enforceCallingOrSelfPermission("android.permission.READ_EXTERNAL_STORAGE",
                "Reading media requires explicit authorization");
    }

    private void writePermission() {
        getContext().enforceCallingOrSelfPermission("android.permission.WRITE_EXTERNAL_STORAGE",
                "Writing media requires explicit authorization");
    }

    private boolean isWithinAllowedRoots(File file) throws IOException {
        File canonical = file.getCanonicalFile();
        if (!file.getAbsoluteFile().equals(canonical)) return false;
        String path = canonical.getPath();
        for (File root : roots) {
            String rootPath = root.getCanonicalPath();
            if (path.startsWith(rootPath + File.separator)) return true;
        }
        return false;
    }

    private File findRootFor(File file) throws IOException {
        String path = file.getCanonicalPath();
        for (File root : roots) {
            if (path.startsWith(root.getCanonicalPath() + File.separator)) return root;
        }
        return null;
    }

    private String uriWhere(Uri uri) {
        if (!"media".equals(uri.getAuthority())) throw new IllegalArgumentException("Unknown media authority");
        List<String> path = uri.getPathSegments();
        if (path.size() < 2 || !(path.get(0).equals("external") || path.get(0).equals("external_primary"))) {
            throw new IllegalArgumentException("Unsupported media volume");
        }
        String where;
        if (path.get(1).equals("images") && path.size() >= 3 && path.get(2).equals("media")) where = "media_type=1";
        else if (path.get(1).equals("video") && path.size() >= 3 && path.get(2).equals("media")) where = "media_type=3";
        else if (path.get(1).equals("file")) where = "1";
        else throw new UnsupportedOperationException("Unsupported MediaStore collection");
        int collection = path.get(1).equals("file") ? 2 : 3;
        if (path.size() == collection + 1) where += " AND _id=" + ContentUris.parseId(uri);
        else if (path.size() != collection) throw new IllegalArgumentException("Unsupported media subpath");
        return where;
    }

    private int collectionKind(Uri uri, ContentValues values) {
        List<String> path = uri.getPathSegments();
        if (path.size() >= 3 && "images".equals(path.get(1)) && "media".equals(path.get(2))) return 1;
        if (path.size() >= 3 && "video".equals(path.get(1)) && "media".equals(path.get(2))) return 3;
        if (path.size() >= 2 && "file".equals(path.get(1))) {
            String mime = values != null ? values.getAsString("mime_type") : null;
            if (mime != null && mime.startsWith("video/")) return 3;
            return 1;
        }
        throw new UnsupportedOperationException("Unsupported MediaStore insert collection");
    }

    private static String sanitizeFileName(String raw, String defaultExt) {
        String name = raw == null ? "" : raw.trim();
        int slash = Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
        if (slash >= 0) name = name.substring(slash + 1);
        name = name.replaceAll("[\\x00-\\x1f\\x7f:*?\"<>|]", "_");
        while (name.startsWith(".")) name = name.substring(1);
        if (name.isEmpty()) name = "IMG_" + System.currentTimeMillis();
        if (name.indexOf('.') < 0 && defaultExt != null && !defaultExt.isEmpty()) {
            name = name + "." + defaultExt;
        }
        return name;
    }

    private static String extensionForMime(String mime, int kind) {
        if (mime != null) {
            String ext = MimeTypeMap.getSingleton().getExtensionFromMimeType(mime.toLowerCase(Locale.ROOT));
            if (ext != null && !ext.isEmpty()) return ext;
            if ("image/jpeg".equalsIgnoreCase(mime) || "image/jpg".equalsIgnoreCase(mime)) return "jpg";
            if ("image/png".equalsIgnoreCase(mime)) return "png";
            if ("image/webp".equalsIgnoreCase(mime)) return "webp";
            if ("image/gif".equalsIgnoreCase(mime)) return "gif";
            if ("video/mp4".equalsIgnoreCase(mime)) return "mp4";
        }
        return kind == 3 ? "mp4" : "jpg";
    }

    private static void validateSelectionClause(String selection) {
        if (selection == null || selection.trim().isEmpty()) return;
        int depth = 0;
        boolean inSingle = false;
        boolean inDouble = false;
        for (int i = 0; i < selection.length(); i++) {
            char ch = selection.charAt(i);
            if (inSingle) {
                if (ch == '\'') inSingle = false;
                continue;
            }
            if (inDouble) {
                if (ch == '"') inDouble = false;
                continue;
            }
            if (ch == '\'') {
                inSingle = true;
            } else if (ch == '"') {
                inDouble = true;
            } else if (ch == '(') {
                depth++;
            } else if (ch == ')') {
                depth--;
                if (depth < 0) throw new IllegalArgumentException("Unbalanced selection parentheses");
            } else if (ch == ';') {
                throw new IllegalArgumentException("Invalid semicolon in selection");
            } else if (ch == '-' && i + 1 < selection.length() && selection.charAt(i + 1) == '-') {
                throw new IllegalArgumentException("Invalid SQL comment in selection");
            } else if (ch == '/' && i + 1 < selection.length() && selection.charAt(i + 1) == '*') {
                throw new IllegalArgumentException("Invalid SQL block comment in selection");
            }
        }
        if (inSingle || inDouble || depth != 0) {
            throw new IllegalArgumentException("Malformed selection clause");
        }
    }

    private static final Set<String> ALLOWED_ORDER_COLUMNS;
    static {
        HashSet<String> set = new HashSet<String>(Arrays.asList(COLUMNS));
        set.add("latitude");
        set.add("longitude");
        ALLOWED_ORDER_COLUMNS = Collections.unmodifiableSet(set);
    }

    private static String validateOrderClause(String order) {
        if (order == null || order.trim().isEmpty()) return null;
        String trimmed = order.trim();
        String[] terms = trimmed.split(",");
        for (String rawTerm : terms) {
            String term = rawTerm.trim();
            if (!term.matches("[A-Za-z_][A-Za-z0-9_]*(\\s+(?i)COLLATE\\s+(?i)(NOCASE|BINARY|RTRIM))?(\\s+(?i)(ASC|DESC))?")) {
                throw new IllegalArgumentException("Invalid media sort order");
            }
            String col = term.split("\\s+")[0];
            if (!ALLOWED_ORDER_COLUMNS.contains(col)) {
                throw new IllegalArgumentException("Unknown media sort column: " + col);
            }
        }
        return trimmed;
    }

    private File resolveTargetDirectory(int kind, ContentValues values) throws IOException {
        String rel = values != null ? values.getAsString("relative_path") : null;
        File chosenRoot = (kind == 3) ? homeVideosRoot : homePicturesRoot;
        List<String> segments = new ArrayList<String>();
        segments.add("SailDroid");
        if (rel != null && !rel.trim().isEmpty()) {
            String cleaned = rel.trim().replace('\\', '/');
            while (cleaned.startsWith("/")) cleaned = cleaned.substring(1);
            while (cleaned.endsWith("/")) cleaned = cleaned.substring(0, cleaned.length() - 1);
            if (!cleaned.contains("..") && !cleaned.contains("\0")) {
                String[] parts = cleaned.split("/");
                String top = parts[0];
                File customRoot = null;
                if ("Pictures".equalsIgnoreCase(top)) customRoot = homePicturesRoot;
                else if ("Videos".equalsIgnoreCase(top)) customRoot = homeVideosRoot;
                else if ("DCIM".equalsIgnoreCase(top)) customRoot = new File(sharedRoot, "DCIM");
                else if ("Movies".equalsIgnoreCase(top)) customRoot = new File(sharedRoot, "Movies");
                if (customRoot != null) {
                    chosenRoot = customRoot;
                    segments.clear();
                    for (int i = 1; i < parts.length; i++) {
                        String seg = parts[i].trim();
                        if (seg.isEmpty() || seg.startsWith(".") || seg.contains("..")) continue;
                        segments.add(seg);
                    }
                }
            }
        }
        // Validate canonical root and walk/create each segment without traversing symlinks.
        if (java.nio.file.Files.isSymbolicLink(chosenRoot.toPath())) {
            throw new SecurityException("Media root cannot be a symbolic link");
        }
        if (!chosenRoot.isDirectory() && !chosenRoot.mkdirs()) {
            throw new IOException("Cannot create media root: " + chosenRoot);
        }
        File rootCanon = chosenRoot.getCanonicalFile();
        File current = rootCanon;
        for (String seg : segments) {
            File next = new File(current, seg);
            if (java.nio.file.Files.isSymbolicLink(next.toPath())) {
                throw new SecurityException("Target media subdirectory cannot be a symbolic link");
            }
            if (!next.exists() && !next.mkdir()) {
                throw new IOException("Cannot create media directory: " + next);
            }
            File nextCanon = next.getCanonicalFile();
            if (!nextCanon.getPath().startsWith(rootCanon.getPath() + File.separator)) {
                throw new SecurityException("Target media directory escaped allowed root");
            }
            current = nextCanon;
        }
        // Ensure parent root is registered in roots (e.g. if Pictures didn't exist at startup).
        File parentRoot = findRootFor(new File(current, "probe"));
        if (parentRoot == null) {
            File cand = (kind == 3) ? homeVideosRoot : homePicturesRoot;
            if (cand.isDirectory() && cand.getAbsoluteFile().equals(cand.getCanonicalFile()) && !roots.contains(cand)) {
                roots.add(cand);
            }
        }
        return current;
    }

    private File uniqueTargetFile(File dir, String desiredName) throws IOException {
        File candidate = new File(dir, desiredName);
        if (!candidate.exists()) return candidate;
        int dot = desiredName.lastIndexOf('.');
        String stem = dot > 0 ? desiredName.substring(0, dot) : desiredName;
        String ext = dot > 0 ? desiredName.substring(dot) : "";
        for (int i = 1; i <= 999; i++) {
            File alt = new File(dir, stem + "_" + i + ext);
            if (!alt.exists()) return alt;
        }
        return new File(dir, stem + "_" + System.nanoTime() + ext);
    }

    private static final String MEDIA_VERSION = "800";

    private static boolean isVersionUri(Uri uri) {
        if (uri == null || !"media".equals(uri.getAuthority())) return false;
        List<String> segs = uri.getPathSegments();
        return segs != null && segs.size() == 2 && "version".equals(segs.get(1));
    }

    @Override public Bundle call(String method, String arg, Bundle extras) {
        if ("get_version".equals(method)) {
            Bundle out = new Bundle();
            out.putString(Intent.EXTRA_TEXT, MEDIA_VERSION);
            return out;
        }
        return super.call(method, arg, extras);
    }

    @Override public synchronized Cursor query(Uri uri, String[] columns, String selection, String[] args, String order) {
        if (isVersionUri(uri)) {
            String[] cols = (columns != null && columns.length > 0) ? columns : new String[]{"version"};
            android.database.MatrixCursor mc = new android.database.MatrixCursor(cols, 1);
            Object[] row = new Object[cols.length];
            Arrays.fill(row, MEDIA_VERSION);
            mc.addRow(row);
            return mc;
        }
        readPermission();
        String where = uriWhere(uri);
        try {
            // Perf #4: throttle full directory rescans to 3s TTL on burst queries.
            long now = System.nanoTime();
            if (lastRefreshNs == 0L || (now - lastRefreshNs) >= SCAN_TTL_NS) {
                refresh();
            }
        } catch (IOException failure) {
            throw new IllegalStateException("Cannot refresh host media", failure);
        }
        SQLiteQueryBuilder query = new SQLiteQueryBuilder();
        query.setTables("media");
        query.setProjectionMap(projection);
        query.setStrict(true);
        query.appendWhere(where);
        String limit = uri.getQueryParameter("limit");
        if (limit != null) {
            if (!limit.matches("[0-9]{1,10}(,[0-9]{1,10})?")) throw new IllegalArgumentException("Invalid media limit");
            for (String value : limit.split(",")) {
                if (Long.parseLong(value) > Integer.MAX_VALUE) throw new IllegalArgumentException("Media limit exceeds API 28 bounds");
            }
        }
        validateSelectionClause(selection);
        String safeOrder = validateOrderClause(order);
        Cursor result = query.query(db, columns == null ? COLUMNS : columns, selection, args, null, null, safeOrder, limit);
        System.err.println("SDMEDIASTORE=query|collection=" + uri.getPathSegments().get(1)
                + "|columns=" + Arrays.toString(columns) + "|rows=" + result.getCount());
        return result;
    }

    @Override public synchronized ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        boolean write = mode != null && (mode.contains("w") || mode.contains("a") || mode.contains("t"));
        if (write) writePermission();
        else readPermission();
        String where = uriWhere(uri);
        if (uri.getLastPathSegment().equals("media") || uri.getLastPathSegment().equals("file")) {
            throw new FileNotFoundException("Media item URI required");
        }
        try (Cursor result = db.query("media", new String[]{"_data"}, where, null, null, null, null)) {
            if (!result.moveToFirst()) throw new FileNotFoundException("Unknown media item");
            File path = new File(result.getString(0));
            try {
                if (!isWithinAllowedRoots(path)) throw new FileNotFoundException("Outside media roots");
            } catch (IOException failure) {
                throw new FileNotFoundException("Media file is unavailable");
            }
            int pfdMode = write ? ParcelFileDescriptor.parseMode(mode) : ParcelFileDescriptor.MODE_READ_ONLY;
            ParcelFileDescriptor pfd = ParcelFileDescriptor.open(path, pfdMode);
            if (write) {
                notifyHostMediaChanged(path);
            }
            return pfd;
        }
    }

    @Override public synchronized String getType(Uri uri) {
        readPermission();
        try (Cursor row = db.query("media", new String[]{"mime_type"}, uriWhere(uri), null, null, null, null)) {
            return row.moveToFirst() ? row.getString(0) : null;
        }
    }

    @Override public synchronized Uri insert(Uri uri, ContentValues values) {
        writePermission();
        int kind = collectionKind(uri, values);
        String mime = values != null ? values.getAsString("mime_type") : null;
        if (mime == null || mime.isEmpty()) mime = (kind == 3) ? "video/mp4" : "image/jpeg";
        String ext = extensionForMime(mime, kind);
        String display = values != null ? values.getAsString("_display_name") : null;
        if (display == null || display.trim().isEmpty()) {
            display = values != null ? values.getAsString("title") : null;
        }
        String fileName = sanitizeFileName(display, ext);
        int isPending = (values != null && values.containsKey("is_pending"))
                ? (values.getAsInteger("is_pending") != null ? values.getAsInteger("is_pending") : 0) : 0;
        try {
            File targetDir = resolveTargetDirectory(kind, values);
            File targetFile = uniqueTargetFile(targetDir, fileName);
            if (!isWithinAllowedRoots(targetFile)) {
                throw new SecurityException("Target media path outside allowed roots");
            }
            if (!targetFile.createNewFile()) {
                throw new IOException("Cannot create target media file");
            }
            String canonical = targetFile.getCanonicalPath();
            long id = allocateIdLocked(canonical);
            File ownerRoot = findRootFor(targetFile);
            ContentValues row = buildRowForFile(ownerRoot, targetFile, id, mime, kind, isPending);
            if (values != null && values.containsKey("title") && values.getAsString("title") != null) {
                row.put("title", values.getAsString("title"));
            }
            if (db.insertWithOnConflict("media", null, row, SQLiteDatabase.CONFLICT_REPLACE) < 0) {
                targetFile.delete();
                throw new SQLiteException("Cannot insert media record");
            }
            indexed.put(canonical, new Stamp(targetFile));
            notifyHostMediaChanged(targetFile);
            Uri inserted = ContentUris.withAppendedId(uri, id);
            System.err.println("SDMEDIASTORE=inserted|uri=" + inserted + "|path=" + canonical);
            return inserted;
        } catch (IOException failure) {
            throw new IllegalStateException("Cannot insert media file", failure);
        }
    }

    @Override public synchronized int update(Uri uri, ContentValues values, String selection, String[] args) {
        writePermission();
        if (values == null) return 0;
        validateSelectionClause(selection);
        String baseWhere = uriWhere(uri);
        String combinedWhere = (selection == null || selection.trim().isEmpty())
                ? baseWhere : ("(" + baseWhere + ") AND (" + selection + ")");
        ArrayList<Long> ids = new ArrayList<Long>();
        ArrayList<String> paths = new ArrayList<String>();
        ArrayList<String> mimes = new ArrayList<String>();
        ArrayList<Integer> kinds = new ArrayList<Integer>();
        try (Cursor c = db.query("media", new String[]{"_id", "_data", "mime_type", "media_type"},
                combinedWhere, args, null, null, null)) {
            while (c.moveToNext()) {
                ids.add(c.getLong(0));
                paths.add(c.getString(1));
                mimes.add(c.getString(2));
                kinds.add(c.getInt(3));
            }
        }
        int updated = 0;
        for (int i = 0; i < ids.size(); i++) {
            long id = ids.get(i);
            File current = new File(paths.get(i));
            try {
                if (!current.isFile() || !isWithinAllowedRoots(current)) continue;
                String newName = values.getAsString("_display_name");
                if (newName != null && !newName.trim().isEmpty()) {
                    String safe = sanitizeFileName(newName, extensionForMime(mimes.get(i), kinds.get(i)));
                    if (!safe.equals(current.getName())) {
                        File renamed = uniqueTargetFile(current.getParentFile(), safe);
                        if (isWithinAllowedRoots(renamed) && current.renameTo(renamed)) {
                            indexed.remove(current.getCanonicalPath());
                            current = renamed;
                        }
                    }
                }
                int pending = values.containsKey("is_pending") && values.getAsInteger("is_pending") != null
                        ? values.getAsInteger("is_pending") : 0;
                ContentValues row = buildRowForFile(findRootFor(current), current, id, mimes.get(i), kinds.get(i), pending);
                if (values.containsKey("title") && values.getAsString("title") != null) {
                    row.put("title", values.getAsString("title"));
                }
                if (values.containsKey("is_favorite") && values.getAsInteger("is_favorite") != null) {
                    row.put("is_favorite", values.getAsInteger("is_favorite"));
                }
                db.update("media", row, "_id=?", new String[]{Long.toString(id)});
                indexed.put(current.getCanonicalPath(), new Stamp(current));
                notifyHostMediaChanged(current);
                updated++;
            } catch (IOException ignored) {
            }
        }
        System.err.println("SDMEDIASTORE=updated|rows=" + updated);
        return updated;
    }

    @Override public synchronized int delete(Uri uri, String selection, String[] args) {
        writePermission();
        validateSelectionClause(selection);
        String baseWhere = uriWhere(uri);
        String combinedWhere = (selection == null || selection.trim().isEmpty())
                ? baseWhere : ("(" + baseWhere + ") AND (" + selection + ")");
        ArrayList<Long> ids = new ArrayList<Long>();
        ArrayList<String> paths = new ArrayList<String>();
        try (Cursor c = db.query("media", new String[]{"_id", "_data"}, combinedWhere, args, null, null, null)) {
            while (c.moveToNext()) {
                ids.add(c.getLong(0));
                paths.add(c.getString(1));
            }
        }
        int deleted = 0;
        for (int i = 0; i < ids.size(); i++) {
            File target = new File(paths.get(i));
            try {
                if (target.exists()) {
                    if (!isWithinAllowedRoots(target)) continue;
                    String canonical = target.getCanonicalPath();
                    if (!target.delete()) continue;
                    indexed.remove(canonical);
                    notifyHostMediaChanged(target);
                }
                db.delete("media", "_id=?", new String[]{Long.toString(ids.get(i))});
                deleted++;
            } catch (IOException ignored) {
            }
        }
        System.err.println("SDMEDIASTORE=deleted|rows=" + deleted);
        return deleted;
    }
}

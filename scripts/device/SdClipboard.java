import android.app.ActivityThread;
import android.app.Application;
import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ContentResolver;
import android.content.IClipboard;
import android.content.IOnPrimaryClipChangedListener;
import android.content.Intent;
import android.net.Uri;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteCallbackList;
import android.os.RemoteException;
import android.text.Html;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.Objects;

/**
 * Android API 28 IClipboard implementation bridged to Sailfish OS Wayland selection
 * (libsdwindow.so) with HostManager1 session fallback (including Unix-FD media)
 * for windowless/cold-start processes.
 */
public final class SdClipboard {
    static final int MAX_CLIP_BYTES = 1024 * 1024;
    static final int MAX_CLIP_MEDIA_BYTES = SdClipboardProvider.DEFAULT_MAX_MEDIA_BYTES;

    static final class SessionMedia {
        final long seq;
        final String mime;
        final byte[] bytes;

        SessionMedia(long seq, String mime, byte[] bytes) {
            this.seq = seq;
            this.mime = mime;
            this.bytes = bytes;
        }
    }

    interface Backend {
        boolean clipSet(long seq, String text, String html);
        boolean clipClear();
        void sessionPut(long seq, String originPackage, String text, String html);
        String[] sessionGet();
        boolean windowStarted();
        int callingUserId();

        default boolean clipSetMedia(long seq, String text, String html, String mediaMime, byte[] mediaBytes) {
            return clipSet(seq, text, html);
        }

        default void sessionPutMedia(long seq, String originPackage, String mime, byte[] bytes) {}

        default SessionMedia sessionGetMedia() {
            return null;
        }

        default String resolveContentMime(Uri uri) {
            return null;
        }

        default byte[] readContentUri(Uri uri, int maxBytes) throws IOException {
            return null;
        }
    }

    private static byte[] readBoundedStream(InputStream in, int maxBytes) throws IOException {
        if (in == null) return null;
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[16384];
        int total = 0;
        int n;
        while ((n = in.read(buf)) != -1) {
            total += n;
            if (total > maxBytes) {
                throw new IllegalArgumentException("Clipboard media payload exceeds limit");
            }
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    private static final Backend DEFAULT_BACKEND = new Backend() {
        @Override public boolean clipSet(long seq, String text, String html) {
            if (!SdWindowHost.isStarted()) return false;
            try {
                return nativeClipSet(seq, text, html);
            } catch (UnsatisfiedLinkError unavailable) {
                return false;
            }
        }

        @Override public boolean clipSetMedia(long seq, String text, String html, String mediaMime, byte[] mediaBytes) {
            if (!SdWindowHost.isStarted()) return false;
            if (mediaMime == null || mediaBytes == null || mediaBytes.length == 0) {
                return clipSet(seq, text, html);
            }
            try {
                return nativeClipSetMedia(seq, text, html, mediaMime, mediaBytes);
            } catch (UnsatisfiedLinkError unavailable) {
                return clipSet(seq, text, html);
            }
        }

        @Override public boolean clipClear() {
            if (!SdWindowHost.isStarted()) return false;
            try {
                return nativeClipClear();
            } catch (UnsatisfiedLinkError unavailable) {
                return false;
            }
        }

        @Override public void sessionPut(long seq, String originPackage, String text, String html) {
            try {
                org.saildroid.host.HostApi.clipboardPut(seq, originPackage, text, html);
            } catch (Throwable ignored) {
            }
        }

        @Override public String[] sessionGet() {
            try {
                return org.saildroid.host.HostApi.clipboardGet();
            } catch (Throwable ignored) {
                return null;
            }
        }

        @Override public void sessionPutMedia(long seq, String originPackage, String mime, byte[] bytes) {
            try {
                org.saildroid.host.HostApi.clipboardPutMedia(seq, originPackage, mime != null ? mime : "", bytes);
            } catch (Throwable ignored) {
            }
        }

        @Override public SessionMedia sessionGetMedia() {
            try {
                Object[] raw = org.saildroid.host.HostApi.clipboardGetMedia();
                if (raw == null || raw.length < 3 || !(raw[0] instanceof Long)
                        || !(raw[1] instanceof String) || !(raw[2] instanceof byte[])) {
                    return null;
                }
                long seq = ((Long) raw[0]).longValue();
                String mime = (String) raw[1];
                byte[] bytes = (byte[]) raw[2];
                if (seq <= 0L || mime.isEmpty() || bytes.length == 0) return null;
                return new SessionMedia(seq, mime, bytes);
            } catch (Throwable ignored) {
                return null;
            }
        }

        @Override public String resolveContentMime(Uri uri) {
            if (uri == null) return null;
            try {
                Application app = ActivityThread.currentApplication();
                ContentResolver cr = app != null ? app.getContentResolver() : null;
                if (cr != null && "content".equals(uri.getScheme())) {
                    return cr.getType(uri);
                }
            } catch (Throwable ignored) {
            }
            return SdClipboardProvider.inferImageMimeFromUri(uri);
        }

        @Override public byte[] readContentUri(Uri uri, int maxBytes) throws IOException {
            if (uri == null) return null;
            String scheme = uri.getScheme();
            if ("content".equals(scheme)) {
                Application app = ActivityThread.currentApplication();
                ContentResolver cr = app != null ? app.getContentResolver() : null;
                if (cr == null) return null;
                try (InputStream in = cr.openInputStream(uri)) {
                    return readBoundedStream(in, maxBytes);
                }
            }
            if ("file".equals(scheme) && uri.getPath() != null) {
                File f = new File(uri.getPath());
                if (!f.isFile()) return null;
                if (f.length() > maxBytes) {
                    throw new IllegalArgumentException("Clipboard media payload exceeds limit");
                }
                try (InputStream in = new FileInputStream(f)) {
                    return readBoundedStream(in, maxBytes);
                }
            }
            return null;
        }

        @Override public boolean windowStarted() {
            return SdWindowHost.isStarted();
        }

        @Override public int callingUserId() {
            return Binder.getCallingUid() / 100000;
        }
    };

    private static final SdClipboard INSTANCE = new SdClipboard();

    private static final class StubHolder {
        static final IClipboard.Stub STUB = new IClipboard.Stub() {
            @Override public void setPrimaryClip(ClipData clip, String callingPackage) {
                INSTANCE.setPrimaryClip(clip, callingPackage);
            }
            @Override public void clearPrimaryClip(String callingPackage) {
                INSTANCE.clearPrimaryClip(callingPackage);
            }
            @Override public ClipData getPrimaryClip(String pkg) {
                return INSTANCE.getPrimaryClip(pkg);
            }
            @Override public ClipDescription getPrimaryClipDescription(String callingPackage) {
                return INSTANCE.getPrimaryClipDescription(callingPackage);
            }
            @Override public boolean hasPrimaryClip(String callingPackage) {
                return INSTANCE.hasPrimaryClip(callingPackage);
            }
            @Override public void addPrimaryClipChangedListener(IOnPrimaryClipChangedListener listener, String callingPackage) {
                INSTANCE.addPrimaryClipChangedListener(listener, callingPackage);
            }
            @Override public void removePrimaryClipChangedListener(IOnPrimaryClipChangedListener listener) {
                INSTANCE.removePrimaryClipChangedListener(listener);
            }
            @Override public boolean hasClipboardText(String callingPackage) {
                return INSTANCE.hasClipboardText(callingPackage);
            }
        };
    }

    private final Object lock = new Object();
    private final Object broadcastLock = new Object();
    private RemoteCallbackList<IOnPrimaryClipChangedListener> listeners;

    private volatile Backend backend = DEFAULT_BACKEND;
    private ClipData primaryClip;
    private String primaryPlain;
    private String primaryHtml;
    private String primaryMediaKey;
    private long localSeq;
    private long seqCounter;
    private long lastSyncedSessionSeq;
    private long lastSyncedMediaSeq;
    private boolean justPutToSession;
    private boolean waylandSelectionObserved;

    private static native boolean nativeClipSet(long seq, String text, String html);
    private static native boolean nativeClipSetMedia(long seq, String text, String html, String mediaMime, byte[] mediaBytes);
    private static native boolean nativeClipClear();

    private SdClipboard() {}

    public static IBinder binder() {
        return StubHolder.STUB;
    }

    static SdClipboard instanceForTest() {
        return INSTANCE;
    }

    static Backend setBackendForTest(Backend replacement) {
        Backend previous = INSTANCE.backend;
        INSTANCE.backend = replacement != null ? replacement : DEFAULT_BACKEND;
        synchronized (INSTANCE.lock) {
            INSTANCE.primaryClip = null;
            INSTANCE.primaryPlain = null;
            INSTANCE.primaryHtml = null;
            INSTANCE.primaryMediaKey = null;
            INSTANCE.localSeq = 0L;
            INSTANCE.seqCounter = 0L;
            INSTANCE.lastSyncedSessionSeq = 0L;
            INSTANCE.lastSyncedMediaSeq = 0L;
            INSTANCE.justPutToSession = false;
            INSTANCE.waylandSelectionObserved = false;
        }
        return previous;
    }

    private void verifyCaller(String callingPackage) {
        verifyCaller(callingPackage, backend.callingUserId());
    }

    void verifyCaller(String callingPackage, int userId) {
        int localUser = Process.myUid() / 100000;
        if (userId != localUser) {
            throw new SecurityException("Cross-user clipboard access unavailable: " + userId);
        }
        if (callingPackage == null) {
            throw new SecurityException("Clipboard calling package required");
        }
        if (SdApkPackage.NAME.equals(callingPackage)) {
            return;
        }
        if (SdInstrumentation.applicationInfo(callingPackage) != null) {
            return;
        }
        throw new SecurityException("Clipboard caller package differs: " + callingPackage);
    }

    private static int utf8Length(String s) {
        return s == null || s.isEmpty() ? 0 : s.getBytes(StandardCharsets.UTF_8).length;
    }

    static String htmlToPlainText(String html) {
        if (html == null || html.isEmpty()) return "";
        try {
            CharSequence spanned = Html.fromHtml(html, Html.FROM_HTML_MODE_LEGACY);
            if (spanned != null) return spanned.toString();
        } catch (Throwable ignored) {
        }
        StringBuilder out = new StringBuilder(html.length());
        boolean inTag = false;
        for (int i = 0; i < html.length(); i++) {
            char c = html.charAt(i);
            if (c == '<') {
                inTag = true;
            } else if (c == '>') {
                inTag = false;
            } else if (!inTag) {
                out.append(c);
            }
        }
        return out.toString()
                .replace("&nbsp;", " ")
                .replace("&lt;", "<")
                .replace("&gt;", ">")
                .replace("&quot;", "\"")
                .replace("&#39;", "'")
                .replace("&amp;", "&");
    }

    private static String extractPlainText(ClipData clip) {
        int count = clip.getItemCount();
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < count; i++) {
            if (i > 0) sb.append('\n');
            ClipData.Item item = clip.getItemAt(i);
            if (item == null) continue;
            CharSequence text = item.getText();
            if (text != null) {
                sb.append(text);
                continue;
            }
            String html = item.getHtmlText();
            if (html != null) {
                sb.append(htmlToPlainText(html));
                continue;
            }
            Uri uri = item.getUri();
            if (uri != null) {
                sb.append(uri.toString());
                continue;
            }
            Intent intent = item.getIntent();
            if (intent != null) {
                sb.append(intent.toUri(Intent.URI_INTENT_SCHEME));
            }
        }
        return sb.toString();
    }

    private static String extractHtmlText(ClipData clip) {
        int count = clip.getItemCount();
        for (int i = 0; i < count; i++) {
            ClipData.Item item = clip.getItemAt(i);
            if (item != null) {
                String html = item.getHtmlText();
                if (html != null && !html.isEmpty()) {
                    return html;
                }
            }
        }
        return null;
    }

    private static final class ExportedMedia {
        final String mime;
        final byte[] bytes;

        ExportedMedia(String mime, byte[] bytes) {
            this.mime = mime;
            this.bytes = bytes;
        }
    }

    private static String descriptionImageMime(ClipDescription desc) {
        if (desc == null) return null;
        int n = desc.getMimeTypeCount();
        String best = null;
        int bestPrio = 0;
        for (int i = 0; i < n; i++) {
            String norm = SdClipboardProvider.normalizeImageMime(desc.getMimeType(i));
            if (norm == null) continue;
            int prio = "image/png".equals(norm) ? 3 : ("image/jpeg".equals(norm) ? 2 : 1);
            if (prio > bestPrio) {
                bestPrio = prio;
                best = norm;
            }
        }
        return best;
    }

    private ExportedMedia extractExportedMedia(ClipData clip, Backend b) {
        String descMime = descriptionImageMime(clip.getDescription());
        int maxBytes = SdClipboardProvider.maxMediaBytes();
        int count = clip.getItemCount();
        for (int i = 0; i < count; i++) {
            ClipData.Item item = clip.getItemAt(i);
            if (item == null) continue;
            Uri uri = item.getUri();
            if (uri == null) continue;
            String scheme = uri.getScheme();
            if (!"content".equals(scheme) && !"file".equals(scheme)) continue;

            String candidateMime = descMime;
            if (candidateMime == null) {
                candidateMime = SdClipboardProvider.normalizeImageMime(b.resolveContentMime(uri));
            }
            if (candidateMime == null) {
                candidateMime = SdClipboardProvider.inferImageMimeFromUri(uri);
            }
            if (candidateMime == null) continue;

            byte[] bytes;
            try {
                bytes = b.readContentUri(uri, maxBytes);
            } catch (IllegalArgumentException tooBig) {
                System.err.println("SDCLIPBOARD=media_too_large|limit=" + maxBytes);
                throw tooBig;
            } catch (Throwable ignored) {
                continue;
            }
            if (bytes != null && bytes.length > maxBytes) {
                System.err.println("SDCLIPBOARD=media_too_large|bytes=" + bytes.length);
                throw new IllegalArgumentException("Clipboard media payload exceeds limit");
            }
            if (bytes != null && bytes.length > 0) {
                return new ExportedMedia(candidateMime, bytes);
            }
        }
        return null;
    }

    private static ClipData buildMultiFormatClip(String plain, String html, Uri mediaUri,
                                                 String mediaMime, boolean isUriList) {
        String normHtml = (html != null && !html.isEmpty()) ? html : null;
        boolean hasText = (plain != null && !plain.isEmpty()) || normHtml != null;

        if (!isUriList && mediaUri == null) {
            String safePlain = plain != null ? plain : (normHtml != null ? htmlToPlainText(normHtml) : "");
            return normHtml != null
                    ? ClipData.newHtmlText("", safePlain, normHtml)
                    : ClipData.newPlainText("", safePlain);
        }

        LinkedHashSet<String> mimeSet = new LinkedHashSet<String>();
        ArrayList<ClipData.Item> items = new ArrayList<ClipData.Item>();

        if (isUriList && plain != null && !plain.isEmpty()) {
            String[] lines = plain.split("\n");
            for (String line : lines) {
                String trimmed = line.trim();
                if (trimmed.isEmpty() || trimmed.startsWith("#")) continue;
                Uri parsed = Uri.parse(trimmed);
                if (parsed != null && parsed.getScheme() != null) {
                    mimeSet.add(ClipDescription.MIMETYPE_TEXT_URILIST);
                    mimeSet.add(ClipDescription.MIMETYPE_TEXT_PLAIN);
                    items.add(new ClipData.Item(trimmed, null, parsed));
                }
            }
            if (items.isEmpty()) {
                mimeSet.add(ClipDescription.MIMETYPE_TEXT_PLAIN);
                items.add(new ClipData.Item(plain));
            }
        } else if (hasText) {
            String safePlain = plain != null ? plain : htmlToPlainText(normHtml);
            mimeSet.add(ClipDescription.MIMETYPE_TEXT_PLAIN);
            if (normHtml != null) {
                mimeSet.add(ClipDescription.MIMETYPE_TEXT_HTML);
                items.add(new ClipData.Item(safePlain, normHtml));
            } else {
                items.add(new ClipData.Item(safePlain));
            }
        }

        if (mediaUri != null && mediaMime != null) {
            mimeSet.add(mediaMime);
            items.add(new ClipData.Item(mediaUri));
        }

        if (items.isEmpty()) {
            return ClipData.newPlainText("", "");
        }
        String[] mimes = mimeSet.toArray(new String[mimeSet.size()]);
        ClipData result = new ClipData(new ClipDescription("", mimes), items.get(0));
        for (int i = 1; i < items.size(); i++) {
            result.addItem(items.get(i));
        }
        return result;
    }

    private void dispatchChangedListeners() {
        synchronized (broadcastLock) {
            if (listeners == null) return;
            int n = listeners.beginBroadcast();
            try {
                for (int i = 0; i < n; i++) {
                    try {
                        listeners.getBroadcastItem(i).dispatchPrimaryClipChanged();
                    } catch (RemoteException ignored) {
                    }
                }
            } finally {
                listeners.finishBroadcast();
            }
        }
    }

    private ClipData currentClipWithSessionFallback() {
        Backend b = backend;
        boolean needSessionCheck;
        synchronized (lock) {
            needSessionCheck = !b.windowStarted() || (!waylandSelectionObserved && primaryClip == null);
            if (!needSessionCheck) {
                return primaryClip;
            }
        }
        String[] cached = b.sessionGet();
        SessionMedia cachedMedia = b.sessionGetMedia();

        long hostSeq = 0L;
        String text = null;
        String html = null;
        if (cached != null && cached.length >= 2 && cached[0] != null) {
            try {
                hostSeq = Long.parseUnsignedLong(cached[0]);
            } catch (NumberFormatException ignored) {
                hostSeq = 0L;
            }
            if (hostSeq > 0L) {
                text = cached[1] != null ? cached[1] : "";
                html = (cached.length > 2 && cached[2] != null && !cached[2].isEmpty()) ? cached[2] : null;
            }
        }

        long mediaSeq = (cachedMedia != null && cachedMedia.seq > 0L
                && cachedMedia.bytes != null && cachedMedia.bytes.length > 0
                && SdClipboardProvider.normalizeImageMime(cachedMedia.mime) != null)
                ? cachedMedia.seq : 0L;

        synchronized (lock) {
            if (hostSeq == 0L && mediaSeq == 0L) {
                if ((lastSyncedSessionSeq != 0L || lastSyncedMediaSeq != 0L) && !b.windowStarted()) {
                    primaryClip = null;
                    primaryPlain = null;
                    primaryHtml = null;
                    primaryMediaKey = null;
                    lastSyncedSessionSeq = 0L;
                    lastSyncedMediaSeq = 0L;
                    justPutToSession = false;
                }
                return primaryClip;
            }
            if (hostSeq == lastSyncedSessionSeq && mediaSeq == lastSyncedMediaSeq) {
                return primaryClip;
            }
            if (justPutToSession && primaryClip != null
                    && Objects.equals(text, primaryPlain)
                    && Objects.equals(html, primaryHtml)
                    && mediaSeq == lastSyncedMediaSeq) {
                lastSyncedSessionSeq = hostSeq;
                justPutToSession = false;
                return primaryClip;
            }

            boolean shouldUpdate = (hostSeq > lastSyncedSessionSeq)
                    || (mediaSeq > lastSyncedMediaSeq)
                    || primaryClip == null;
            if (shouldUpdate) {
                int totalBytes = utf8Length(text) + utf8Length(html);
                if (totalBytes <= MAX_CLIP_BYTES) {
                    Uri mediaUri = null;
                    String normMediaMime = null;
                    if (mediaSeq > 0L) {
                        normMediaMime = SdClipboardProvider.normalizeImageMime(cachedMedia.mime);
                        try {
                            mediaUri = SdClipboardProvider.registerBytes(cachedMedia.bytes, normMediaMime);
                        } catch (Throwable ignored) {
                            mediaUri = null;
                        }
                    }
                    if (hostSeq > 0L || mediaUri != null) {
                        primaryClip = buildMultiFormatClip(
                                hostSeq > 0L ? text : null,
                                hostSeq > 0L ? html : null,
                                mediaUri, normMediaMime, false);
                        primaryPlain = hostSeq > 0L ? text : null;
                        primaryHtml = hostSeq > 0L ? html : null;
                        primaryMediaKey = mediaUri != null ? (normMediaMime + ":" + mediaSeq) : null;
                        lastSyncedSessionSeq = hostSeq;
                        lastSyncedMediaSeq = mediaSeq;
                        justPutToSession = false;
                    }
                }
            }
            return primaryClip;
        }
    }

    public void setPrimaryClip(ClipData clip, String callingPackage) {
        verifyCaller(callingPackage);
        if (clip == null || clip.getItemCount() <= 0) {
            throw new IllegalArgumentException("No items");
        }
        ClipData copy = new ClipData(clip);
        String plain = extractPlainText(copy);
        String html = extractHtmlText(copy);
        int plainBytes = utf8Length(plain);
        int htmlBytes = utf8Length(html);
        if (plainBytes + htmlBytes > MAX_CLIP_BYTES) {
            System.err.println("SDCLIPBOARD=too_large|bytes=" + (plainBytes + htmlBytes));
            throw new IllegalArgumentException("Clipboard payload exceeds 1 MiB");
        }

        Backend b = backend;
        ExportedMedia media = extractExportedMedia(copy, b);

        long seq;
        synchronized (lock) {
            seq = ++seqCounter;
            localSeq = seq;
            primaryClip = copy;
            primaryPlain = plain;
            primaryHtml = html;
            primaryMediaKey = media != null ? (media.mime + ":local:" + seq) : null;
            justPutToSession = true;
        }

        boolean nativeExported = (media != null)
                ? b.clipSetMedia(seq, plain, html, media.mime, media.bytes)
                : b.clipSet(seq, plain, html);
        b.sessionPut(seq, SdApkPackage.NAME, plain, html != null ? html : "");
        if (media != null) {
            b.sessionPutMedia(seq, SdApkPackage.NAME, media.mime, media.bytes);
        } else {
            b.sessionPutMedia(0L, SdApkPackage.NAME, "", null);
        }
        System.err.println("SDCLIPBOARD=set|seq=" + seq + "|items=" + copy.getItemCount()
                + "|plain_bytes=" + plainBytes + "|html_bytes=" + htmlBytes
                + "|media_bytes=" + (media != null ? media.bytes.length : 0)
                + "|wayland=" + nativeExported);
        dispatchChangedListeners();
    }

    public void clearPrimaryClip(String callingPackage) {
        verifyCaller(callingPackage);
        boolean hadClip;
        synchronized (lock) {
            hadClip = primaryClip != null;
            ++seqCounter;
            localSeq = 0L;
            primaryClip = null;
            primaryPlain = null;
            primaryHtml = null;
            primaryMediaKey = null;
            lastSyncedSessionSeq = 0L;
            lastSyncedMediaSeq = 0L;
            justPutToSession = false;
        }
        SdClipboardProvider.clearAll();
        Backend b = backend;
        boolean nativeCleared = b.clipClear();
        b.sessionPut(0L, SdApkPackage.NAME, "", "");
        b.sessionPutMedia(0L, SdApkPackage.NAME, "", null);
        System.err.println("SDCLIPBOARD=cleared|had_clip=" + hadClip + "|wayland=" + nativeCleared);
        if (hadClip) {
            dispatchChangedListeners();
        }
    }

    public ClipData getPrimaryClip(String pkg) {
        verifyCaller(pkg);
        ClipData current = currentClipWithSessionFallback();
        ClipData result = current == null ? null : new ClipData(current);
        System.err.println("SDCLIPBOARD=get|present=" + (result != null));
        return result;
    }

    public ClipDescription getPrimaryClipDescription(String callingPackage) {
        verifyCaller(callingPackage);
        ClipData current = currentClipWithSessionFallback();
        return current == null ? null : new ClipDescription(current.getDescription());
    }

    public boolean hasPrimaryClip(String callingPackage) {
        verifyCaller(callingPackage);
        return currentClipWithSessionFallback() != null;
    }

    public boolean hasClipboardText(String callingPackage) {
        verifyCaller(callingPackage);
        ClipData current = currentClipWithSessionFallback();
        if (current == null || current.getItemCount() <= 0) {
            return false;
        }
        CharSequence text = current.getItemAt(0).getText();
        return text != null && text.length() > 0;
    }

    public void addPrimaryClipChangedListener(IOnPrimaryClipChangedListener listener, String callingPackage) {
        verifyCaller(callingPackage);
        if (listener == null) {
            throw new IllegalArgumentException("Listener required");
        }
        synchronized (broadcastLock) {
            if (listeners == null) {
                listeners = new RemoteCallbackList<IOnPrimaryClipChangedListener>();
            }
            listeners.register(listener);
        }
    }

    public void removePrimaryClipChangedListener(IOnPrimaryClipChangedListener listener) {
        if (listener == null) return;
        synchronized (broadcastLock) {
            if (listeners != null) {
                listeners.unregister(listener);
            }
        }
    }

    /** Called from libsdwindow.so (sdclipboard.c) for text/HTML-only selection updates. */
    public static void onHostClip(long seq, String text, String html) {
        INSTANCE.handleHostClipRich(seq, text, html, null, null, false);
    }

    /** Called from libsdwindow.so (sdclipboard.c) for multi-format (text + HTML + image + URI-list) selection updates. */
    public static void onHostClipRich(long seq, String text, String html,
                                      String mediaMime, String mediaPath, boolean isUriList) {
        INSTANCE.handleHostClipRich(seq, text, html, mediaMime, mediaPath, isUriList);
    }

    void handleHostClip(long seq, String text, String html) {
        handleHostClipRich(seq, text, html, null, null, false);
    }

    void handleHostClipRich(long seq, String text, String html,
                            String mediaMime, String mediaPath, boolean isUriList) {
        Backend b = backend;
        if (seq <= 0L && text == null && html == null && mediaPath == null) {
            boolean hadClip;
            synchronized (lock) {
                waylandSelectionObserved = true;
                hadClip = primaryClip != null;
                primaryClip = null;
                primaryPlain = null;
                primaryHtml = null;
                primaryMediaKey = null;
                localSeq = 0L;
                lastSyncedSessionSeq = 0L;
                lastSyncedMediaSeq = 0L;
                justPutToSession = false;
            }
            SdClipboardProvider.clearAll();
            b.sessionPut(0L, SdApkPackage.NAME, "", "");
            b.sessionPutMedia(0L, SdApkPackage.NAME, "", null);
            System.err.println("SDCLIPBOARD=host_cleared|had_clip=" + hadClip);
            if (hadClip) {
                dispatchChangedListeners();
            }
            return;
        }

        String normHtml = (html != null && !html.isEmpty()) ? html : null;
        String normPlain = text != null ? text : (normHtml != null ? htmlToPlainText(normHtml) : null);
        int plainBytes = utf8Length(normPlain);
        int htmlBytes = utf8Length(normHtml);
        if (plainBytes + htmlBytes > MAX_CLIP_BYTES) {
            System.err.println("SDCLIPBOARD=too_large|bytes=" + (plainBytes + htmlBytes));
            return;
        }

        String normMediaMime = SdClipboardProvider.normalizeImageMime(mediaMime);
        Uri mediaUri = null;
        byte[] mediaBytesForSession = null;
        String mediaKey = null;
        if (normMediaMime != null && mediaPath != null && !mediaPath.isEmpty()) {
            try {
                File f = new File(mediaPath);
                mediaUri = SdClipboardProvider.registerFile(f, normMediaMime);
                mediaKey = normMediaMime + ":" + f.getCanonicalPath() + ":" + f.length();
                int maxBytes = SdClipboardProvider.maxMediaBytes();
                if (f.length() > 0L && f.length() <= maxBytes) {
                    try (InputStream in = new FileInputStream(f)) {
                        mediaBytesForSession = readBoundedStream(in, maxBytes);
                    } catch (Throwable ignored) {
                    }
                }
            } catch (Throwable failure) {
                System.err.println("SDCLIPBOARD=host_media_rejected|cause=" + failure.getClass().getSimpleName());
                if (normPlain == null && normHtml == null) {
                    return;
                }
            }
        }

        if (normPlain == null && normHtml == null && mediaUri == null) {
            normPlain = "";
        }

        long pushSeq;
        synchronized (lock) {
            waylandSelectionObserved = true;
            if (primaryClip != null
                    && Objects.equals(normPlain, primaryPlain)
                    && Objects.equals(normHtml, primaryHtml)
                    && Objects.equals(mediaKey, primaryMediaKey)) {
                System.err.println("SDCLIPBOARD=host_offer_unchanged|plain_bytes=" + plainBytes
                        + "|html_bytes=" + htmlBytes);
                return;
            }
            ClipData incoming = buildMultiFormatClip(normPlain, normHtml, mediaUri, normMediaMime, isUriList);
            pushSeq = ++seqCounter;
            localSeq = pushSeq;
            primaryClip = incoming;
            primaryPlain = normPlain;
            primaryHtml = normHtml;
            primaryMediaKey = mediaKey;
            justPutToSession = true;
        }

        if (normPlain != null || normHtml != null) {
            b.sessionPut(pushSeq, SdApkPackage.NAME, normPlain != null ? normPlain : "", normHtml != null ? normHtml : "");
        }
        if (mediaBytesForSession != null && normMediaMime != null) {
            b.sessionPutMedia(pushSeq, SdApkPackage.NAME, normMediaMime, mediaBytesForSession);
        } else {
            b.sessionPutMedia(0L, SdApkPackage.NAME, "", null);
        }
        System.err.println("SDCLIPBOARD=host_offer|seq=" + seq + "|plain_bytes=" + plainBytes
                + "|html_bytes=" + htmlBytes + "|media=" + (normMediaMime != null ? normMediaMime : "none"));
        dispatchChangedListeners();
    }
}

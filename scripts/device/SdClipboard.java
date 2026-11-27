import android.content.ClipData;
import android.content.ClipDescription;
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
import java.nio.charset.StandardCharsets;
import java.util.Objects;

/**
 * Android API 28 IClipboard implementation bridged to Sailfish OS Wayland selection
 * (libsdwindow.so) with HostManager1 session fallback for windowless/cold-start processes.
 */
public final class SdClipboard {
    static final int MAX_CLIP_BYTES = 1024 * 1024;

    interface Backend {
        boolean clipSet(long seq, String text, String html);
        boolean clipClear();
        void sessionPut(long seq, String originPackage, String text, String html);
        String[] sessionGet();
        boolean windowStarted();
        int callingUserId();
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
    private long localSeq;
    private long seqCounter;
    private long lastSyncedSessionSeq;
    private boolean justPutToSession;
    private boolean waylandSelectionObserved;

    private static native boolean nativeClipSet(long seq, String text, String html);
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
            INSTANCE.localSeq = 0L;
            INSTANCE.seqCounter = 0L;
            INSTANCE.lastSyncedSessionSeq = 0L;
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
        synchronized (lock) {
            if (cached == null || cached.length < 2 || cached[0] == null) {
                if (lastSyncedSessionSeq != 0L && !b.windowStarted()) {
                    primaryClip = null;
                    primaryPlain = null;
                    primaryHtml = null;
                    lastSyncedSessionSeq = 0L;
                    justPutToSession = false;
                }
                return primaryClip;
            }
            long hostSeq;
            try {
                hostSeq = Long.parseUnsignedLong(cached[0]);
            } catch (NumberFormatException badSeq) {
                return primaryClip;
            }
            if (hostSeq == 0L) {
                if (lastSyncedSessionSeq != 0L && !b.windowStarted()) {
                    primaryClip = null;
                    primaryPlain = null;
                    primaryHtml = null;
                    lastSyncedSessionSeq = 0L;
                    justPutToSession = false;
                }
                return primaryClip;
            }
            String text = cached[1] != null ? cached[1] : "";
            String html = (cached.length > 2 && cached[2] != null && !cached[2].isEmpty()) ? cached[2] : null;
            if (hostSeq == lastSyncedSessionSeq) {
                return primaryClip;
            }
            if (justPutToSession && primaryClip != null
                    && Objects.equals(text, primaryPlain)
                    && Objects.equals(html, primaryHtml)) {
                lastSyncedSessionSeq = hostSeq;
                justPutToSession = false;
                return primaryClip;
            }
            if (hostSeq > lastSyncedSessionSeq || primaryClip == null) {
                int totalBytes = utf8Length(text) + utf8Length(html);
                if (totalBytes <= MAX_CLIP_BYTES) {
                    primaryClip = html != null
                            ? ClipData.newHtmlText("", text, html)
                            : ClipData.newPlainText("", text);
                    primaryPlain = text;
                    primaryHtml = html;
                    lastSyncedSessionSeq = hostSeq;
                    justPutToSession = false;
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

        long seq;
        synchronized (lock) {
            seq = ++seqCounter;
            localSeq = seq;
            primaryClip = copy;
            primaryPlain = plain;
            primaryHtml = html;
            justPutToSession = true;
        }

        Backend b = backend;
        boolean nativeExported = b.clipSet(seq, plain, html);
        b.sessionPut(seq, SdApkPackage.NAME, plain, html != null ? html : "");
        System.err.println("SDCLIPBOARD=set|seq=" + seq + "|items=" + copy.getItemCount()
                + "|plain_bytes=" + plainBytes + "|html_bytes=" + htmlBytes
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
            lastSyncedSessionSeq = 0L;
            justPutToSession = false;
        }
        Backend b = backend;
        boolean nativeCleared = b.clipClear();
        b.sessionPut(0L, SdApkPackage.NAME, "", "");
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

    /** Called from libsdwindow.so (sdclipboard.c) when Sailfish Wayland selection changes. */
    public static void onHostClip(long seq, String text, String html) {
        INSTANCE.handleHostClip(seq, text, html);
    }

    void handleHostClip(long seq, String text, String html) {
        Backend b = backend;
        if (seq <= 0L && text == null && html == null) {
            boolean hadClip;
            synchronized (lock) {
                waylandSelectionObserved = true;
                hadClip = primaryClip != null;
                primaryClip = null;
                primaryPlain = null;
                primaryHtml = null;
                localSeq = 0L;
                lastSyncedSessionSeq = 0L;
                justPutToSession = false;
            }
            b.sessionPut(0L, SdApkPackage.NAME, "", "");
            System.err.println("SDCLIPBOARD=host_cleared|had_clip=" + hadClip);
            if (hadClip) {
                dispatchChangedListeners();
            }
            return;
        }

        String normHtml = (html != null && !html.isEmpty()) ? html : null;
        String normPlain = text != null ? text : (normHtml != null ? htmlToPlainText(normHtml) : "");
        int plainBytes = utf8Length(normPlain);
        int htmlBytes = utf8Length(normHtml);
        if (plainBytes + htmlBytes > MAX_CLIP_BYTES) {
            System.err.println("SDCLIPBOARD=too_large|bytes=" + (plainBytes + htmlBytes));
            return;
        }

        long pushSeq;
        synchronized (lock) {
            waylandSelectionObserved = true;
            if (primaryClip != null
                    && Objects.equals(normPlain, primaryPlain)
                    && Objects.equals(normHtml, primaryHtml)) {
                System.err.println("SDCLIPBOARD=host_offer_unchanged|plain_bytes=" + plainBytes
                        + "|html_bytes=" + htmlBytes);
                return;
            }
            ClipData incoming = normHtml != null
                    ? ClipData.newHtmlText("", normPlain, normHtml)
                    : ClipData.newPlainText("", normPlain);
            pushSeq = ++seqCounter;
            localSeq = pushSeq;
            primaryClip = incoming;
            primaryPlain = normPlain;
            primaryHtml = normHtml;
            justPutToSession = true;
        }

        b.sessionPut(pushSeq, SdApkPackage.NAME, normPlain, normHtml != null ? normHtml : "");
        System.err.println("SDCLIPBOARD=host_offer|seq=" + seq + "|plain_bytes=" + plainBytes
                + "|html_bytes=" + htmlBytes);
        dispatchChangedListeners();
    }
}

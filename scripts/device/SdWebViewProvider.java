import android.content.Context;
import android.net.Uri;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Bitmap;
import android.graphics.Rect;
import android.view.MotionEvent;
import android.view.KeyEvent;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.ExtractedText;
import android.view.inputmethod.ExtractedTextRequest;
import android.view.inputmethod.InputMethodManager;
import android.text.InputType;
import org.json.JSONObject;
import android.view.View;
import android.webkit.*;
import android.webkit.WebViewProvider.ViewDelegate;
import android.webkit.WebViewProvider.ScrollDelegate;
import java.lang.reflect.*;
import java.util.*;

/**
 * API 28 WebView provider using an isolated host Qt/WPE process. Pixel and event
 * traffic is asynchronous and bounded; the host never creates a visible window.
 * An absent or failed renderer produces an error callback and a diagnostic page.
 * See native/webview/qt-helper/UPSTREAM.md for verified scope and current gaps.
 */
public final class SdWebViewProvider {

    /**
     * Custom {@code onReceivedError} code for "this build has no renderer at all".
     *
     * <p>It is stable, negative and never emitted by a working WebView, so a client
     * can tell the two states apart without matching strings:
     * <ul>
     *   <li>{@code onPageStarted} fired and this code has NOT arrived yet ⇒ <b>loading</b>
     *       (progress stays 0; the placeholder page shows the loading state);</li>
     *   <li>this code arrived ⇒ <b>permanently unrenderable</b>; the load is over and
     *       {@code onPageFinished} will never fire for it.</li>
     * </ul>
     */
    public static final int ERROR_NO_RENDERER = -1001;

    /** Render phases drawn by the provider delegate. */
    static final int PHASE_IDLE = 0;
    static final int PHASE_LOADING = 1;
    static final int PHASE_ERROR_NO_RENDERER = 2;
    static final int PHASE_READY = 3;

    /** Diagnostic shown on screen and in callbacks. Keep in sync with the design doc. */
    static final String RENDERER_STATE = "WebView renderer unavailable (WPE bridge not connected)";
    static final String ERROR_DETAIL = "SailDroid: no WebView rendering engine in this build;"
            + "page content, JavaScript and networking are not executed. See docs/SD-WEBVIEW-DESIGN.md.";


    // ---------------------------------------------------------- evidence colours
    //
    // IRON RULE for every static field of this class: it must be a *literal*
    // (int/String) or a plain-Java object. `SdWebViewProvider.<clinit>` runs in the
    // binder broker too, and that process has no graphics natives: a single
    // `new Paint()` here killed the broker with
    //   UnsatisfiedLinkError: android.graphics.Paint.nInit  -> System.exit(12)
    // and took QQ plus every other launch down with it. Hence the colours are
    // written as ARGB literals instead of Color.rgb(...): even loading
    // android.graphics.Color from <clinit> is needless risk in a graphics-less
    // process. Guard: native/webview/tools/check-clinit-safety.py (runs in the
    // javac wrapper, so it cannot regress silently).
    //
    // The two placeholder states must be distinguishable by a *screenshot*, byte for
    // byte, without OCR and without string matching: the whole canvas is filled with
    // one solid colour per state, so an image check can assert on the modal colour.
    //
    //   idle    bg #10131A  band #455A64  marker #9E9E9E
    //   loading bg #1B2A49  band #2E86DE  marker #00C2A8
    //   error   bg #4A1D1D  band #E74C3C  marker #F1C40F
    //
    // The bottom 12 px bar carries `marker`: a full-width, exact-colour strip that
    // survives JPEG-ish noise in the middle of the frame, so a checker can look at
    // one row and say "this is the placeholder, and this is which state".
    static final int BG_IDLE = 0xFF10131A;
    static final int BG_LOADING = 0xFF1B2A49;
    static final int BG_ERROR = 0xFF4A1D1D;
    static final int BAND_IDLE = 0xFF455A64;
    static final int BAND_LOADING = 0xFF2E86DE;
    static final int BAND_ERROR = 0xFFE74C3C;
    static final int MARKER_IDLE = 0xFF9E9E9E;
    static final int MARKER_LOADING = 0xFF00C2A8;
    static final int MARKER_ERROR = 0xFFF1C40F;
    static final int TEXT_TITLE = 0xFFFFFFFF;
    static final int TEXT_BODY = 0xFFDEE2EA;
    static final int TEXT_MUTED = 0xFF8C94A2;

    static String hex(int argb) { return String.format("#%06X", argb & 0xFFFFFF); }

    /** Minimum {@code WebResourceError} the API23 {@code onReceivedError} overload needs. */
    static final class SdWebResourceError extends WebResourceError {
        private final int code;
        private final CharSequence description;
        SdWebResourceError(int code, String description) {
            this.code = code;
            this.description = description;
        }
        @Override public int getErrorCode() { return code; }
        @Override public CharSequence getDescription() { return description; }
    }

    /**
     * Minimum {@code WebResourceRequest}. There is no engine, so there is nothing
     * real to report: the request is the main-frame GET we were asked to load, with
     * no headers (an engine would fill these in; we do not invent them).
     */
    static final class SdWebResourceRequest implements WebResourceRequest {
        private final Uri uri;
        private boolean mainFrame=true,redirect,gesture;private String method="GET";
        private Map<String,String> headers=Collections.emptyMap();
        SdWebResourceRequest(JSONObject request){this(request.optString("url"));mainFrame=request.optBoolean("mainFrame",true);redirect=request.optBoolean("redirect");gesture=request.optBoolean("gesture");method=request.optString("method","GET");}
        SdWebResourceRequest(String url) {
            Uri parsed;
            try { parsed = Uri.parse(url); } catch (Throwable t) { parsed = Uri.EMPTY; }
            this.uri = parsed;
        }
        SdWebResourceRequest(String url, Map<String,String> headers) {
            this(url);
            if (headers != null) this.headers = Collections.unmodifiableMap(new HashMap<>(headers));
        }
        SdWebResourceRequest(String url, boolean mainFrame) { this(url); this.mainFrame = mainFrame; }
        @Override public Uri getUrl() { return uri; }
        @Override public boolean isForMainFrame() { return mainFrame; }
        @Override public boolean isRedirect() { return redirect; }
        @Override public boolean hasGesture() { return gesture; }
        @Override public String getMethod() { return method; }
        @Override public Map<String, String> getRequestHeaders() { return headers; }
    }

    // ---------------------------------------------------------------- cookies

    // Per-app private cookie mirror, synchronized with the real WebKit session.
    private static SdWebCookies COOKIES;
    static synchronized SdWebCookies cookies(){
        if(COOKIES==null)COOKIES=new SdWebCookies();
        return COOKIES;
    }

    // --------------------------------------------------------------- settings

    /**
     * One settings object per WebView, created once. The previous provider returned
     * a fresh object from every {@code getSettings()} call, so every value the app
     * wrote was silently dropped; a caller that reads back what it wrote must at
     * least see its own values here.
     */
    private static final class Settings extends WebSettings {
        private final Map<String, Object> values = new HashMap<String, Object>();
        Settings() {
            values.put("supportZoom", Boolean.TRUE);
            values.put("mediaGesture", Boolean.TRUE);
            values.put("file", Boolean.TRUE);
            values.put("content", Boolean.TRUE);
            values.put("form", Boolean.TRUE);
            values.put("textZoom", Integer.valueOf(100));
            values.put("standard", "sans-serif");
            values.put("fixed", "monospace");
            values.put("sans", "sans-serif");
            values.put("serif", "serif");
            values.put("cursive", "cursive");
            values.put("fantasy", "fantasy");
            values.put("min", Integer.valueOf(8));
            values.put("minLogical", Integer.valueOf(8));
            values.put("font", Integer.valueOf(16));
            values.put("fixedFont", Integer.valueOf(13));
            values.put("images", Boolean.TRUE);
            values.put("encoding", "UTF-8");
            values.put("cache", Integer.valueOf(WebSettings.LOAD_DEFAULT));
            values.put("mixed", Integer.valueOf(WebSettings.MIXED_CONTENT_NEVER_ALLOW));
            values.put("safeBrowsing", Boolean.TRUE);
        }
        private boolean bool(String k) { Object v = values.get(k); return v instanceof Boolean ? (Boolean) v : false; }
        private int integer(String k) { Object v = values.get(k); return v instanceof Integer ? (Integer) v : 0; }
        private long integer64(String k) { Object v = values.get(k); return v instanceof Long ? (Long) v : 0L; }
        private String string(String k) { Object v = values.get(k); return v == null ? null : String.valueOf(v); }
        private void put(String k, Object v) { values.put(k, v); }

        public void setNavDump(boolean v) { put("nav", v); } public boolean getNavDump() { return bool("nav"); }
        public void setSupportZoom(boolean v) { put("supportZoom", v); } public boolean supportZoom() { return bool("supportZoom"); }
        public void setMediaPlaybackRequiresUserGesture(boolean v) { put("mediaGesture", v); } public boolean getMediaPlaybackRequiresUserGesture() { return bool("mediaGesture"); }
        public void setBuiltInZoomControls(boolean v) { put("builtZoom", v); } public boolean getBuiltInZoomControls() { return bool("builtZoom"); }
        public void setDisplayZoomControls(boolean v) { put("displayZoom", v); } public boolean getDisplayZoomControls() { return bool("displayZoom"); }
        public void setAllowFileAccess(boolean v) { put("file", v); } public boolean getAllowFileAccess() { return bool("file"); }
        public void setAllowContentAccess(boolean v) { put("content", v); } public boolean getAllowContentAccess() { return bool("content"); }
        public void setLoadWithOverviewMode(boolean v) { put("overview", v); } public boolean getLoadWithOverviewMode() { return bool("overview"); }
        public void setEnableSmoothTransition(boolean v) { put("smooth", v); } public boolean enableSmoothTransition() { return bool("smooth"); }
        public void setUseWebViewBackgroundForOverscrollBackground(boolean v) { put("overscroll", v); } public boolean getUseWebViewBackgroundForOverscrollBackground() { return bool("overscroll"); }
        public void setSaveFormData(boolean v) { put("form", v); } public boolean getSaveFormData() { return bool("form"); }
        public void setSavePassword(boolean v) { put("password", v); } public boolean getSavePassword() { return bool("password"); }
        public void setTextZoom(int v) { put("textZoom", v); } public int getTextZoom() { return integer("textZoom"); }
        public void setAcceptThirdPartyCookies(boolean v) { put("thirdParty", v); } public boolean getAcceptThirdPartyCookies() { return bool("thirdParty"); }
        public void setDefaultZoom(ZoomDensity v) { put("defaultZoom", v); } public ZoomDensity getDefaultZoom() { Object v = values.get("defaultZoom"); return v instanceof ZoomDensity ? (ZoomDensity) v : ZoomDensity.MEDIUM; }
        public void setLightTouchEnabled(boolean v) { put("light", v); } public boolean getLightTouchEnabled() { return bool("light"); }
        public void setUserAgent(int v) { put("ua", v); } public int getUserAgent() { return integer("ua"); }
        public void setUseWideViewPort(boolean v) { put("wide", v); } public boolean getUseWideViewPort() { return bool("wide"); }
        public void setSupportMultipleWindows(boolean v) { put("windows", v); } public boolean supportMultipleWindows() { return bool("windows"); }
        public void setLayoutAlgorithm(LayoutAlgorithm v) { put("layout", v); } public LayoutAlgorithm getLayoutAlgorithm() { Object v = values.get("layout"); return v instanceof LayoutAlgorithm ? (LayoutAlgorithm) v : LayoutAlgorithm.NORMAL; }
        public void setStandardFontFamily(String v) { put("standard", v); } public String getStandardFontFamily() { return string("standard"); }
        public void setFixedFontFamily(String v) { put("fixed", v); } public String getFixedFontFamily() { return string("fixed"); }
        public void setSansSerifFontFamily(String v) { put("sans", v); } public String getSansSerifFontFamily() { return string("sans"); }
        public void setSerifFontFamily(String v) { put("serif", v); } public String getSerifFontFamily() { return string("serif"); }
        public void setCursiveFontFamily(String v) { put("cursive", v); } public String getCursiveFontFamily() { return string("cursive"); }
        public void setFantasyFontFamily(String v) { put("fantasy", v); } public String getFantasyFontFamily() { return string("fantasy"); }
        public void setMinimumFontSize(int v) { put("min", v); } public int getMinimumFontSize() { return integer("min"); }
        public void setMinimumLogicalFontSize(int v) { put("minLogical", v); } public int getMinimumLogicalFontSize() { return integer("minLogical"); }
        public void setDefaultFontSize(int v) { put("font", v); } public int getDefaultFontSize() { return integer("font"); }
        public void setDefaultFixedFontSize(int v) { put("fixedFont", v); } public int getDefaultFixedFontSize() { return integer("fixedFont"); }
        public void setLoadsImagesAutomatically(boolean v) { put("images", v); } public boolean getLoadsImagesAutomatically() { return bool("images"); }
        public void setBlockNetworkImage(boolean v) { put("blockImage", v); } public boolean getBlockNetworkImage() { return bool("blockImage"); }
        public void setBlockNetworkLoads(boolean v) { put("blockNetwork", v); } public boolean getBlockNetworkLoads() { return bool("blockNetwork"); }
        public void setJavaScriptEnabled(boolean v) { put("js", v); } public boolean getJavaScriptEnabled() { return bool("js"); }
        public void setAllowUniversalAccessFromFileURLs(boolean v) { put("universal", v); } public boolean getAllowUniversalAccessFromFileURLs() { return bool("universal"); }
        public void setAllowFileAccessFromFileURLs(boolean v) { put("fileUrls", v); } public boolean getAllowFileAccessFromFileURLs() { return bool("fileUrls"); }
        public void setPluginsEnabled(boolean v) { put("plugins", v); } public boolean getPluginsEnabled() { return bool("plugins"); }
        public void setPluginState(PluginState v) { put("pluginState", v); } public PluginState getPluginState() { Object v = values.get("pluginState"); return v instanceof PluginState ? (PluginState) v : PluginState.OFF; }
        public void setDatabasePath(String v) { put("databasePath", v); } public String getDatabasePath() { return string("databasePath"); }
        public void setGeolocationDatabasePath(String v) { put("geoDb", v); }
        public void setAppCacheEnabled(boolean v) { put("appCache", v); }
        public void setAppCachePath(String v) { put("appCachePath", v); }
        public void setAppCacheMaxSize(long v) { put("appCacheMax", v); }
        public void setDatabaseEnabled(boolean v) { put("database", v); } public boolean getDatabaseEnabled() { return bool("database"); }
        public void setDomStorageEnabled(boolean v) { put("dom", v); } public boolean getDomStorageEnabled() { return bool("dom"); }
        public void setGeolocationEnabled(boolean v) { put("geo", v); }
        public void setJavaScriptCanOpenWindowsAutomatically(boolean v) { put("jsWindows", v); } public boolean getJavaScriptCanOpenWindowsAutomatically() { return bool("jsWindows"); }
        public void setDefaultTextEncodingName(String v) { put("encoding", v); } public String getDefaultTextEncodingName() { return string("encoding"); }
        public void setUserAgentString(String v) { put("uaString", v); }
        public String getUserAgentString() {
            String v = string("uaString");
            return v != null ? v : defaultUserAgent();
        }
        public void setNeedInitialFocus(boolean v) { put("initialFocus", v); }
        public void setRenderPriority(RenderPriority v) { put("renderPriority", v); }
        public void setCacheMode(int v) { put("cache", v); } public int getCacheMode() { return integer("cache"); }
        public void setMixedContentMode(int v) { put("mixed", v); } public int getMixedContentMode() { return integer("mixed"); }
        public void setVideoOverlayForEmbeddedEncryptedVideoEnabled(boolean v) { put("videoOverlay", v); }
        public boolean getVideoOverlayForEmbeddedEncryptedVideoEnabled() { return bool("videoOverlay"); }
        public void setOffscreenPreRaster(boolean v) { put("preRaster", v); } public boolean getOffscreenPreRaster() { return bool("preRaster"); }
        public void setSafeBrowsingEnabled(boolean v) { put("safeBrowsing", v); } public boolean getSafeBrowsingEnabled() { return bool("safeBrowsing"); }
        public void setDisabledActionModeMenuItems(int v) { put("disabledActionMode", v); } public int getDisabledActionModeMenuItems() { return integer("disabledActionMode"); }
        public void setForceDark(int v) { put("forceDark", v); } public int getForceDark() { return integer("forceDark"); }
        public void setAlgorithmicDarkeningAllowed(boolean v) { put("algoDarkening", v); } public boolean isAlgorithmicDarkeningAllowed() { return bool("algoDarkening"); }
    }

    static final String DEFAULT_UA =
            "Mozilla/5.0 (Linux; Android 9; SailDroid Build/PQ3A.190801.002; wv) AppleWebKit/537.36 (KHTML, like Gecko) Version/4.0 Chrome/114.0.5735.196 Mobile Safari/537.36";

    static String defaultUserAgent() {
        String model = null;
        try {
            model = android.os.Build.MODEL;
        } catch (Throwable ignored) {
        }
        if (model == null) return DEFAULT_UA;
        StringBuilder clean = new StringBuilder(model.length());
        for (int i = 0; i < model.length(); i++) {
            char c = model.charAt(i);
            if (c >= 0x20 && c <= 0x7E && c != ';' && c != '(' && c != ')') {
                clean.append(c);
            }
        }
        String trimmed = clean.toString().trim();
        if (trimmed.isEmpty() || "unknown".equalsIgnoreCase(trimmed)) return DEFAULT_UA;
        return "Mozilla/5.0 (Linux; Android 9; " + trimmed
                + " Build/PQ3A.190801.002; wv) AppleWebKit/537.36 (KHTML, like Gecko) Version/4.0 Chrome/114.0.5735.196 Mobile Safari/537.36";
    }

    // ------------------------------------------------------------ diagnostics

    private static final java.util.regex.Pattern URL_REDACT =
            java.util.regex.Pattern.compile("(?i)(https?|jsbridge|mqq|intent)://[^\\s|\"<>]+");
    private static final String[] AUDIT_KEYS = {
            "event","status","action","accepted","id","active","frames","renders","elapsed_ms","value"
    };

    private static void log(String line) {
        // URLs in a login flow carry account IDs, tickets and session secrets.
        if (line.indexOf("://") >= 0) {
            line = URL_REDACT.matcher(line).replaceAll("$1://[redacted]");
        }
        System.err.println("SDWEBVIEW=" + line);
    }
    private static String eventAudit(JSONObject event){
        JSONObject safe=new JSONObject();
        try{for(String key:AUDIT_KEYS)if(event.has(key))safe.put(key,event.get(key));}catch(Exception ignored){}
        return safe.toString();
    }

    private static void unsupported(String api) { log("unsupported|" + api); }

    private static Object defaultValue(Class<?> type) {
        if (type == Boolean.TYPE) return Boolean.FALSE;
        if (type == Integer.TYPE) return Integer.valueOf(0);
        if (type == Long.TYPE) return Long.valueOf(0L);
        if (type == Float.TYPE) return Float.valueOf(0f);
        if (type == Double.TYPE) return Double.valueOf(0d);
        if (type == Byte.TYPE) return Byte.valueOf((byte) 0);
        if (type == Short.TYPE) return Short.valueOf((short) 0);
        if (type == Character.TYPE) return Character.valueOf((char) 0);
        if (type == String.class) return "";
        if (type.isArray()) return Array.newInstance(type.getComponentType(), 0);
        return null;
    }

    // Paints must never be created in <clinit>: the binder broker process initializes this
    // class but has no graphics natives (android.graphics.Paint.nInit is missing there), so a
    // throwing class initializer takes the whole broker down with "registry_failed" (exit 12).
    private static Paint PANEL, TITLE, BODY;

    private static void ensurePaints() {
        if (PANEL != null) return;
        Paint panel = new Paint(), title = new Paint(), body = new Paint();
        panel.setStyle(Paint.Style.FILL);
        title.setColor(TEXT_TITLE);
        title.setAntiAlias(true);
        body.setColor(TEXT_BODY);
        body.setAntiAlias(true);
        PANEL = panel;
        TITLE = title;
        BODY = body;
    }

    /** True when {@code client}'s class overrides this method itself (not inherited). */
    private static boolean overrides(Object client, String name, Class<?>... params) {
        try {
            return client.getClass().getMethod(name, params).getDeclaringClass() != WebViewClient.class;
        } catch (Throwable t) {
            return false;
        }
    }

    // -------------------------------------------------------------- one view

    // Active WebView registry (plain Java only — <clinit> must stay graphics-free).
    private static final Object ACTIVE_VIEWS_LOCK = new Object();
    private static final java.util.WeakHashMap<SdWebView, Boolean> ACTIVE_VIEWS =
            new java.util.WeakHashMap<SdWebView, Boolean>();
    private static volatile boolean coverSnapshotActive;

    /** Called by SdWindowSession when visible windows or IME change Z-order. */
    public static void notifyWindowStackChanged() {
        final ArrayList<SdWebView> snapshot;
        synchronized (ACTIVE_VIEWS_LOCK) {
            if (ACTIVE_VIEWS.isEmpty()) return;
            snapshot = new ArrayList<SdWebView>(ACTIVE_VIEWS.keySet());
        }
        for (int i = 0; i < snapshot.size(); i++) {
            final SdWebView wv = snapshot.get(i);
            if (wv != null && !wv.destroyed && wv.view != null) {
                try {
                    wv.view.post(new Runnable() {
                        public void run() { wv.syncZeroCopySurface(); }
                    });
                } catch (Throwable ignored) {}
            }
        }
    }

    /** Called by SdCoverSnapshot right before capturing the View tree so zero-copy
     *  WebViews have a live Bitmap available for the software Cover snapshot. */
    public static void prepareCoverSnapshots() {
        final ArrayList<SdWebView> zeroCopyViews = new ArrayList<SdWebView>();
        synchronized (ACTIVE_VIEWS_LOCK) {
            for (SdWebView wv : ACTIVE_VIEWS.keySet()) {
                if (wv != null && !wv.destroyed && wv.engine != null
                        && wv.engine.isZeroCopyActive() && wv.windowVisible && !wv.paused) {
                    if (wv.webFrame == null || wv.zeroCopyFrameSeq > wv.webFrameSeq) {
                        zeroCopyViews.add(wv);
                    }
                }
            }
        }
        if (zeroCopyViews.isEmpty()) return;
        for (int i = 0; i < zeroCopyViews.size(); i++) {
            SdWebView wv = zeroCopyViews.get(i);
            wv.snapshotLatch = new java.util.concurrent.CountDownLatch(1);
            wv.engine.requestSnapshot();
        }
        long deadline = System.currentTimeMillis() + 80L;
        for (int i = 0; i < zeroCopyViews.size(); i++) {
            SdWebView wv = zeroCopyViews.get(i);
            java.util.concurrent.CountDownLatch latch = wv.snapshotLatch;
            if (latch != null) {
                long rem = deadline - System.currentTimeMillis();
                if (rem > 0L) {
                    try { latch.await(rem, java.util.concurrent.TimeUnit.MILLISECONDS); }
                    catch (InterruptedException ignored) {}
                }
                wv.snapshotLatch = null;
            }
        }
    }

    private static String sanitizeProfileSuffix(String raw) {
        if (raw == null || raw.isEmpty()) return "";
        StringBuilder sb = new StringBuilder(raw.length());
        for (int i = 0; i < raw.length() && sb.length() < 48; i++) {
            char c = raw.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9') || c == '_' || c == '-') {
                sb.append(c);
            } else {
                sb.append('_');
            }
        }
        return sb.toString();
    }

    private static java.io.File resolveWebViewProfileDir(Context ctx) {
        String dirName = "saidroid-webview";
        try {
            Class<?> factory = Class.forName("android.webkit.WebViewFactory");
            Field sufField = factory.getDeclaredField("sDataDirectorySuffix");
            sufField.setAccessible(true);
            Object rawSuf = sufField.get(null);
            if (rawSuf instanceof String && !((String) rawSuf).isEmpty()) {
                String clean = sanitizeProfileSuffix((String) rawSuf);
                if (!clean.isEmpty()) dirName = "saidroid-webview-" + clean;
            } else {
                String proc = SdApkPackage.processName();
                if (proc != null) {
                    int colon = proc.indexOf(':');
                    if (colon > 0 && colon + 1 < proc.length()) {
                        String clean = sanitizeProfileSuffix(proc.substring(colon + 1));
                        if (!clean.isEmpty()) dirName = "saidroid-webview-proc-" + clean;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return ctx.getDir(dirName, 0);
    }

    private static final class SdWebMessagePort extends WebMessagePort {
        SdWebMessagePort peer;
        private WebMessageCallback callback;
        private android.os.Handler handler;
        private volatile boolean closed;

        @Override public void postMessage(final WebMessage message) {
            if (closed) throw new IllegalStateException("Port is already closed");
            final SdWebMessagePort dst = peer;
            if (dst == null || dst.closed) return;
            final WebMessageCallback cb;
            android.os.Handler h;
            synchronized (dst) {
                cb = dst.callback;
                h = dst.handler;
            }
            if (cb == null) return;
            if (h == null) h = new android.os.Handler(android.os.Looper.getMainLooper());
            h.post(new Runnable() {
                @Override public void run() {
                    if (!dst.closed) {
                        try { cb.onMessage(dst, message); } catch (Throwable ignored) {}
                    }
                }
            });
        }

        @Override public synchronized void close() {
            closed = true;
            callback = null;
            handler = null;
        }

        @Override public void setWebMessageCallback(WebMessageCallback cb) {
            setWebMessageCallback(cb, null);
        }

        @Override public synchronized void setWebMessageCallback(WebMessageCallback cb, android.os.Handler h) {
            if (closed) throw new IllegalStateException("Port is already closed");
            this.callback = cb;
            this.handler = h;
        }
    }

    /** Per-WebView state: everything the old provider threw away between calls. */
    private static final class SdWebView {
        final WebView view;
        final WebView.PrivateAccess access;
        final Settings settings = new Settings();
        final SdWebInterfaces interfaces=new SdWebInterfaces();
        final SdWebCookies.Listener cookieListener;
        boolean commitPending;
        boolean pageStartedDispatched;
        boolean pendingReload;
        String url = "";
        String committedUrl = "";
        String title = "";
        WebViewClient client;
        WebChromeClient chrome;
        DownloadListener download;
        int frameW, frameH;
        SdWebEngine engine;
        Bitmap webFrame;
        long webFrameSeq, zeroCopyFrameSeq;
        volatile java.util.concurrent.CountDownLatch snapshotLatch;
        boolean overlayFallback;
        int lastSubX = Integer.MIN_VALUE, lastSubY = Integer.MIN_VALUE, lastSubW = -1, lastSubH = -1;
        boolean lastSubVisible;
        final int[] screenLoc = new int[2];
        final Rect myScreenRect = new Rect();
        final Rect sibScreenRect = new Rect();
        int progress, contentHeight, scrollY;
        boolean canBack, canForward, paused;
        boolean windowVisible=true;
        int scriptSequence;
        final Map<Integer, ValueCallback<String>> scripts = new HashMap<Integer, ValueCallback<String>>();
        boolean destroyed;
        boolean editorActive;
        String editorText="";
        int editorCursor,editorAnchor,editorPurpose,editorHints,editorEpoch;
        Runnable pendingImeHide;
        int activeTouchPointerId = MotionEvent.INVALID_POINTER_ID;
        InputMethodConnection inputConnection;
        int phase = PHASE_IDLE;
        int errorCode=ERROR_NO_RENDERER;
        String errorDetail=ERROR_DETAIL;
        /**
         * The WebView paints its own background before onDraw, so colouring the view keeps the
         * state visible even when the host never reaches {@code WebView.onDraw} (measured: QQ's
         * com.tencent.smtt.sdk.WebView$a never triggers the draw callback, leaving a white hole).
         */
        private void applyPhaseBackground(int argb) {
            if (view == null) return;
            try {
                view.setBackgroundColor(argb);
                view.invalidate();
            } catch (Throwable t) {
                log("phase_background_failed|" + t.getClass().getName());
            }
        }
        long loadStartedAt;
        int drawSeq, webDrawSeq;
        int dispatchSeq;
        int diagDumps;
        int loggedPhase = -1;

        SdWebView(WebView view, WebView.PrivateAccess access) {
            this.view=view;this.access=access;
            cookieListener=new SdWebCookies.Listener(){public void changed(JSONObject operation){command(operation);}};
            cookies().attach(cookieListener);
            synchronized (ACTIVE_VIEWS_LOCK) { ACTIVE_VIEWS.put(this, Boolean.TRUE); }
        }

        private static boolean isVisibleDrawable(android.graphics.drawable.Drawable d) {
            if (d == null) return false;
            if (d instanceof android.graphics.drawable.ColorDrawable) {
                return (((android.graphics.drawable.ColorDrawable) d).getColor() >>> 24) > 0;
            }
            return d.getOpacity() != android.graphics.PixelFormat.TRANSPARENT;
        }

        private static boolean hasVisibleDrawingContent(android.view.View v, Rect targetRect,
                                                        int[] tmpLoc, Rect tmpRect, int depth) {
            if (v == null || depth > 16 || v.getVisibility() != View.VISIBLE
                    || v.getAlpha() <= 0.01f || v.getWidth() < 1 || v.getHeight() < 1) {
                return false;
            }
            v.getLocationOnScreen(tmpLoc);
            tmpRect.set(tmpLoc[0], tmpLoc[1], tmpLoc[0] + v.getWidth(), tmpLoc[1] + v.getHeight());
            if (!Rect.intersects(targetRect, tmpRect)) return false;
            if (!v.willNotDraw() || isVisibleDrawable(v.getBackground()) || isVisibleDrawable(v.getForeground())) {
                return true;
            }
            if (v instanceof android.view.ViewGroup) {
                android.view.ViewGroup vg = (android.view.ViewGroup) v;
                int n = vg.getChildCount();
                for (int i = 0; i < n; i++) {
                    if (hasVisibleDrawingContent(vg.getChildAt(i), targetRect, tmpLoc, tmpRect, depth + 1)) {
                        return true;
                    }
                }
            }
            return false;
        }

        private final int[] sibScreenLoc = new int[2];

        private boolean hasInWindowOverlay() {
            if (view == null || customFullscreenView != null) return true;
            if (view.getAlpha() < 0.99f || view.getRotation() != 0f
                    || view.getScaleX() != 1f || view.getScaleY() != 1f) {
                return true;
            }
            int w = view.getWidth(), h = view.getHeight();
            if (w < 1 || h < 1) return false;
            view.getLocationOnScreen(screenLoc);
            myScreenRect.set(screenLoc[0], screenLoc[1], screenLoc[0] + w, screenLoc[1] + h);
            android.view.View current = view;
            android.view.ViewParent parent = current.getParent();
            while (parent instanceof android.view.ViewGroup) {
                android.view.ViewGroup vg = (android.view.ViewGroup) parent;
                if (vg.getAlpha() < 0.99f || vg.getRotation() != 0f
                        || vg.getScaleX() != 1f || vg.getScaleY() != 1f) {
                    return true;
                }
                int idx = vg.indexOfChild(current);
                int count = vg.getChildCount();
                for (int i = idx + 1; i < count; i++) {
                    android.view.View sib = vg.getChildAt(i);
                    if (hasVisibleDrawingContent(sib, myScreenRect, sibScreenLoc, sibScreenRect, 0)) {
                        return true;
                    }
                }
                current = vg;
                parent = vg.getParent();
            }
            return false;
        }

        boolean isOverlaid() {
            if (view == null) return true;
            return SdWindowSession.hasOverlayAbove(view) || hasInWindowOverlay();
        }

        void syncZeroCopySurface() {
            if (engine == null) return;
            if (destroyed || view == null) {
                if (lastSubVisible) {
                    lastSubVisible = false;
                    SdWindowHost.setWebViewLayout(engine.getViewId(), 0, 0, 0, 0, false);
                }
                return;
            }
            boolean overlaid = isOverlaid();
            if (overlaid != overlayFallback) {
                overlayFallback = overlaid;
                engine.setTransportMode(overlaid ? "shm3" : "auto");
                log("overlay_fallback|view=" + engine.getViewId() + "|overlaid=" + overlaid
                        + "|transport=" + engine.getActiveTransport());
            }
            int w = view.getWidth(), h = view.getHeight();
            view.getLocationOnScreen(screenLoc);
            int x = screenLoc[0], y = screenLoc[1];
            boolean showSub = windowVisible && !paused && !overlaid && engine.isZeroCopyActive() && w > 0 && h > 0;
            if (showSub != lastSubVisible || (showSub && (x != lastSubX || y != lastSubY || w != lastSubW || h != lastSubH))) {
                lastSubVisible = showSub;
                lastSubX = x; lastSubY = y; lastSubW = w; lastSubH = h;
                SdWindowHost.setWebViewLayout(engine.getViewId(), x, y, w, h, showSub);
            }
        }

        boolean startEngine() {
            if (destroyed || view == null || !SdWebEngine.available()) return false;
            if (engine != null) return true;
            engine = new SdWebEngine(resolveWebViewProfileDir(view.getContext()),
                    frameW > 0 ? frameW : SdDisplayShim.WIDTH,
                    frameH > 0 ? frameH : SdDisplayShim.HEIGHT, new SdWebEngine.ZeroCopyListener() {
                public void frame(Bitmap bitmap, long seq) {
                    if (destroyed) return;
                    webFrame = bitmap;
                    webFrameSeq = seq;
                    java.util.concurrent.CountDownLatch latch = snapshotLatch;
                    if (latch != null) latch.countDown();
                    view.postInvalidateOnAnimation();
                    if (customFullscreenView != null) customFullscreenView.postInvalidateOnAnimation();
                    if(commitPending){commitPending=false;if(client!=null)client.onPageCommitVisible(view,committedUrl.isEmpty()?url:committedUrl);}

                    if (seq <= 3 || seq % 60 == 0) log("frame|seq=" + seq + "|w=" + bitmap.getWidth() + "|h=" + bitmap.getHeight());
                }
                public void zeroCopyFrame(String format, int w, int h, long seq) {
                    if (destroyed) return;
                    zeroCopyFrameSeq = seq;
                    syncZeroCopySurface();
                    if(commitPending){commitPending=false;if(client!=null)client.onPageCommitVisible(view,committedUrl.isEmpty()?url:committedUrl);}
                    if (seq <= 3 || seq % 60 == 0) log("frame|transport=" + format + "|seq=" + seq + "|w=" + w + "|h=" + h);
                }
                public void transportChanged(String mode) {
                    if (destroyed) return;
                    syncZeroCopySurface();
                    if ("shm3".equals(mode)) view.postInvalidateOnAnimation();
                    log("transport|mode=" + mode + "|overlay_fallback=" + overlayFallback);
                }
                public void event(JSONObject event) {
                    if (destroyed) return;
                    String kind = event.optString("event");
                    if(kind.equals("editor")){editorState(event);return;}
                    if(kind.equals("navigation")){navigation(event);return;}
                    if(kind.equals("js_interface")){
                        final int id=event.optInt("id");interfaces.call(event.optJSONObject("request"),new SdWebInterfaces.Reply(){public void send(JSONObject response){
                            try{command(new JSONObject().put("op","js_interface_reply").put("id",id).put("confirmed",true).put("text",response.toString()));}catch(Exception ignored){}
                        }});return;
                    }
                    if(kind.equals("resource_intercept")){
                        handleDynamicResourceIntercept(event);return;
                    }
                    if(kind.equals("js_dialog")){scriptDialog(event);return;}
                    if(kind.equals("download")){handleDownloadEvent(event);return;}
                    if(kind.equals("file_chooser")){handleNativeFileChooser(event);return;}
                    if(kind.equals("cookies")){cookies().nativeSnapshot(event.optJSONArray("entries"),event.optLong("version"));return;}
                    if(kind.equals("document_committed")){
                        String committed=event.optString("url","");
                        if(!committed.isEmpty())url=committed;
                        committedUrl=url;
                        commitPending=true;phase=PHASE_LOADING;pageStartedDispatched=true;
                        boolean isReload=pendingReload;pendingReload=false;
                        if(client!=null){
                            client.onPageStarted(view,committedUrl,null);
                            client.doUpdateVisitedHistory(view,committedUrl,isReload);
                        }
                        log("engine_event|" + eventAudit(event));
                        return;
                    }
                    if (kind.equals("title")) {
                        title = event.optString("title");
                        if (chrome != null) chrome.onReceivedTitle(view, title);
                    } else if (kind.equals("url")) {
                        String prevUrl = url;
                        url = event.optString("url", url);
                        if (!committedUrl.isEmpty() && (pageStartedDispatched || phase == PHASE_READY)
                                && !url.isEmpty() && !url.equals(prevUrl) && client != null) {
                            client.doUpdateVisitedHistory(view, url, false);
                        }
                    }
                    else if (kind.equals("progress")) {
                        progress = event.optInt("value"); if (chrome != null) chrome.onProgressChanged(view,progress);
                    } else if (kind.equals("history")) {
                        canBack = event.optBoolean("back"); canForward = event.optBoolean("forward");
                    } else if (kind.equals("scroll")) {
                        scrollY = event.optInt("y");contentHeight = event.optInt("height");
                    } else if (kind.equals("eval")) {
                        ValueCallback<String> callback = scripts.remove(event.optInt("id"));
                        if (callback != null) callback.onReceiveValue(event.optString("result","null"));
                    } else if (kind.equals("load")) {
                        int status=event.optInt("status");
                        if (status == 0) {
                            // Defer onPageStarted until document_committed (WEBKIT_LOAD_COMMITTED):
                            // WPE emits LoadStartedStatus provisionally while the outgoing document's
                            // DOMWindow and URL are still active, so scripts evaluated in onPageStarted
                            // would run on the old page and be discarded on commit.
                            committedUrl="";commitPending=false;phase=PHASE_LOADING;pageStartedDispatched=false;
                        } else if (status == 1) {
                            commitPending=false;pageStartedDispatched=false;pendingReload=false;
                        } else if (status == 2 && phase != PHASE_ERROR_NO_RENDERER) {
                            String finishedUrl=event.optString("url","");
                            if(!finishedUrl.isEmpty())url=finishedUrl;
                            if(!pageStartedDispatched){
                                committedUrl=url;
                                boolean isReload=pendingReload;pendingReload=false;
                                pageStartedDispatched=true;
                                if(client!=null){
                                    client.onPageStarted(view,url,null);
                                    client.doUpdateVisitedHistory(view,url,isReload);
                                }
                            }
                            phase=PHASE_READY;progress=100;pageStartedDispatched=false;injectPageCompatShim();
                            finishResourceDocument();
                            if (client != null) client.onPageFinished(view,url);
                            if (System.getenv("SAILDROID_WEBVIEW_DIAGNOSTICS")!=null) {
                                view.postDelayed(new Runnable(){public void run(){try{command(new JSONObject().put("op","stats"));}catch(Exception ignored){}}},3000);
                                view.postDelayed(new Runnable(){public void run(){try{command(new JSONObject().put("op","stats"));}catch(Exception ignored){}}},6000);
                            }
                        } else if (status == 3) {
                            discardDeferredResourceScripts();
                            String failedUrl = event.optString("url", url);
                            if (failedUrl != null && (failedUrl.startsWith("http://") || failedUrl.startsWith("https://")
                                    || failedUrl.startsWith("file://") || failedUrl.startsWith("data:") || failedUrl.startsWith("about:"))) {
                                if (!pageStartedDispatched && phase != PHASE_ERROR_NO_RENDERER && client != null) {
                                    pageStartedDispatched = true;url = failedUrl;client.onPageStarted(view, failedUrl, null);
                                }
                                commitPending = false;pendingReload = false;pageStartedDispatched = false;
                                failLoad(failedUrl, WebViewClient.ERROR_UNKNOWN, event.optString("error", "page load failed"));
                            } else {
                                log("load_ignored_custom_scheme|status=3");
                            }
                        }
                    } else if (kind.equals("error")) engineFailed(event.optString("message","engine error"));
                    log("engine_event|" + eventAudit(event));
                }
                public void failed(String reason) { if (!destroyed) engineFailed(reason); }
            });
            log("engine_started|renderer=qt-wpe|isolated=true");
            return true;
        }
        private final Rect editorFocusRect = new Rect();
        private float touchStartX, touchStartY;
        private boolean touchInterceptReleased;

        private InputMethodManager inputManager(){return(InputMethodManager)view.getContext().getSystemService(Context.INPUT_METHOD_SERVICE);}
        private void editorState(JSONObject state){
            int epoch=state.optInt("epoch");boolean active=state.optBoolean("active");
            if(epoch<editorEpoch)return;
            boolean changed=epoch!=editorEpoch||editorActive!=active||editorPurpose!=state.optInt("purpose")||editorHints!=state.optInt("hints");
            editorEpoch=epoch;editorActive=active;editorPurpose=state.optInt("purpose");editorHints=state.optInt("hints");
            editorText=state.optString("text");editorCursor=Math.max(0,Math.min(editorText.length(),state.optInt("cursor")));editorAnchor=Math.max(0,Math.min(editorText.length(),state.optInt("anchor")));
            int rx=state.optInt("x",0),ry=state.optInt("y",0),rw=state.optInt("width",0),rh=state.optInt("height",0);
            if(active&&(rx>0||ry>0||rw>0||rh>0)){
                float density=Math.max(1f,view.getResources().getDisplayMetrics().density);
                int vw=Math.max(1,view.getWidth()),vh=Math.max(1,view.getHeight());
                // WPE WebKit cursor area is in CSS pixels when page uses deviceScale.
                boolean cssCoords=(ry+Math.max(1,rh))<=Math.ceil(vh/density)+4;
                float scale=cssCoords?density:1f;
                int left=Math.max(0,Math.min(vw-1,Math.round(rx*scale)));
                int top=Math.max(0,Math.min(vh-1,Math.round(ry*scale)));
                int right=Math.max(left+1,Math.min(vw,Math.round((rx+Math.max(4,rw))*scale)));
                int bottom=Math.max(top+1,Math.min(vh,Math.round((ry+Math.max(20,rh))*scale)));
                editorFocusRect.set(left,top,right,bottom);
            }else if(!active){
                editorFocusRect.setEmpty();
            }
            if(inputConnection!=null&&inputConnection.epoch==epoch)inputConnection.updateMirror();
            InputMethodManager imm=inputManager();
            if(active){
                if(pendingImeHide!=null){view.removeCallbacks(pendingImeHide);pendingImeHide=null;}
                view.setFocusableInTouchMode(true);view.requestFocusFromTouch();view.requestFocus();
                if(!editorFocusRect.isEmpty()){
                    try{view.requestRectangleOnScreen(new Rect(editorFocusRect),false);}catch(Throwable ignored){}
                }
                if(imm!=null){
                    if(changed||!imm.isActive(view))imm.restartInput(view);
                    imm.updateSelection(view,editorCursor,editorAnchor,-1,-1);
                    if((editorHints&32)==0&&view.hasWindowFocus())imm.showSoftInput(view,InputMethodManager.SHOW_IMPLICIT);
                }
            }else if(imm!=null&&imm.isActive(view)){
                if(pendingImeHide!=null)view.removeCallbacks(pendingImeHide);
                pendingImeHide=new Runnable(){
                    public void run(){
                        pendingImeHide=null;
                        if(!destroyed&&!editorActive){
                            InputMethodManager cur=inputManager();
                            if(cur!=null&&cur.isActive(view)){
                                cur.hideSoftInputFromWindow(view.getWindowToken(),0);
                                cur.restartInput(view);
                            }
                        }
                    }
                };
                view.postDelayed(pendingImeHide,80L);
            }
            View focus=view.getRootView().findFocus();
            log("editor_state|active="+active+"|epoch="+epoch+"|purpose="+editorPurpose+"|window_focus="+view.hasWindowFocus()+"|has_focus="+view.hasFocus()+"|focused_view="+(focus==null?"none":focus.getClass().getName())+"|served="+(imm!=null&&imm.isActive(view)));
        }
        InputMethodConnection createInputConnection(EditorInfo out){
            log("input_connection_requested|active="+editorActive+"|has_focus="+view.hasFocus()+"|out="+(out!=null));
            if(out==null||!editorActive)return null;
            out.packageName=SdApkPackage.NAME;out.fieldId=view.getId();out.initialSelStart=editorCursor;out.initialSelEnd=editorAnchor;
            out.inputType=InputType.TYPE_CLASS_TEXT;
            if(editorPurpose==6)out.inputType|=InputType.TYPE_TEXT_VARIATION_PASSWORD;
            else if(editorPurpose==4)out.inputType|=InputType.TYPE_TEXT_VARIATION_URI;
            else if(editorPurpose==5)out.inputType|=InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
            else if(editorPurpose==3)out.inputType=InputType.TYPE_CLASS_PHONE;
            else if(editorPurpose==1||editorPurpose==2)out.inputType=InputType.TYPE_CLASS_NUMBER;
            if((editorHints&1)==0)out.inputType|=InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            out.imeOptions=EditorInfo.IME_ACTION_DONE|EditorInfo.IME_FLAG_NO_EXTRACT_UI;
            inputConnection=new InputMethodConnection(view);log("input_connection|epoch="+editorEpoch+"|purpose="+editorPurpose);return inputConnection;
        }
        final class InputMethodConnection extends BaseInputConnection{
            final int epoch=editorEpoch;
            final android.text.Editable mirror=new android.text.SpannableStringBuilder();
            boolean closed;
            InputMethodConnection(View target){super(target,true);updateMirror();}
            void updateMirror(){
                if(closed||epoch!=editorEpoch)return;
                if(!mirror.toString().equals(editorText)){mirror.replace(0,mirror.length(),editorText);BaseInputConnection.removeComposingSpans(mirror);}
                android.text.Selection.setSelection(mirror,editorCursor,editorAnchor);
            }
            @Override public android.text.Editable getEditable(){return mirror;}
            private boolean valid(){return!closed&&editorActive&&epoch==editorEpoch;}
            private boolean send(String op,JSONObject packet){if(!valid())return false;try{packet.put("op",op).put("epoch",epoch);return command(packet);}catch(Exception e){return false;}}
            public boolean commitText(CharSequence text,int pos){try{if(!valid())return false;super.commitText(text==null?"":text,pos);return send("ime_commit",new JSONObject().put("text",text==null?"":text.toString()));}catch(Exception e){return false;}}
            public boolean setComposingText(CharSequence text,int pos){try{if(!valid())return false;super.setComposingText(text==null?"":text,pos);return send("ime_preedit",new JSONObject().put("text",text==null?"":text.toString()).put("cursor",pos));}catch(Exception e){return false;}}
            public boolean finishComposingText(){if(!valid())return false;super.finishComposingText();return send("ime_finish",new JSONObject());}
            public boolean deleteSurroundingText(int before,int after){try{if(!valid()||before<0||after<0)return false;super.deleteSurroundingText(before,after);return send("ime_delete",new JSONObject().put("before",before).put("after",after));}catch(Exception e){return false;}}
            public boolean setSelection(int start,int end){try{if(!valid()||start<0||end<0||start>mirror.length()||end>mirror.length())return false;super.setSelection(start,end);return send("ime_select",new JSONObject().put("start",start).put("end",end));}catch(Exception e){return false;}}
            public boolean sendKeyEvent(KeyEvent event){try{return send("ime_key",new JSONObject().put("code",event.getKeyCode()).put("down",event.getAction()==KeyEvent.ACTION_DOWN).put("unicode",event.getUnicodeChar()).put("modifiers",event.getMetaState()));}catch(Exception e){return false;}}
            public boolean performEditorAction(int action){try{return send("ime_key",new JSONObject().put("code",KeyEvent.KEYCODE_ENTER).put("down",true))&&send("ime_key",new JSONObject().put("code",KeyEvent.KEYCODE_ENTER).put("down",false));}catch(Exception e){return false;}}
            public ExtractedText getExtractedText(ExtractedTextRequest request,int flags){if(!valid())return null;ExtractedText value=new ExtractedText();value.text=mirror.toString();value.startOffset=0;value.selectionStart=android.text.Selection.getSelectionStart(mirror);value.selectionEnd=android.text.Selection.getSelectionEnd(mirror);value.partialStartOffset=-1;value.partialEndOffset=-1;return value;}
            public boolean requestCursorUpdates(int mode){return valid();}
            public void closeConnection(){closed=true;super.closeConnection();}
        }

        void engineFailed(String reason) {
            if(engine != null){SdWindowHost.removeWebView(engine.getViewId());engine.close();}
            engine=null;webFrame=null;lastSubVisible=false;overlayFallback=false;
            log("engine_failed|reason=" + reason);
            for(ValueCallback<String> callback:scripts.values())if(callback!=null)callback.onReceiveValue(null);
            scripts.clear();phase=PHASE_LOADING;failLoad(url,WebViewClient.ERROR_UNKNOWN,"SailDroid WebView engine failed: "+reason);
        }
        boolean command(JSONObject packet) { return engine != null && engine.send(packet); }
        static String sanitizeUserAgent(String raw) {
            if (raw == null || raw.isEmpty()) return defaultUserAgent();
            StringBuilder clean = new StringBuilder(raw.length());
            boolean changed = false;
            for (int i = 0; i < raw.length(); i++) {
                char c = raw.charAt(i);
                if (c >= 0x20 && c <= 0x7E) {
                    clean.append(c);
                } else if (c == '\t' || c == '\r' || c == '\n') {
                    clean.append(' ');
                    changed = true;
                } else {
                    changed = true;
                }
            }
            String out = changed ? clean.toString().trim() : raw.trim();
            return out.isEmpty() ? defaultUserAgent() : out;
        }
        void configureEngine() throws Exception {
            command(new JSONObject().put("op","settings").put("javascript",settings.getJavaScriptEnabled()).put("deviceScale",view.getResources().getDisplayMetrics().density)
                .put("javascriptWindows",settings.getJavaScriptCanOpenWindowsAutomatically())
                .put("images",!settings.values.containsKey("images") || settings.getLoadsImagesAutomatically())
                .put("storage",settings.getDomStorageEnabled())
                .put("userAgent",sanitizeUserAgent(settings.getUserAgentString())));
            command(new JSONObject().put("op","interfaces").put("interfaces",interfaces.description()));
            command(cookies().snapshot());
        }
        private static byte[] readInterceptedBody(WebResourceResponse response, int limit)
                throws java.io.IOException {
            java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
            try (java.io.InputStream input = response.getData()) {
                if (input != null) {
                    byte[] buffer = new byte[16384];
                    int count;
                    while ((count = input.read(buffer)) != -1) {
                        if (bytes.size() + count > limit)
                            throw new java.io.IOException("intercepted resource exceeds limit");
                        bytes.write(buffer, 0, count);
                    }
                }
            }
            return bytes.toByteArray();
        }

        private static String inferInterceptedMime(String url, String rawMime) {
            if (rawMime != null && rawMime.matches("[A-Za-z0-9.+_-]+/[A-Za-z0-9.+_-]+")) return rawMime;
            String path = url == null ? "" : url.toLowerCase();
            int q = path.indexOf('?');
            if (q >= 0) path = path.substring(0, q);
            if (path.endsWith(".js") || path.endsWith(".mjs")) return "application/javascript";
            if (path.endsWith(".css")) return "text/css";
            if (path.endsWith(".json")) return "application/json";
            if (path.endsWith(".html") || path.endsWith(".htm")) return "text/html";
            if (path.endsWith(".svg")) return "image/svg+xml";
            if (path.endsWith(".png")) return "image/png";
            if (path.endsWith(".jpg") || path.endsWith(".jpeg")) return "image/jpeg";
            if (path.endsWith(".webp")) return "image/webp";
            if (path.endsWith(".gif")) return "image/gif";
            if (path.endsWith(".woff2")) return "font/woff2";
            if (path.endsWith(".woff")) return "font/woff";
            return "application/octet-stream";
        }

        private static final java.util.concurrent.ExecutorService subresourcePool =
            java.util.concurrent.Executors.newFixedThreadPool(4, new java.util.concurrent.ThreadFactory() {
                private int idx = 0;
                @Override public Thread newThread(Runnable r) {
                    Thread t = new Thread(r, "sd-webview-subres-" + (++idx));
                    t.setDaemon(true);
                    return t;
                }
            });
        private static final android.os.Handler mainHandler =
            new android.os.Handler(android.os.Looper.getMainLooper());

        private void handleDynamicResourceIntercept(final JSONObject event) {
            final int id = event.optInt("id");
            final JSONObject req = event.optJSONObject("request");
            final String targetUrl = req != null ? req.optString("url", "") : "";
            final WebViewClient current = client;
            if (current == null || targetUrl.isEmpty()) {
                try { command(new JSONObject().put("op", "js_interface_reply").put("id", id).put("confirmed", true).put("text", "{\"ok\":false}")); } catch (Exception ignored) {}
                return;
            }
            subresourcePool.execute(() -> {
                JSONObject reply = new JSONObject();
                try {
                    WebResourceResponse response = current.shouldInterceptRequest(view, new SdWebResourceRequest(targetUrl, false));
                    if (response != null) {
                        byte[] data = readInterceptedBody(response, 6 * 1024 * 1024);
                        String mime = inferInterceptedMime(targetUrl, response.getMimeType());
                        int status = response.getStatusCode();
                        reply.put("ok", true)
                            .put("mime", mime)
                            .put("status", status > 0 ? status : 200)
                            .put("body", android.util.Base64.encodeToString(data, android.util.Base64.NO_WRAP));
                    } else {
                        reply.put("ok", false);
                    }
                } catch (Exception failure) {
                    try { reply.put("ok", false); } catch (Exception ignored) {}
                    log("resource_intercept_failed|dynamic=true|type=" + failure.getClass().getSimpleName());
                }
                final String payload = reply.toString();
                mainHandler.post(() -> {
                    if (!destroyed) {
                        try {
                            command(new JSONObject().put("op", "js_interface_reply").put("id", id).put("confirmed", true).put("text", payload));
                        } catch (Exception ignored) {}
                    }
                });
            });
        }

        /** Resolve static HTML script and stylesheet requests through the app client.
         * WebKit's load-bytes API cannot apply Android's callbacks to its subresources.
         * Inlined data URLs cover the initial document assets without issuing DNS
         * requests for application-local hosts. Dynamic fetches need an engine hook.
         */
        private byte[] interceptDocumentAssets(WebViewClient current, String target,
                                               byte[] body, String encoding)
                throws Exception {
            String html = new String(body, encoding);
            java.util.regex.Pattern tags = java.util.regex.Pattern.compile(
                "(?is)<(?:script|link)\\b[^>]*>");
            java.util.regex.Pattern attrs = java.util.regex.Pattern.compile(
                "(?is)\\b(?:src|href)\\s*=\\s*(?:\"([^\"]*)\"|'([^']*)'|([^\\s>]+))");
            java.util.regex.Matcher matcher = tags.matcher(html);
            StringBuffer output = new StringBuffer();
            Map<String,String> cache = new HashMap<>();
            int total = body.length;
            while (matcher.find()) {
                String tag = matcher.group();
                java.util.regex.Matcher attr = attrs.matcher(tag);
                if (!attr.find()) continue;
                String relative = attr.group(1) != null ? attr.group(1)
                        : attr.group(2) != null ? attr.group(2) : attr.group(3);
                String address;
                try { address = new java.net.URI(target).resolve(relative).toString(); }
                catch (Exception invalid) { continue; }
                if (!address.startsWith("https://") && !address.startsWith("http://")) continue;
                String replacement = cache.get(address);
                if (replacement == null && !cache.containsKey(address)) {
                    WebResourceResponse response =
                            current.shouldInterceptRequest(view, new SdWebResourceRequest(address, false));
                    if (response != null) {
                        String type = response.getMimeType();
                        if (type == null || !type.matches("[A-Za-z0-9.+_-]+/[A-Za-z0-9.+_-]+"))
                            type = relative.endsWith(".css") ? "text/css" : "application/javascript";
                        byte[] data = readInterceptedBody(response, 3 * 1024 * 1024);
                        replacement = "data:" + type + ";base64,"
                            + android.util.Base64.encodeToString(data, android.util.Base64.NO_WRAP);
                        total += replacement.length();
                        if (total > 9 * 1024 * 1024)
                            throw new java.io.IOException("intercepted document assets exceed limit");
                        log("resource_intercepted|main_frame=false|bytes=" + data.length);
                    }
                    cache.put(address, replacement);
                }
                if (replacement != null) {
                    int equals = tag.indexOf('=', attr.start());
                    tag = tag.substring(0, equals + 1) + "\"" + replacement + "\"" + tag.substring(attr.end());
                    matcher.appendReplacement(output, java.util.regex.Matcher.quoteReplacement(tag));
                }
            }
            matcher.appendTail(output);
            byte[] result = output.toString().getBytes(encoding);
            if (result.length > 10 * 1024 * 1024)
                throw new java.io.IOException("intercepted document exceeds transport limit");
            return result;
        }

        private long resourceLoadGeneration;
        private boolean resourceDocumentPending;
        private final List<JSONObject> deferredResourceScripts = new ArrayList<>();

        private void discardDeferredResourceScripts() {
            for (JSONObject script : deferredResourceScripts) {
                ValueCallback<String> callback = scripts.remove(script.optInt("id"));
                if (callback != null) callback.onReceiveValue(null);
            }
            deferredResourceScripts.clear();
            resourceDocumentPending = false;
        }

        private void evaluateResourceScript(JSONObject script) {
            if (resourceDocumentPending && deferredResourceScripts.size() < 128)
                deferredResourceScripts.add(script);
            else command(script);
        }

        private void finishResourceDocument() {
            resourceDocumentPending = false;
            for (JSONObject script : deferredResourceScripts) command(script);
            deferredResourceScripts.clear();
        }

        private void dispatchMainResource(final String target, final Map<String,String> headers,
                                          final JSONObject fallback) {
            discardDeferredResourceScripts();
            final long generation = ++resourceLoadGeneration;
            final WebViewClient current = client;
            if (current == null || (!overrides(current, "shouldInterceptRequest", WebView.class, WebResourceRequest.class)
                    && !overrides(current, "shouldInterceptRequest", WebView.class, String.class))) {
                command(fallback);
                return;
            }
            resourceDocumentPending = true;
            final SdWebResourceRequest request = new SdWebResourceRequest(target, headers);
            subresourcePool.execute(() -> {
                JSONObject result = fallback;
                boolean intercepted = false;
                try {
                    WebResourceResponse response = current.shouldInterceptRequest(view, request);
                    if (response != null) {
                        byte[] bytes = readInterceptedBody(response, 6 * 1024 * 1024);
                        String mime = response.getMimeType();
                        if (mime != null && mime.equalsIgnoreCase("text/html")) {
                            String encoding = response.getEncoding();
                            if (encoding == null) encoding = "UTF-8";
                            bytes = interceptDocumentAssets(current, target, bytes, encoding);
                        }
                        result = new JSONObject().put("op", "load")
                            .put("url", target).put("intercepted", true)
                            .put("body", android.util.Base64.encodeToString(bytes, android.util.Base64.NO_WRAP))
                            .put("mime", response.getMimeType() == null ? "text/html" : response.getMimeType())
                            .put("encoding", response.getEncoding() == null ? "UTF-8" : response.getEncoding())
                            .put("status", response.getStatusCode());
                        intercepted = true;
                        log("resource_intercepted|main_frame=true|bytes=" + bytes.length + "|status=" + response.getStatusCode());
                    }
                } catch (Exception failure) {
                    log("resource_intercept_failed|type=" + failure.getClass().getSimpleName());
                }
                final JSONObject load = result;
                final boolean wasIntercepted = intercepted;
                mainHandler.post(() -> {
                    if (destroyed || generation != resourceLoadGeneration) return;
                    if (!command(load)) {
                        engineFailed("intercepted resource dispatch failed");
                        return;
                    }
                    if (!wasIntercepted) finishResourceDocument();
                });
            });
        }

        boolean engineLoad(String target,String html,String base){return engineLoad(target,html,base,null);}
        boolean engineLoad(String target, String html, String base,Map<String,String> headers) {
            if (!startEngine()) return false;
            try {
                configureEngine();
                JSONObject load=new JSONObject().put("op","load");
                if(html != null)load.put("html",html).put("base",base == null ? "about:blank" : base);
                else {load.put("url",target);if(headers!=null)load.put("headers",new JSONObject(headers));}
                phase=PHASE_LOADING;progress=0;url=target;committedUrl="";commitPending=false;pageStartedDispatched=false;pendingReload=false;loadStartedAt=System.currentTimeMillis();
                if (html == null) dispatchMainResource(target, headers, load);
                else { ++resourceLoadGeneration; discardDeferredResourceScripts(); command(load); }
                updateVisibility();log("load|renderer=qt-wpe|via="+(html==null?"url":"html"));return true;
            }catch(Exception failure){engineFailed(failure.getClass().getSimpleName());return true;}
        }
        void updateVisibility() {
            if(engine==null)return;
            try{command(new JSONObject().put("op","visibility").put("active",windowVisible&&!paused));}
            catch(Exception failure){engineFailed("visibility");}
            syncZeroCopySurface();
        }
        void resizeEngine() {
            if(engine == null || frameW < 1 || frameH < 1)return;
            int[] size=SdWebEngine.hostSize(frameW,frameH);
            try{command(new JSONObject().put("op","resize").put("width",size[0]).put("height",size[1]));}
            catch(Exception failure){engineFailed("resize:"+failure.getClass().getSimpleName());}
            syncZeroCopySurface();
        }

        void navigation(final JSONObject event){
            boolean handled=false;
            try{if(client!=null)handled=client.shouldOverrideUrlLoading(view,new SdWebResourceRequest(event));}
            catch(Throwable callback){log("navigation_callback_failed|type="+callback.getClass().getSimpleName());handled=true;}
            try{command(new JSONObject().put("op","navigation_reply").put("id",event.optInt("id")).put("handled",handled).put("newWindow",event.optBoolean("newWindow")).put("url",event.optString("url")));}
            catch(Exception failure){engineFailed("navigation reply failed");}
            log("navigation_decision|handled="+handled+"|gesture="+event.optBoolean("gesture")+"|new_window="+event.optBoolean("newWindow"));
        }
        private static final String INTERNAL_FS_PREFIX = "__sd_internal_fs__:";
        private static final String INTERNAL_FILE_PREFIX = "__sd_internal_file__:";
        private static final String PAGE_SHIM_JS =
                "(function(){if(window.__sdShimInstalled)return;window.__sdShimInstalled=true;"
                + "function notifyFs(){try{var a=!!(document.fullscreenElement||document.webkitFullscreenElement);"
                + "window.prompt('__sd_internal_fs__:'+(a?'1':'0'),'');}catch(e){}}"
                + "document.addEventListener('fullscreenchange',notifyFs,true);"
                + "document.addEventListener('webkitfullscreenchange',notifyFs,true);"
                + "document.addEventListener('click',function(ev){try{"
                + "var el=ev.target;if(el&&el.tagName==='INPUT'&&el.type==='file'&&!el.disabled){"
                + "window.__sdLastFileInput=el;"
                + "var r=window.prompt('__sd_internal_file__:'+JSON.stringify({accept:el.accept||'',multiple:!!el.multiple}),'');"
                + "if(r==='handled'){ev.preventDefault();ev.stopPropagation();}"
                + "}}catch(e){}},true);})();";
        private boolean customFullscreenActive;
        private View customFullscreenView;

        void injectPageCompatShim() {
            if (destroyed || engine == null || !settings.getJavaScriptEnabled()) return;
            try {
                command(new JSONObject().put("op", "eval").put("id", -1).put("script", PAGE_SHIM_JS));
            } catch (Exception ignored) {
            }
        }

        private final class FullscreenProxyView extends View {
            private final Rect srcRect = new Rect();
            private final Rect dstRect = new Rect();

            FullscreenProxyView(Context ctx) {
                super(ctx);
                setBackgroundColor(0xFF000000);
                setFocusable(true);
                setFocusableInTouchMode(true);
            }

            @Override protected void onDraw(Canvas canvas) {
                super.onDraw(canvas);
                Bitmap bmp = webFrame;
                if (bmp == null || bmp.isRecycled() || getWidth() < 1 || getHeight() < 1) return;
                srcRect.set(0, 0, bmp.getWidth(), bmp.getHeight());
                dstRect.set(0, 0, getWidth(), getHeight());
                canvas.drawBitmap(bmp, srcRect, dstRect, null);
            }

            @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
                super.onSizeChanged(w, h, oldw, oldh);
                if (engine != null && w > 0 && h > 0) {
                    int[] sz = SdWebEngine.hostSize(w, h);
                    try {
                        command(new JSONObject().put("op", "resize").put("width", sz[0]).put("height", sz[1]));
                    } catch (Exception ignored) {
                    }
                }
            }

            @Override public boolean onTouchEvent(MotionEvent event) {
                if (engine == null || getWidth() < 1 || getHeight() < 1) return false;
                int act = event.getActionMasked();
                if (act == MotionEvent.ACTION_DOWN || act == MotionEvent.ACTION_MOVE
                        || act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
                    try {
                        command(SdWebEngine.touchCommand(act, event.getX(), event.getY(),
                                event.getEventTime(), getWidth(), getHeight()));
                        return true;
                    } catch (Exception ignored) {
                    }
                }
                return super.onTouchEvent(event);
            }
        }

        private void handleFullscreenBridge(boolean active) {
            if (active == customFullscreenActive) return;
            customFullscreenActive = active;
            log("fullscreen|active=" + active);
            if (chrome == null) return;
            try {
                if (active) {
                    View placeholder = new FullscreenProxyView(view.getContext());
                    customFullscreenView = placeholder;
                    chrome.onShowCustomView(placeholder, new WebChromeClient.CustomViewCallback() {
                        @Override public void onCustomViewHidden() {
                            customFullscreenActive = false;
                            customFullscreenView = null;
                            resizeEngine();
                            try {
                                command(new JSONObject().put("op", "eval").put("id", -1)
                                        .put("script", "if(document.exitFullscreen)document.exitFullscreen();else if(document.webkitExitFullscreen)document.webkitExitFullscreen();"));
                            } catch (Exception ignored) {
                            }
                        }
                    });
                } else {
                    customFullscreenView = null;
                    resizeEngine();
                    chrome.onHideCustomView();
                }
            } catch (Throwable failure) {
                log("fullscreen_callback_failed|type=" + failure.getClass().getSimpleName());
            }
        }

        private void handleDownloadEvent(JSONObject event) {
            final String dlUrl = event.optString("url", "");
            final String mime = event.optString("mimeType", "application/octet-stream");
            final String disp = event.optString("contentDisposition", "");
            final long len = event.optLong("contentLength", -1L);
            final String ua = settings != null ? settings.getUserAgentString() : "";
            log("download_start|mime=" + mime + "|len=" + len + "|listener=" + (download != null));
            if (download != null) {
                try {
                    download.onDownloadStart(dlUrl, ua, disp, mime, len);
                } catch (Throwable failure) {
                    log("download_callback_failed|type=" + failure.getClass().getSimpleName());
                }
            }
        }

        private void handleNativeFileChooser(JSONObject event) {
            final int id = event.optInt("id");
            final boolean allowMultiple = event.optBoolean("multiple", false);
            org.json.JSONArray acceptArr = event.optJSONArray("accept");
            final String[] acceptTypes;
            if (acceptArr != null && acceptArr.length() > 0) {
                acceptTypes = new String[acceptArr.length()];
                for (int i = 0; i < acceptArr.length(); i++) {
                    acceptTypes[i] = acceptArr.optString(i, "*/*");
                }
            } else {
                acceptTypes = new String[]{"*/*"};
            }
            if (chrome == null) {
                try { command(new JSONObject().put("op", "file_chooser_reply").put("id", id).put("files", new org.json.JSONArray())); }
                catch (Exception ignored) {}
                return;
            }
            final WebChromeClient.FileChooserParams params = new WebChromeClient.FileChooserParams() {
                @Override public int getMode() { return allowMultiple ? MODE_OPEN_MULTIPLE : MODE_OPEN; }
                @Override public String[] getAcceptTypes() { return acceptTypes; }
                @Override public boolean isCaptureEnabled() { return false; }
                @Override public CharSequence getTitle() { return "选择文件"; }
                @Override public String getFilenameHint() { return null; }
                @Override public android.content.Intent createIntent() {
                    android.content.Intent i = new android.content.Intent(android.content.Intent.ACTION_GET_CONTENT);
                    i.addCategory(android.content.Intent.CATEGORY_OPENABLE);
                    i.setType(acceptTypes.length > 0 && !acceptTypes[0].trim().isEmpty() ? acceptTypes[0].trim() : "*/*");
                    if (allowMultiple) i.putExtra(android.content.Intent.EXTRA_ALLOW_MULTIPLE, true);
                    return i;
                }
            };
            ValueCallback<Uri[]> cb = new ValueCallback<Uri[]>() {
                @Override public void onReceiveValue(final Uri[] uris) {
                    if (destroyed) return;
                    if (uris == null || uris.length == 0) {
                        try { command(new JSONObject().put("op", "file_chooser_reply").put("id", id).put("files", new org.json.JSONArray())); }
                        catch (Exception ignored) {}
                        return;
                    }
                    Thread stager = new Thread(new Runnable() {
                        @Override public void run() {
                            final org.json.JSONArray paths = new org.json.JSONArray();
                            try {
                                android.content.ContentResolver cr = view.getContext().getContentResolver();
                                java.io.File stageDir = new java.io.File(view.getContext().getCacheDir(), "webview-uploads");
                                if (!stageDir.isDirectory()) stageDir.mkdirs();
                                for (Uri u : uris) {
                                    if (u == null) continue;
                                    if ("file".equals(u.getScheme()) && u.getPath() != null) {
                                        java.io.File f = new java.io.File(u.getPath());
                                        if (f.isFile() && f.canRead()) { paths.put(f.getCanonicalPath()); continue; }
                                    }
                                    String fname = u.getLastPathSegment();
                                    if (fname == null || fname.isEmpty()) fname = "upload.bin";
                                    int slash = fname.lastIndexOf('/');
                                    if (slash >= 0) fname = fname.substring(slash + 1);
                                    fname = fname.replaceAll("[^A-Za-z0-9._-]", "_");
                                    java.io.File out = new java.io.File(stageDir, System.nanoTime() + "-" + fname);
                                    try (java.io.InputStream in = cr.openInputStream(u);
                                         java.io.FileOutputStream os = new java.io.FileOutputStream(out)) {
                                        if (in == null) continue;
                                        byte[] buf = new byte[65536];
                                        int n;
                                        while ((n = in.read(buf)) > 0) os.write(buf, 0, n);
                                    }
                                    paths.put(out.getCanonicalPath());
                                }
                            } catch (Throwable failure) {
                                log("native_file_chooser_stage_failed|type=" + failure.getClass().getSimpleName());
                            }
                            view.post(new Runnable() {
                                @Override public void run() {
                                    if (!destroyed) {
                                        try { command(new JSONObject().put("op", "file_chooser_reply").put("id", id).put("files", paths)); }
                                        catch (Exception ignored) {}
                                    }
                                }
                            });
                        }
                    }, "SailDroid-webview-native-upload");
                    stager.setDaemon(true);
                    stager.start();
                }
            };
            try {
                boolean handled = chrome.onShowFileChooser(view, cb, params);
                log("native_file_chooser|handled=" + handled + "|multiple=" + allowMultiple);
                if (!handled) {
                    command(new JSONObject().put("op", "file_chooser_reply").put("id", id).put("files", new org.json.JSONArray()));
                }
            } catch (Throwable failure) {
                log("native_file_chooser_failed|type=" + failure.getClass().getSimpleName());
                try { command(new JSONObject().put("op", "file_chooser_reply").put("id", id).put("files", new org.json.JSONArray())); }
                catch (Exception ignored) {}
            }
        }

        private boolean handleFileChooserBridge(String jsonMeta) {
            if (chrome == null) return false;
            String acceptRaw = "";
            boolean multiple = false;
            try {
                JSONObject meta = new JSONObject(jsonMeta);
                acceptRaw = meta.optString("accept", "");
                multiple = meta.optBoolean("multiple", false);
            } catch (Throwable ignored) {
            }
            final String[] acceptTypes = acceptRaw.isEmpty() ? new String[]{"*/*"} : acceptRaw.split(",");
            final boolean allowMultiple = multiple;
            final WebChromeClient.FileChooserParams params = new WebChromeClient.FileChooserParams() {
                @Override public int getMode() {
                    return allowMultiple ? MODE_OPEN_MULTIPLE : MODE_OPEN;
                }
                @Override public String[] getAcceptTypes() { return acceptTypes; }
                @Override public boolean isCaptureEnabled() { return false; }
                @Override public CharSequence getTitle() { return "选择文件"; }
                @Override public String getFilenameHint() { return null; }
                @Override public android.content.Intent createIntent() {
                    android.content.Intent i = new android.content.Intent(android.content.Intent.ACTION_GET_CONTENT);
                    i.addCategory(android.content.Intent.CATEGORY_OPENABLE);
                    i.setType(acceptTypes.length > 0 && !acceptTypes[0].trim().isEmpty()
                            ? acceptTypes[0].trim() : "*/*");
                    if (allowMultiple) i.putExtra(android.content.Intent.EXTRA_ALLOW_MULTIPLE, true);
                    return i;
                }
            };
            ValueCallback<Uri[]> cb = new ValueCallback<Uri[]>() {
                @Override public void onReceiveValue(final Uri[] uris) {
                    if (destroyed || uris == null || uris.length == 0) return;
                    Thread loader = new Thread(new Runnable() {
                        @Override public void run() {
                            try {
                                org.json.JSONArray arr = new org.json.JSONArray();
                                android.content.ContentResolver cr = view.getContext().getContentResolver();
                                for (Uri u : uris) {
                                    if (u == null) continue;
                                    String mime = null;
                                    try { mime = cr.getType(u); } catch (Throwable ignored) {}
                                    if (mime == null || mime.isEmpty()) mime = "application/octet-stream";
                                    String fname = u.getLastPathSegment();
                                    if (fname == null || fname.isEmpty()) fname = "upload.bin";
                                    int slash = fname.lastIndexOf('/');
                                    if (slash >= 0) fname = fname.substring(slash + 1);
                                    java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream();
                                    try (java.io.InputStream in = cr.openInputStream(u)) {
                                        if (in == null) continue;
                                        byte[] buf = new byte[32768];
                                        int n;
                                        int total = 0;
                                        while ((n = in.read(buf)) > 0) {
                                            total += n;
                                            if (total > 16 * 1024 * 1024) break;
                                            baos.write(buf, 0, n);
                                        }
                                    }
                                    String b64 = android.util.Base64.encodeToString(
                                            baos.toByteArray(), android.util.Base64.NO_WRAP);
                                    arr.put(new JSONObject().put("name", fname).put("type", mime).put("b64", b64));
                                }
                                if (arr.length() == 0) return;
                                final String js = "(function(items){var el=window.__sdLastFileInput;if(!el)return;"
                                        + "var dt=new DataTransfer();for(var i=0;i<items.length;i++){"
                                        + "var bin=atob(items[i].b64),u8=new Uint8Array(bin.length);"
                                        + "for(var j=0;j<bin.length;j++)u8[j]=bin.charCodeAt(j);"
                                        + "dt.items.add(new File([u8],items[i].name,{type:items[i].type}));}"
                                        + "el.files=dt.files;"
                                        + "el.dispatchEvent(new Event('input',{bubbles:true}));"
                                        + "el.dispatchEvent(new Event('change',{bubbles:true}));})("
                                        + arr.toString() + ");";
                                view.post(new Runnable() {
                                    @Override public void run() {
                                        if (!destroyed) {
                                            try {
                                                command(new JSONObject().put("op", "eval").put("id", -1).put("script", js));
                                                log("file_chooser_delivered|count=" + uris.length);
                                            } catch (Exception ignored) {
                                            }
                                        }
                                    }
                                });
                            } catch (Throwable failure) {
                                log("file_chooser_load_failed|type=" + failure.getClass().getSimpleName());
                            }
                        }
                    }, "SailDroid-webview-upload");
                    loader.setDaemon(true);
                    loader.start();
                }
            };
            try {
                boolean handled = chrome.onShowFileChooser(view, cb, params);
                log("file_chooser|handled=" + handled + "|multiple=" + allowMultiple);
                return handled;
            } catch (Throwable failure) {
                log("file_chooser_failed|type=" + failure.getClass().getSimpleName());
                return false;
            }
        }

        void scriptDialog(final JSONObject event){
            final int id=event.optInt("id"),kind=event.optInt("kind");
            if (kind == 2) {
                String msg = event.optString("message", "");
                if (msg.startsWith(INTERNAL_FS_PREFIX)) {
                    boolean active = "1".equals(msg.substring(INTERNAL_FS_PREFIX.length()));
                    try { command(new JSONObject().put("op", "js_dialog_reply").put("id", id).put("confirmed", true).put("text", "ok")); }
                    catch (Exception ignored) {}
                    handleFullscreenBridge(active);
                    return;
                }
                if (msg.startsWith(INTERNAL_FILE_PREFIX)) {
                    boolean handled = handleFileChooserBridge(msg.substring(INTERNAL_FILE_PREFIX.length()));
                    try { command(new JSONObject().put("op", "js_dialog_reply").put("id", id).put("confirmed", true).put("text", handled ? "handled" : "")); }
                    catch (Exception ignored) {}
                    return;
                }
            }
            android.webkit.JsResult.ResultReceiver receiver=new android.webkit.JsResult.ResultReceiver(){public void onJsResultComplete(android.webkit.JsResult result){
                try{JSONObject response=new JSONObject().put("op","js_dialog_reply").put("id",id).put("confirmed",result.getResult());if(result instanceof android.webkit.JsPromptResult)response.put("text",((android.webkit.JsPromptResult)result).getStringResult());command(response);}
                catch(Exception ignored){}
            }};
            android.webkit.JsResult result=kind==2?new android.webkit.JsPromptResult(receiver):new android.webkit.JsResult(receiver);
            boolean handled=false;
            try{if(chrome!=null){
                String address=event.optString("url",url),message=event.optString("message");
                if(kind==0)handled=chrome.onJsAlert(view,address,message,result);
                else if(kind==1)handled=chrome.onJsConfirm(view,address,message,result);
                else if(kind==2)handled=chrome.onJsPrompt(view,address,message,event.optString("default"),(android.webkit.JsPromptResult)result);
                else handled=chrome.onJsBeforeUnload(view,address,message,result);
            }}catch(Throwable callback){log("script_dialog_failed|type="+callback.getClass().getSimpleName());}
            if(!handled){
                final android.webkit.JsResult answer=result;
                try{android.app.AlertDialog.Builder dialog=new android.app.AlertDialog.Builder(view.getContext()).setMessage(event.optString("message"));
                    final android.widget.EditText input;
                    if(kind==2){input=new android.widget.EditText(view.getContext());input.setText(event.optString("default"));dialog.setView(input);}else input=null;
                    dialog.setPositiveButton(android.R.string.ok,new android.content.DialogInterface.OnClickListener(){public void onClick(android.content.DialogInterface d,int which){if(input!=null)((android.webkit.JsPromptResult)answer).confirm(input.getText().toString());else answer.confirm();}});
                    if(kind!=0)dialog.setNegativeButton(android.R.string.cancel,new android.content.DialogInterface.OnClickListener(){public void onClick(android.content.DialogInterface d,int which){answer.cancel();}});
                    dialog.setOnCancelListener(new android.content.DialogInterface.OnCancelListener(){public void onCancel(android.content.DialogInterface d){answer.cancel();}});dialog.show();
                }catch(Throwable unavailable){result.cancel();}
            }
        }

        // ---------------------------------------------------------- draw audit
        // Why this exists: QQ reaches QQBrowserActivity without crashing, but the
        // content area is white and ViewDelegate.onDraw is never called. The framework
        // bytecode says WebView.onDraw -> ViewDelegate.onDraw is the *only* paint path
        // (android.webkit.WebView.onDraw has exactly three instructions), so "no onDraw"
        // means either (a) the view is not in the drawn hierarchy (GONE/INVISIBLE/0x0/
        // clipped), (b) PFLAG_SKIP_DRAW is set (View.draw then skips onDraw entirely),
        // or (c) a different WebView instance is on screen. These dumps separate (a)
        // from (b) from (c) without guessing, and without touching the host tree.

        static String visName(View v) {
            if (v == null) return "null";
            int vis = v.getVisibility();
            return vis == View.VISIBLE ? "VISIBLE" : (vis == View.INVISIBLE ? "INVISIBLE" :
                    (vis == View.GONE ? "GONE" : ("?" + vis)));
        }

        static String className(Object o) {
            return o == null ? "null" : o.getClass().getName();
        }

        static String lpName(View v) {
            if (v == null) return "null";
            try {
                Object lp = v.getLayoutParams();
                return lp == null ? "null" : lp.getClass().getName();
            } catch (Throwable t) {
                return "err:" + t.getClass().getSimpleName();
            }
        }

        void scheduleDiag(String when) {
            if (view == null) return;
            try {
                view.postDelayed(new Runnable() {
                    public void run() { diagDump(when + "+1s"); }
                }, 1000L);
                view.postDelayed(new Runnable() {
                    public void run() { diagDump(when + "+3s"); }
                }, 3000L);
            } catch (Throwable t) {
                log("diag_failed|" + t.getClass().getName());
            }
        }

        void diagDump(String when) {
            if (view == null) return;
            diagDumps++;
            StringBuilder sb = new StringBuilder("diag|when=").append(when)
                    .append("|self=").append(className(view))
                    .append("|vis=").append(visName(view))
                    .append("|shown=").append(view.isShown())
                    .append("|willNotDraw=").append(view.willNotDraw())
                    .append("|alpha=").append(view.getAlpha())
                    .append("|attached=").append(view.isAttachedToWindow())
                    .append("|hw=").append(view.isHardwareAccelerated())
                    .append("|w=").append(view.getWidth())
                    .append("|h=").append(view.getHeight())
                    .append("|meas=").append(view.getMeasuredWidth()).append("x")
                    .append(view.getMeasuredHeight())
                    .append("|lp=").append(lpName(view))
                    .append("|draw_calls=").append(drawSeq)
                    .append("|dispatch_calls=").append(dispatchSeq);
            try {
                // Rect is pure Java (no native constructor), so this is safe here;
                // Paint/Bitmap in <clinit> is what killed the binder broker earlier.
                android.graphics.Rect r = new android.graphics.Rect();
                boolean gv = view.getGlobalVisibleRect(r);
                sb.append("|globVis=").append(gv)
                        .append("|glob=").append(r.left).append(",").append(r.top)
                        .append(",").append(r.right).append(",").append(r.bottom);
            } catch (Throwable t) {
                sb.append("|globVis=err:").append(t.getClass().getSimpleName());
            }
            log(sb.toString());
            Object cur = view;
            for (int depth = 0; depth < 8 && cur instanceof View; depth++) {
                View pv = (View) cur;
                log("diag|parent|depth=" + depth + "|class=" + className(pv)
                        + "|vis=" + visName(pv) + "|willNotDraw=" + pv.willNotDraw()
                        + "|w=" + pv.getWidth() + "|h=" + pv.getHeight()
                        + "|lp=" + lpName(pv));
                Object parent;
                try {
                    parent = pv.getParent();
                } catch (Throwable t) {
                    log("diag|parent_failed|" + t.getClass().getName());
                    break;
                }
                cur = parent;
            }
        }

        /**
         * Two-step, honest lifecycle: first {@code loading}, then (once we know the
         * renderer is absent) a terminal error with {@link #ERROR_NO_RENDERER}.
         * {@code onPageFinished} is never called, so nothing can mistake this for a
         * successfully loaded page.
         */
        void startLoad(String target, String how) {
            url = target;
            title = "";
            phase = PHASE_LOADING;
            loadStartedAt = System.currentTimeMillis();
            drawSeq = 0;
            log("state|phase=loading|url=" + target + "|via=" + how + "|renderer=none");
            if (client != null) {
                try {
                    client.onPageStarted(view, target, null);
                    log("callback|onPageStarted|url=" + target);
                } catch (Throwable t) {
                    log("callback_failed|onPageStarted|" + t.getClass().getName());
                }
            }
            applyPhaseBackground(0xFF1B2A49);
            log("progress|url=" + target + "|value=0|phase=loading");
            if (view != null) {
                view.postInvalidateOnAnimation();
                // One short frame in the loading state, then the terminal error: the
                // host sees an observable transition instead of a silent white screen.
                view.postDelayed(new Runnable() {
                    public void run() { failNoRenderer(SdWebView.this.url); }
                }, 180);
            } else {
                failNoRenderer(target);
            }
        }

        /** Terminal state: no renderer exists, so this load can never complete. */
        void failNoRenderer(String target) { failLoad(target,ERROR_NO_RENDERER,ERROR_DETAIL); }
        void failLoad(String target,int code,String detail) {
            if (destroyed || phase == PHASE_ERROR_NO_RENDERER) return;
            boolean noRenderer = (code == ERROR_NO_RENDERER);
            if (noRenderer) {
                phase = PHASE_ERROR_NO_RENDERER;
                applyPhaseBackground(0xFF4A1D1D);
            } else {
                phase = PHASE_READY;
                progress = 100;
            }
            errorCode=code;errorDetail=detail;
            long ms = loadStartedAt == 0 ? 0 : System.currentTimeMillis() - loadStartedAt;
            log("state|phase=" + (noRenderer ? "error_no_renderer" : "load_error") + "|url=" + target + "|ms=" + ms
                    + "|code=" + errorCode + "|renderer=" + (engine == null ? "none" : "qt-wpe"));
            if (client != null) {
                boolean api23 = overrides(client, "onReceivedError",
                        WebView.class, WebResourceRequest.class, WebResourceError.class);
                boolean legacy = overrides(client, "onReceivedError",
                        WebView.class, int.class, String.class, String.class);
                if (api23) {
                    try {
                        client.onReceivedError(view, new SdWebResourceRequest(target),
                                new SdWebResourceError(errorCode, errorDetail));
                        log("callback|onReceivedError_api23|code=" + errorCode
                                + "|url=" + target + "|for_main_frame=true");
                    } catch (Throwable t) {
                        log("callback_failed|onReceivedError_api23|" + t.getClass().getName());
                    }
                }
                if (legacy) {
                    try {
                        client.onReceivedError(view, errorCode, errorDetail, target);
                        log("callback|onReceivedError|code=" + errorCode
                                + "|url=" + target);
                    } catch (Throwable t) {
                        log("callback_failed|onReceivedError|" + t.getClass().getName());
                    }
                }
                log("error_delivery|api23=" + api23 + "|legacy=" + legacy
                        + "|client=" + client.getClass().getName() + "|url=" + target);
                if (!noRenderer) {
                    try { client.onPageFinished(view, target); }
                    catch (Throwable t) { log("callback_failed|onPageFinished|" + t.getClass().getName()); }
                }
            }
            log("load_failed|url=" + target + "|code=" + errorCode
                    + "|reason=" + (engine == null ? "renderer_unavailable" : "page_load_failed")
                    + "|delivered_onPageFinished=" + (!noRenderer));
            if (view != null) view.postInvalidateOnAnimation();
        }

        void draw(Canvas canvas) {
            if (canvas == null) return;
            if (engine != null && !coverSnapshotActive) {
                syncZeroCopySurface();
                if (lastSubVisible && !overlayFallback && engine.isZeroCopyActive() && canvas.isHardwareAccelerated()) {
                    // Live Wayland subsurface covers this viewport directly (zero readback & zero overdraw).
                    drawSeq++;
                    return;
                }
            }
            if (webFrame != null && !webFrame.isRecycled()) {
                canvas.drawBitmap(webFrame,null,new Rect(0,0,view.getWidth(),view.getHeight()),null);
                drawSeq++;if(++webDrawSeq<=3)log("draw|renderer=qt-wpe|seq="+webDrawSeq+"|w="+view.getWidth()+"|h="+view.getHeight());
                return;
            }
            if(System.getenv("SAILDROID_WEBVIEW_DIAGNOSTICS")==null){
                // A working engine's first frame can be asynchronous. Keep the
                // application's chosen WebView background, without a debug page.
                if(phase==PHASE_ERROR_NO_RENDERER){
                    ensurePaints();canvas.drawColor(0xfffafafa);TITLE.setColor(0xff333333);
                    TITLE.setTextSize(18*view.getResources().getDisplayMetrics().density);
                    canvas.drawText("网页暂时无法加载",24*view.getResources().getDisplayMetrics().density,64*view.getResources().getDisplayMetrics().density,TITLE);
                }
                return;
            }
            ensurePaints();
            int w = canvas.getWidth();
            int h = canvas.getHeight();
            drawSeq++;
            boolean loading = phase == PHASE_LOADING;
            boolean failed = phase == PHASE_ERROR_NO_RENDERER;
            int bg = failed ? BG_ERROR : (loading ? BG_LOADING : BG_IDLE);
            int band = failed ? BAND_ERROR : (loading ? BAND_LOADING : BAND_IDLE);
            int marker = failed ? MARKER_ERROR : (loading ? MARKER_LOADING : MARKER_IDLE);
            String phaseName = failed ? "error_no_renderer" : (loading ? "loading" : "idle");
            // Log the first few frames, then sparsely: enough to prove the placeholder
            // is really being drawn into the host's canvas, not so much that it spams.
            if (drawSeq <= 3 || drawSeq % 60 == 0) {
                log("draw|phase=" + phaseName + "|seq=" + drawSeq + "|w=" + w + "|h=" + h
                        + "|renderer=none");
            }
            if (loggedPhase != phase) {
                loggedPhase = phase;
                log("placeholder|phase=" + phaseName + "|bg=" + hex(bg) + "|band=" + hex(band)
                        + "|marker=" + hex(marker));
            }
            // Solid state colour over the whole canvas: the modal colour of any
            // screenshot of this placeholder identifies the state exactly.
            PANEL.setColor(bg);
            canvas.drawRect(0, 0, w, h, PANEL);
            float bandH = Math.max(64f, h * 0.03f);
            PANEL.setColor(band);
            canvas.drawRect(0, 0, w, bandH, PANEL);
            // Full-width exact-colour strip: readable from a single pixel row.
            PANEL.setColor(marker);
            canvas.drawRect(0, h - 12f, w, h, PANEL);
            float pad = Math.max(16f, w * 0.05f);
            float titleSize = Math.max(22f, Math.min(w, h) * 0.045f);
            float bodySize = Math.max(16f, titleSize * 0.62f);
            TITLE.setColor(TEXT_TITLE);
            TITLE.setTextSize(titleSize);
            BODY.setTextSize(bodySize);
            float y = bandH + pad + titleSize;
            canvas.drawText(loading ? "Loading web content" : "WebView unavailable", pad, y, TITLE);
            y += titleSize * 0.9f;
            canvas.drawText(loading && engine!=null ? "Starting WebKit renderer"
                    : (loading ? "Checking renderer availability" : errorDetail), pad, y, BODY);
            y += bodySize * 1.8f;
            if (failed) for (String line : wrap(errorDetail, 46)) {
                canvas.drawText(line, pad, y, BODY);
                y += bodySize * 1.25f;
            }
            y += bodySize * 0.8f;
            BODY.setColor(TEXT_MUTED);
            canvas.drawText("requested url:", pad, y, BODY);
            y += bodySize * 1.25f;
            BODY.setColor(TEXT_BODY);
            for (String line : wrap(url.length() == 0 ? "(none)" : url, 46)) {
                canvas.drawText(line, pad, y, BODY);
                y += bodySize * 1.25f;
            }
            BODY.setColor(TEXT_MUTED);
            y += bodySize * 0.8f;
            canvas.drawText("frame " + frameW + "x" + frameH + "  progress 0%  renderer=none"
                    + (loading ? "  state=loading" : (failed ? "  error=" + errorCode : "  state=idle")),
                    pad, y, BODY);
            BODY.setColor(TEXT_BODY);
        }

        private static List<String> wrap(String text, int cols) {
            List<String> out = new ArrayList<String>();
            if (text == null) return out;
            String rest = text;
            while (rest.length() > cols) {
                int cut = rest.lastIndexOf(' ', cols);
                if (cut <= 0) cut = cols;
                out.add(rest.substring(0, cut));
                rest = rest.substring(cut).trim();
            }
            if (rest.length() > 0) out.add(rest);
            return out;
        }

        Object handle(String name, Method m, Object[] args) {
            Class<?> rt = m.getReturnType();

            // ---- navigation: recorded, reported, never faked as success
            if (name.equals("loadUrl")) {
                String target = args != null && args.length > 0 ? String.valueOf(args[0]) : "(null)";
                if (target.startsWith("javascript:")) {
                    if (engine != null || startEngine()) {
                        try {
                            String rawScript = target.substring(11);
                            String decoded = Uri.decode(rawScript);
                            evaluateResourceScript(new JSONObject().put("op","eval").put("id",0).put("script",decoded != null ? decoded : rawScript));
                        } catch (Exception failure) { engineFailed("javascript command"); }
                    }
                    return null;
                }
                url = target;
                title = "";
                if (engineLoad(target,null,null,args.length>1&&args[1] instanceof Map?(Map<String,String>)args[1]:null)) return null;
                log("load_url|url=" + target + "|renderer=none");
                startLoad(target, "loadUrl");
                return null;
            }
            if (name.equals("postUrl")) {
                if(startEngine())try{++resourceLoadGeneration;discardDeferredResourceScripts();configureEngine();url=String.valueOf(args[0]);committedUrl="";commitPending=false;phase=PHASE_LOADING;pageStartedDispatched=false;pendingReload=false;command(new JSONObject().put("op","post").put("url",url).put("body",android.util.Base64.encodeToString((byte[])args[1],android.util.Base64.NO_WRAP)));return null;}catch(Exception failure){engineFailed("POST request failed");}
                else startLoad(String.valueOf(args[0]),"postUrl");return null;
            }
            if (name.equals("loadData") || name.equals("loadDataWithBaseURL")) {
                boolean withBase=name.equals("loadDataWithBaseURL");
                String base=withBase && args[0]!=null ? String.valueOf(args[0]) : "about:blank";
                String data=String.valueOf(args[withBase?1:0]);
                String encoding=String.valueOf(args[withBase?3:2]);
                try {
                    if("base64".equalsIgnoreCase(encoding))data=new String(android.util.Base64.decode(data,android.util.Base64.DEFAULT),"UTF-8");
                    if(engineLoad(base,data,base))return null;
                }catch(Exception failure){log("load_data_failed|"+failure.getClass().getSimpleName());}
                startLoad(base,"loadData");return null;
            }
            if (name.equals("reload") || name.equals("goBack") || name.equals("goForward")
                    || name.equals("goBackOrForward") || name.equals("stopLoading")) {
                ++resourceLoadGeneration;discardDeferredResourceScripts();
                if(engine!=null)try {
                    String op=name.equals("reload")?"reload":name.equals("goBack")?"back":name.equals("goForward")?"forward":name.equals("stopLoading")?"stop":"unsupported";
                    if(name.equals("reload"))pendingReload=true;
                    else if(name.equals("goBack")||name.equals("goForward")||name.equals("stopLoading"))pendingReload=false;
                    command(new JSONObject().put("op",op));return null;
                }catch(Exception failure){engineFailed("navigation");}
                unsupported(name);return null;
            }
            if(name.equals("canGoBack"))return Boolean.valueOf(canBack);
            if(name.equals("canGoForward"))return Boolean.valueOf(canForward);
            if (name.equals("canGoBack") || name.equals("canGoForward")
                    || name.equals("canGoBackOrForward")) {
                return Boolean.FALSE;
            }
            if (name.equals("getUrl") || name.equals("getOriginalUrl")) return url;
            if (name.equals("getTitle")) return title;
            if (name.equals("getProgress")) return Integer.valueOf(progress);
            if (name.equals("getContentHeight")) return Integer.valueOf(contentHeight);
            if (name.equals("getContentWidth")) return Integer.valueOf(frameW);
            if (name.equals("getFavicon") || name.equals("getTouchIconUrl")) return null;
            if (name.equals("getCertificate")) return null;
            if (name.equals("getScale")) return Float.valueOf(1f);

            // ---- the rendering surface itself
            if (name.equals("getViewDelegate")) return viewDelegate();
            if (name.equals("getScrollDelegate")) return scrollDelegate();
            if (name.equals("getSettings")) return settings;

            // ---- clients
            if(name.equals("getWebViewClient"))return client;
            if(name.equals("getWebChromeClient"))return chrome;
            if (name.equals("setWebViewClient")) { client = (WebViewClient) args[0]; return null; }
            if (name.equals("setWebChromeClient")) { chrome = (WebChromeClient) args[0]; return null; }
            if (name.equals("setDownloadListener")) { download = (DownloadListener) args[0]; return null; }
            if (name.equals("setFindListener")) { unsupported("setFindListener"); return null; }
            if (name.equals("setPictureListener")) { unsupported("setPictureListener"); return null; }
            if (name.equals("setCertificate")) { unsupported("setCertificate"); return null; }

            // ---- script bridge: explicitly absent, not silently ignored
            if (name.equals("addJavascriptInterface")) {
                interfaces.add(String.valueOf(args[1]),args[0]);
                if(engine!=null)try{command(new JSONObject().put("op","interfaces").put("interfaces",interfaces.description()));}catch(Exception ignored){}
                return null;
            }
            if (name.equals("removeJavascriptInterface")) {
                interfaces.remove(String.valueOf(args[0]));
                if(engine!=null)try{command(new JSONObject().put("op","interfaces").put("interfaces",interfaces.description()));}catch(Exception ignored){}
                return null;
            }
            if (name.equals("createWebMessageChannel")) {
                SdWebMessagePort p0 = new SdWebMessagePort();
                SdWebMessagePort p1 = new SdWebMessagePort();
                p0.peer = p1;
                p1.peer = p0;
                return new WebMessagePort[]{p0, p1};
            }
            if (name.equals("postMessageToMainFrame")) {
                if (args != null && args.length >= 2 && args[0] instanceof WebMessage) {
                    WebMessage msg = (WebMessage) args[0];
                    Uri targetOrigin = (args[1] instanceof Uri) ? (Uri) args[1] : null;
                    String originStr = targetOrigin != null ? targetOrigin.toString() : "*";
                    if (engine != null || startEngine()) {
                        try {
                            String dataJson = JSONObject.quote(msg.getData() != null ? msg.getData() : "");
                            String originJson = JSONObject.quote(originStr);
                            String js = "(function(d,o){try{if(o==='*'||location.origin===o){"
                                    + "window.dispatchEvent(new MessageEvent('message',{data:d,origin:location.origin}));"
                                    + "}}catch(e){}})(" + dataJson + "," + originJson + ");";
                            evaluateResourceScript(new JSONObject().put("op", "eval").put("id", -1).put("script", js));
                        } catch (Exception ignored) {}
                    }
                }
                return null;
            }
            if (name.equals("evaluateJavaScript")) {
                if(engine!=null)try {
                    int id=++scriptSequence;
                    if(args.length>1 && args[1] instanceof ValueCallback)scripts.put(id,(ValueCallback<String>)args[1]);
                    evaluateResourceScript(new JSONObject().put("op","eval").put("id",id).put("script",String.valueOf(args[0])));return null;
                }catch(Exception failure){engineFailed("eval:"+failure.getClass().getSimpleName());}
                unsupported("evaluateJavaScript|len=" + (args != null && args.length > 0 && args[0] != null ? String.valueOf(args[0]).length() : 0));
                if (args != null && args.length > 1 && args[1] instanceof ValueCallback) {
                    ((ValueCallback<?>) args[1]).onReceiveValue(null);
                }
                return null;
            }

            if(name.equals("onPause")||name.equals("onResume")) {
                paused=name.equals("onPause");updateVisibility();return null;
            }
            if(name.equals("isPaused"))return Boolean.valueOf(paused);
            if(name.equals("clearView")){webFrame=null;view.invalidate();return null;}
            // ---- lifecycle / misc: state only
            if (name.equals("destroy")) { if(pendingImeHide!=null&&view!=null){view.removeCallbacks(pendingImeHide);pendingImeHide=null;} destroyed = true; synchronized(ACTIVE_VIEWS_LOCK){ACTIVE_VIEWS.remove(this);} if(engine!=null){SdWindowHost.removeWebView(engine.getViewId());engine.close();} engine=null;webFrame=null;lastSubVisible=false;scripts.clear();interfaces.close();cookies().detach(cookieListener);log("destroyed"); return null; }
            if (name.equals("getHitTestResult")) {
                try { return new WebView.HitTestResult(); } catch (Throwable ignored) { return null; }
            }
            if (name.equals("copyBackForwardList")) {
                return new EmptyBackForwardList();
            }
            if (name.equals("onPause") || name.equals("onResume") || name.equals("pauseTimers")
                    || name.equals("resumeTimers") || name.equals("freeMemory")
                    || name.equals("clearCache") || name.equals("clearFormData")
                    || name.equals("clearHistory") || name.equals("clearSslPreferences")
                    || name.equals("savePassword") || name.equals("setNetworkAvailable")
                    || name.equals("notifyFindDialogDismissed") || name.equals("saveState")
                    || name.equals("restoreState") || name.equals("savePicture")
                    || name.equals("restorePicture") || name.equals("zoomIn") || name.equals("zoomOut")
                    || name.equals("zoomBy") || name.equals("invokeZoomPicker") || name.equals("flingScroll")) {
                return null;
            }
            if (name.equals("copyBackForwardList") || name.equals("getHitTestResult")
                    || name.equals("capturePicture") || name.equals("createPrintDocumentAdapter")
                    || name.equals("saveWebArchive") || name.equals("findAll") || name.equals("findNext")
                    || name.equals("getHttpAuthUsernamePassword") || name.equals("getZoomControls")
                    || name.equals("setHttpAuthUsernamePassword") || name.equals("setInitialScale")
                    || name.equals("getRendererPriorityWaivedWhenNotVisible") || name.equals("getRendererRequestedPriority")
                    || name.equals("requestFocusNodeHref") || name.equals("requestImageRef")
                    || name.equals("setMapTrackballToArrowKeys") || name.equals("setRendererPriorityPolicy")
                    || name.equals("dumpViewHierarchyWithProperties") || name.equals("findHierarchyView")) {
                unsupported(name);
                return defaultValue(rt);
            }
            log("unhandled|" + name);
            return defaultValue(rt);
        }

        Object viewDelegate() {
            return Proxy.newProxyInstance(ViewDelegate.class.getClassLoader(),
                    new Class<?>[]{ViewDelegate.class}, new InvocationHandler() {
                        public Object invoke(Object p, Method m, Object[] args) {
                            String n = m.getName();
                            if (n.equals("toString")) return "SdWebView.ViewDelegate";
                            if (n.equals("hashCode")) return Integer.valueOf(System.identityHashCode(p));
                            if (n.equals("equals")) return Boolean.valueOf(p == args[0]);
                            if (n.equals("onDraw")) { draw(args != null && args.length > 0 ? (Canvas) args[0] : null); return null; }
                            if (n.equals("setBackgroundColor") && args != null && args.length == 1) {
                                // WebView.setBackgroundColor() forwards here, so the default View
                                // behaviour never runs and the host stays white. Re-apply it through
                                // View.setBackground(Drawable), which WebView does not override.
                                try {
                                    view.setBackground(new android.graphics.drawable.ColorDrawable(
                                            ((Integer) args[0]).intValue()));
                                    view.invalidate();
                                } catch (Throwable t) {
                                    log("set_background_failed|" + t.getClass().getName());
                                }
                                return null;
                            }
                            if (n.equals("setFrame")) {
                                // ViewDelegate.setFrame returns a boolean primitive: returning null here
                                // makes the proxy throw "Expected to unbox a 'boolean' primitive type but
                                // was returned null" from WebView.setFrame during the layout pass, which
                                // killed the process (2026-10-27, QQBrowserActivity first layout).
                                frameW = ((Integer) args[2]).intValue() - ((Integer) args[0]).intValue();
                                frameH = ((Integer) args[3]).intValue() - ((Integer) args[1]).intValue();
                                boolean changed=access.super_setFrame((Integer)args[0],(Integer)args[1],(Integer)args[2],(Integer)args[3]);
                                view.setWillNotDraw(false);
                                log("set_frame|" + frameW + "x" + frameH+"|actual="+view.getWidth()+"x"+view.getHeight());
                                resizeEngine();return Boolean.valueOf(changed);
                            }
                            if (n.equals("onSizeChanged")) {
                                frameW = ((Integer) args[0]).intValue();
                                frameH = ((Integer) args[1]).intValue();
                                log("size_changed|" + frameW + "x" + frameH);
                                resizeEngine();return null;
                            }
                            if (n.equals("onMeasure")) {
                                // No engine, so no intrinsic content size is claimed here; the
                                // WebView keeps the size its parent gave it.
                                return null;
                            }
                            if (n.equals("onAttachedToWindow")) {
                                view.setWillNotDraw(false);windowVisible=true;updateVisibility();
                                log("attached");
                                scheduleDiag("attach");
                                return null;
                            }
                            if (n.equals("onDetachedFromWindow")) { windowVisible=false;updateVisibility();log("detached"); return null; }
                            if (n.equals("onWindowVisibilityChanged")) {
                                windowVisible=((Integer)args[0]).intValue()==View.VISIBLE;updateVisibility();
                                log("diag|window_visibility|vis=" + (args != null && args.length > 0 ? String.valueOf(args[0]) : "?"));
                                return null;
                            }
                            if (n.equals("preDispatchDraw")) {
                                dispatchSeq++;
                                if (dispatchSeq <= 3) log("diag|predispatch|seq=" + dispatchSeq);
                                return Boolean.FALSE;
                            }
                            if (n.equals("setLayoutParams")) {
                                access.super_setLayoutParams((android.view.ViewGroup.LayoutParams) args[0]);
                                return null;
                            }
                            if (n.equals("shouldDelayChildPressedState")) return Boolean.FALSE;
                            if (n.equals("getAccessibilityNodeProvider")) return null;
                            if (n.equals("getFocusedRect") && args != null && args.length == 1 && args[0] instanceof Rect) {
                                Rect out = (Rect) args[0];
                                if (editorActive && !editorFocusRect.isEmpty()) {
                                    out.set(editorFocusRect);
                                } else {
                                    out.set(0, 0, Math.max(1, view.getWidth()), Math.max(1, view.getHeight()));
                                }
                                return null;
                            }
                            if (n.equals("onCreateInputConnection")) {
                                EditorInfo info=args!=null&&args.length > 0?(EditorInfo)args[0]:null;
                                return createInputConnection(info);
                            }
                            if (n.equals("onCheckIsTextEditor")) return Boolean.valueOf(editorActive);
                            if (n.equals("onTouchEvent") && engine!=null) {
                                MotionEvent event=(MotionEvent)args[0];
                                if(view.getWidth()<1||view.getHeight()<1)return Boolean.FALSE;
                                int action=event.getActionMasked();
                                try {
                                    if(action==MotionEvent.ACTION_DOWN){
                                        activeTouchPointerId=event.getPointerId(0);
                                        touchStartX=event.getX(0);
                                        touchStartY=event.getY(0);
                                        touchInterceptReleased=false;
                                        if(view.getParent()!=null)view.getParent().requestDisallowInterceptTouchEvent(true);
                                        command(SdWebEngine.touchCommand(MotionEvent.ACTION_DOWN,touchStartX,touchStartY,event.getEventTime(),view.getWidth(),view.getHeight()));
                                        return Boolean.TRUE;
                                    }
                                    if(action==MotionEvent.ACTION_POINTER_DOWN){
                                        return Boolean.TRUE;
                                    }
                                    if(action==MotionEvent.ACTION_POINTER_UP){
                                        int pointerIndex=event.getActionIndex();
                                        if(event.getPointerId(pointerIndex)==activeTouchPointerId){
                                            int newIndex=pointerIndex==0?1:0;
                                            if(newIndex<event.getPointerCount()){
                                                activeTouchPointerId=event.getPointerId(newIndex);
                                                command(SdWebEngine.touchCommand(MotionEvent.ACTION_MOVE,event.getX(newIndex),event.getY(newIndex),event.getEventTime(),view.getWidth(),view.getHeight()));
                                            }
                                        }
                                        return Boolean.TRUE;
                                    }
                                    int idx=event.findPointerIndex(activeTouchPointerId);
                                    if(idx<0)idx=0;
                                    float tx=event.getX(idx),ty=event.getY(idx);
                                    if(action==MotionEvent.ACTION_MOVE&&!touchInterceptReleased&&event.getPointerCount()==1&&view.getParent()!=null){
                                        float dx=tx-touchStartX,dy=ty-touchStartY;
                                        float slop=8f*Math.max(1f,view.getResources().getDisplayMetrics().density);
                                        if(Math.abs(dy)>slop&&Math.abs(dy)>Math.abs(dx)*1.25f){
                                            boolean atTop=(dy>0f&&scrollY<=0);
                                            boolean atBottom=(dy<0f&&contentHeight>0&&(scrollY+view.getHeight())>=contentHeight-2);
                                            if(atTop||atBottom){
                                                touchInterceptReleased=true;
                                                view.getParent().requestDisallowInterceptTouchEvent(false);
                                            }
                                        }
                                    }
                                    if(action==MotionEvent.ACTION_UP||action==MotionEvent.ACTION_CANCEL){
                                        activeTouchPointerId=MotionEvent.INVALID_POINTER_ID;
                                        touchInterceptReleased=false;
                                    }
                                    command(SdWebEngine.touchCommand(action,tx,ty,event.getEventTime(),view.getWidth(),view.getHeight()));
                                    return Boolean.TRUE;
                                }
                                catch(Exception failure){engineFailed("touch");return Boolean.FALSE;}
                            }
                            if (n.equals("dispatchKeyEvent") || n.equals("onTouchEvent")
                                    || n.equals("onKeyDown") || n.equals("onKeyUp")
                                    || n.equals("onGenericMotionEvent") || n.equals("onHoverEvent")
                                    || n.equals("onTrackballEvent") || n.equals("onDragEvent")) {
                                // No engine consumes input; returning false lets the host
                                // view (and its scroll container) handle the gesture.
                                return Boolean.FALSE;
                            }
                            if (n.equals("requestFocus")) return access.super_requestFocus((Integer)args[0],(Rect)args[1]);
                            if (n.equals("performLongClick")) return access.super_performLongClick();
                            // WebView passes its super result into these delegate calls.
                            // IMM needs both the actual Handler and focused View to
                            // bind a served editor; null silently aborts startInput.
                            if (n.equals("getHandler")||n.equals("findFocus")) return args[0];
                            return defaultValue(m.getReturnType());
                        }
                    });
        }

        Object scrollDelegate() {
            return Proxy.newProxyInstance(ScrollDelegate.class.getClassLoader(),
                    new Class<?>[]{ScrollDelegate.class}, new InvocationHandler() {
                        public Object invoke(Object p, Method m, Object[] args) {
                            String n = m.getName();
                            if (n.equals("toString")) return "SdWebView.ScrollDelegate";
                            if (n.equals("hashCode")) return Integer.valueOf(System.identityHashCode(p));
                            if (n.equals("equals")) return Boolean.valueOf(p == args[0]);
                            if (n.equals("computeVerticalScrollOffset")) return Integer.valueOf(Math.max(0, scrollY));
                            if (n.equals("computeVerticalScrollExtent")) return Integer.valueOf(view != null ? Math.max(0, view.getHeight()) : 0);
                            if (n.equals("computeVerticalScrollRange")) {
                                int vh = view != null ? Math.max(0, view.getHeight()) : 0;
                                return Integer.valueOf(Math.max(vh, contentHeight));
                            }
                            if (n.equals("computeHorizontalScrollExtent") || n.equals("computeHorizontalScrollRange")) {
                                return Integer.valueOf(view != null ? Math.max(0, view.getWidth()) : 0);
                            }
                            return defaultValue(m.getReturnType());
                        }
                    });
        }
    }

    private static final class EmptyBackForwardList extends WebBackForwardList {
        @Override public WebHistoryItem getCurrentItem() { return null; }
        @Override public int getCurrentIndex() { return -1; }
        @Override public WebHistoryItem getItemAtIndex(int index) { return null; }
        @Override public int getSize() { return 0; }
        @Override protected WebBackForwardList clone() { return new EmptyBackForwardList(); }
    }

    private static final class EmptyWebViewDatabase extends WebViewDatabase {
        @Override public boolean hasUsernamePassword() { return false; }
        @Override public void clearUsernamePassword() {}
        @Override public boolean hasHttpAuthUsernamePassword() { return false; }
        @Override public void clearHttpAuthUsernamePassword() {}
        @Override public void setHttpAuthUsernamePassword(String host, String realm, String username, String password) {}
        @Override public String[] getHttpAuthUsernamePassword(String host, String realm) { return null; }
        @Override public boolean hasFormData() { return false; }
        @Override public void clearFormData() {}
    }

    private static final class EmptyServiceWorkerSettings extends ServiceWorkerWebSettings {
        private int cacheMode = WebSettings.LOAD_DEFAULT;
        private boolean content = true, file = true, blockNet = false;
        @Override public void setCacheMode(int mode) { cacheMode = mode; }
        @Override public int getCacheMode() { return cacheMode; }
        @Override public void setAllowContentAccess(boolean allow) { content = allow; }
        @Override public boolean getAllowContentAccess() { return content; }
        @Override public void setAllowFileAccess(boolean allow) { file = allow; }
        @Override public boolean getAllowFileAccess() { return file; }
        @Override public void setBlockNetworkLoads(boolean flag) { blockNet = flag; }
        @Override public boolean getBlockNetworkLoads() { return blockNet; }
    }

    private static final class EmptyServiceWorkerController extends ServiceWorkerController {
        private final ServiceWorkerWebSettings swSettings = new EmptyServiceWorkerSettings();
        @Override public ServiceWorkerWebSettings getServiceWorkerWebSettings() { return swSettings; }
        @Override public void setServiceWorkerClient(ServiceWorkerClient client) {}
    }

    // ------------------------------------------------------------- the bridge

    private static Object provider(WebView view, WebView.PrivateAccess access) {
        final SdWebView state = new SdWebView(view,access);
        log("webview_created|class=" + (view == null ? "null" : view.getClass().getName()));
        return Proxy.newProxyInstance(WebViewProvider.class.getClassLoader(),
                new Class<?>[]{WebViewProvider.class}, new InvocationHandler() {
                    public Object invoke(Object p, Method m, Object[] args) {
                        String n = m.getName();
                        if (n.equals("toString")) return "SdWebViewProvider.WebViewProvider";
                        if (n.equals("hashCode")) return Integer.valueOf(System.identityHashCode(p));
                        if (n.equals("equals")) return Boolean.valueOf(p == args[0]);
                        if (n.equals("init")) {
                            log("provider_init|params=" + (args != null && args.length > 0 && args[0] instanceof Map
                                    ? ((Map<?, ?>) args[0]).size() : 0));
                            return null;
                        }
                        return state.handle(n, m, args);
                    }
                });
    }

    private static Object statics() {
        return Proxy.newProxyInstance(WebViewFactoryProvider.Statics.class.getClassLoader(),
                new Class<?>[]{WebViewFactoryProvider.Statics.class}, new InvocationHandler() {
                    public Object invoke(Object p, Method m, Object[] args) {
                        String n = m.getName();
                        if (n.equals("toString")) return "SdWebViewProvider.Statics";
                        if (n.equals("hashCode")) return Integer.valueOf(System.identityHashCode(p));
                        if (n.equals("equals")) return Boolean.valueOf(p == args[0]);
                        if (n.equals("getDefaultUserAgent")) return defaultUserAgent();
                        if (n.equals("findAddress")) return defaultValue(m.getReturnType());
                        if (n.equals("freeMemoryForTests")) return defaultValue(m.getReturnType());
                        return defaultValue(m.getReturnType());
                    }
                });
    }

    private static android.os.IBinder updateBinder;

    static android.content.pm.PackageInfo webViewPackageInfo() {
        android.content.pm.PackageInfo pi = SdPackageManagerService.service() != null
                ? buildAndroidWebViewPackageInfo() : null;
        return pi;
    }

    private static android.content.pm.PackageInfo buildAndroidWebViewPackageInfo() {
        android.content.pm.ApplicationInfo ai = new android.content.pm.ApplicationInfo();
        ai.packageName = "android";
        ai.name = ai.className = "android.app.Application";
        ai.processName = "android";
        ai.uid = android.os.Process.SYSTEM_UID;
        String root = System.getenv("ANDROID_ROOT");
        ai.sourceDir = ai.publicSourceDir = (root != null ? root : "/system") + "/framework/framework-res.apk";
        ai.flags = android.content.pm.ApplicationInfo.FLAG_SYSTEM | android.content.pm.ApplicationInfo.FLAG_INSTALLED;
        ai.targetSdkVersion = 28;
        ai.enabled = true;
        android.os.Bundle meta = new android.os.Bundle();
        meta.putString("com.android.webview.WebViewLibrary", "webviewchromium");
        ai.metaData = meta;
        android.content.pm.PackageInfo pi = new android.content.pm.PackageInfo();
        pi.packageName = "android";
        pi.versionCode = 28;
        pi.versionName = "9";
        pi.applicationInfo = ai;
        pi.signatures = SdPackageManagerService.platformSignatures();
        return pi;
    }

    public static synchronized android.os.IBinder updateServiceBinder() {
        if (updateBinder != null) return updateBinder;
        final android.os.Binder binder = new android.os.Binder();
        android.webkit.IWebViewUpdateService impl = (android.webkit.IWebViewUpdateService) Proxy.newProxyInstance(
                android.webkit.IWebViewUpdateService.class.getClassLoader(),
                new Class<?>[]{android.webkit.IWebViewUpdateService.class},
                new InvocationHandler() {
                    public Object invoke(Object proxy, Method m, Object[] args) {
                        String n = m.getName();
                        if ("asBinder".equals(n)) return binder;
                        if ("toString".equals(n)) return "SdWebViewUpdateService";
                        if ("hashCode".equals(n)) return Integer.valueOf(System.identityHashCode(proxy));
                        if ("equals".equals(n)) return Boolean.valueOf(proxy == args[0]);
                        if ("waitForAndGetProvider".equals(n)) {
                            return new android.webkit.WebViewProviderResponse(
                                    buildAndroidWebViewPackageInfo(), WebViewFactory.LIBLOAD_SUCCESS);
                        }
                        if ("getCurrentWebViewPackage".equals(n)) {
                            return buildAndroidWebViewPackageInfo();
                        }
                        if ("getCurrentWebViewPackageName".equals(n) || "changeProviderAndSetting".equals(n)) {
                            return "android";
                        }
                        if ("getValidWebViewPackages".equals(n) || "getAllWebViewPackages".equals(n)) {
                            return new android.webkit.WebViewProviderInfo[0];
                        }
                        if ("isFallbackPackage".equals(n) || "isMultiProcessEnabled".equals(n)) {
                            return Boolean.FALSE;
                        }
                        return defaultValue(m.getReturnType());
                    }
                });
        binder.attachInterface(impl, "android.webkit.IWebViewUpdateService");
        updateBinder = binder;
        return binder;
    }

    public static synchronized WebViewFactoryProvider createFactoryProvider() {
        WebViewFactoryProvider instance = (WebViewFactoryProvider) Proxy.newProxyInstance(
                WebViewFactoryProvider.class.getClassLoader(),
                new Class<?>[]{WebViewFactoryProvider.class}, new InvocationHandler() {
                    public Object invoke(Object p, Method m, Object[] args) {
                        String n = m.getName();
                        if (n.equals("toString")) return "SdWebViewProvider";
                        if (n.equals("hashCode")) return Integer.valueOf(System.identityHashCode(p));
                        if (n.equals("equals")) return Boolean.valueOf(p == args[0]);
                        if (n.equals("createWebView")) {
                            SdViewRepair.enable();
                            WebView created = (WebView) args[0];
                            try {
                                created.setWillNotDraw(false);
                            } catch (Throwable t) {
                                log("set_will_not_draw_failed|" + t.getClass().getName());
                            }
                            return provider(created, (WebView.PrivateAccess) args[1]);
                        }
                        if (n.equals("getCookieManager")) return cookies();
                        if (n.equals("getWebViewClassLoader")) return SdWebViewProvider.class.getClassLoader();
                        if (n.equals("getStatics")) return statics();
                        if (n.equals("getWebStorage")) { try { return new WebStorage(); } catch (Throwable ignored) { return null; } }
                        if (n.equals("getGeolocationPermissions")) { try { return new GeolocationPermissions(); } catch (Throwable ignored) { return null; } }
                        if (n.equals("getWebViewDatabase")) { try { return new EmptyWebViewDatabase(); } catch (Throwable ignored) { return null; } }
                        if (n.equals("getServiceWorkerController")) { try { return new EmptyServiceWorkerController(); } catch (Throwable ignored) { return null; } }
                        if (n.startsWith("get")) return defaultValue(m.getReturnType());
                        return defaultValue(m.getReturnType());
                    }
                });
        String suffix = null;
        try {
            Class<?> factory = Class.forName("android.webkit.WebViewFactory");
            Field pkgField = factory.getDeclaredField("sPackageInfo");
            pkgField.setAccessible(true);
            if (pkgField.get(null) == null) pkgField.set(null, buildAndroidWebViewPackageInfo());
            Field sufField = factory.getDeclaredField("sDataDirectorySuffix");
            sufField.setAccessible(true);
            Object rawSuf = sufField.get(null);
            if (rawSuf instanceof String) suffix = (String) rawSuf;
        } catch (Throwable ignored) {
        }
        log("provider_installed|mode=" + (SdWebEngine.available() ? "isolated-qt-wpe" : "diagnostic-only")
                + (suffix != null ? "|suffix=" + suffix : "") + "|ua=" + defaultUserAgent());
        return instance;
    }

    /**
     * Marks WebView as supported while leaving {@code sProviderInstance == null}
     * so {@code Application.onCreate()} callers can invoke
     * {@code WebView.setDataDirectorySuffix(...)} or {@code WebView.disableWebView()}
     * without hitting {@code IllegalStateException: WebView already initialized}.
     */
    public static void installLazy() {
        try {
            Class<?> factory = Class.forName("android.webkit.WebViewFactory");
            Field supported = factory.getDeclaredField("sWebViewSupported");
            supported.setAccessible(true);
            supported.set(null, Boolean.TRUE);
        } catch (Throwable failure) {
            log("provider_lazy_failed|type=" + failure.getClass().getName() + "|msg=" + failure.getMessage());
        }
    }

    /**
     * Binds {@code sProviderInstance} after {@code Application.onCreate()} completes,
     * unless the application explicitly called {@code WebView.disableWebView()} or
     * already triggered lazy provider creation during {@code onCreate()}.
     */
    public static void installAfterApplicationBind() {
        try {
            Class<?> factory = Class.forName("android.webkit.WebViewFactory");
            Field disabled = factory.getDeclaredField("sWebViewDisabled");
            disabled.setAccessible(true);
            if (Boolean.TRUE.equals(disabled.get(null))) {
                log("provider_skipped|reason=disabled_by_app");
                return;
            }
            Field field = factory.getDeclaredField("sProviderInstance");
            field.setAccessible(true);
            if (field.get(null) != null) return;
            install();
        } catch (Throwable failure) {
            log("provider_post_bind_failed|type=" + failure.getClass().getName());
        }
    }

    /** Installs the provider once. Never throws: a failure is logged, not swallowed silently. */
    public static void install() {
        try {
            Class<?> factory = Class.forName("android.webkit.WebViewFactory");
            Field field = factory.getDeclaredField("sProviderInstance");
            field.setAccessible(true);
            if (field.get(null) != null) {
                log("provider_present|action=none");
                return;
            }
            Object instance = createFactoryProvider();
            field.set(null, instance);
        } catch (Throwable failure) {
            log("provider_failed|type=" + failure.getClass().getName() + "|msg=" + failure.getMessage());
        }
    }

    private SdWebViewProvider() {}
}

import android.graphics.Bitmap;
import android.os.Handler;
import android.os.Looper;
import org.json.JSONObject;
import java.io.*;
import java.nio.ByteBuffer;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.LinkedBlockingDeque;
import java.util.concurrent.TimeUnit;

/**
 * Isolated Qt/WPE host bridge for WebView.
 *
 * Supports:
 * - Zero-readback frames (W4b Path A: Mesa DMA-BUF + zwp_linux_dmabuf_v1;
 *   Path B: libhybris/Mesa sdwlproxy wl_subsurface) with runtime shm3 fallback
 *   for Android overlays/Dialogs and on-demand Cover snapshots.
 * - Triple-slot SHM mailbox decoupling WPE rendering from UI draw when in shm3 mode.
 * - Multi-WebView shared daemon multiplexing (one sdwebviewd + one WPENetworkProcess
 *   per app profile when the helper advertises multiplex_capable=true).
 */
public final class SdWebEngine {
    public static final int MAX_HOST_WIDTH=2160,MAX_HOST_HEIGHT=4096;
    public static final int MAX_FRAME_BYTES=MAX_HOST_WIDTH*MAX_HOST_HEIGHT*4;
    public static final int SHM_SLOT_COUNT=3;
    private static final int MAX_COMMAND_BYTES=16*1024*1024-4;

    /** Match the native host's dimensions AND byte budget without distorting pages. */
    public static int[] hostSize(int requestedWidth, int requestedHeight) {
        int w=Math.max(1,requestedWidth),h=Math.max(1,requestedHeight);
        double scale=Math.min(1.0,Math.min((double)MAX_HOST_WIDTH/w,(double)MAX_HOST_HEIGHT/h));
        scale=Math.min(scale,Math.sqrt((double)MAX_FRAME_BYTES/4/w/h));
        return new int[]{Math.max(1,(int)Math.floor(w*scale)),Math.max(1,(int)Math.floor(h*scale))};
    }

    public static JSONObject touchCommand(int action,float x,float y,long time,int viewWidth,int viewHeight)
            throws org.json.JSONException {
        return new JSONObject().put("op","touch").put("action",action).put("x",x).put("y",y)
                .put("viewWidth",viewWidth).put("viewHeight",viewHeight).put("time",time);
    }

    public interface Listener {
        void event(JSONObject event);
        void frame(Bitmap bitmap, long sequence);
        void failed(String reason);
    }

    /** Optional listener extension for zero-readback ("dmabuf" / "subsurface") frames. */
    public interface ZeroCopyListener extends Listener {
        void zeroCopyFrame(String format, int width, int height, long sequence);
        void transportChanged(String mode);
    }

    private static final java.util.concurrent.atomic.AtomicLong nextShmId = new java.util.concurrent.atomic.AtomicLong();
    private static final boolean WEBVIEW_DIAGNOSTICS = System.getenv("SAILDROID_WEBVIEW_DIAGNOSTICS") != null;
    private static final Object SHARED_LOCK = new Object();
    private static final HashMap<String, SharedWebHost> SHARED_HOSTS = new HashMap<String, SharedWebHost>();

    private static String hostWindowString(String method) {
        try {
            Class<?> cls = Class.forName("SdWindowHost");
            Object v = cls.getMethod(method).invoke(null);
            return v instanceof String ? (String) v : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static String resolveHostProxyString(String method) {
        try {
            Class<?> cls = Class.forName("SdConnectivity");
            Object v = cls.getMethod(method).invoke(null);
            return v instanceof String ? (String) v : "";
        } catch (Throwable ignored) {
            return "";
        }
    }

    private static boolean sharedHostEnabled() {
        return !"0".equals(System.getenv("SAILDROID_WEBVIEW_SHARED_HOST"));
    }

    /** Shared sdwebview-host daemon process multiplexed across WebViews in one app profile. */
    private static final class SharedWebHost {
        final String key;
        final String helper;
        final String profile;
        final LinkedBlockingDeque<JSONObject> commands = new LinkedBlockingDeque<JSONObject>(512);
        final Object queueLock = new Object();
        final HashMap<Integer, SdWebEngine> sessions = new HashMap<Integer, SdWebEngine>();
        final java.util.concurrent.CountDownLatch readyLatch = new java.util.concurrent.CountDownLatch(1);
        int nextViewId = 1;
        boolean started;
        boolean closed;
        volatile boolean multiplexCapable = (System.getenv("SAILDROID_WEBVIEW_HELPER") == null);
        java.lang.Process process;

        SharedWebHost(String key, String helper, String profile) {
            this.key = key;
            this.helper = helper;
            this.profile = profile;
        }

        boolean isAttachableForSecondView() {
            synchronized (SHARED_LOCK) {
                return !closed && started && multiplexCapable && !sessions.isEmpty();
            }
        }

        int attachExtraView(SdWebEngine engine) {
            synchronized (SHARED_LOCK) {
                if (closed || !started || !multiplexCapable) return -1;
                int vid = nextViewId++;
                sessions.put(vid, engine);
                return vid;
            }
        }

        void startPrimary(final SdWebEngine primary) {
            synchronized (SHARED_LOCK) {
                sessions.put(0, primary);
                started = true;
            }
            Thread starter = new Thread(new Runnable() {
                public void run() { runLoop(primary); }
            }, "sd-webview-reader");
            starter.setDaemon(true);
            starter.start();
        }

        private void runLoop(SdWebEngine primary) {
            try {
                File home = new File(profile);
                if (!home.isDirectory() && !home.mkdirs()) throw new IOException("profile directory unavailable");
                primary.ensureSharedBuffers(home);
                synchronized (SHARED_LOCK) { if (closed) return; }

                ProcessBuilder builder = new ProcessBuilder(helper, String.valueOf(primary.width), String.valueOf(primary.height));
                Map<String, String> env = builder.environment();
                // Do not feed the ART preload/linker configuration into a glibc host.
                env.clear();
                env.put("PATH", "/usr/bin:/bin");
                env.put("HOME", profile);
                env.put("XDG_DATA_HOME", profile + "/data");
                env.put("XDG_CACHE_HOME", profile + "/cache");
                env.put("XDG_CONFIG_HOME", profile + "/config");
                env.put("XDG_RUNTIME_DIR", "/run/user/" + android.os.Process.myUid());
                env.put("WAYLAND_DISPLAY", "../../display/wayland-0");
                env.put("DBUS_SESSION_BUS_ADDRESS", "unix:path=/run/user/" + android.os.Process.myUid() + "/dbus/user_bus_socket");
                env.put("SAILDROID_WEBVIEW_VIEW_ID", "0");
                if (primary.shmFile != null) env.put("SAILDROID_WEBVIEW_SHM_PATH", primary.shmFile.getAbsolutePath());

                String wvMode = System.getenv("SAILDROID_WEBVIEW_MODE");
                if (wvMode != null && !wvMode.isEmpty()) env.put("SAILDROID_WEBVIEW_MODE", wvMode);
                String wvDma = System.getenv("SAILDROID_WEBVIEW_DMABUF");
                if (wvDma != null && !wvDma.isEmpty()) env.put("SAILDROID_WEBVIEW_DMABUF", wvDma);
                String dmaSock = hostWindowString("webViewTransportSocket");
                if (dmaSock != null && !dmaSock.isEmpty()) env.put("SAILDROID_WEBVIEW_DMABUF_SOCK", dmaSock);
                String wlSock = hostWindowString("webViewProxySocket");
                if (wlSock != null && !wlSock.isEmpty()) env.put("SAILDROID_WEBVIEW_WLPROXY_SOCK", wlSock);
                String httpProxyUrl = resolveHostProxyString("currentHttpProxyUrl");
                if (!httpProxyUrl.isEmpty()) {
                    String noProxy = resolveHostProxyString("currentHttpProxyExcludes");
                    if (noProxy.isEmpty()) noProxy = "localhost,127.0.0.1,::1";
                    env.put("http_proxy", httpProxyUrl);
                    env.put("https_proxy", httpProxyUrl);
                    env.put("HTTP_PROXY", httpProxyUrl);
                    env.put("HTTPS_PROXY", httpProxyUrl);
                    env.put("no_proxy", noProxy);
                    env.put("NO_PROXY", noProxy);
                }

                java.lang.Process child = builder.start();
                synchronized (SHARED_LOCK) {
                    process = child;
                    if (closed) { child.destroy(); return; }
                }

                Thread errors = new Thread(new Runnable() {
                    public void run() {
                        try (BufferedReader log = new BufferedReader(new InputStreamReader(child.getErrorStream(), "UTF-8"))) {
                            String line;
                            while ((line = log.readLine()) != null) System.err.println("SDWEBHOST_LOG=" + line);
                        } catch (IOException ignored) {}
                    }
                }, "sd-webview-log");
                errors.setDaemon(true);
                errors.start();

                Thread writer = new Thread(new Runnable() {
                    public void run() {
                        try (DataOutputStream out = new DataOutputStream(child.getOutputStream())) {
                            while (!closed) {
                                JSONObject command = commands.poll(1, TimeUnit.SECONDS);
                                if (command == null) continue;
                                byte[] encoded = command.toString().getBytes("UTF-8");
                                if (encoded.length > MAX_COMMAND_BYTES) throw new IOException(
                                        "command too large: " + encoded.length + " bytes (limit " + MAX_COMMAND_BYTES + ")");
                                out.writeInt(encoded.length);
                                out.write(encoded);
                                if (commands.peek() == null) out.flush();
                            }
                        } catch (Exception failure) {
                            if (!closed) failAll("write:" + failure.getClass().getSimpleName() + ":" + failure.getMessage());
                        }
                    }
                }, "sd-webview-writer");
                writer.setDaemon(true);
                writer.start();

                try (DataInputStream input = new DataInputStream(new BufferedInputStream(child.getInputStream(), 65536))) {
                    while (!closed) {
                        int bytes = input.readInt();
                        if (bytes < 1 || bytes > 1024 * 1024) throw new IOException("invalid event length");
                        byte[] json = new byte[bytes];
                        input.readFully(json);
                        final JSONObject event = new JSONObject(new String(json, "UTF-8"));
                        final int vid = event.optInt("view", 0);
                        if ("ready".equals(event.optString("event"))) {
                            if (event.optBoolean("multiplex_capable", false) || event.optInt("protocol", 1) >= 2) {
                                multiplexCapable = true;
                            }
                            readyLatch.countDown();
                        }
                        SdWebEngine target;
                        synchronized (SHARED_LOCK) {
                            target = sessions.get(vid);
                            if (target == null && vid == 0 && !sessions.isEmpty()) {
                                target = sessions.values().iterator().next();
                            }
                        }
                        if ("frame".equals(event.optString("event"))) {
                            String format = event.optString("format");
                            int count = event.optInt("bytes", 0);
                            if (target == null) {
                                if ("rgba8888".equals(format) && count > 0) {
                                    byte[] skip = new byte[Math.min(count, 65536)];
                                    int rem = count;
                                    while (rem > 0) {
                                        int chunk = Math.min(rem, skip.length);
                                        input.readFully(skip, 0, chunk);
                                        rem -= chunk;
                                    }
                                }
                                continue;
                            }
                            target.onIncomingFrame(event, input);
                        } else if (target != null) {
                            target.onIncomingEvent(event);
                        }
                    }
                }
            } catch (Exception failure) {
                if (!closed) failAll("host:" + failure.getClass().getSimpleName() + ":" + failure.getMessage());
            }
        }

        boolean sendCommand(int viewId, JSONObject command) {
            if (closed || command == null) return false;
            String op = command.optString("op");
            boolean isTouchMove = "touch".equals(op) && command.optInt("action", -1) == 2;
            JSONObject toQueue = command;
            try {
                if (viewId != 0 && !command.has("view")) {
                    toQueue = new JSONObject(command.toString());
                    toQueue.put("view", viewId);
                }
            } catch (Throwable ignored) {}
            synchronized (queueLock) {
                if (closed) return false;
                if (isTouchMove) {
                    // Only coalesce consecutive ACTION_MOVE samples when the IPC queue is backed up
                    // (>8 pending packets) so slider-CAPTCHA pointer trajectories retain natural samples.
                    if (commands.size() > 8) {
                        JSONObject tail = commands.peekLast();
                        if (tail != null && "touch".equals(tail.optString("op"))
                                && tail.optInt("action", -1) == 2 && tail.optInt("view", 0) == viewId) {
                            commands.pollLast();
                        }
                    }
                    commands.offerLast(toQueue);
                    return true;
                }
                if (!commands.offerLast(toQueue)) {
                    failAll("command queue overflow");
                    return false;
                }
                return true;
            }
        }

        void detach(int viewId) {
            boolean shouldShutdown = false;
            synchronized (SHARED_LOCK) {
                sessions.remove(viewId);
                if (sessions.isEmpty()) {
                    shouldShutdown = true;
                    closed = true;
                    if (SHARED_HOSTS.get(key) == this) SHARED_HOSTS.remove(key);
                }
            }
            if (!shouldShutdown) {
                try {
                    sendCommand(viewId, new JSONObject().put("op", "destroy_view").put("view", viewId));
                } catch (Throwable ignored) {}
            } else {
                readyLatch.countDown();
                commands.clear();
                if (process != null) process.destroy();
            }
        }

        void failAll(String reason) {
            SdWebEngine[] activeList;
            synchronized (SHARED_LOCK) {
                if (closed) return;
                closed = true;
                if (SHARED_HOSTS.get(key) == this) SHARED_HOSTS.remove(key);
                activeList = sessions.values().toArray(new SdWebEngine[0]);
                sessions.clear();
            }
            readyLatch.countDown();
            commands.clear();
            if (process != null) process.destroy();
            for (SdWebEngine eng : activeList) {
                eng.onHostFailed(reason);
            }
        }
    }

    private final Listener listener;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Object slotLock = new Object();
    private volatile boolean closed;
    private volatile boolean active = true;
    private volatile String activeTransport = "shm3";
    private final Bitmap[] bitmaps = new Bitmap[2];
    private int bitmapIndex = 0;
    private final byte[][] pipeSlots = new byte[SHM_SLOT_COUNT][];
    private File shmFile;
    private RandomAccessFile shmHandle;
    private java.nio.MappedByteBuffer[] shmSlots;
    private ByteBuffer[] shmSlotViews;
    private int writeSlot = 0;
    private int latestReadySlot = -1;
    private int uiReadingSlot = -1;
    private int latestWidth, latestHeight, latestBytes;
    private long latestSeq;
    private boolean latestIsShm;
    private boolean uiSwapScheduled;
    private final String helper, profile;
    private final int width, height;
    private final SharedWebHost host;
    private final int viewId;
    private boolean createViewQueued;
    private java.util.ArrayList<JSONObject> pendingBeforeCreate;

    private final Runnable uiFrameConsumer = new Runnable() {
        public void run() {
            if (closed) return;
            final int slot, w, h, count;
            final long seq;
            final ByteBuffer frameSource;
            synchronized (slotLock) {
                uiSwapScheduled = false;
                if (!active || latestReadySlot < 0) return;
                slot = latestReadySlot;
                latestReadySlot = -1;
                uiReadingSlot = slot;
                w = latestWidth;
                h = latestHeight;
                count = latestBytes;
                seq = latestSeq;
                if (latestIsShm) {
                    ByteBuffer view = shmSlotViews != null && slot < shmSlotViews.length ? shmSlotViews[slot] : null;
                    if (view == null) { uiReadingSlot = -1; fail("frame:SharedBufferUnavailable"); return; }
                    view.clear();
                    view.limit(count);
                    frameSource = view;
                } else {
                    byte[] buf = pipeSlots[slot];
                    if (buf == null || buf.length < count) { uiReadingSlot = -1; fail("frame:PipeBufferUnavailable"); return; }
                    frameSource = ByteBuffer.wrap(buf, 0, count);
                }
            }
            try {
                int idx = bitmapIndex;
                bitmapIndex = idx ^ 1;
                Bitmap target = bitmaps[idx];
                if (target == null || target.getWidth() != w || target.getHeight() != h) {
                    target = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                    bitmaps[idx] = target;
                }
                target.copyPixelsFromBuffer(frameSource);
                if (WEBVIEW_DIAGNOSTICS && seq <= 20) {
                    try (java.io.FileOutputStream dump = new java.io.FileOutputStream(profile + "/frame-" + viewId + "-" + seq + ".png")) {
                        target.compress(Bitmap.CompressFormat.PNG, 100, dump);
                    } catch (IOException diagnostic) {
                        System.err.println("SDWEBVIEW=frame_dump_failed");
                    }
                }
                listener.frame(target, seq);
            } catch (Throwable failure) {
                fail("frame:" + failure.getClass().getSimpleName());
            } finally {
                boolean reschedule = false;
                synchronized (slotLock) {
                    uiReadingSlot = -1;
                    if (!closed && active && latestReadySlot >= 0 && !uiSwapScheduled) {
                        uiSwapScheduled = true;
                        reschedule = true;
                    }
                }
                if (reschedule) ui.post(this);
            }
        }
    };

    public static String helperPath() {
        String override = System.getenv("SAILDROID_WEBVIEW_HELPER");
        String root = System.getenv("ANDROID_ROOT");
        return override != null ? override : root + "/libexec/sdwebview-host";
    }
    public static boolean available() { return new File(helperPath()).canExecute(); }

    public SdWebEngine(File directory, int w, int h, Listener target) {
        helper = helperPath();
        profile = new File(directory, "webview-host").getAbsolutePath();
        int[] size = hostSize(w, h);
        width = size[0];
        height = size[1];
        listener = target;

        String key = helper + "\0" + profile;
        SharedWebHost chosen = null;
        int assignedId = 0;
        boolean attachedExtra = false;
        if (sharedHostEnabled()) {
            synchronized (SHARED_LOCK) {
                SharedWebHost existing = SHARED_HOSTS.get(key);
                if (existing != null && existing.isAttachableForSecondView()) {
                    int vid = existing.attachExtraView(this);
                    if (vid > 0) {
                        chosen = existing;
                        assignedId = vid;
                        attachedExtra = true;
                    }
                }
                if (chosen == null) {
                    chosen = new SharedWebHost(key, helper, profile);
                    if (existing == null) SHARED_HOSTS.put(key, chosen);
                }
            }
        } else {
            chosen = new SharedWebHost(key + "#" + nextShmId.incrementAndGet(), helper, profile);
        }
        this.host = chosen;
        this.viewId = assignedId;
        synchronized (chosen.queueLock) {
            this.createViewQueued = !attachedExtra;
        }
        if (attachedExtra) {
            Thread attachThread = new Thread(new Runnable() {
                public void run() {
                    try {
                        File home = new File(profile);
                        if (!home.isDirectory()) home.mkdirs();
                        ensureSharedBuffers(home);
                        host.readyLatch.await(2000L, TimeUnit.MILLISECONDS);
                        if (closed || host.closed) return;
                        JSONObject req = new JSONObject()
                                .put("op", "create_view")
                                .put("view", viewId)
                                .put("width", width)
                                .put("height", height);
                        if (shmFile != null) req.put("shm_path", shmFile.getAbsolutePath());
                        synchronized (host.queueLock) {
                            if (closed || host.closed) return;
                            host.sendCommand(viewId, req);
                            createViewQueued = true;
                            if (pendingBeforeCreate != null) {
                                for (int i = 0; i < pendingBeforeCreate.size(); i++) {
                                    host.sendCommand(viewId, pendingBeforeCreate.get(i));
                                }
                                pendingBeforeCreate = null;
                            }
                        }
                    } catch (Throwable failure) {
                        if (!closed) fail("attach:" + failure.getClass().getSimpleName());
                    }
                }
            }, "sd-webview-attach-" + viewId);
            attachThread.setDaemon(true);
            attachThread.start();
        } else {
            host.startPrimary(this);
        }
    }

    public int getViewId() { return viewId; }
    public String getActiveTransport() { return activeTransport; }
    public boolean isZeroCopyActive() {
        String t = activeTransport;
        return "dmabuf".equals(t) || "subsurface".equals(t);
    }

    public boolean setTransportMode(String mode) {
        if (mode == null || mode.isEmpty()) mode = "auto";
        try {
            return send(new JSONObject().put("op", "transport").put("mode", mode));
        } catch (org.json.JSONException failure) {
            return false;
        }
    }

    public boolean requestSnapshot() {
        try {
            return send(new JSONObject().put("op", "snapshot"));
        } catch (org.json.JSONException failure) {
            return false;
        }
    }

    private void onIncomingEvent(final JSONObject event) {
        final String kind = event.optString("event");
        if ("ready".equals(kind)) {
            String t = event.optString("transport", "");
            if (!t.isEmpty()) activeTransport = t;
        } else if ("transport".equals(kind)) {
            final String mode = event.optString("mode", "shm3");
            activeTransport = mode;
            if (listener instanceof ZeroCopyListener) {
                ui.post(new Runnable() {
                    public void run() {
                        if (!closed) ((ZeroCopyListener) listener).transportChanged(mode);
                    }
                });
            }
        }
        ui.post(new Runnable() {
            public void run() {
                if (!closed) try {
                    listener.event(event);
                } catch (Throwable callback) {
                    System.err.println("SDWEBVIEW=callback_failed|" + callback.getClass().getSimpleName());
                }
            }
        });
    }

    private void onIncomingFrame(final JSONObject event, DataInputStream input) throws IOException, org.json.JSONException {
        final int w = event.getInt("width"), h = event.getInt("height"), count = event.optInt("bytes", 0);
        final long seq = event.getLong("seq");
        final String format = event.getString("format");

        if ("dmabuf".equals(format) || "subsurface".equals(format)) {
            if (w < 1 || h < 1 || w > MAX_HOST_WIDTH || h > MAX_HOST_HEIGHT) {
                throw new IOException("invalid zero-copy frame geometry");
            }
            activeTransport = format;
            if (listener instanceof ZeroCopyListener) {
                ui.post(new Runnable() {
                    public void run() {
                        if (!closed) ((ZeroCopyListener) listener).zeroCopyFrame(format, w, h, seq);
                    }
                });
            }
            return;
        }

        if (w < 1 || h < 1 || w > MAX_HOST_WIDTH || h > MAX_HOST_HEIGHT || (long) w * h * 4 != count || count > MAX_FRAME_BYTES) {
            throw new IOException("invalid frame geometry");
        }
        final boolean isShm;
        final int slot;
        if ("shm_rgba8888".equals(format)) {
            slot = event.getInt("slot");
            if (shmSlots == null || slot < 0 || slot >= SHM_SLOT_COUNT || shmSlots[slot] == null) {
                throw new IOException("shared frame buffer unavailable");
            }
            isShm = true;
        } else if ("rgba8888".equals(format)) {
            isShm = false;
            synchronized (slotLock) {
                slot = (writeSlot >= 0 && writeSlot < SHM_SLOT_COUNT && writeSlot != latestReadySlot && writeSlot != uiReadingSlot)
                        ? writeSlot : pickFreeSlotLocked(latestReadySlot >= 0 ? latestReadySlot : 0);
                if (pipeSlots[slot] == null || pipeSlots[slot].length < count) pipeSlots[slot] = new byte[count];
            }
            input.readFully(pipeSlots[slot], 0, count);
        } else {
            throw new IOException("invalid frame format: " + format);
        }
        final boolean isSnapshot = event.optBoolean("snapshot", false);
        final int nextSlot;
        boolean postUi = false;
        synchronized (slotLock) {
            latestReadySlot = slot;
            latestWidth = w;
            latestHeight = h;
            latestBytes = count;
            latestSeq = seq;
            latestIsShm = isShm;
            nextSlot = pickFreeSlotLocked(slot);
            writeSlot = nextSlot;
            if ((active || isSnapshot) && !uiSwapScheduled) {
                uiSwapScheduled = true;
                postUi = true;
            }
        }
        send(new JSONObject().put("op", "frame_ack").put("seq", seq).put("next_slot", nextSlot));
        if (postUi) ui.post(uiFrameConsumer);
    }

    private int pickFreeSlotLocked(int currentReadySlot) {
        for (int offset = 1; offset <= SHM_SLOT_COUNT; offset++) {
            int candidate = (currentReadySlot + offset) % SHM_SLOT_COUNT;
            if (candidate != currentReadySlot && candidate != uiReadingSlot) {
                return candidate;
            }
        }
        return 0;
    }

    private static void createPrivateShmFile(File candidate) throws Exception {
        try {
            java.nio.file.Files.deleteIfExists(candidate.toPath());
            java.nio.file.Files.createFile(candidate.toPath(),
                    java.nio.file.attribute.PosixFilePermissions.asFileAttribute(
                            java.nio.file.attribute.PosixFilePermissions.fromString("rw-------")));
            return;
        } catch (Throwable nioUnavailable) {
            if (candidate.exists()) candidate.delete();
            java.io.FileDescriptor fd = android.system.Os.open(
                    candidate.getAbsolutePath(),
                    android.system.OsConstants.O_RDWR
                            | android.system.OsConstants.O_CREAT
                            | android.system.OsConstants.O_EXCL
                            | android.system.OsConstants.O_NOFOLLOW,
                    0600);
            try {
                android.system.Os.fchmod(fd, 0600);
            } finally {
                android.system.Os.close(fd);
            }
        }
    }

    private static volatile boolean staleShmSwept;
    private static void sweepStaleShmFiles(File parent) {
        if (parent == null || !parent.isDirectory()) return;
        File[] entries = parent.listFiles();
        if (entries == null) return;
        int myPid = android.os.Process.myPid();
        for (File entry : entries) {
            String name = entry.getName();
            if (!name.startsWith("webview-shm-") || !name.endsWith(".bin")) continue;
            int dash = name.indexOf('-', 12);
            if (dash <= 12) continue;
            try {
                int pid = Integer.parseInt(name.substring(12, dash));
                if (pid > 1 && pid != myPid && !new File("/proc/" + pid).exists()) {
                    entry.delete();
                }
            } catch (Throwable ignored) {}
        }
    }

    private synchronized void ensureSharedBuffers(File fallbackDir) {
        if (closed || shmFile != null || System.getenv("SAILDROID_NO_WEBVIEW_SHM") != null) return;
        File runtimeDir = new File("/run/user/" + android.os.Process.myUid() + "/saildroid");
        File[] parents = (runtimeDir.isDirectory() && runtimeDir.canWrite())
                ? new File[]{runtimeDir, fallbackDir}
                : new File[]{fallbackDir};
        if (!staleShmSwept) {
            staleShmSwept = true;
            for (File parent : parents) sweepStaleShmFiles(parent);
        }
        Throwable lastFailure = null;
        for (File parent : parents) {
            if (parent == null || (!parent.isDirectory() && !parent.mkdirs())) continue;
            File candidate = null;
            RandomAccessFile raf = null;
            try {
                candidate = new File(parent, "webview-shm-" + android.os.Process.myPid() + "-" + nextShmId.incrementAndGet() + ".bin");
                createPrivateShmFile(candidate);
                raf = new RandomAccessFile(candidate, "rw");
                raf.setLength((long) SHM_SLOT_COUNT * MAX_FRAME_BYTES);
                java.nio.channels.FileChannel channel = raf.getChannel();
                java.nio.MappedByteBuffer[] mapped = new java.nio.MappedByteBuffer[SHM_SLOT_COUNT];
                ByteBuffer[] views = new ByteBuffer[SHM_SLOT_COUNT];
                for (int i = 0; i < SHM_SLOT_COUNT; i++) {
                    mapped[i] = channel.map(java.nio.channels.FileChannel.MapMode.READ_ONLY,
                            (long) i * MAX_FRAME_BYTES, MAX_FRAME_BYTES);
                    views[i] = mapped[i].duplicate();
                }
                shmSlots = mapped;
                shmSlotViews = views;
                shmFile = candidate;
                shmHandle = raf;
                return;
            } catch (Throwable unavailable) {
                lastFailure = unavailable;
                shmSlots = null;
                shmSlotViews = null;
                if (raf != null) try { raf.close(); } catch (IOException ignored) {}
                if (candidate != null) candidate.delete();
            }
        }
        if (lastFailure != null) {
            System.err.println("SDWEBVIEW=shm_fallback_pipe|reason=" + lastFailure.getClass().getSimpleName() + ":" + lastFailure.getMessage());
        }
    }

    private void updateActiveState(boolean visible) {
        boolean postUi = false;
        synchronized (slotLock) {
            active = visible;
            if (visible && !closed && latestReadySlot >= 0 && !uiSwapScheduled) {
                uiSwapScheduled = true;
                postUi = true;
            }
        }
        if (postUi) ui.post(uiFrameConsumer);
    }

    public boolean setVisibility(boolean visible) {
        try {
            return send(new JSONObject().put("op", "visibility").put("active", visible));
        } catch (org.json.JSONException failure) {
            return false;
        }
    }

    public boolean send(JSONObject command) {
        if (closed || command == null) return false;
        if ("visibility".equals(command.optString("op"))) {
            updateActiveState(command.optBoolean("active", true));
        }
        synchronized (host.queueLock) {
            if (closed || host.closed) return false;
            if (!createViewQueued) {
                if (pendingBeforeCreate == null) pendingBeforeCreate = new java.util.ArrayList<JSONObject>(16);
                if (pendingBeforeCreate.size() < 256) pendingBeforeCreate.add(command);
                return true;
            }
            return host.sendCommand(viewId, command);
        }
    }

    private void onHostFailed(final String reason) {
        if (closed) return;
        synchronized (this) {
            if (closed) return;
            closed = true;
            synchronized (host.queueLock) { pendingBeforeCreate = null; }
            cleanupSharedBuffers();
        }
        ui.post(new Runnable() { public void run() { listener.failed(reason); } });
    }

    private void fail(final String reason) {
        if (closed) return;
        close();
        ui.post(new Runnable() { public void run() { listener.failed(reason); } });
    }

    private synchronized void cleanupSharedBuffers() {
        if (shmHandle != null) { try { shmHandle.close(); } catch (IOException ignored) {} shmHandle = null; }
        if (shmFile != null) { shmFile.delete(); shmFile = null; }
    }

    public synchronized void close() {
        if (closed) return;
        closed = true;
        synchronized (host.queueLock) { pendingBeforeCreate = null; }
        host.detach(viewId);
        cleanupSharedBuffers();
    }
}

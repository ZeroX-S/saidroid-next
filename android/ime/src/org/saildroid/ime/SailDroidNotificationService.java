package org.saildroid.ime;

import android.app.Notification;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.session.MediaController;
import android.media.session.MediaSessionManager;
import android.media.session.PlaybackState;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.service.notification.NotificationListenerService;
import android.service.notification.StatusBarNotification;
import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * Privileged SailDroid Fusion Service running inside high-API Android containers.
 * Bridges 5 core subsystems over /run/ime/saildroid_fusion.sock with zero polling:
 *   1. StatusBarManager disable/disable2 lockout (blocks Android pull-down shade & QS)
 *   2. Bidirectional Android <-> Sailfish OS Lipstick notifications + PendingIntent launch
 *   3. Android MediaSession -> SFOS Lockscreen / Events View MPRIS2 controls
 *   4. Bidirectional SFOS MainVolume2 <-> Android AudioManager volume + ringer sync
 *   5. Bidirectional SFOS Wayland wl_data_device <-> Android ClipboardManager sync
 */
public final class SailDroidNotificationService extends NotificationListenerService {
    private static final String TAG = "SailDroidFusion";
    private static final String FUSION_SOCK = "/run/ime/saildroid_fusion.sock";
    private static final int MAX_CLIP_CHARS = 131072;

    // AOSP StatusBarManager disable / disable2 bitmasks
    private static final int DISABLE_EXPAND = 0x00010000;
    private static final int DISABLE_NOTIFICATION_ICONS = 0x00020000;
    private static final int DISABLE_NOTIFICATION_ALERTS = 0x00040000;
    private static final int DISABLE_SYSTEM_INFO = 0x00100000;
    private static final int DISABLE_CLOCK = 0x00800000;
    private static final int DISABLE2_QUICK_SETTINGS = 1;
    private static final int DISABLE2_NOTIFICATION_SHADE = 4;

    private final Binder statusBarLockToken = new Binder();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final LinkedBlockingQueue<String> sendQueue = new LinkedBlockingQueue<String>(256);
    private final ConcurrentHashMap<String, PendingIntent> pendingIntents =
            new ConcurrentHashMap<String, PendingIntent>();
    private final ConcurrentHashMap<String, String> appLabelCache =
            new ConcurrentHashMap<String, String>();

    private volatile boolean stopped = false;
    private volatile LocalSocket activeSock = null;
    private Thread ioThread;
    private Thread writerThread;

    private ClipboardManager clipboard;
    private volatile String lastHostClip = "";
    private volatile long lastHostClipAtMs = 0L;

    private AudioManager audioManager;
    private volatile int lastHostVolIdx = -1;
    private volatile long lastHostVolAtMs = 0L;
    private BroadcastReceiver volumeReceiver;

    private MediaSessionManager mediaSessionManager;
    private volatile MediaController activeMediaController;
    private final MediaController.Callback mediaCallback = new MediaController.Callback() {
        @Override
        public void onPlaybackStateChanged(PlaybackState state) {
            pushMediaState(activeMediaController);
        }

        @Override
        public void onMetadataChanged(MediaMetadata metadata) {
            pushMediaState(activeMediaController);
        }

        @Override
        public void onSessionDestroyed() {
            refreshMediaSessions();
        }
    };

    private final MediaSessionManager.OnActiveSessionsChangedListener sessionsListener =
            new MediaSessionManager.OnActiveSessionsChangedListener() {
                @Override
                public void onActiveSessionsChanged(List<MediaController> controllers) {
                    selectMediaController(controllers);
                }
            };

    private final ClipboardManager.OnPrimaryClipChangedListener clipListener =
            new ClipboardManager.OnPrimaryClipChangedListener() {
                @Override
                public void onPrimaryClipChanged() {
                    handleGuestClipboardChanged();
                }
            };

    @Override
    public void onCreate() {
        super.onCreate();
        stopped = false;
        lockOutAndroidStatusBar();
        initAudioSync();
        initClipboardSync();
        startSocketLoops();
        Log.i(TAG, "SailDroidNotificationService created");
    }

    @Override
    public void onListenerConnected() {
        super.onListenerConnected();
        lockOutAndroidStatusBar();
        initMediaSessionSync();
        try {
            StatusBarNotification[] active = getActiveNotifications();
            if (active != null) {
                for (StatusBarNotification sbn : active) {
                    if (sbn != null) forwardNotificationPosted(sbn);
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "initial active notifications failed: " + t);
        }
    }

    @Override
    public void onDestroy() {
        stopped = true;
        try {
            if (clipboard != null) clipboard.removePrimaryClipChangedListener(clipListener);
        } catch (Throwable ignored) {
        }
        try {
            if (volumeReceiver != null) unregisterReceiver(volumeReceiver);
        } catch (Throwable ignored) {
        }
        try {
            if (mediaSessionManager != null) {
                mediaSessionManager.removeOnActiveSessionsChangedListener(sessionsListener);
            }
            if (activeMediaController != null) {
                activeMediaController.unregisterCallback(mediaCallback);
                activeMediaController = null;
            }
        } catch (Throwable ignored) {
        }
        closeSocket();
        if (ioThread != null) ioThread.interrupt();
        if (writerThread != null) writerThread.interrupt();
        super.onDestroy();
    }

    // -------------------------------------------------------------------------
    // 1. Status Bar & Pull-Down Shade Permanent Lockout
    // -------------------------------------------------------------------------

    private void lockOutAndroidStatusBar() {
        try {
            Class<?> smClass = Class.forName("android.os.ServiceManager");
            Method getService = smClass.getMethod("getService", String.class);
            IBinder binder = (IBinder) getService.invoke(null, "statusbar");
            if (binder == null) return;
            Class<?> stubClass = Class.forName("com.android.internal.statusbar.IStatusBarService$Stub");
            Method asInterface = stubClass.getMethod("asInterface", IBinder.class);
            Object svc = asInterface.invoke(null, binder);
            if (svc == null) return;

            int mask1 = DISABLE_EXPAND | DISABLE_NOTIFICATION_ICONS
                    | DISABLE_NOTIFICATION_ALERTS | DISABLE_SYSTEM_INFO | DISABLE_CLOCK;
            int mask2 = DISABLE2_QUICK_SETTINGS | DISABLE2_NOTIFICATION_SHADE;

            try {
                Method m1 = svc.getClass().getMethod("disable", int.class, IBinder.class, String.class);
                m1.invoke(svc, mask1, statusBarLockToken, getPackageName());
            } catch (Throwable t1) {
                Log.w(TAG, "IStatusBarService.disable failed: " + t1);
            }
            try {
                Method m2 = svc.getClass().getMethod("disable2", int.class, IBinder.class, String.class);
                m2.invoke(svc, mask2, statusBarLockToken, getPackageName());
            } catch (Throwable t2) {
                Log.w(TAG, "IStatusBarService.disable2 failed: " + t2);
            }
            try {
                Method col = svc.getClass().getMethod("collapsePanels");
                col.invoke(svc);
            } catch (Throwable ignored) {
            }
            Log.i(TAG, "Locked out Android status bar pull-down shade & QS (mask1=0x"
                    + Integer.toHexString(mask1) + ", mask2=0x" + Integer.toHexString(mask2) + ")");
        } catch (Throwable t) {
            Log.w(TAG, "lockOutAndroidStatusBar unavailable: " + t);
        }
    }

    // -------------------------------------------------------------------------
    // 2. Bidirectional Android <-> SFOS Notifications
    // -------------------------------------------------------------------------

    @Override
    public void onNotificationPosted(StatusBarNotification sbn) {
        if (sbn != null) forwardNotificationPosted(sbn);
    }

    @Override
    public void onNotificationRemoved(StatusBarNotification sbn) {
        if (sbn == null) return;
        String key = sbn.getKey();
        if (key == null) return;
        pendingIntents.remove(key);
        try {
            JSONObject obj = new JSONObject();
            obj.put("op", "notif_remove");
            obj.put("key", key);
            obj.put("pkg", sbn.getPackageName());
            enqueueJson(obj);
        } catch (Throwable ignored) {
        }
    }

    private void forwardNotificationPosted(StatusBarNotification sbn) {
        String pkg = sbn.getPackageName();
        if (pkg == null || pkg.isEmpty()) return;
        // Skip Android internal / system shell notifications
        if ("android".equals(pkg) || "com.android.systemui".equals(pkg)
                || "org.saildroid.ime".equals(pkg) || "com.android.phone".equals(pkg)) {
            return;
        }
        Notification n = sbn.getNotification();
        if (n == null) return;
        if ((n.flags & Notification.FLAG_GROUP_SUMMARY) != 0) return;

        // Media transport notifications are already rendered natively via SFOS MPRIS2
        if (Notification.CATEGORY_TRANSPORT.equals(n.category)
                || (n.extras != null && n.extras.containsKey(Notification.EXTRA_MEDIA_SESSION))) {
            refreshMediaSessions();
            return;
        }

        Bundle extras = n.extras;
        String title = "";
        String body = "";
        if (extras != null) {
            CharSequence ct = extras.getCharSequence(Notification.EXTRA_TITLE);
            if (ct != null) title = ct.toString().trim();
            CharSequence cb = extras.getCharSequence(Notification.EXTRA_BIG_TEXT);
            if (cb == null || cb.length() == 0) cb = extras.getCharSequence(Notification.EXTRA_TEXT);
            if (cb == null || cb.length() == 0) cb = extras.getCharSequence(Notification.EXTRA_SUB_TEXT);
            if (cb != null) body = cb.toString().trim();
        }
        if (title.isEmpty() && body.isEmpty()) return;
        if (title.length() > 180) title = title.substring(0, 180);
        if (body.length() > 512) body = body.substring(0, 512);

        String key = sbn.getKey();
        if (key == null || key.isEmpty()) key = pkg + ":" + sbn.getId();
        if (n.contentIntent != null) {
            pendingIntents.put(key, n.contentIntent);
        }

        boolean ongoing = (n.flags & (Notification.FLAG_ONGOING_EVENT | Notification.FLAG_FOREGROUND_SERVICE)) != 0;
        String appName = resolveAppLabel(pkg);
        try {
            JSONObject obj = new JSONObject();
            obj.put("op", "notif_post");
            obj.put("key", key);
            obj.put("pkg", pkg);
            obj.put("app", appName);
            obj.put("title", title.isEmpty() ? appName : title);
            obj.put("body", body);
            obj.put("ongoing", ongoing);
            obj.put("priority", n.priority);
            obj.put("ts", sbn.getPostTime());
            enqueueJson(obj);
        } catch (Throwable ignored) {
        }
    }

    private String resolveAppLabel(String pkg) {
        String cached = appLabelCache.get(pkg);
        if (cached != null) return cached;
        String lbl = pkg;
        try {
            PackageManager pm = getPackageManager();
            ApplicationInfo ai = pm.getApplicationInfo(pkg, 0);
            CharSequence cs = pm.getApplicationLabel(ai);
            if (cs != null && cs.length() > 0) lbl = cs.toString();
        } catch (Throwable ignored) {
        }
        appLabelCache.put(pkg, lbl);
        return lbl;
    }

    // -------------------------------------------------------------------------
    // 3. Android MediaSession -> SFOS MPRIS2 Lock-Screen Controls
    // -------------------------------------------------------------------------

    private void initMediaSessionSync() {
        try {
            mediaSessionManager = (MediaSessionManager) getSystemService(Context.MEDIA_SESSION_SERVICE);
            if (mediaSessionManager == null) return;
            ComponentName cn = new ComponentName(this, SailDroidNotificationService.class);
            mediaSessionManager.addOnActiveSessionsChangedListener(sessionsListener, cn, mainHandler);
            refreshMediaSessions();
        } catch (Throwable t) {
            Log.w(TAG, "MediaSession sync unavailable: " + t);
        }
    }

    private void refreshMediaSessions() {
        try {
            if (mediaSessionManager == null) return;
            ComponentName cn = new ComponentName(this, SailDroidNotificationService.class);
            selectMediaController(mediaSessionManager.getActiveSessions(cn));
        } catch (Throwable ignored) {
        }
    }

    private void selectMediaController(List<MediaController> controllers) {
        MediaController best = null;
        if (controllers != null) {
            for (MediaController mc : controllers) {
                if (mc == null) continue;
                PlaybackState ps = mc.getPlaybackState();
                int st = ps != null ? ps.getState() : PlaybackState.STATE_NONE;
                if (st == PlaybackState.STATE_PLAYING || st == PlaybackState.STATE_BUFFERING) {
                    best = mc;
                    break;
                }
                if (best == null && (st == PlaybackState.STATE_PAUSED || mc.getMetadata() != null)) {
                    best = mc;
                }
            }
        }
        if (activeMediaController != best) {
            if (activeMediaController != null) {
                try { activeMediaController.unregisterCallback(mediaCallback); } catch (Throwable ignored) {}
            }
            activeMediaController = best;
            if (best != null) {
                try { best.registerCallback(mediaCallback, mainHandler); } catch (Throwable ignored) {}
            }
        }
        pushMediaState(best);
    }

    private void pushMediaState(MediaController mc) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("op", "media_state");
            if (mc == null) {
                obj.put("active", false);
                obj.put("playing", false);
                enqueueJson(obj);
                return;
            }
            PlaybackState ps = mc.getPlaybackState();
            int st = ps != null ? ps.getState() : PlaybackState.STATE_NONE;
            boolean playing = (st == PlaybackState.STATE_PLAYING || st == PlaybackState.STATE_BUFFERING);
            boolean active = playing || (st == PlaybackState.STATE_PAUSED);
            MediaMetadata md = mc.getMetadata();
            String pkg = mc.getPackageName() != null ? mc.getPackageName() : "";
            String app = pkg.isEmpty() ? "SailDroid" : resolveAppLabel(pkg);
            String title = "";
            String artist = "";
            String album = "";
            long durMs = 0L;
            if (md != null) {
                CharSequence t = md.getText(MediaMetadata.METADATA_KEY_DISPLAY_TITLE);
                if (t == null || t.length() == 0) t = md.getText(MediaMetadata.METADATA_KEY_TITLE);
                if (t != null) title = t.toString();
                CharSequence ar = md.getText(MediaMetadata.METADATA_KEY_ARTIST);
                if (ar == null || ar.length() == 0) ar = md.getText(MediaMetadata.METADATA_KEY_ALBUM_ARTIST);
                if (ar != null) artist = ar.toString();
                CharSequence al = md.getText(MediaMetadata.METADATA_KEY_ALBUM);
                if (al != null) album = al.toString();
                durMs = Math.max(0L, md.getLong(MediaMetadata.METADATA_KEY_DURATION));
            }
            long posMs = ps != null ? Math.max(0L, ps.getPosition()) : 0L;
            obj.put("active", active);
            obj.put("playing", playing);
            obj.put("pkg", pkg);
            obj.put("app", app);
            obj.put("title", title.isEmpty() ? app : title);
            obj.put("artist", artist);
            obj.put("album", album);
            obj.put("duration_ms", durMs);
            obj.put("position_ms", posMs);
            enqueueJson(obj);
        } catch (Throwable ignored) {
        }
    }

    private void handleMediaControl(String cmd) {
        MediaController mc = activeMediaController;
        if (mc == null) {
            refreshMediaSessions();
            mc = activeMediaController;
        }
        if (mc == null) return;
        MediaController.TransportControls tc = mc.getTransportControls();
        if (tc == null) return;
        if ("Play".equals(cmd)) {
            tc.play();
        } else if ("Pause".equals(cmd)) {
            tc.pause();
        } else if ("PlayPause".equals(cmd)) {
            PlaybackState ps = mc.getPlaybackState();
            boolean playing = ps != null && (ps.getState() == PlaybackState.STATE_PLAYING
                    || ps.getState() == PlaybackState.STATE_BUFFERING);
            if (playing) tc.pause(); else tc.play();
        } else if ("Next".equals(cmd)) {
            tc.skipToNext();
        } else if ("Previous".equals(cmd)) {
            tc.skipToPrevious();
        } else if ("Stop".equals(cmd)) {
            tc.stop();
        }
    }

    // -------------------------------------------------------------------------
    // 4. Bidirectional SFOS MainVolume2 <-> Android AudioManager Sync
    // -------------------------------------------------------------------------

    private void initAudioSync() {
        audioManager = (AudioManager) getSystemService(Context.AUDIO_SERVICE);
        if (audioManager == null) return;
        volumeReceiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                if (intent == null) return;
                int stream = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_TYPE", -1);
                if (stream != AudioManager.STREAM_MUSIC) return;
                int idx = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_VALUE", -1);
                if (idx < 0) return;
                long now = SystemClock.uptimeMillis();
                if (idx == lastHostVolIdx && (now - lastHostVolAtMs) < 700L) return;
                int maxIdx = Math.max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
                try {
                    JSONObject obj = new JSONObject();
                    obj.put("op", "vol_guest");
                    obj.put("idx", idx);
                    obj.put("max", maxIdx);
                    enqueueJson(obj);
                } catch (Throwable ignored) {
                }
            }
        };
        try {
            IntentFilter f = new IntentFilter("android.media.VOLUME_CHANGED_ACTION");
            registerReceiver(volumeReceiver, f);
        } catch (Throwable t) {
            Log.w(TAG, "volumeReceiver register failed: " + t);
        }
    }

    private void applyHostVolume(int step, int count) {
        if (audioManager == null || count <= 1) return;
        int maxIdx = Math.max(1, audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
        int idx;
        if (step <= 0) idx = 0;
        else if (step >= count - 1) idx = maxIdx;
        else idx = Math.max(1, Math.min(maxIdx, Math.round((float) step * (float) maxIdx / (float) (count - 1))));
        lastHostVolIdx = idx;
        lastHostVolAtMs = SystemClock.uptimeMillis();
        try {
            // flags = 0 -> zero duplicate Android VolumeDialog popup!
            audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, idx, 0);
        } catch (Throwable t) {
            Log.w(TAG, "setStreamVolume failed: " + t);
        }
    }

    private void applyHostRinger(String mode) {
        if (audioManager == null) return;
        try {
            int rm = AudioManager.RINGER_MODE_NORMAL;
            if ("silent".equals(mode)) rm = AudioManager.RINGER_MODE_SILENT;
            else if ("vibrate".equals(mode)) rm = AudioManager.RINGER_MODE_VIBRATE;
            audioManager.setRingerMode(rm);
        } catch (Throwable ignored) {
        }
    }

    // -------------------------------------------------------------------------
    // 5. Bidirectional Clipboard Sync
    // -------------------------------------------------------------------------

    private void initClipboardSync() {
        clipboard = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (clipboard != null) {
            try {
                clipboard.addPrimaryClipChangedListener(clipListener);
            } catch (Throwable t) {
                Log.w(TAG, "clipboard listener failed: " + t);
            }
        }
    }

    private void handleGuestClipboardChanged() {
        if (clipboard == null) return;
        try {
            ClipData cd = clipboard.getPrimaryClip();
            if (cd == null || cd.getItemCount() == 0) return;
            CharSequence cs = cd.getItemAt(0).coerceToText(this);
            if (cs == null || cs.length() == 0) return;
            String txt = cs.toString();
            if (txt.length() > MAX_CLIP_CHARS) txt = txt.substring(0, MAX_CLIP_CHARS);
            long now = SystemClock.uptimeMillis();
            if (txt.equals(lastHostClip) && (now - lastHostClipAtMs) < 2500L) return;
            JSONObject obj = new JSONObject();
            obj.put("op", "clip_guest");
            obj.put("text", txt);
            enqueueJson(obj);
        } catch (Throwable ignored) {
        }
    }

    private void applyHostClipboard(final String text) {
        if (clipboard == null || text == null || text.isEmpty()) return;
        final String clipped = text.length() > MAX_CLIP_CHARS ? text.substring(0, MAX_CLIP_CHARS) : text;
        mainHandler.post(new Runnable() {
            @Override
            public void run() {
                try {
                    lastHostClip = clipped;
                    lastHostClipAtMs = SystemClock.uptimeMillis();
                    clipboard.setPrimaryClip(ClipData.newPlainText("SailfishOS", clipped));
                } catch (Throwable t) {
                    Log.w(TAG, "setPrimaryClip failed: " + t);
                }
            }
        });
    }

    // -------------------------------------------------------------------------
    // Persistent Socket I/O Loop (/run/ime/saildroid_fusion.sock)
    // -------------------------------------------------------------------------

    private void enqueueJson(JSONObject obj) {
        String line = obj.toString() + "\n";
        if (!sendQueue.offer(line)) {
            sendQueue.poll();
            sendQueue.offer(line);
        }
    }

    private void closeSocket() {
        LocalSocket s = activeSock;
        activeSock = null;
        if (s != null) {
            try { s.close(); } catch (Throwable ignored) {}
        }
    }

    private void startSocketLoops() {
        writerThread = new Thread(new Runnable() {
            @Override
            public void run() {
                while (!stopped) {
                    try {
                        String line = sendQueue.take();
                        LocalSocket s = activeSock;
                        if (s == null) continue;
                        OutputStream os = s.getOutputStream();
                        os.write(line.getBytes(StandardCharsets.UTF_8));
                        os.flush();
                    } catch (InterruptedException ie) {
                        if (stopped) break;
                    } catch (Throwable t) {
                        closeSocket();
                    }
                }
            }
        }, "sd-fusion-tx");
        writerThread.setDaemon(true);
        writerThread.start();

        ioThread = new Thread(new Runnable() {
            @Override
            public void run() {
                while (!stopped) {
                    LocalSocket sock = null;
                    try {
                        sock = new LocalSocket();
                        sock.connect(new LocalSocketAddress(
                                FUSION_SOCK, LocalSocketAddress.Namespace.FILESYSTEM));
                        activeSock = sock;
                        JSONObject hello = new JSONObject();
                        hello.put("op", "fusion_hello");
                        hello.put("version", 1);
                        enqueueJson(hello);

                        BufferedReader br = new BufferedReader(
                                new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));
                        String line;
                        while (!stopped && (line = br.readLine()) != null) {
                            if (line.isEmpty()) continue;
                            handleHostCommand(line);
                        }
                    } catch (Throwable ignored) {
                    } finally {
                        if (activeSock == sock) activeSock = null;
                        if (sock != null) {
                            try { sock.close(); } catch (Throwable ignored) {}
                        }
                    }
                    if (!stopped) {
                        try { Thread.sleep(1500L); } catch (InterruptedException ignored) {}
                    }
                }
            }
        }, "sd-fusion-rx");
        ioThread.setDaemon(true);
        ioThread.start();
    }

    private void handleHostCommand(String rawLine) {
        try {
            final JSONObject req = new JSONObject(rawLine);
            final String op = req.optString("op", "");
            if ("notif_action".equals(op)) {
                final String key = req.optString("key", "");
                PendingIntent pi = pendingIntents.get(key);
                if (pi != null) {
                    try {
                        android.app.ActivityOptions opts = android.app.ActivityOptions.makeBasic();
                        try {
                            Method m = opts.getClass().getMethod(
                                    "setPendingIntentBackgroundActivityStartMode", int.class);
                            m.invoke(opts, Integer.valueOf(1));
                        } catch (Throwable ignored) {
                        }
                        pi.send(SailDroidNotificationService.this, 0, null, null, null, null,
                                opts.toBundle());
                    } catch (Throwable t) {
                        try { pi.send(); } catch (Throwable ignored) {}
                    }
                }
            } else if ("notif_dismiss".equals(op)) {
                final String key = req.optString("key", "");
                if (!key.isEmpty()) {
                    pendingIntents.remove(key);
                    mainHandler.post(new Runnable() {
                        @Override public void run() {
                            try { cancelNotification(key); } catch (Throwable ignored) {}
                        }
                    });
                }
            } else if ("media_ctrl".equals(op)) {
                final String cmd = req.optString("cmd", "");
                mainHandler.post(new Runnable() {
                    @Override public void run() { handleMediaControl(cmd); }
                });
            } else if ("vol_sync".equals(op)) {
                final int step = req.optInt("step", -1);
                final int count = req.optInt("count", 0);
                if (step >= 0 && count > 1) {
                    mainHandler.post(new Runnable() {
                        @Override public void run() { applyHostVolume(step, count); }
                    });
                }
            } else if ("ringer_sync".equals(op)) {
                final String mode = req.optString("mode", "normal");
                mainHandler.post(new Runnable() {
                    @Override public void run() { applyHostRinger(mode); }
                });
            } else if ("clip_host".equals(op)) {
                applyHostClipboard(req.optString("text", ""));
            } else if ("lock_statusbar".equals(op)) {
                mainHandler.post(new Runnable() {
                    @Override public void run() { lockOutAndroidStatusBar(); }
                });
            }
        } catch (Throwable ignored) {
        }
    }
}

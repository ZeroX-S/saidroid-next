package org.saildroid.ime;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.ColorDrawable;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.Window;

import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;

/**
 * Event-driven zero-UI Home activity for high-API Android container slots.
 *
 * Two coordinated lifecycle modes:
 * 1. Guest KEYCODE_HOME transition: starts translucent (zero black frame before
 *    host unmaps Wayland / captures Cover snapshot), sends "home\n" over
 *    /run/ime/saildroid_home.sock, waits for the host's synchronous "ok" reply
 *    confirming Wayland unmap completed, then converts to opaque so Android
 *    ActivityTaskManager immediately drives the parked app through onStop() and
 *    onSaveInstanceState() (setting ActivityRecord.haveState = true so the app's
 *    Task and MainActivity state survive any subsequent OOM/LMKD memory kill).
 * 2. Host-driven silent park ("sd_opaque_park" = true, invoked after Wayland is
 *    already unmapped): converts directly to opaque without re-firing "home\n".
 */
public final class SailDroidHomeActivity extends Activity {
    private static final String HOME_SOCKET_PATH = "/run/ime/saildroid_home.sock";
    private static final String EXTRA_OPAQUE_PARK = "sd_opaque_park";
    private long lastNotifyMs = 0L;
    private boolean currentlyOpaque = false;

    private void applyOpaqueMode(boolean opaque) {
        if (currentlyOpaque == opaque) return;
        Window w = getWindow();
        if (w != null) {
            if (opaque) {
                w.setBackgroundDrawable(new ColorDrawable(Color.BLACK));
                w.setFormat(PixelFormat.OPAQUE);
            } else {
                w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
                w.setFormat(PixelFormat.TRANSLUCENT);
            }
        }
        try {
            Method m = Activity.class.getMethod("setTranslucent", boolean.class);
            m.invoke(this, Boolean.valueOf(!opaque));
        } catch (Throwable t) {
            try {
                if (opaque) {
                    convertFromTranslucent();
                } else {
                    convertToTranslucent(null, null);
                }
            } catch (Throwable ignored) {
            }
        }
        currentlyOpaque = opaque;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        overridePendingTransition(0, 0);
        Intent in = getIntent();
        boolean silentOpaque = (in != null && in.getBooleanExtra(EXTRA_OPAQUE_PARK, false));
        applyOpaqueMode(silentOpaque);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        overridePendingTransition(0, 0);
        setIntent(intent);
    }

    @Override
    protected void onPause() {
        super.onPause();
        // Reset back to translucent whenever an app resumes above Home so a subsequent
        // guest KEYCODE_HOME never flashes black before Wayland unmaps.
        applyOpaqueMode(false);
    }

    @Override
    protected void onResume() {
        super.onResume();
        overridePendingTransition(0, 0);
        Intent in = getIntent();
        if (in != null && in.getBooleanExtra(EXTRA_OPAQUE_PARK, false)) {
            in.removeExtra(EXTRA_OPAQUE_PARK);
            applyOpaqueMode(true);
            return;
        }
        applyOpaqueMode(false);
        long now = SystemClock.uptimeMillis();
        if (now - lastNotifyMs < 250L) return;
        lastNotifyMs = now;
        new Thread(new Runnable() {
            @Override
            public void run() {
                LocalSocket sock = null;
                boolean gotAck = false;
                try {
                    sock = new LocalSocket();
                    sock.connect(new LocalSocketAddress(
                            HOME_SOCKET_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
                    sock.setSoTimeout(1500);
                    OutputStream os = sock.getOutputStream();
                    os.write("home\n".getBytes(StandardCharsets.UTF_8));
                    os.flush();
                    InputStream is = sock.getInputStream();
                    byte[] ack = new byte[8];
                    int n = is.read(ack);
                    if (n > 0) gotAck = true;
                } catch (Throwable ignored) {
                } finally {
                    if (sock != null) {
                        try { sock.close(); } catch (Throwable ignored) {}
                    }
                }
                if (gotAck) {
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            if (!isFinishing() && !isDestroyed()) {
                                applyOpaqueMode(true);
                            }
                        }
                    });
                }
            }
        }, "sd-home-notify").start();
    }
}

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

import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Transparent zero-UI Home activity for high-API Android container slots.
 * Replaces AOSP Launcher3 as the default HOME handler so tapping Android's
 * Home button minimizes the active app into a native Sailfish OS Switcher card
 * instead of showing an Android desktop or closing the app's Switcher card.
 */
public final class SailDroidHomeActivity extends Activity {
    private static final String HOME_SOCKET_PATH = "/run/ime/saildroid_home.sock";
    private long lastNotifyMs = 0L;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Window w = getWindow();
        if (w != null) {
            w.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            w.setFormat(PixelFormat.TRANSLUCENT);
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        long now = SystemClock.uptimeMillis();
        if (now - lastNotifyMs < 400L) return;
        lastNotifyMs = now;
        new Thread(new Runnable() {
            @Override
            public void run() {
                LocalSocket sock = null;
                try {
                    sock = new LocalSocket();
                    sock.connect(new LocalSocketAddress(
                            HOME_SOCKET_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
                    OutputStream os = sock.getOutputStream();
                    os.write("home\n".getBytes(StandardCharsets.UTF_8));
                    os.flush();
                } catch (Throwable ignored) {
                } finally {
                    if (sock != null) {
                        try { sock.close(); } catch (Throwable ignored) {}
                    }
                }
            }
        }, "sd-home-notify").start();
    }
}

package org.saildroid.ime;

import android.app.Activity;
import android.content.Intent;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Uri;
import android.os.Bundle;

import org.json.JSONObject;

import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Transparent zero-UI handoff Activity that forwards Android tel:, mailto:, sms:/smsto:,
 * geo:, and (when SailDroidBrowserLinkActivity alias is opted-in) http:/https: intents
 * directly to Sailfish OS native apps via xdg-open on the host fusion bridge.
 */
public final class SailDroidExternalLinkActivity extends Activity {
    private static final String FUSION_SOCK = "/run/ime/saildroid_fusion.sock";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        handleIntent(getIntent());
        finish();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleIntent(intent);
        finish();
    }

    private void handleIntent(Intent intent) {
        if (intent == null) return;
        Uri uri = intent.getData();
        if (uri == null) return;
        String scheme = uri.getScheme();
        if (scheme == null) return;
        String low = scheme.toLowerCase();
        if (!"tel".equals(low) && !"mailto".equals(low) && !"sms".equals(low)
                && !"smsto".equals(low) && !"geo".equals(low)
                && !"http".equals(low) && !"https".equals(low)) {
            return;
        }
        final String uriStr = uri.toString();
        if (uriStr.length() > 1024) return;
        new Thread(new Runnable() {
            @Override
            public void run() {
                LocalSocket sock = null;
                try {
                    sock = new LocalSocket();
                    sock.connect(new LocalSocketAddress(
                            FUSION_SOCK, LocalSocketAddress.Namespace.FILESYSTEM));
                    JSONObject msg = new JSONObject();
                    msg.put("op", "open_uri");
                    msg.put("uri", uriStr);
                    OutputStream os = sock.getOutputStream();
                    os.write((msg.toString() + "\n").getBytes(StandardCharsets.UTF_8));
                    os.flush();
                } catch (Throwable ignored) {
                } finally {
                    if (sock != null) {
                        try { sock.close(); } catch (Throwable ignored) {}
                    }
                }
            }
        }, "sd-ext-uri").start();
    }
}

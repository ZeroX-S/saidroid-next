package com.android.webview.chromium;

import android.webkit.WebViewDelegate;
import android.webkit.WebViewFactoryProvider;

/**
 * Entry point invoked reflectively by API 28 {@code android.webkit.WebViewFactory}
 * when an application initializes WebView lazily during {@code Application.onCreate()}
 * (for example right after calling {@code WebView.setDataDirectorySuffix(...)}).
 */
public final class WebViewChromiumFactoryProviderForP {
    private WebViewChromiumFactoryProviderForP() {}

    public static WebViewFactoryProvider create(WebViewDelegate delegate) {
        try {
            Class<?> bridge = Class.forName("SdWebViewProvider");
            return (WebViewFactoryProvider) bridge.getMethod("createFactoryProvider").invoke(null);
        } catch (Throwable failure) {
            throw new RuntimeException("Failed to create SailDroid WebViewFactoryProvider", failure);
        }
    }
}

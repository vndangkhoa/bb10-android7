package org.bb10.webviewtest;

import android.app.Activity;
import android.os.Bundle;
import android.webkit.*;
import android.widget.TextView;

/** Offline smoke test. It accepts no URLs or incoming data. */
public final class Probe extends Activity {
    private boolean complete;

    private void status(String text) {
        System.out.println("WEBVIEW_TEST " + text);
        TextView label = new TextView(this);
        label.setTextSize(20);
        label.setGravity(android.view.Gravity.CENTER);
        label.setText(text);
        setContentView(label);
    }

    private WebView pending;
    public void startOfflineTest() {
        if (pending == null) return;
        WebView web = pending;
        pending = null;
        System.out.println("WEBVIEW_TEST loading offline page");
        web.loadData("<html><body><h1>Offline WebView test</h1><p id='n'></p>" +
                "<script>document.getElementById('n').textContent=6*7;</script></body></html>",
                "text/html", "UTF-8");
        new android.os.Handler().postDelayed(() -> {
            if (!complete) status("WebView test timed out");
        }, 20000);
    }

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        status("Starting WebView test");
        try {
            WebView web = new WebView(this);
            System.out.println("WEBVIEW_TEST constructed");
            WebSettings settings = web.getSettings();
            settings.setBlockNetworkLoads(true);
            settings.setAllowFileAccess(false);
            settings.setAllowContentAccess(false);
            settings.setJavaScriptEnabled(true);
            web.setWebViewClient(new WebViewClient() {
                @Override public boolean shouldOverrideUrlLoading(WebView view, String url) { return true; }
                @Override public void onPageFinished(WebView view, String url) {
                    System.out.println("WEBVIEW_TEST page loaded");
                    view.evaluateJavascript("document.getElementById('n').textContent", value -> {
                        complete = true;
                        if ("\"42\"".equals(value)) System.out.println("WEBVIEW_TEST PASS");
                        else status("WebView script check failed");
                    });
                }
            });
            setContentView(web);
            // The host calls this after the visible screen is available.
            pending = web;

        } catch (Throwable e) {
            e.printStackTrace(System.err);
            status("WebView unavailable (" + e.getClass().getSimpleName() + ")");
        }
    }
}

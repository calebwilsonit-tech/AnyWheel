package app.anywheel.remote;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.webkit.JavascriptInterface;
import android.webkit.WebResourceRequest;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONArray;
import org.json.JSONObject;

import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InterfaceAddress;
import java.net.NetworkInterface;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import java.util.HashSet;
import java.util.Set;

/**
 * AnyWheel phone remote. The UI is the same web page the PC app serves (assets/index.html);
 * this activity hosts it and adds what a web page can't do: find the PC on Wi-Fi (UDP
 * broadcast), report the app version, and open the update download.
 */
public class MainActivity extends Activity {
    private static final int DISCOVERY_PORT = 47801;   // PC remote port 47800 + 1
    private WebView web;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        int bar = Color.parseColor("#0B0D11");
        getWindow().setStatusBarColor(bar);
        getWindow().setNavigationBarColor(bar);

        web = new WebView(this);
        web.setBackgroundColor(Color.parseColor("#0F1115"));
        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setAllowFileAccess(true);
        s.setAllowContentAccess(false);
        s.setSupportZoom(false);
        web.addJavascriptInterface(new Bridge(), "AnyWheelNative");
        web.setWebViewClient(new WebViewClient() {
            @Override
            public boolean shouldOverrideUrlLoading(WebView v, WebResourceRequest r) {
                Uri u = r.getUrl();
                if ("file".equals(u.getScheme())) return false;
                openExternal(u.toString());   // links (e.g. the APK download) go to the browser
                return true;
            }
        });
        setContentView(web);
        if (state != null) web.restoreState(state); else web.loadUrl("file:///android_asset/index.html");
    }

    @Override
    protected void onSaveInstanceState(Bundle out) { super.onSaveInstanceState(out); web.saveState(out); }

    @Override
    public void onBackPressed() { if (web.canGoBack()) web.goBack(); else super.onBackPressed(); }

    private void openExternal(String url) {
        if (!url.startsWith("https://")) return;   // only open https links outside the app
        try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url))); } catch (Exception ignored) { }
    }

    /** Methods callable from the page as window.AnyWheelNative.* */
    private class Bridge {
        @JavascriptInterface
        public String version() {
            try {
                PackageInfo p = getPackageManager().getPackageInfo(getPackageName(), 0);
                return p.versionName;
            } catch (Exception e) { return "0.0.0"; }
        }

        @JavascriptInterface
        public void openUrl(String url) { runOnUiThread(() -> openExternal(url)); }

        /** Broadcasts a discovery packet and calls window[callback](list) with the PCs that answer. */
        @JavascriptInterface
        public void discover(final String callback) {
            if (callback == null || !callback.matches("[A-Za-z_][A-Za-z0-9_]*")) return;
            new Thread(() -> {
                JSONArray found = new JSONArray();
                Set<String> seen = new HashSet<>();
                try (DatagramSocket sock = new DatagramSocket()) {
                    sock.setBroadcast(true);
                    sock.setSoTimeout(300);
                    byte[] msg = "ANYWHEEL_DISCOVER".getBytes(StandardCharsets.US_ASCII);
                    Set<InetAddress> targets = new HashSet<>();
                    targets.add(InetAddress.getByName("255.255.255.255"));
                    for (NetworkInterface ni : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                        if (!ni.isUp() || ni.isLoopback()) continue;
                        for (InterfaceAddress ia : ni.getInterfaceAddresses())
                            if (ia.getBroadcast() != null) targets.add(ia.getBroadcast());
                    }
                    long end = System.currentTimeMillis() + 2000;
                    int round = 0;
                    byte[] buf = new byte[1024];
                    while (System.currentTimeMillis() < end) {
                        if (round++ % 3 == 0)   // resend a few times; UDP can drop packets
                            for (InetAddress t : targets) sock.send(new DatagramPacket(msg, msg.length, t, DISCOVERY_PORT));
                        try {
                            DatagramPacket p = new DatagramPacket(buf, buf.length);
                            sock.receive(p);
                            String ip = p.getAddress().getHostAddress();
                            if (!seen.add(ip)) continue;
                            JSONObject o = new JSONObject(new String(p.getData(), 0, p.getLength(), StandardCharsets.UTF_8));
                            if (!"AnyWheel".equals(o.optString("app"))) continue;
                            o.put("ip", ip);
                            found.put(o);
                        } catch (SocketTimeoutException ignored) { }
                    }
                } catch (Exception ignored) { }
                final String js = "window." + callback + "(" + found + ")";
                runOnUiThread(() -> web.evaluateJavascript(js, null));
            }).start();
        }
    }
}

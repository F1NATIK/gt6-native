package com.gt6recomp.trackeditor;

import android.Manifest;
import android.app.Activity;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.MediaStore;
import android.util.Base64;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.webkit.JavascriptInterface;
import android.webkit.ValueCallback;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.HttpURLConnection;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.URL;
import java.net.URLEncoder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/** A full-screen WebView around the editor page. The page is in the app; the maps and any pictures come from the PC, once,
 *  unless this is the private build that carries them as assets. */
public class MainActivity extends Activity {
    private static final String ORIGIN = "https://gt6.local/";
    private static final List<String> THEMES = Arrays.asList("deathvalley", "eifel", "eifel_flat", "andalusia");
    private static final int PICK_FILE = 1, ASK_GPS = 2;

    private WebView web;
    private ValueCallback<Uri[]> picking;
    private SharedPreferences prefs;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        prefs = getSharedPreferences("editor", Context.MODE_PRIVATE);
        if (Build.VERSION.SDK_INT >= 30) {
            android.view.WindowManager.LayoutParams a = getWindow().getAttributes();
            a.layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            getWindow().setAttributes(a);
            getWindow().setDecorFitsSystemWindows(false);
        }
        web = new WebView(this);
        setContentView(web);
        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setAllowFileAccess(false);
        s.setAllowContentAccess(true);
        s.setSupportZoom(false);
        s.setMediaPlaybackRequiresUserGesture(true);
        web.setOverScrollMode(View.OVER_SCROLL_NEVER);
        web.addJavascriptInterface(new Bridge(), "GT6App");
        web.setWebViewClient(new WebViewClient() {
            @Override public WebResourceResponse shouldInterceptRequest(WebView v, WebResourceRequest r) { return serve(r.getUrl()); }
            @Override public boolean shouldOverrideUrlLoading(WebView v, WebResourceRequest r) { return !r.getUrl().toString().startsWith(ORIGIN); }
        });
        web.setWebChromeClient(new WebChromeClient() {
            @Override public boolean onShowFileChooser(WebView v, ValueCallback<Uri[]> cb, FileChooserParams p) {
                if (picking != null) picking.onReceiveValue(null);
                picking = cb;
                Intent i = new Intent(Intent.ACTION_GET_CONTENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
                startActivityForResult(i, PICK_FILE);
                return true;
            }
        });
        web.loadUrl(ORIGIN + "index.html");
        takeLink(getIntent());
        fetchArtLater();
    }

    @Override public void onWindowFocusChanged(boolean has) {
        super.onWindowFocusChanged(has);
        if (!has) return;
        if (Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.systemBars());
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
        }
    }

    @Override protected void onNewIntent(Intent i) { super.onNewIntent(i); setIntent(i); takeLink(i); }

    // The launcher's QR code for this app: gt6editor://connect?pc=http://192.168.0.35:8088/
    private void takeLink(Intent i) {
        Uri d = i == null ? null : i.getData();
        if (d == null || !"gt6editor".equals(d.getScheme())) return;
        String pc = d.getQueryParameter("pc");
        if (pc != null && clean(pc) != null) {
            prefs.edit().putString("pc", clean(pc)).apply();
            web.postDelayed(() -> web.evaluateJavascript("window.gt6connected&&gt6connected()", null), 800);
            fetchArtLater();
        }
    }

    @Override public boolean onKeyDown(int key, KeyEvent e) {
        if (key == KeyEvent.KEYCODE_BACK) { web.evaluateJavascript("window.gt6back&&gt6back()", r -> { if (!"true".equals(r)) finish(); }); return true; }
        return super.onKeyDown(key, e);
    }

    @Override protected void onActivityResult(int req, int res, Intent d) {
        if (req == PICK_FILE && picking != null) {
            picking.onReceiveValue(res == RESULT_OK && d != null && d.getData() != null ? new Uri[]{d.getData()} : null);
            picking = null;
        }
    }

    @Override public void onRequestPermissionsResult(int req, String[] perms, int[] grant) {
        if (req != ASK_GPS) return;
        if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED) startRecording();
        else GpsService.error = "Recording needs location permission.";
        web.postDelayed(() -> web.evaluateJavascript("window.gt6gps&&gt6gps()", null), 700);
    }

    private void startRecording() { startForegroundService(new Intent(this, GpsService.class)); }

    // ---- what the page loads --------------------------------------------------------------------------
    private WebResourceResponse serve(Uri u) {
        if (!u.toString().startsWith(ORIGIN)) return reply(403, "text/plain", new byte[0]);
        String p = u.getPath();
        if (p == null || p.equals("/")) p = "/index.html";
        p = p.substring(1);
        try {
            if (p.startsWith("art/")) {
                String n = p.substring(4);
                if (!n.matches("[A-Za-z0-9_]+\\.(png|jpg|json)")) return reply(404, "text/plain", new byte[0]);
                String type = n.endsWith("png") ? "image/png" : n.endsWith("jpg") ? "image/jpeg" : "application/json";
                if (hasAsset("art_" + n)) return reply(200, type, read(getAssets().open("art_" + n)));
                File f = new File(artDir(), n);
                return f.exists() ? reply(200, type, read(new FileInputStream(f))) : reply(404, "text/plain", new byte[0]);
            }
            if (p.startsWith("scenery_") && p.endsWith(".json")) {
                String theme = p.substring(8, p.length() - 5);
                if (!THEMES.contains(theme)) return reply(404, "text/plain", new byte[0]);
                if (hasAsset(p)) return reply(200, "application/json", read(getAssets().open(p)));
                File f = mapFile(theme);
                if (!f.exists() && !copyMap(theme)) return reply(404, "text/plain", new byte[0]);
                return reply(200, "application/json", read(new FileInputStream(f)));
            }
            if (p.equals("index.html") || p.equals("tedgen.js")) return reply(200, p.endsWith("js") ? "text/javascript" : "text/html", read(getAssets().open(p)));
        } catch (IOException e) { /* falls through */ }
        return reply(404, "text/plain", new byte[0]);
    }
    private static WebResourceResponse reply(int code, String type, byte[] body) {
        return new WebResourceResponse(type, "utf-8", code, code == 200 ? "OK" : "No", Collections.singletonMap("Cache-Control", "no-store"), new java.io.ByteArrayInputStream(body));
    }
    private static byte[] read(InputStream in) throws IOException {
        try (InputStream i = in) {
            ByteArrayOutputStream o = new ByteArrayOutputStream();
            byte[] b = new byte[65536];
            for (int n; (n = i.read(b)) > 0; ) o.write(b, 0, n);
            return o.toByteArray();
        }
    }
    private boolean hasAsset(String name) {
        try { getAssets().open(name).close(); return true; } catch (IOException e) { return false; }
    }
    private volatile boolean copyingArt;
    private File artDir() { File d = new File(getFilesDir(), "art"); d.mkdirs(); return d; }
    // The old app's pictures, if the PC has them: a private folder there, copied here once. Without them the page keeps its own drawings.
    private void fetchArtLater() {
        if (hasAsset("art_index.json") || new File(artDir(), "index.json").exists() || prefs.getString("pc", "").isEmpty()) return;
        if (copyingArt) return;
        copyingArt = true;
        new Thread(() -> {
            if (copyArt()) web.post(() -> web.evaluateJavascript("window.gt6art&&gt6art()", null));
            copyingArt = false;
        }).start();
    }
    private boolean copyArt() {
        String pc = prefs.getString("pc", "");
        try {
            HttpURLConnection c = open(pc + "art/index.json", 4000, 30000);
            if (c.getResponseCode() != 200) return false;
            byte[] index = read(c.getInputStream());
            JSONObject files = new JSONObject(new String(index, "UTF-8")).getJSONObject("files");
            for (java.util.Iterator<String> it = files.keys(); it.hasNext(); ) {
                String n = it.next();
                if (!n.matches("[A-Za-z0-9_]+\\.(png|jpg)")) continue;
                File f = new File(artDir(), n);
                if (f.exists()) continue;
                HttpURLConnection d = open(pc + "art/" + n, 4000, 30000);
                if (d.getResponseCode() != 200) return false;
                File tmp = new File(f.getPath() + ".part");
                try (OutputStream o = new FileOutputStream(tmp)) { o.write(read(d.getInputStream())); }
                if (!tmp.renameTo(f)) return false;
            }
            // Last, so a broken copy tries again next time.
            try (OutputStream o = new FileOutputStream(new File(artDir(), "index.json"))) { o.write(index); }
            return true;
        } catch (IOException | org.json.JSONException e) { return false; }
    }
    private File mapFile(String theme) { File d = new File(getFilesDir(), "maps"); d.mkdirs(); return new File(d, "scenery_" + theme + ".json"); }
    private boolean copyMap(String theme) {
        String pc = prefs.getString("pc", "");
        if (pc.isEmpty()) return false;
        File f = mapFile(theme), tmp = new File(f.getPath() + ".part");
        try {
            HttpURLConnection c = open(pc + "scenery_" + theme + ".json", 4000, 30000);
            if (c.getResponseCode() != 200) return false;
            try (InputStream i = c.getInputStream(); OutputStream o = new FileOutputStream(tmp)) {
                byte[] b = new byte[65536];
                for (int n; (n = i.read(b)) > 0; ) o.write(b, 0, n);
            }
            return tmp.renameTo(f);
        } catch (IOException e) { tmp.delete(); return false; }
    }

    // ---- the PC's address ------------------------------------------------------------------------------
    // Only a numeric private address, so the app can't be pointed anywhere off the home network.
    static String clean(String typed) {
        String t = typed.trim().replaceFirst("^https?://", "");
        int slash = t.indexOf('/');
        if (slash >= 0) t = t.substring(0, slash);
        String host = t;
        int port = 8088, colon = t.indexOf(':');
        if (colon >= 0) {
            host = t.substring(0, colon);
            try { port = Integer.parseInt(t.substring(colon + 1)); } catch (NumberFormatException e) { return null; }
            if (port < 1 || port > 65535) return null;
        }
        return isPrivate(host) ? "http://" + host + ":" + port + "/" : null;
    }
    private static boolean isPrivate(String ip) {
        if (!ip.matches("\\d{1,3}(\\.\\d{1,3}){3}")) return false;
        String[] v = ip.split("\\.");
        int a = Integer.parseInt(v[0]), b = Integer.parseInt(v[1]);
        for (String x : v) if (Integer.parseInt(x) > 255) return false;
        return a == 10 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168);
    }
    private static HttpURLConnection open(String url, int connectMs, int readMs) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(connectMs);
        c.setReadTimeout(readMs);
        c.setUseCaches(false);
        return c;
    }
    private static boolean looksLikeHost(String base, int ms) {
        try {
            HttpURLConnection c = open(base + "info", ms, ms);
            if (c.getResponseCode() != 200) return false;
            String t = new String(read(c.getInputStream()), "UTF-8");
            new JSONObject(t).getBoolean("import");
            return true;
        } catch (Exception e) { return false; }
    }
    private void done(String id, boolean ok, String text) {
        runOnUiThread(() -> web.evaluateJavascript("gt6cb(" + JSONObject.quote(id) + "," + ok + "," + JSONObject.quote(text) + ")", null));
    }

    // The launcher answers on port 8088 once Use on Phone is on; GT6LocalServer answers GT6LS? when its firewall allows.
    private String search() {
        String saved = prefs.getString("pc", "");
        if (!saved.isEmpty() && looksLikeHost(saved, 800)) return saved;
        if (looksLikeHost("http://10.0.2.2:8088/", 500)) return "http://10.0.2.2:8088/";  // the PC running an emulator
        String heard = udpAsk();
        if (heard != null) { String c = clean(heard + ":8088"); if (c != null && looksLikeHost(c, 1000)) return c; }
        AtomicReference<String> found = new AtomicReference<>();
        ExecutorService pool = Executors.newFixedThreadPool(32);
        for (String prefix : subnets()) {
            for (int i = 1; i < 255; i++) {
                final String base = "http://" + prefix + i + ":8088/";
                pool.execute(() -> { if (found.get() == null && looksLikeHost(base, 500)) found.compareAndSet(null, base); });
            }
        }
        pool.shutdown();
        try { pool.awaitTermination(12, TimeUnit.SECONDS); } catch (InterruptedException e) { }
        return found.get();
    }
    private static List<String> subnets() {
        List<String> out = new ArrayList<>();
        try {
            for (NetworkInterface n : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                if (!n.isUp() || n.isLoopback()) continue;
                for (InetAddress a : Collections.list(n.getInetAddresses())) {
                    if (!(a instanceof Inet4Address) || !isPrivate(a.getHostAddress())) continue;
                    String ip = a.getHostAddress();
                    String pre = ip.substring(0, ip.lastIndexOf('.') + 1);
                    if (!out.contains(pre)) out.add(pre);
                }
            }
        } catch (IOException e) { }
        return out;
    }
    private static String udpAsk() {
        try (DatagramSocket s = new DatagramSocket()) {
            s.setBroadcast(true);
            s.setSoTimeout(800);
            byte[] q = "GT6LS?".getBytes("US-ASCII");
            s.send(new DatagramPacket(q, q.length, InetAddress.getByName("255.255.255.255"), UDP_PORT));
            DatagramPacket r = new DatagramPacket(new byte[256], 256);
            s.receive(r);
            String t = new String(r.getData(), 0, r.getLength(), "US-ASCII");
            return t.startsWith("GT6LS") ? r.getAddress().getHostAddress() : null;
        } catch (IOException e) { return null; }
    }
    private static final int UDP_PORT = 47360;

    // ---- calls from the page ---------------------------------------------------------------------------
    private class Bridge {
        @JavascriptInterface public String pcUrl() { return prefs.getString("pc", ""); }
        @JavascriptInterface public String setPc(String typed) {
            String c = clean(typed);
            if (c == null) return "That isn't a home network address.";
            prefs.edit().putString("pc", c).apply();
            return "Using " + c;
        }
        @JavascriptInterface public void findPc(String id) {
            new Thread(() -> {
                String f = search();
                if (f != null) prefs.edit().putString("pc", f).apply();
                done(id, f != null, f != null ? "Found your PC at " + f : "No PC found. In the launcher, open Track Editor and press Use on Phone, on the same network.");
            }).start();
        }
        @JavascriptInterface public boolean builtIn() { return hasAsset("scenery_eifel.json"); }
        @JavascriptInterface public String mapStatus() {
            int n = 0;
            for (String t : THEMES) if (mapFile(t).exists()) n++;
            return n + " of " + THEMES.size() + " themes on this phone.";
        }
        @JavascriptInterface public void fetchMaps(String id) {
            new Thread(() -> {
                int n = 0;
                fetchArtLater();
                for (String t : THEMES) if (mapFile(t).exists() || copyMap(t)) n++;
                done(id, n == THEMES.size(), n == THEMES.size() ? "All the maps are on this phone now." : "Copied " + n + " of " + THEMES.size() + ". Check the connection to the PC.");
            }).start();
        }
        @JavascriptInterface public void upload(String id, String name, String b64) {
            new Thread(() -> {
                String pc = prefs.getString("pc", "");
                if (pc.isEmpty()) { done(id, false, "there's no PC address yet. Set one in Options"); return; }
                try {
                    byte[] body = Base64.decode(b64, Base64.DEFAULT);
                    HttpURLConnection c = open(pc + "save?name=" + URLEncoder.encode(name, "UTF-8").replace("+", "%20"), 5000, 30000);
                    c.setRequestMethod("POST");
                    c.setDoOutput(true);
                    c.setFixedLengthStreamingMode(body.length);
                    c.setRequestProperty("Content-Type", "application/octet-stream");
                    try (OutputStream o = c.getOutputStream()) { o.write(body); }
                    int code = c.getResponseCode();
                    String t = new String(read(code < 400 ? c.getInputStream() : c.getErrorStream()), "UTF-8");
                    done(id, code == 200, t);
                } catch (IOException e) { done(id, false, "the PC didn't answer at " + pc); }
            }).start();
        }
        // The PC's course list and files, for opening one here.
        @JavascriptInterface public void pcGet(String id, String path) {
            new Thread(() -> {
                String pc = prefs.getString("pc", "");
                if (pc.isEmpty()) { done(id, false, "there's no PC address yet. Set one in Options"); return; }
                if (!path.matches("info|courses|course\\?id=\\d{1,11}")) { done(id, false, "that isn't something the PC shares"); return; }
                try {
                    HttpURLConnection c = open(pc + path, 5000, 30000);
                    if (c.getResponseCode() != 200) { done(id, false, "the PC answered " + c.getResponseCode()); return; }
                    done(id, true, Base64.encodeToString(read(c.getInputStream()), Base64.NO_WRAP));
                } catch (IOException e) { done(id, false, "the PC didn't answer at " + pc); }
            }).start();
        }
        // Add Heights From Terrain Data, the only thing here that goes to the internet, and only when it's pressed.
        @JavascriptInterface public void netGet(String id, String url) {
            new Thread(() -> {
                if (!url.startsWith("https://api.opentopodata.org/v1/")) { done(id, false, "that address isn't allowed"); return; }
                try {
                    HttpURLConnection c = open(url, 8000, 30000);
                    int code = c.getResponseCode();
                    String t = new String(read(code < 400 ? c.getInputStream() : c.getErrorStream()), "UTF-8");
                    done(id, code == 200, code == 200 ? t : "the service answered " + code);
                } catch (IOException e) { done(id, false, "couldn't reach the service"); }
            }).start();
        }
        @JavascriptInterface public String saveFile(String name, String b64) {
            byte[] body = Base64.decode(b64, Base64.DEFAULT);
            try {
                if (Build.VERSION.SDK_INT >= 29) {
                    ContentValues v = new ContentValues();
                    v.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
                    v.put(MediaStore.MediaColumns.MIME_TYPE, "application/octet-stream");
                    Uri u = getContentResolver().insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
                    try (OutputStream o = getContentResolver().openOutputStream(u)) { o.write(body); }
                    return "Saved to Downloads as " + name;
                }
                File f = new File(getExternalFilesDir(null), name);
                try (OutputStream o = new FileOutputStream(f)) { o.write(body); }
                return "Saved to " + f.getPath();
            } catch (Exception e) { return "Couldn't save it: " + e.getMessage(); }
        }
        @JavascriptInterface public String gpsStart() {
            List<String> need = new ArrayList<>();
            if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) need.add(Manifest.permission.ACCESS_FINE_LOCATION);
            if (Build.VERSION.SDK_INT >= 33 && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) need.add(Manifest.permission.POST_NOTIFICATIONS);
            if (!need.isEmpty() && need.contains(Manifest.permission.ACCESS_FINE_LOCATION)) {
                requestPermissions(need.toArray(new String[0]), ASK_GPS);
                return "";
            }
            GpsService.error = "";
            runOnUiThread(MainActivity.this::startRecording);
            return "";
        }
        @JavascriptInterface public void gpsStop() { stopService(new Intent(MainActivity.this, GpsService.class)); }
        @JavascriptInterface public String gpsStatus() {
            try {
                return new JSONObject().put("running", GpsService.running).put("points", GpsService.points).put("dist", GpsService.metres)
                    .put("waiting", GpsService.running && GpsService.points == 0).put("error", GpsService.error).toString();
            } catch (Exception e) { return "{}"; }
        }
        @JavascriptInterface public String gpsFiles() {
            JSONArray a = new JSONArray();
            File[] all = GpsService.folder(MainActivity.this).listFiles((d, n) -> n.endsWith(".gpx"));
            if (all != null) {
                Arrays.sort(all, (x, y) -> y.getName().compareTo(x.getName()));
                for (File f : all) a.put(f.getName());
            }
            return a.toString();
        }
        @JavascriptInterface public String gpsRead(String name) {
            if (name.contains("/") || name.contains("..")) return "";
            try { return new String(read(new FileInputStream(new File(GpsService.folder(MainActivity.this), name))), "UTF-8"); }
            catch (IOException e) { return ""; }
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.PackageInstaller;
import android.os.Build;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;

/**
 * The developer link to a computer on the same network (scripts/devlink.py serve), for
 * phones where adb cannot reach the app: on HarmonyOS the app runs in a container (AnCo)
 * that USB debugging does not see into. Off until an address is set (Settings, Developer
 * diagnostics). While it is on and the panel is open, the app sends the running boot's
 * ikernel.log there every 20 s, sends each log archive it collects, looks every 5 s for what
 * the computer asks ("logs": collect and send them; "update": install the computer's APK),
 * and at its start installs the computer's APK if it differs from its own (the phone asks to
 * confirm). Plain HTTP over a socket: Android's cleartext policy covers its HTTP clients,
 * and the link is a developer's, to an address the developer typed.
 */
final class DevLink {
    private static final String TAG = "iDroid";
    static final String PREF = "devlink_host";  // "host[:port]", in the "panel" preferences
    private static final int DEFAULT_PORT = 8765;
    private static final String INSTALLED = "dev.idroid.panel.DEVLINK_INSTALLED";

    private DevLink() {}

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences("panel", Context.MODE_PRIVATE);
    }

    /** The computer's address as set, or null when the link is off. */
    static String host(Context c) {
        String h = prefs(c).getString(PREF, "");
        return h == null || h.trim().isEmpty() ? null : h.trim();
    }

    static void setHost(Context c, String h) {
        prefs(c).edit().putString(PREF, h == null ? "" : h.trim()).apply();
    }

    // ---- HTTP/1.0 over a socket ----

    private static Socket open(String hostPort, int timeoutMs) throws IOException {
        String host = hostPort;
        int port = DEFAULT_PORT;
        int colon = hostPort.lastIndexOf(':');
        if (colon > 0 && hostPort.indexOf(':') == colon) {
            host = hostPort.substring(0, colon);
            port = Integer.parseInt(hostPort.substring(colon + 1));
        }
        Socket s = new Socket();
        s.connect(new InetSocketAddress(host, port), timeoutMs);
        s.setSoTimeout(60_000);
        return s;
    }

    /** The body of a 200 reply, or null for any other status. */
    private static byte[] request(String hostPort, String method, String path, File body, byte[] bytes,
                                  int connectTimeoutMs) throws IOException {
        try (Socket s = open(hostPort, connectTimeoutMs)) {
            OutputStream out = s.getOutputStream();
            long len = body != null ? body.length() : bytes != null ? bytes.length : 0;
            String head = method + " " + path + " HTTP/1.0\r\nHost: " + hostPort + "\r\n"
                    + (method.equals("POST") ? "Content-Type: application/octet-stream\r\nContent-Length: " + len + "\r\n" : "")
                    + "\r\n";
            out.write(head.getBytes(StandardCharsets.US_ASCII));
            if (body != null) {
                try (InputStream in = new FileInputStream(body)) {
                    byte[] buf = new byte[64 << 10];
                    for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
                }
            } else if (bytes != null) {
                out.write(bytes);
            }
            out.flush();
            InputStream in = s.getInputStream();
            ByteArrayOutputStream all = new ByteArrayOutputStream();
            byte[] buf = new byte[64 << 10];
            for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
            byte[] r = all.toByteArray();
            int end = -1;
            for (int i = 0; i + 3 < r.length; i++)
                if (r[i] == '\r' && r[i + 1] == '\n' && r[i + 2] == '\r' && r[i + 3] == '\n') { end = i; break; }
            if (end < 0) return null;
            String status = new String(r, 0, Math.min(end, 64), StandardCharsets.US_ASCII);
            if (!status.startsWith("HTTP/1.0 200") && !status.startsWith("HTTP/1.1 200")) return null;
            byte[] out2 = new byte[r.length - end - 4];
            System.arraycopy(r, end + 4, out2, 0, out2.length);
            return out2;
        }
    }

    // ---- what it does ----

    /** Sends a log archive (on the caller's thread). Says whether the computer took it. */
    static boolean uploadLogs(Context c, File zip) {
        String h = host(c);
        if (h == null || zip == null) return false;
        try {
            boolean ok = request(h, "POST", "/logs?name=" + zip.getName(), zip, null, 3000) != null;
            Log.i(TAG, "devlink: logs " + (ok ? "sent to " : "refused by ") + h);
            return ok;
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "devlink: cannot send logs to " + h + ": " + e);
            return false;
        }
    }

    /** Sends the last 1 MiB of ikernel.log. */
    static void pushLive(Context c) {
        String h = host(c);
        if (h == null) return;
        File log = new File(Kernel.home(c), "ikernel.log");
        if (!log.isFile()) return;
        try (RandomAccessFile f = new RandomAccessFile(log, "r")) {
            long len = f.length();
            int n = (int) Math.min(len, 1L << 20);
            byte[] b = new byte[n];
            f.seek(len - n);
            f.readFully(b);
            request(h, "POST", "/live", null, b, 2000);
        } catch (IOException | RuntimeException e) {
            // the computer is away: next time
        }
    }

    private static String command(String h) {
        try {
            byte[] r = request(h, "GET", "/cmd", null, null, 2000);
            return r == null ? "" : new String(r, StandardCharsets.UTF_8).trim();
        } catch (IOException | RuntimeException e) {
            return "";
        }
    }

    private static String sha256(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[1 << 20];
            for (int n; (n = in.read(buf)) > 0; ) md.update(buf, 0, n);
            StringBuilder sb = new StringBuilder();
            for (byte x : md.digest()) sb.append(String.format("%02x", x));
            return sb.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
    }

    /**
     * Installs the computer's APK if it is not this one (on the caller's thread; the phone
     * asks the user to confirm). `always`: even when it is the same.
     */
    static synchronized void update(Activity a, boolean always) {
        String h = host(a);
        if (h == null) return;
        try {
            byte[] sum = request(h, "GET", "/apk/sha256", null, null, 3000);
            if (sum == null) return;
            String theirs = new String(sum, StandardCharsets.US_ASCII).trim();
            String ours = sha256(new File(a.getPackageCodePath()));
            if (!always && theirs.equalsIgnoreCase(ours)) return;
            Log.i(TAG, "devlink: the computer has another APK (" + theirs.substring(0, 12) + "), installing");
            byte[] apk = request(h, "GET", "/apk", null, null, 3000);
            if (apk == null || apk.length < 1024) return;
            File f = new File(a.getCacheDir(), "devlink.apk");
            try (FileOutputStream out = new FileOutputStream(f)) {
                out.write(apk);
            }
            if (!theirs.equalsIgnoreCase(sha256(f))) {
                Log.w(TAG, "devlink: the APK came in damaged");
                return;
            }
            install(a, f);
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "devlink: update from " + h + " failed: " + e);
        }
    }

    private static volatile long lastInstallMs;  // elapsedRealtime of the last install session, or 0

    private static void install(Activity a, File apk) throws IOException {
        if (Build.VERSION.SDK_INT >= 26 && !a.getPackageManager().canRequestPackageInstalls()) {
            // Once: the phone's own switch, "install unknown apps" for iDroid.
            a.runOnUiThread(() -> {
                android.widget.Toast.makeText(a, "Allow iDroid to install apps, for the Mac dev link's updates",
                        android.widget.Toast.LENGTH_LONG).show();
                a.startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                        android.net.Uri.parse("package:" + a.getPackageName())));
            });
            return;
        }
        PackageInstaller pi = a.getPackageManager().getPackageInstaller();
        // One install at a time: a second session while the first one's prompt is up (the
        // start-up check and an "update" command seconds apart) makes the phone's installer
        // fail the prompt with "Parse error". Within two minutes of the last one, the newer
        // request waits for that one; after that, sessions left behind are abandoned.
        long now = android.os.SystemClock.elapsedRealtime();
        if (lastInstallMs != 0 && now - lastInstallMs < 120_000) {
            Log.i(TAG, "devlink: an install is already waiting for its confirmation");
            return;
        }
        for (PackageInstaller.SessionInfo old : pi.getMySessions()) {
            try { pi.abandonSession(old.getSessionId()); } catch (RuntimeException ignored) { }
        }
        lastInstallMs = now;
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(
                PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(a.getPackageName());
        // An app updating itself may do so without the confirmation (Android 12 on); where the
        // system still wants it, STATUS_PENDING_USER_ACTION below asks as before.
        if (Build.VERSION.SDK_INT >= 31)
            params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED);
        int id = pi.createSession(params);
        try (PackageInstaller.Session session = pi.openSession(id)) {
            try (OutputStream out = session.openWrite("idroid.apk", 0, apk.length());
                 InputStream in = new FileInputStream(apk)) {
                byte[] buf = new byte[1 << 20];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
                session.fsync(out);
            }
            Context app = a.getApplicationContext();
            BroadcastReceiver r = new BroadcastReceiver() {
                @Override
                public void onReceive(Context c, Intent i) {
                    int st = i.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
                    if (st == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                        Intent confirm = i.getParcelableExtra(Intent.EXTRA_INTENT);
                        // A few seconds first: right after the commit the phone's installer at
                        // times answers a good APK with "Parse error" (still taking the copy in?).
                        if (confirm != null)
                            new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(
                                    () -> c.startActivity(confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)), 4000);
                        return;  // the next status comes when the user has answered
                    }
                    lastInstallMs = 0;
                    Log.i(TAG, "devlink: install status " + st + " "
                            + i.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
                    try { app.unregisterReceiver(this); } catch (RuntimeException ignored) { }
                }
            };
            IntentFilter filter = new IntentFilter(INSTALLED);
            if (Build.VERSION.SDK_INT >= 33) app.registerReceiver(r, filter, Context.RECEIVER_NOT_EXPORTED);
            else app.registerReceiver(r, filter);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
            PendingIntent done = PendingIntent.getBroadcast(app, id,
                    new Intent(INSTALLED).setPackage(a.getPackageName()), flags);
            session.commit(done.getIntentSender());
        }
    }

    /** "X Y", each 0..1 of iOS's screen: one tap there. */
    private static void tap(MainActivity a, String xy) {
        String[] p = xy.split("\\s+");
        if (p.length != 2) return;
        try {
            float x = Float.parseFloat(p[0]), y = Float.parseFloat(p[1]);
            a.runOnUiThread(() -> a.tapPanel(x, y));
        } catch (NumberFormatException ignored) {
        }
    }

    /**
     * The link's loop, for as long as `a` lives: the APK check once, then the commands and
     * the log's tail. Does nothing while no address is set (it looks again every 5 s).
     */
    static Thread start(Activity a, Runnable collectAndShare) {
        Thread t = new Thread(() -> {
            boolean checked = false;
            long lastLive = 0;
            while (!a.isDestroyed()) {
                String h = host(a);
                if (h != null) {
                    if (!checked) {
                        checked = true;
                        update(a, false);
                    }
                    String cmd = command(h);
                    if (cmd.equals("logs")) collectAndShare.run();
                    else if (cmd.equals("update")) update(a, true);
                    else if (cmd.equals("probe")) Probe.run(a.getApplicationContext());
                    else if (cmd.equals("drill")) LogShare.swapDrill(null);
                    else if (cmd.startsWith("drill ")) LogShare.swapDrill(cmd.substring(6).trim());
                    else if (cmd.startsWith("swap ")) LogShare.signalNamed(cmd.substring(5).trim(), 60);
                    else if (cmd.equals("home") && a instanceof MainActivity) a.runOnUiThread(((MainActivity) a)::pressHome);
                    else if (cmd.startsWith("tap ") && a instanceof MainActivity) tap((MainActivity) a, cmd.substring(4).trim());
                    else if (cmd.startsWith("budget ")) tuneBudget(a, cmd.substring(7).trim());
                    else if (cmd.startsWith("args ")) kernelArgs(a, cmd.substring(5).trim());
                    else if (cmd.startsWith("restart ")) LogShare.signalNamed(cmd.substring(8).trim(), 9);
                    // kDumpSignal (SIGPWR): the process logs every guest thread's frames.
                    else if (cmd.startsWith("dump ")) LogShare.signalNamed(cmd.substring(5).trim(), 30);
                    long now = android.os.SystemClock.uptimeMillis();
                    if (now - lastLive >= 20_000) {
                        lastLive = now;
                        pushLive(a);
                    }
                }
                try {
                    Thread.sleep(5000);
                } catch (InterruptedException e) {
                    return;
                }
            }
        }, "devlink");
        t.setDaemon(true);
        t.start();
        return t;
    }

    /**
     * The process budget's knobs while iOS runs: budget.conf beside ikernel.log, which ikernel
     * reads again once a second (proc.cpp, reload_budget_tune). "reset" removes it (the
     * defaults); otherwise each "key=value" is set and the others kept.
     */
    static void tuneBudget(Context c, String args) {
        File conf = new File(Kernel.home(c), "budget.conf");
        if (args.equals("reset")) {
            if (!conf.delete() && conf.exists()) Log.w(TAG, "devlink: cannot remove " + conf);
            return;
        }
        java.util.LinkedHashMap<String, String> kv = new java.util.LinkedHashMap<>();
        if (conf.isFile()) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(conf))) {
                for (String line; (line = r.readLine()) != null; ) {
                    int eq = line.indexOf('=');
                    if (eq > 0) kv.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
                }
            } catch (IOException e) {
                Log.w(TAG, "devlink: cannot read " + conf + ": " + e);
            }
        }
        for (String t : args.split("\\s+")) {
            int eq = t.indexOf('=');
            if (eq > 0) kv.put(t.substring(0, eq), t.substring(eq + 1));
        }
        StringBuilder out = new StringBuilder();
        for (java.util.Map.Entry<String, String> e : kv.entrySet())
            out.append(e.getKey()).append('=').append(e.getValue()).append('\n');
        File tmp = new File(conf.getPath() + ".tmp");
        try (FileOutputStream o = new FileOutputStream(tmp)) {
            o.write(out.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "devlink: cannot write " + tmp + ": " + e);
            return;
        }
        if (!tmp.renameTo(conf)) Log.w(TAG, "devlink: cannot replace " + conf);
    }

    /**
     * ikernel.args (Kernel.lines), options for ikernel from the next boot on: the words of args,
     * one a line. "reset" removes the file.
     */
    static void kernelArgs(Context c, String args) {
        File f = new File(Kernel.home(c), "ikernel.args");
        if (args.equals("reset")) {
            if (!f.delete() && f.exists()) Log.w(TAG, "devlink: cannot remove " + f);
            return;
        }
        try (FileOutputStream o = new FileOutputStream(f)) {
            o.write((String.join("\n", args.split("\\s+")) + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "devlink: cannot write " + f + ": " + e);
        }
    }

    /** After an update installed through the link: iDroid opens again, booting iOS. */
    public static final class Updated extends BroadcastReceiver {
        @Override
        public void onReceive(Context c, Intent i) {
            if (host(c) == null) return;
            Log.i(TAG, "devlink: updated, opening again");
            try {
                c.startActivity(new Intent(c, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            } catch (RuntimeException e) {
                Log.w(TAG, "devlink: cannot open again: " + e);
            }
        }
    }

    /** Asks once for what reopening after an update needs (display over other apps). */
    static void askToReopen(Activity a) {
        if (Build.VERSION.SDK_INT < 23 || android.provider.Settings.canDrawOverlays(a)) return;
        new android.app.AlertDialog.Builder(a)
                .setTitle("Open again after updates")
                .setMessage("To open by itself after an update from the Mac, iDroid needs to be allowed to "
                        + "display over other apps.")
                .setPositiveButton("Allow", (d, w) -> a.startActivity(new Intent(
                        android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                        android.net.Uri.parse("package:" + a.getPackageName()))))
                .setNegativeButton("Not now", null)
                .show();
    }

    /** The address dialog (Settings). */
    static void edit(Activity a, Runnable changed) {
        android.widget.EditText in = new android.widget.EditText(a);
        in.setHint("192.168.1.10:8765");
        in.setSingleLine(true);
        in.setInputType(android.text.InputType.TYPE_CLASS_TEXT | android.text.InputType.TYPE_TEXT_VARIATION_URI);
        String h = host(a);
        if (h != null) in.setText(h);
        int pad = (int) (20 * a.getResources().getDisplayMetrics().density);
        android.widget.FrameLayout box = new android.widget.FrameLayout(a);
        box.setPadding(pad, pad / 2, pad, 0);
        box.addView(in);
        new android.app.AlertDialog.Builder(a)
                .setTitle("Mac dev link")
                .setMessage("The address scripts/devlink.py serve prints. Empty turns the link off.")
                .setView(box)
                .setPositiveButton(android.R.string.ok, (d, w) -> {
                    setHost(a, in.getText().toString());
                    if (changed != null) changed.run();
                    if (host(a) != null) askToReopen(a);
                })
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }
}

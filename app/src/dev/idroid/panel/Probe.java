// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.ActivityManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * A developer probe (the Mac dev link's "probe"): whether a guest could live in one of the
 * app's own declared processes rather than in a process forked from the app, which Android
 * counts against its 32 phantom processes. A service in the process ":slot" becomes another
 * program in place (exec), as such a guest would have to; the app then watches for three
 * minutes whether Android (or the host around it) lets that process live, and sends the
 * Mac what it saw.
 */
final class Probe {
    private static final String TAG = "iDroid";

    private Probe() {}

    static native int execInPlace(String path, String arg);

    private static String read(String path) {
        try {
            return new String(Files.readAllBytes(new File(path).toPath()), StandardCharsets.UTF_8)
                    .replace('\0', ' ').trim();
        } catch (Exception e) {
            return "(" + e.getClass().getSimpleName() + ")";
        }
    }

    /** In the app's own process, on a background thread: the slot without exec, then with it. */
    static void run(Context c) {
        StringBuilder r = new StringBuilder();
        r.append("probe ").append(new java.util.Date()).append('\n');
        r.append("app pid ").append(android.os.Process.myPid()).append(" cgroup:\n")
                .append(read("/proc/self/cgroup")).append('\n');
        r.append("\n== control: the slot stays a Java process (30 s)\n");
        phase(c, r, false, 30);
        r.append("\n== exec: the slot becomes /system/bin/sleep (180 s)\n");
        phase(c, r, true, 180);
        try {
            File out = new File(c.getCacheDir(), "probe-" + System.currentTimeMillis() / 1000 + ".txt");
            try (FileOutputStream f = new FileOutputStream(out)) {
                f.write(r.toString().getBytes(StandardCharsets.UTF_8));
            }
            DevLink.uploadLogs(c, out);
        } catch (Exception e) {
            Log.w(TAG, "probe: cannot send", e);
        }
    }

    private static void phase(Context c, StringBuilder r, boolean exec, int seconds) {
        File pidFile = new File(c.getFilesDir(), "probe-slot.pid");
        pidFile.delete();
        c.startService(new Intent(c, Slot.class).putExtra("exec", exec));
        int pid = 0;
        for (int i = 0; i < 100 && pid == 0; i++) {
            try {
                Thread.sleep(100);
                if (pidFile.isFile()) pid = Integer.parseInt(read(pidFile.getPath()).split("\\s+")[0]);
            } catch (Exception ignored) { }
        }
        r.append("slot: ").append(pid == 0 ? "never reported" : read(pidFile.getPath())).append('\n');
        ActivityManager am = (ActivityManager) c.getSystemService(Context.ACTIVITY_SERVICE);
        if (pid != 0) {
            long t0 = android.os.SystemClock.elapsedRealtime();
            for (int t = 0; t <= seconds; t = (int) ((android.os.SystemClock.elapsedRealtime() - t0) / 1000)) {
                String cmd = read("/proc/" + pid + "/cmdline");
                String state = read("/proc/" + pid + "/stat");
                boolean listed = false;
                java.util.List<ActivityManager.RunningAppProcessInfo> procs = am.getRunningAppProcesses();
                if (procs != null)
                    for (ActivityManager.RunningAppProcessInfo p : procs) listed |= p.pid == pid;
                r.append(String.format("t=%3ds alive=%s cmdline=[%s] listed-by-activity-manager=%s state=%s%n",
                        t, new File("/proc/" + pid).exists(), cmd, listed,
                        state.length() > 40 ? state.substring(0, 40) : state));
                if (!new File("/proc/" + pid).exists()) break;
                try { Thread.sleep(t < 10 ? 1000 : 10_000); } catch (InterruptedException e) { break; }
            }
            if (new File("/proc/" + pid).exists()) {
                r.append("still alive at the end: stopped by the probe\n");
                android.os.Process.killProcess(pid);
            }
            try { Thread.sleep(1500); } catch (InterruptedException ignored) { }
            if (android.os.Build.VERSION.SDK_INT >= 30) {
                for (android.app.ApplicationExitInfo e : am.getHistoricalProcessExitReasons(c.getPackageName(), pid, 3))
                    r.append("exit record: reason ").append(e.getReason()).append(" status ").append(e.getStatus())
                            .append(" importance ").append(e.getImportance()).append(" process ")
                            .append(e.getProcessName()).append(" description [").append(e.getDescription())
                            .append("]\n");
            }
        }
        c.stopService(new Intent(c, Slot.class));
        try { Thread.sleep(1000); } catch (InterruptedException ignored) { }
    }

    /** The declared process ":slot": reports itself, then becomes /system/bin/sleep. */
    public static final class Slot extends Service {
        @Override
        public void onCreate() {
            super.onCreate();
            String about = android.os.Process.myPid() + " uid " + android.os.Process.myUid() + " cgroup: "
                    + read("/proc/self/cgroup").replace('\n', ';');
            try (FileOutputStream f = new FileOutputStream(new File(getFilesDir(), "probe-slot.pid"))) {
                f.write(about.getBytes(StandardCharsets.UTF_8));
            } catch (Exception ignored) { }
        }

        @Override
        public int onStartCommand(Intent i, int flags, int id) {
            if (i != null && i.getBooleanExtra("exec", false)) {
                new Thread(() -> {
                    try { Thread.sleep(3000); } catch (InterruptedException ignored) { }
                    System.loadLibrary("idroidpanel");
                    int e = execInPlace("/system/bin/sleep", "3600");
                    Log.w(TAG, "probe: exec failed: errno " + e);
                }, "probe-exec").start();
            }
            return START_NOT_STICKY;
        }

        @Override
        public IBinder onBind(Intent i) {
            return null;
        }
    }
}

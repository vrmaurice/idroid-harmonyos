// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * The logs, for a problem's report: one ZIP archive, shared with what the user picks (the
 * settings' "share the logs", SettingsActivity), through LogProvider. In it: this device and
 * app (SettingsActivity.device), what files/ holds, ikernel's log and those of the GPU's host
 * and the firmware's preparation, the debugging files beside them, this app's logcat and iOS's
 * crash reports. A log is its last LOG_TAIL bytes: ikernel's grows for as long as iOS runs.
 */
final class LogShare {
    private static final long LOG_TAIL = 16L << 20, LOGCAT_TAIL = 4L << 20, CRASH_TAIL = 1L << 20;
    private static final int CRASH_REPORTS = 30;
    private static final String[] LOGS = {"ikernel.log", "ikernel.prev.log", "gpu-host.log", "gpu-probe.log", "fwprep.log", "fwprep-job.log", "fwprep-registry.log", "host-probe.txt"};
    private static final String[] SETTINGS = {"ikernel.args", "ikernel.run", "gpu-host.args"};
    private static final String[] CRASH_DIRS = {
        "root/private/var/mobile/Library/Logs/CrashReporter", "root/private/var/root/Library/Logs/CrashReporter",
    };

    private LogShare() {}

    /** Writes the archive (on a thread of the caller's: it reads megabytes) and returns it. */
    static File collect(Context c) throws IOException {
        File dir = LogProvider.dir(c);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("no " + dir);
        File[] old = dir.listFiles();
        if (old != null) for (File f : old) f.delete();  // an archive is shared once

        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
        File zip = new File(dir, "idroid-logs-" + stamp + ".zip");
        File home = Kernel.home(c);
        String procDump = dumpLiveIkernelProcs();
        try (ZipOutputStream out = new ZipOutputStream(new FileOutputStream(zip))) {
            text(out, "device.txt", "Collected " + new Date() + "\n\n" + SettingsActivity.device(c)
                    + "- Process budget: " + Setup.phantom(c)
                    + "\n- Saved IPv4 default route: " + NetworkSummary.ipv4(new File(home, "network-v4"))
                    + "\n- Last guest exit: " + ExitReport.lastSummary(c)
                    + "\n- Current launchd status: " + (Kernel.exitStatus() != null ? Kernel.exitStatus() : "running/none")
                    + "\n\n" + historicalExits(c)
                    + "\n" + listing(home));
            if (!procDump.isEmpty()) text(out, "proc_dump.txt", procDump);
            for (String name : LOGS) tail(out, name, new File(home, name), LOG_TAIL);
            for (String name : SETTINGS) tail(out, name, new File(home, name), LOG_TAIL);
            logcat(out);
            for (String d : CRASH_DIRS) crashReports(out, new File(home, d));
        }
        return zip;
    }

    static void shareSummary(Activity a, String text) {
        Intent send = new Intent(Intent.ACTION_SEND).setType("text/plain")
                .putExtra(Intent.EXTRA_TEXT, text);
        a.startActivity(Intent.createChooser(send, a.getString(R.string.exit_title)));
    }

    /** The share sheet, for an archive collect made. */
    static void share(Activity a, File zip) {
        android.net.Uri uri = LogProvider.uri(zip);
        Intent send = new Intent(Intent.ACTION_SEND)
                .setType("application/zip")
                .putExtra(Intent.EXTRA_STREAM, uri)
                .putExtra(Intent.EXTRA_SUBJECT, zip.getName())
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        send.setClipData(ClipData.newRawUri(zip.getName(), uri));  // the grant reaches the chooser's pick
        Intent chooser = Intent.createChooser(send, a.getString(R.string.settings_logs));
        // Not to iOS: InstallActivity takes ZIP files too.
        chooser.putExtra(Intent.EXTRA_EXCLUDE_COMPONENTS,
                new android.content.ComponentName[] {new android.content.ComponentName(a, InstallActivity.class)});
        a.startActivity(chooser);
    }

    /**
     * What files/ holds, one level down: which debugging files are there, how big things are,
     * and when each file was last written. A log is not always this boot's: gpu-probe.log is
     * written by the first-run guide alone, so after an update it is still the older version's.
     */
    /**
     * Sends kDumpSignal (30 / SIGPWR) to every live libikernel.so process of this app so ikernel
     * dumps every guest thread's PC/stack and blocked syscall into ikernel.log, then snapshots
     * /proc/<pid> state, CPU ticks, VmRSS, and per-thread wchan into proc_dump.txt.
     */
    private static String dumpLiveIkernelProcs() {
        java.util.ArrayList<Integer> pids = ikernelPids();
        for (int pid : pids) {
            try { android.system.Os.kill(pid, 30 /* kDumpSignal / SIGPWR */); }
            catch (android.system.ErrnoException ignored) { }
        }
        if (!pids.isEmpty()) android.os.SystemClock.sleep(400);
        return procSnapshot(pids);
    }

    /**
     * Sends kDrillSignal (62) to every live libikernel.so process: each freezes all its guest
     * threads, holds them two seconds and thaws them (process swapping, phase 1), and logs how
     * it went. With `only`, just the processes whose name (/proc/pid/comm) contains it, so that
     * one process at a time has the swapper to itself. Returns how many processes it reached.
     */
    static int swapDrill(String only) {
        return signalNamed(only, 62);
    }

    /**
     * Sends `sig` to the libikernel.so processes whose name contains `only` (every one when it
     * is null or empty): 62 a swap drill, 60 a real swap out (process swapping, phase 3), 30 a
     * dump of every guest thread's frames to ikernel.log, 9 an end (launchd starts it again).
     */
    static int signalNamed(String only, int sig) {
        int n = 0;
        for (int pid : ikernelPids()) {
            if (only != null && !only.isEmpty()) {
                String comm = "";
                try (java.io.BufferedReader r = new java.io.BufferedReader(
                        new java.io.FileReader("/proc/" + pid + "/comm"))) {
                    String line = r.readLine();
                    if (line != null) comm = line.trim();
                } catch (IOException ignored) {
                    continue;
                }
                if (!comm.contains(only)) continue;
            }
            try { android.system.Os.kill(pid, sig); n++; }
            catch (android.system.ErrnoException ignored) { }
        }
        android.util.Log.i("idroid", "signal " + sig + " sent to " + n + " processes" + (only == null ? "" : " named *" + only + "*"));
        return n;
    }

    /** This app's processes running libikernel.so, in pid order. */
    private static java.util.ArrayList<Integer> ikernelPids() {
        java.util.ArrayList<Integer> pids = new java.util.ArrayList<>();
        File[] entries = new File("/proc").listFiles();
        if (entries == null) return pids;
        int uid = android.os.Process.myUid();
        int self = android.os.Process.myPid();
        for (File e : entries) {
            int pid;
            try { pid = Integer.parseInt(e.getName()); }
            catch (NumberFormatException x) { continue; }
            if (pid == self) continue;
            try {
                if (android.system.Os.stat(e.getPath()).st_uid != uid) continue;
                String exe = android.system.Os.readlink("/proc/" + pid + "/exe");
                if (exe.endsWith("/libikernel.so")) pids.add(pid);
            } catch (android.system.ErrnoException ignored) { }
        }
        java.util.Collections.sort(pids);
        return pids;
    }

    private static String procSnapshot(java.util.ArrayList<Integer> pids) {
        StringBuilder sb = new StringBuilder();
        sb.append("live_ikernel_procs=").append(pids.size()).append('\n');
        for (int pid : pids) {
            sb.append("\n=== host_pid=").append(pid).append(" ===\n");
            String stat = readSmallFile("/proc/" + pid + "/stat");
            if (stat != null) sb.append("stat: ").append(stat.trim()).append('\n');
            String status = readSmallFile("/proc/" + pid + "/status");
            if (status != null) {
                for (String line : status.split("\n")) {
                    if (line.startsWith("State:") || line.startsWith("PPid:") || line.startsWith("Threads:")
                            || line.startsWith("VmRSS:") || line.startsWith("VmSize:")
                            || line.startsWith("SigBlk:") || line.startsWith("SigPnd:")) {
                        sb.append(line).append('\n');
                    }
                }
            }
            File[] tasks = new File("/proc/" + pid + "/task").listFiles();
            if (tasks != null) {
                Arrays.sort(tasks);
                for (File t : tasks) {
                    String tid = t.getName();
                    String wc = readSmallFile("/proc/" + pid + "/task/" + tid + "/wchan");
                    String ts = readSmallFile("/proc/" + pid + "/task/" + tid + "/stat");
                    sb.append("  tid=").append(tid)
                            .append(" wchan=").append(wc == null ? "?" : wc.trim());
                    if (ts != null) {
                        int rp = ts.lastIndexOf(')');
                        if (rp > 0 && rp + 2 < ts.length()) {
                            String[] f = ts.substring(rp + 2).trim().split("\\s+");
                            if (f.length > 12) {
                                sb.append(" state=").append(f[0])
                                        .append(" utime=").append(f[11])
                                        .append(" stime=").append(f[12]);
                            }
                        }
                    }
                    sb.append('\n');
                }
            }
        }
        return sb.toString();
    }

    private static String readSmallFile(String path) {
        try {
            byte[] b = java.nio.file.Files.readAllBytes(new File(path).toPath());
            return new String(b, java.nio.charset.StandardCharsets.UTF_8);
        } catch (IOException e) {
            return null;
        }
    }

    private static String historicalExits(Context c) {
        if (android.os.Build.VERSION.SDK_INT < 30) return "";
        StringBuilder sb = new StringBuilder("historical_app_exits:\n");
        try {
            android.app.ActivityManager am = c.getSystemService(android.app.ActivityManager.class);
            if (am == null) return "";
            java.util.List<android.app.ApplicationExitInfo> list =
                    am.getHistoricalProcessExitReasons(c.getPackageName(), 0, 6);
            for (android.app.ApplicationExitInfo info : list) {
                sb.append("  ").append(new Date(info.getTimestamp()))
                        .append(" pid=").append(info.getPid())
                        .append(" reason=").append(info.getReason())
                        .append(" status=").append(info.getStatus())
                        .append(" pss=").append(info.getPss()).append("KB")
                        .append(" rss=").append(info.getRss()).append("KB")
                        .append(" desc=").append(info.getDescription())
                        .append('\n');
            }
        } catch (Throwable t) {
            sb.append("  error: ").append(t).append('\n');
        }
        return sb.toString();
    }

    private static String listing(File home) {
        StringBuilder s = new StringBuilder("files/:\n");
        File[] files = home.listFiles();
        if (files == null) return s.append("  (cannot list)\n").toString();
        Arrays.sort(files);
        SimpleDateFormat time = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT);
        for (File f : files)
            s.append("  ").append(f.getName()).append(f.isDirectory() ? "/"
                    : "  " + f.length() + " bytes  " + time.format(new Date(f.lastModified()))).append('\n');
        return s.toString();
    }

    private static void text(ZipOutputStream out, String name, String text) throws IOException {
        out.putNextEntry(new ZipEntry(name));
        out.write(text.getBytes("UTF-8"));
        out.closeEntry();
    }

    /** A file's last bytes, with a line that says what was left out. */
    private static void tail(ZipOutputStream out, String name, File f, long max) throws IOException {
        if (!f.isFile()) return;
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            long len = r.length(), from = Math.max(0, len - max);
            out.putNextEntry(new ZipEntry(name));
            if (from > 0) out.write(("[the first " + from + " of " + len + " bytes are left out]\n").getBytes("UTF-8"));
            r.seek(from);
            if (from > 0) while (r.getFilePointer() < len && r.read() != '\n') { }  // from a line's start
            byte[] buf = new byte[64 << 10];
            for (int n; (n = r.read(buf)) > 0; ) out.write(buf, 0, n);
            out.closeEntry();
        } catch (IOException e) {
            out.closeEntry();  // (one unreadable file does not spoil the rest)
        }
    }

    /** This app's own log lines (an app reads no one else's), the last LOGCAT_TAIL bytes of them. */
    private static void logcat(ZipOutputStream out) throws IOException {
        Process p;
        try {
            p = new ProcessBuilder("logcat", "-d", "-v", "threadtime").redirectErrorStream(true).start();
        } catch (IOException e) {
            text(out, "logcat.txt", "logcat did not start: " + e + "\n");
            return;
        }
        // Read it all, keeping the end: a ring of LOGCAT_TAIL bytes.
        byte[] ring = new byte[(int) LOGCAT_TAIL];
        long total = 0;
        try (InputStream in = p.getInputStream()) {
            byte[] buf = new byte[64 << 10];
            for (int n; (n = in.read(buf)) > 0; total += n)
                for (int i = 0; i < n; ) {
                    int at = (int) ((total + i) % ring.length), k = Math.min(n - i, ring.length - at);
                    System.arraycopy(buf, i, ring, at, k);
                    i += k;
                }
        } finally {
            p.destroy();
        }
        out.putNextEntry(new ZipEntry("logcat.txt"));
        if (total <= ring.length) out.write(ring, 0, (int) total);
        else {
            int at = (int) (total % ring.length);
            out.write(ring, at, ring.length - at);
            out.write(ring, 0, at);
        }
        out.closeEntry();
    }

    /** The newest of iOS's crash reports in a directory. */
    private static void crashReports(ZipOutputStream out, File dir) throws IOException {
        File[] files = dir.listFiles(File::isFile);
        if (files == null || files.length == 0) return;
        Arrays.sort(files, (x, y) -> Long.compare(y.lastModified(), x.lastModified()));
        String prefix = "crash/" + dir.getParentFile().getParentFile().getParentFile().getName() + "/";  // mobile/, root/
        for (int i = 0; i < Math.min(files.length, CRASH_REPORTS); i++)
            tail(out, prefix + files[i].getName(), files[i], CRASH_TAIL);
    }
}

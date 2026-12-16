// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.compat;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.PowerManager;
import android.os.StatFs;
import android.provider.Settings;
import android.system.ErrnoException;
import android.system.Os;
import android.system.StructUtsname;
import android.util.TypedValue;
import android.view.Display;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Date;
import java.util.concurrent.TimeUnit;

/**
 * Non-invasive host environment and kernel capability diagnostic probe.
 * Collects Android-framework facts and invokes `libikernel.so --probe-host`
 * (which runs every risky syscall/ISA test inside fork-isolated child processes)
 * so HarmonyOS NEXT / DroiTong capabilities can be verified empirically before
 * applying any compatibility workarounds.
 */
public final class HostProbe {
    public static final String REPORT_FILE = "host-probe.txt";
    private static final int NATIVE_TIMEOUT_SEC = 30;

    private static final String[] PROPS = {
            "ro.build.version.ohos",
            "hw_sc.build.platform.version",
            "ro.build.hw_emui_api_level",
            "ro.build.characteristics",
            "ro.anco.version",
            "ro.anco.mode",
            "ro.product.manufacturer",
            "ro.product.model",
            "ro.hardware",
            "ro.board.platform",
            "persist.sys.fflag.override.settings_enable_monitor_phantom_procs",
    };

    private HostProbe() { }

    /** Runs the full Android + native capability probe off the UI thread and saves host-probe.txt. */
    public static String collect(Context c) {
        StringBuilder out = new StringBuilder(8192);
        out.append("=== iDroid Host Compatibility Probe ===\n");
        out.append("collected=").append(new Date()).append('\n');

        appendAndroidSection(c, out);
        appendPropsSection(out);
        appendVulkanAndDisplaySection(c, out);
        out.append("\n[check_caps]\n").append(HostCapabilities.get(c).summary()).append('\n');
        appendNativeProbeSection(c, out);

        String report = out.toString();
        saveReport(c, report);
        return report;
    }

    private static void appendAndroidSection(Context c, StringBuilder out) {
        out.append("\n[android]\n");
        out.append("manufacturer=").append(Build.MANUFACTURER).append('\n');
        out.append("brand=").append(Build.BRAND).append('\n');
        out.append("model=").append(Build.MODEL).append('\n');
        out.append("device=").append(Build.DEVICE).append('\n');
        out.append("product=").append(Build.PRODUCT).append('\n');
        out.append("hardware=").append(Build.HARDWARE).append('\n');
        out.append("board=").append(Build.BOARD).append('\n');
        out.append("display=").append(Build.DISPLAY).append('\n');
        out.append("fingerprint=").append(Build.FINGERPRINT).append('\n');
        out.append("android_release=").append(Build.VERSION.RELEASE).append('\n');
        out.append("android_sdk_int=").append(Build.VERSION.SDK_INT).append('\n');
        out.append("abis_64=").append(Arrays.toString(Build.SUPPORTED_64_BIT_ABIS)).append('\n');
        if (Build.VERSION.SDK_INT >= 31) {
            out.append("soc_manufacturer=").append(Build.SOC_MANUFACTURER).append('\n');
            out.append("soc_model=").append(Build.SOC_MODEL).append('\n');
        }
        try {
            StructUtsname u = Os.uname();
            out.append("os_uname=").append(u.sysname).append(' ').append(u.release)
                    .append(' ').append(u.machine).append('\n');
        } catch (Throwable t) {
            out.append("os_uname=error (").append(t).append(")\n");
        }
        try {
            ActivityManager am = c.getSystemService(ActivityManager.class);
            ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
            am.getMemoryInfo(mi);
            out.append("total_mem_mb=").append(mi.totalMem >> 20).append('\n');
            out.append("avail_mem_mb=").append(mi.availMem >> 20).append('\n');
        } catch (Throwable t) {
            out.append("memory_info=error (").append(t).append(")\n");
        }
        try {
            StatFs sf = new StatFs(c.getFilesDir().getPath());
            out.append("free_storage_mb=").append(sf.getAvailableBytes() >> 20).append('\n');
        } catch (Throwable t) {
            out.append("free_storage=error (").append(t).append(")\n");
        }
        try {
            String v = Settings.Global.getString(c.getContentResolver(), "settings_enable_monitor_phantom_procs");
            out.append("settings_phantom_global=").append(v == null ? "<null>" : v).append('\n');
        } catch (Throwable t) {
            out.append("settings_phantom_global=error (").append(t).append(")\n");
        }
        try {
            int dev = Settings.Global.getInt(c.getContentResolver(), Settings.Global.DEVELOPMENT_SETTINGS_ENABLED, -1);
            out.append("settings_dev_options=").append(dev).append('\n');
        } catch (Throwable t) {
            out.append("settings_dev_options=error (").append(t).append(")\n");
        }
        try {
            PowerManager pm = c.getSystemService(PowerManager.class);
            out.append("battery_unrestricted=").append(pm != null && pm.isIgnoringBatteryOptimizations(c.getPackageName())).append('\n');
        } catch (Throwable t) {
            out.append("battery_unrestricted=error (").append(t).append(")\n");
        }

        String libDir = c.getApplicationInfo().nativeLibraryDir;
        File ikernel = new File(libDir, "libikernel.so");
        File fwprep = new File(libDir, "libfwprep.so");
        File gpuhost = new File(libDir, "libgpuhost.so");
        out.append("native_lib_dir=").append(libDir).append('\n');
        out.append("files_dir=").append(c.getFilesDir().getPath()).append('\n');
        out.append("libikernel=exists:").append(ikernel.exists()).append(" exec:").append(ikernel.canExecute())
                .append(" size:").append(ikernel.length()).append('\n');
        out.append("libfwprep=exists:").append(fwprep.exists()).append(" exec:").append(fwprep.canExecute()).append('\n');
        out.append("libgpuhost=exists:").append(gpuhost.exists()).append(" exec:").append(gpuhost.canExecute()).append('\n');

        try {
            File[] procEntries = new File("/proc").listFiles();
            out.append("java_proc_entries=").append(procEntries == null ? "null" : procEntries.length).append('\n');
        } catch (Throwable t) {
            out.append("java_proc_entries=error (").append(t).append(")\n");
        }
        try {
            out.append("java_proc_self_exe=").append(Os.readlink("/proc/self/exe")).append('\n');
        } catch (ErrnoException | RuntimeException e) {
            out.append("java_proc_self_exe=error (").append(e).append(")\n");
        }
    }

    private static void appendPropsSection(StringBuilder out) {
        out.append("\n[getprop]\n");
        for (String key : PROPS) {
            String v = readProp(key);
            if (v != null && !v.isEmpty()) {
                out.append(key).append('=').append(v).append('\n');
            }
        }
    }

    private static String readProp(String name) {
        Process p = null;
        try {
            p = new ProcessBuilder("/system/bin/getprop", name).redirectErrorStream(true).start();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line = r.readLine();
                return line == null ? null : line.trim();
            }
        } catch (IOException e) {
            return null;
        } finally {
            if (p != null) p.destroy();
        }
    }

    private static void appendVulkanAndDisplaySection(Context c, StringBuilder out) {
        out.append("\n[graphics_display]\n");
        try {
            PackageManager pm = c.getPackageManager();
            FeatureInfo[] features = pm.getSystemAvailableFeatures();
            if (features != null) {
                for (FeatureInfo f : features) {
                    if (f != null && f.name != null && f.name.contains("vulkan")) {
                        out.append(f.name).append("=0x").append(Integer.toHexString(f.version)).append('\n');
                    }
                }
            }
        } catch (Throwable t) {
            out.append("vulkan_features=error (").append(t).append(")\n");
        }
        try {
            DisplayManager dm = c.getSystemService(DisplayManager.class);
            Display d = dm != null ? dm.getDisplay(Display.DEFAULT_DISPLAY) : null;
            if (d != null) {
                Display.Mode mode = d.getMode();
                if (mode != null) {
                    out.append("display_active_mode=").append(mode.getPhysicalWidth()).append('x')
                            .append(mode.getPhysicalHeight()).append('@').append(mode.getRefreshRate()).append("Hz\n");
                }
            }
        } catch (Throwable t) {
            out.append("display=error (").append(t).append(")\n");
        }
    }

    private static void appendNativeProbeSection(Context c, StringBuilder out) {
        out.append('\n');
        File ikernel = new File(c.getApplicationInfo().nativeLibraryDir, "libikernel.so");
        File scratch = new File(c.getFilesDir(), "probe-tmp");
        scratch.mkdirs();
        if (!ikernel.exists()) {
            out.append("[native_probe]\nerror=libikernel.so missing at ").append(ikernel.getPath()).append('\n');
            return;
        }
        Process p = null;
        try {
            p = new ProcessBuilder(ikernel.getPath(), "--probe-host", scratch.getPath())
                    .directory(c.getFilesDir())
                    .redirectErrorStream(true)
                    .start();
            final Process proc = p;
            final StringBuilder nativeOut = new StringBuilder(4096);
            Thread reader = new Thread(() -> {
                try (BufferedReader r = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                    for (String line; (line = r.readLine()) != null; ) {
                        nativeOut.append(line).append('\n');
                    }
                } catch (IOException ignored) { }
            }, "host-probe-read");
            reader.start();
            boolean finished = p.waitFor(NATIVE_TIMEOUT_SEC, TimeUnit.SECONDS);
            if (!finished) {
                p.destroyForcibly();
                reader.join(1000);
                out.append(nativeOut);
                out.append("native_probe_status=timeout (").append(NATIVE_TIMEOUT_SEC).append("s)\n");
            } else {
                reader.join(2000);
                out.append(nativeOut);
                out.append("native_probe_exit=").append(p.exitValue()).append('\n');
            }
        } catch (Throwable t) {
            out.append("[native_probe]\nexec_error=").append(t).append('\n');
        } finally {
            if (p != null) p.destroyForcibly();
            deleteDir(scratch);
        }
    }

    private static void saveReport(Context c, String report) {
        File f = new File(c.getFilesDir(), REPORT_FILE);
        try (FileOutputStream fos = new FileOutputStream(f)) {
            fos.write(report.getBytes(StandardCharsets.UTF_8));
        } catch (IOException ignored) { }
    }

    private static void deleteDir(File dir) {
        File[] children = dir.listFiles();
        if (children != null) {
            for (File child : children) {
                if (child.isDirectory()) deleteDir(child);
                else child.delete();
            }
        }
        dir.delete();
    }

    /** Shows a modal diagnostic dialog running the host probe and offering Copy/Share actions. */
    public static void showDialog(Activity activity) {
        final TextView tv = new TextView(activity);
        int pad = (int) TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, 16, activity.getResources().getDisplayMetrics());
        tv.setPadding(pad, pad, pad, pad);
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        tv.setTextIsSelectable(true);
        tv.setText("Running fork-isolated host capability probe…\nThis takes 2–5 seconds.");

        ScrollView scroll = new ScrollView(activity);
        scroll.addView(tv);

        final String[] reportHolder = new String[1];
        AlertDialog dialog = new AlertDialog.Builder(activity)
                .setTitle("Host Compatibility Probe")
                .setView(scroll)
                .setPositiveButton("Copy report", null)
                .setNeutralButton("Share", null)
                .setNegativeButton(android.R.string.ok, null)
                .create();
        dialog.show();

        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(false);
        dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setEnabled(false);
        dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            if (reportHolder[0] == null) return;
            ClipboardManager cm = activity.getSystemService(ClipboardManager.class);
            if (cm != null) {
                cm.setPrimaryClip(ClipData.newPlainText("iDroid Host Probe", reportHolder[0]));
                Toast.makeText(activity, "Probe report copied", Toast.LENGTH_SHORT).show();
            }
        });
        dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener(v -> {
            if (reportHolder[0] == null) return;
            Intent send = new Intent(Intent.ACTION_SEND)
                    .setType("text/plain")
                    .putExtra(Intent.EXTRA_SUBJECT, "iDroid Host Compatibility Probe")
                    .putExtra(Intent.EXTRA_TEXT, reportHolder[0]);
            try {
                activity.startActivity(Intent.createChooser(send, "Share probe report"));
            } catch (RuntimeException e) {
                Toast.makeText(activity, "Share unavailable; use Copy report", Toast.LENGTH_SHORT).show();
            }
        });

        final Context app = activity.getApplicationContext();
        new Thread(() -> {
            String report = collect(app);
            activity.runOnUiThread(() -> {
                if (activity.isFinishing() || activity.isDestroyed() || !dialog.isShowing()) return;
                reportHolder[0] = report;
                tv.setText(report);
                dialog.getButton(AlertDialog.BUTTON_POSITIVE).setEnabled(true);
                dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setEnabled(true);
            });
        }, "host-probe").start();
    }
}

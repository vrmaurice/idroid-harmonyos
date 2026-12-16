// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.compat;

import android.content.Context;
import android.os.Build;
import android.provider.Settings;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;

/**
 * Cached runtime capabilities empirically verified by `libikernel.so --check-caps`.
 * Used to distinguish incorrectly detected features (e.g., spoofed HWCAP_PACA on
 * HarmonyOS NEXT / DroiTong where `pacia` traps SIGILL, or missing Android Developer
 * Options where 48+ child processes run unrestricted) from genuinely missing kernel
 * requirements.
 */
public final class HostCapabilities {
    public final boolean valid;
    public final boolean lse;
    public final boolean hwPauth;
    public final boolean pacKeyCtl;
    public final boolean fpacTrap;
    public final boolean seccompTrap;
    public final boolean udfSvcTrap;
    public final boolean scmRightsPeek;
    public final boolean vaOk;
    public final boolean shmOk;
    public final boolean fork48Ok;

    private static volatile HostCapabilities cached;
    private static final Object LOCK = new Object();

    private HostCapabilities(boolean valid, boolean lse, boolean hwPauth, boolean pacKeyCtl,
                             boolean fpacTrap, boolean seccompTrap, boolean udfSvcTrap,
                             boolean scmRightsPeek, boolean vaOk, boolean shmOk, boolean fork48Ok) {
        this.valid = valid;
        this.lse = lse;
        this.hwPauth = hwPauth;
        this.pacKeyCtl = pacKeyCtl;
        this.fpacTrap = fpacTrap;
        this.seccompTrap = seccompTrap;
        this.udfSvcTrap = udfSvcTrap;
        this.scmRightsPeek = scmRightsPeek;
        this.vaOk = vaOk;
        this.shmOk = shmOk;
        this.fork48Ok = fork48Ok;
    }

    private static final HostCapabilities INVALID =
            new HostCapabilities(false, false, true, false, false, false, false, false, false, false, false);

    /** Pre-warms the native capability cache on a background thread (e.g., from SetupActivity.onCreate). */
    public static void warmUp(Context c) {
        if (cached != null) return;
        final Context app = c.getApplicationContext();
        Thread t = new Thread(() -> get(app), "compat-caps");
        t.setDaemon(true);
        t.start();
    }

    /** Returns the cached capability probe result, running `libikernel.so --check-caps` once if needed. */
    public static HostCapabilities get(Context c) {
        HostCapabilities r = cached;
        if (r != null) return r;
        synchronized (LOCK) {
            if (cached != null) return cached;
            cached = runProbe(c);
            return cached;
        }
    }

    /**
     * True when all hard native execution prerequisites verified by `--check-caps` hold:
     * LSE atomics, usable guest VA range, shared memory + cross-fork futex, a working
     * guest syscall interception path (SECCOMP_RET_TRAP or UDF SIGILL), and PAuth
     * handling (either no hardware Address PAuth, working PR_PAC_SET_ENABLED_KEYS, or
     * deterministic ARMv8.6 FEAT_FPAC trapping for proactive stripping + emulation).
     */
    public boolean nativeKernelReady() {
        return valid && lse && vaOk && shmOk
                && (seccompTrap || udfSvcTrap)
                && (!hwPauth || pacKeyCtl || fpacTrap);
    }

    /** Human-readable summary of failed native capability checks, or null when ready. */
    public String failureReason() {
        if (!valid) return "native capability probe failed";
        StringBuilder sb = new StringBuilder();
        if (!lse) appendReason(sb, "LSE atomics");
        if (!vaOk) appendReason(sb, "guest VA reservation");
        if (!shmOk) appendReason(sb, "shared memory / futex");
        if (!seccompTrap && !udfSvcTrap) appendReason(sb, "syscall trap");
        if (hwPauth && !pacKeyCtl && !fpacTrap) appendReason(sb, "pointer auth key control");
        return sb.length() == 0 ? null : "missing " + sb;
    }

    private static void appendReason(StringBuilder sb, String item) {
        if (sb.length() > 0) sb.append(", ");
        sb.append(item);
    }

    /**
     * Soft live-process ceiling passed to `ikernel --max-procs` on 32-process-capped
     * containers (leaving headroom below Android's system-wide MAX_PHANTOM_PROCESSES = 32
     * for transient xpcproxy spawns and other container processes).
     */
    public static final int CONSTRAINED_MAX_PROCS = 27;

    /**
     * True when running on Android 12+ inside a sealed Android container (such as HarmonyOS
     * NEXT / DroiTong) where standard Android Developer Options are absent
     * (`DEVELOPMENT_SETTINGS_ENABLED` unset) so the user cannot disable Android's 32-process
     * phantom monitor. Standard Android devices always define `DEVELOPMENT_SETTINGS_ENABLED`
     * (0 or 1), so this returns false there and preserves the standard setup flow.
     *
     * Note: a short 1.2 s `fork_48_ok` check only proves the Linux kernel has no RLIMIT_NPROC
     * cap below 48; it does NOT prove Android's ~20-30 s PhantomProcessList sweep is disabled.
     */
    public static boolean usesConstrainedProcessBudget(Context c) {
        if (Build.VERSION.SDK_INT < 31) return false;
        int devOpt;
        try {
            devOpt = Settings.Global.getInt(
                    c.getContentResolver(), Settings.Global.DEVELOPMENT_SETTINGS_ENABLED, -1);
        } catch (RuntimeException e) {
            devOpt = -1;
        }
        // Standard Android devices define DEVELOPMENT_SETTINGS_ENABLED as 0 or 1;
        // never bypass their phantom-process setup flow.
        if (devOpt >= 0) return false;
        HostCapabilities caps = get(c);
        return caps.valid;
    }

    private static HostCapabilities runProbe(Context c) {
        File ikernel = new File(c.getApplicationInfo().nativeLibraryDir, "libikernel.so");
        if (!ikernel.exists()) return INVALID;
        Process p = null;
        try {
            p = new ProcessBuilder(ikernel.getPath(), "--check-caps")
                    .directory(c.getFilesDir())
                    .redirectErrorStream(true)
                    .start();
            boolean lse = false, hwPauth = true, pacKeyCtl = false, fpacTrap = false;
            boolean seccompTrap = false, udfSvcTrap = false, scmPeek = false;
            boolean vaOk = false, shmOk = false, fork48Ok = false;
            int keysSeen = 0;
            try (BufferedReader r = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                for (String line; (line = r.readLine()) != null; ) {
                    int eq = line.indexOf('=');
                    if (eq <= 0) continue;
                    String k = line.substring(0, eq).trim();
                    boolean v = "1".equals(line.substring(eq + 1).trim());
                    switch (k) {
                        case "lse": lse = v; keysSeen++; break;
                        case "hw_pauth": hwPauth = v; keysSeen++; break;
                        case "pac_key_ctl": pacKeyCtl = v; keysSeen++; break;
                        case "fpac_trap": fpacTrap = v; keysSeen++; break;
                        case "seccomp_trap": seccompTrap = v; keysSeen++; break;
                        case "udf_svc_trap": udfSvcTrap = v; keysSeen++; break;
                        case "scm_rights_peek": scmPeek = v; keysSeen++; break;
                        case "va_ok": vaOk = v; keysSeen++; break;
                        case "shm_ok": shmOk = v; keysSeen++; break;
                        case "fork_48_ok": fork48Ok = v; keysSeen++; break;
                        default: break;
                    }
                }
            }
            if (!p.waitFor(10, TimeUnit.SECONDS)) {
                p.destroyForcibly();
                return INVALID;
            }
            if (p.exitValue() != 0 || keysSeen < 10) return INVALID;
            return new HostCapabilities(true, lse, hwPauth, pacKeyCtl, fpacTrap,
                    seccompTrap, udfSvcTrap, scmPeek, vaOk, shmOk, fork48Ok);
        } catch (IOException | InterruptedException e) {
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            return INVALID;
        } finally {
            if (p != null) p.destroyForcibly();
        }
    }

    public String summary() {
        if (!valid) return "valid=0";
        return "valid=1 lse=" + b(lse)
                + " hw_pauth=" + b(hwPauth)
                + " pac_key_ctl=" + b(pacKeyCtl)
                + " fpac_trap=" + b(fpacTrap)
                + " seccomp_trap=" + b(seccompTrap)
                + " udf_svc_trap=" + b(udfSvcTrap)
                + " scm_peek=" + b(scmRightsPeek)
                + " va_ok=" + b(vaOk)
                + " shm_ok=" + b(shmOk)
                + " fork_48_ok=" + b(fork48Ok)
                + " ready=" + b(nativeKernelReady());
    }

    private static int b(boolean v) { return v ? 1 : 0; }
}

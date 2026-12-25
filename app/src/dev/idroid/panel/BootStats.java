// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** One local boot. All timestamps are elapsedRealtime milliseconds. */
final class BootStats {
    final long start;
    long launched = -1, connected = -1, ready = -1, first = -1, last = -1;
    long logo = -1, home = -1, shown = -1;
    long sampled = -1, fps = -1;
    boolean failed, gpu, serviceGpu;
    Process child;

    // ikernel takes option/value pairs up to the guest executable (kernel/main.cpp).
    static boolean requestsGpu(java.util.List<String> command) {
        for (int i = 1; i + 1 < command.size() && command.get(i).startsWith("-"); i += 2) {
            if ("--gpu".equals(command.get(i)) && !command.get(i + 1).isEmpty()) return true;
        }
        return false;
    }

    synchronized boolean ended() {
        return failed || (child != null && !child.isAlive());
    }
    private long frames, since;

    BootStats(long now, long baseline) {
        start = since = now;
        frames = baseline;
    }

    synchronized void sample(long now, long count) {
        if (now <= since) return;
        if (count > frames) {
            if (first < 0) {
                first = now;
                Kernel.mark(this, now, "first frame");
            }
            last = now;
        }
        if (now - since >= 500 && count >= frames) {
            fps = Math.round((count - frames) * 1000.0 / (now - since));
            sampled = now;
        }
        frames = count;
        since = now;
    }

    synchronized void resume(long now, long count) {
        since = now;
        frames = count;
    }

    synchronized void connection(long now) {
        if (connected < 0) {
            connected = now;
            Kernel.mark(this, now, "panel connected");
        }
    }

    synchronized void home(long now) {
        if (ready < 0) {
            ready = now;
            Kernel.mark(this, now, "home screen ready");
            Gpu.reachedHome();
        }
    }

    /** Whether the frames are still to be looked at (BootScreen). */
    synchronized boolean watchesScreen() {
        return home < 0;
    }

    /** A frame of iOS's screen shows `screen` (BootScreen). */
    synchronized void screen(long now, int screen) {
        if (screen == BootScreen.LOGO && logo < 0 && home < 0) {
            logo = now;
            Kernel.mark(this, now, "logo drawn");
        } else if (screen == BootScreen.HOME && home < 0) {
            home = now;
            Kernel.mark(this, now, "home screen drawn");
        }
    }

    /** The app's boot animation gives way to iOS's screen, on iOS's word (HomeReady) or without it. */
    synchronized void shown(long now, boolean word) {
        if (shown < 0) {
            shown = now;
            Kernel.mark(this, now, word ? "boot animation ends" : "boot animation ends (home-ready never came)");
        }
    }
}

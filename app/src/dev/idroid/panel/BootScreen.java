// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;

/**
 * What a frame of iOS's screen shows during a boot, told from a few hundred of its pixels: nothing,
 * the boot screen (the Apple logo, in the middle of one colour), or the Home Screen. For the
 * boot's times only (BootStats): idroid-installd's word (HomeReady) can come while the logo still
 * stands. The Home Screen is told by its Dock, near the bottom edge, where the boot screen has
 * nothing: the rest of it may be as black as the boot screen, with a black wallpaper.
 */
final class BootScreen {
    static final int BLANK = 0, LOGO = 1, HOME = 2;

    private static final int COLUMNS = 40, ROWS = 8;
    /** How far a colour channel is from the row's edge for a pixel to be something drawn there. */
    private static final int DIFFERS = 32;

    private BootScreen() { }

    /** `pixels`: width * height of 4 bytes each, from its start (its position is not used). */
    static int classify(int width, int height, ByteBuffer pixels) {
        if (width < COLUMNS || height < 10 * ROWS || pixels.capacity() / 4 / width < height) return BLANK;
        // Four icons take well over half of the Dock's width. A third: some may not be drawn yet.
        if (drawn(width, height, pixels, 0.05f, 0.95f, 0.91f, 0.95f) * 3 >= COLUMNS * ROWS) return HOME;
        return drawn(width, height, pixels, 0.35f, 0.65f, 0.40f, 0.60f) * 20 >= COLUMNS * ROWS ? LOGO : BLANK;
    }

    /** How many of COLUMNS * ROWS pixels spread over a part of the frame differ from their row's edge. */
    private static int drawn(int width, int height, ByteBuffer pixels, float left, float right, float top, float bottom) {
        int n = 0;
        for (int r = 0; r < ROWS; ++r) {
            int y = (int) (height * (top + (bottom - top) * r / (ROWS - 1)));
            int edge = y * width + width / 100;
            for (int c = 0; c < COLUMNS; ++c) {
                int x = (int) (width * (left + (right - left) * c / (COLUMNS - 1)));
                if (differ(pixels, edge, y * width + x)) ++n;
            }
        }
        return n;
    }

    private static boolean differ(ByteBuffer pixels, int a, int b) {
        for (int channel = 0; channel < 3; ++channel) {
            int d = (pixels.get(a * 4 + channel) & 0xFF) - (pixels.get(b * 4 + channel) & 0xFF);
            if (d > DIFFERS || d < -DIFFERS) return true;
        }
        return false;
    }
}

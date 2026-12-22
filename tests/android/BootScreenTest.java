// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;

public class BootScreenTest {
    private static final int W = 390, H = 844;

    private static ByteBuffer filled(int colour) {
        ByteBuffer b = ByteBuffer.allocate(W * H * 4);
        rect(b, 0, 0, W, H, colour);
        return b;
    }

    private static void rect(ByteBuffer b, int x0, int y0, int x1, int y1, int colour) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) b.putInt((y * W + x) * 4, colour);
    }

    private static void icons(ByteBuffer b, int y, int colour) {
        for (int i = 0; i < 4; ++i) rect(b, 27 + i * 90, y, 91 + i * 90, y + 64, colour);
    }

    private static void check(String what, int want, ByteBuffer frame) {
        int got = BootScreen.classify(W, H, frame);
        if (got != want) throw new AssertionError(what + ": " + got + ", not " + want);
    }

    public static void main(String[] args) {
        final int black = 0x000000FF, white = 0xFFFFFFFF, green = 0x30D158FF;
        check("black", BootScreen.BLANK, filled(black));
        check("white", BootScreen.BLANK, filled(white));

        ByteBuffer logo = filled(black);
        rect(logo, 160, 375, 230, 460, white);
        check("logo", BootScreen.LOGO, logo);
        rect(logo, 85, 560, 200, 566, white);  // the first boot's progress bar
        check("logo and progress", BootScreen.LOGO, logo);
        ByteBuffer dark = filled(white);
        rect(dark, 160, 375, 230, 460, black);
        check("dark logo", BootScreen.LOGO, dark);

        ByteBuffer home = filled(black);
        for (int row = 0; row < 4; ++row) icons(home, 260 + row * 98, white);
        check("icons, no Dock yet", BootScreen.LOGO, home);
        icons(home, 752, green);
        check("Home Screen on black", BootScreen.HOME, home);
        ByteBuffer light = filled(0xC8D8F0FF);
        icons(light, 752, green);
        check("Home Screen on a light wallpaper", BootScreen.HOME, light);

        // The Lock Screen: the clock, two round buttons and the Home bar.
        ByteBuffer lock = filled(black);
        rect(lock, 60, 110, 330, 200, white);
        rect(lock, 46, 744, 96, 794, white);
        rect(lock, 294, 744, 344, 794, white);
        rect(lock, 125, 831, 265, 836, white);
        check("Lock Screen", BootScreen.BLANK, lock);

        check("short buffer", BootScreen.BLANK, ByteBuffer.allocate(16));
        if (home.position() != 0) throw new AssertionError("position moved");
        System.out.println("BootScreen OK");
    }
}

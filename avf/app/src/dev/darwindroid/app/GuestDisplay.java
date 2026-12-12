// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

/**
 * The guest's display size and how the app maps it to the screen, without Android classes (avf/app/test/run.sh checks it on a Mac).
 *
 * The settings' Display choice (SettingsActivity): Standard is a 1280x800 framebuffer, which macOS draws at 1x and the app shows at
 * 2x on the tablet's 2560x1600 screen (each guest pixel a 2x2 square). Sharp is a 2560x1600 framebuffer: DroidVMDisplay (patch
 * 0008 of avf/patches/macos-droidvm) makes it a HiDPI display for a framebuffer that size, macOS draws "looks like 1280x800" at 2x,
 * and the app shows it 1:1. Everything sized by points (windows, text, the menu bar) stays as large as with Standard.
 *
 * The framebuffer reaches the guest as darwindroid.fb=WxH on the firmware's command line (VmRunner.start); the boot disk's boot-args
 * cannot change per start, so the framebuffer's size is what turns HiDPI on in the guest.
 */
final class GuestDisplay {
    static final String STANDARD = "standard", SHARP = "sharp";
    static final int STANDARD_WIDTH = 1280, STANDARD_HEIGHT = 800;
    static final int SHARP_WIDTH = 2560, SHARP_HEIGHT = 1600;
    /** The largest framebuffer the firmware, DarwinBoot and the kexts take (README: 4096 on every path). */
    static final int MOST = 4096;

    private GuestDisplay() {}

    /** "WxH" as {width, height}, or null when it is not two numbers from 64 to MOST. */
    static int[] parse(String wxh) {
        if (wxh == null || !wxh.matches("\\d{2,4}x\\d{2,4}")) return null;
        int x = wxh.indexOf('x');
        int width = Integer.parseInt(wxh.substring(0, x)), height = Integer.parseInt(wxh.substring(x + 1));
        return width < 64 || height < 64 || width > MOST || height > MOST ? null : new int[] {width, height};
    }

    /** The size a choice saved in the settings gives; anything but SHARP (null too) is Standard. */
    static int[] sizeOf(String choice) {
        return SHARP.equals(choice) ? new int[] {SHARP_WIDTH, SHARP_HEIGHT} : new int[] {STANDARD_WIDTH, STANDARD_HEIGHT};
    }

    /**
     * The framebuffer for a macOS start. The intent extra fb=WxH wins. A development start (one of the extras that make
     * SettingsActivity.forStart give nothing) is as before the setting: 1280x800. Otherwise the saved Display choice.
     */
    static int[] framebuffer(String fbExtra, boolean developmentStart, String savedChoice) {
        int[] given = parse(fbExtra);
        if (given != null) return given;
        return developmentStart ? sizeOf(STANDARD) : sizeOf(savedChoice);
    }

    /**
     * Where the guest's picture goes on a surface (left, top, right, bottom): as large as fits, centred, keeping its shape. A
     * 2560x1600 guest on the tablet's 2560x1600 surface is the whole surface, 1:1.
     */
    static int[] fit(int surfaceWidth, int surfaceHeight, int guestWidth, int guestHeight) {
        int dw = surfaceWidth, dh = (int) ((long) surfaceWidth * guestHeight / guestWidth);
        if (dh > surfaceHeight) {
            dh = surfaceHeight;
            dw = (int) ((long) surfaceHeight * guestWidth / guestHeight);
        }
        return new int[] {(surfaceWidth - dw) / 2, (surfaceHeight - dh) / 2, (surfaceWidth + dw) / 2, (surfaceHeight + dh) / 2};
    }

    /**
     * Whether the picture in that rectangle needs filtering: only at a scale that is not a whole number. 1:1 (Sharp on the tablet)
     * and 2x (Standard on the tablet) are drawn without it, so every edge stays sharp.
     */
    static boolean filtered(int width, int height, int guestWidth, int guestHeight) {
        return width % guestWidth != 0 || height % guestHeight != 0;
    }

    /**
     * A view coordinate as a guest framebuffer coordinate along one axis: shownStart and shownSize are where the picture is on
     * the view, guestSize the framebuffer's size on that axis. Clamped to the framebuffer. Touches and the mouse go to the guest
     * as framebuffer coordinates over the framebuffer's size (GuestInput, GuestPointer), and AVFInput in the guest scales them to
     * the display, so Sharp needs no other change there.
     */
    static int toGuest(float view, int shownStart, int shownSize, int guestSize) {
        int v = (int) ((view - shownStart) * guestSize / shownSize);
        return v < 0 ? 0 : v >= guestSize ? guestSize - 1 : v;
    }
}

// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

/**
 * The Display setting's logic (GuestDisplay) on a desktop JVM (avf/app/test/run.sh): which framebuffer a start uses, how the
 * picture fits the tablet's 2560x1600 screen, and how a touch or the mouse maps to guest framebuffer coordinates. Exits 1 at the
 * first check that fails.
 */
public final class GuestDisplayTest {
    private static int checks;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) {
            System.err.println("FAIL: " + what);
            System.exit(1);
        }
        System.out.println("ok    " + what);
    }

    private static boolean is(int[] got, int... want) {
        return java.util.Arrays.equals(got, want);
    }

    public static void main(String[] args) {
        // Which framebuffer a start uses.
        check(is(GuestDisplay.framebuffer(null, false, null), 1280, 800), "nothing saved: Standard, 1280x800 (as before the setting)");
        check(is(GuestDisplay.framebuffer(null, false, GuestDisplay.STANDARD), 1280, 800), "Standard: 1280x800");
        check(is(GuestDisplay.framebuffer(null, false, GuestDisplay.SHARP), 2560, 1600), "Sharp: 2560x1600");
        check(is(GuestDisplay.framebuffer(null, false, "bogus"), 1280, 800), "an unknown saved value: Standard");
        check(is(GuestDisplay.framebuffer(null, true, GuestDisplay.SHARP), 1280, 800), "a development start ignores Sharp: 1280x800");
        check(is(GuestDisplay.framebuffer("2560x1600", true, GuestDisplay.STANDARD), 2560, 1600), "the extra fb wins on a development start");
        check(is(GuestDisplay.framebuffer("1280x800", false, GuestDisplay.SHARP), 1280, 800), "the extra fb wins over Sharp");
        check(is(GuestDisplay.framebuffer("1920x1200", false, null), 1920, 1200), "the extra fb takes another size");
        check(is(GuestDisplay.framebuffer("8192x8192", false, GuestDisplay.SHARP), 2560, 1600), "an fb over 4096 is ignored");
        check(is(GuestDisplay.framebuffer("abc", false, null), 1280, 800), "an fb that is not WxH is ignored");
        check(GuestDisplay.parse("32x32") == null && GuestDisplay.parse("4096x4096") != null, "parse: 64 to 4096");

        // How the picture fits the tablet's screen (2560x1600, landscape, full screen).
        int[] sharp = GuestDisplay.fit(2560, 1600, 2560, 1600);
        check(is(sharp, 0, 0, 2560, 1600), "Sharp on the 2560x1600 surface: the whole surface");
        check(!GuestDisplay.filtered(2560, 1600, 2560, 1600), "Sharp: 1:1, not filtered");
        int[] standard = GuestDisplay.fit(2560, 1600, 1280, 800);
        check(is(standard, 0, 0, 2560, 1600), "Standard on the 2560x1600 surface: the whole surface");
        check(!GuestDisplay.filtered(2560, 1600, 1280, 800), "Standard: 2x, not filtered");
        int[] short_ = GuestDisplay.fit(2560, 1500, 2560, 1600);
        check(is(short_, 80, 0, 2480, 1500), "a shorter surface: centred, keeps 16:10");
        check(GuestDisplay.filtered(short_[2] - short_[0], short_[3] - short_[1], 2560, 1600), "a scale that is not whole: filtered");
        int[] portrait = GuestDisplay.fit(1600, 2560, 2560, 1600);
        check(is(portrait, 0, 780, 1600, 1780), "portrait: letterboxed");

        // A touch or the mouse at view coordinates, as guest framebuffer coordinates.
        check(GuestDisplay.toGuest(0f, 0, 2560, 2560) == 0, "Sharp: the left edge is 0");
        check(GuestDisplay.toGuest(1280.5f, 0, 2560, 2560) == 1280, "Sharp: 1:1 in the middle");
        check(GuestDisplay.toGuest(2559.9f, 0, 2560, 2560) == 2559, "Sharp: the right edge is 2559");
        check(GuestDisplay.toGuest(1280.5f, 0, 2560, 1280) == 640, "Standard: half");
        check(GuestDisplay.toGuest(2600f, 0, 2560, 2560) == 2559 && GuestDisplay.toGuest(-5f, 0, 2560, 2560) == 0, "clamped to the framebuffer");
        check(GuestDisplay.toGuest(80f + 1200f, 80, 2400, 2560) == 1280, "a centred picture: the offset is taken off first");
        // The same spot of the screen is the same fraction of the guest's display with either choice (AVFInput scales by the size).
        float x = 1777f, y = 333f;
        double sx = GuestDisplay.toGuest(x, 0, 2560, 2560) / 2560.0, tx = GuestDisplay.toGuest(x, 0, 2560, 1280) / 1280.0;
        double sy = GuestDisplay.toGuest(y, 0, 1600, 1600) / 1600.0, ty = GuestDisplay.toGuest(y, 0, 1600, 800) / 800.0;
        check(Math.abs(sx - tx) < 1.0 / 1280 && Math.abs(sy - ty) < 1.0 / 800, "a spot maps to the same place of the display either way");
        System.out.println(checks + " checks passed");
    }
}

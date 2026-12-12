// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.graphics.Rect;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.virtualizationservice.InputDevice;
import android.util.Log;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.View;

import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.function.Supplier;

/**
 * A mouse or touchpad on the tablet (SOURCE_MOUSE) as the VM's pointer (unless intent extra pointer=0), on two crosvm --input devices
 * beside GuestInput's touch screen and keyboard, in the same 8-byte virtio-input events (avf/docs/reports/audio-bluetooth.md):
 *
 *   - an absolute pointer: AVF's SingleTouch device (ABS_X/ABS_Y in guest pixels), which the guest's AVFInput kext takes as its
 *     "tablet" (QEMU's tablet report: absolute X/Y, three buttons, a wheel). Hover moves macOS's pointer with no button down; the
 *     buttons go as BTN_LEFT/BTN_RIGHT/BTN_MIDDLE and the wheel as REL_WHEEL, which crosvm passes on although the device does not
 *     declare them and AVFInput takes from any pointer device. Android's own arrow is hidden over the VM's screen (macOS draws one).
 *     AVFInput sends a tablet report only when it differs from the last one, so a wheel step is followed by an empty frame (a report
 *     with the wheel at 0): two equal steps in a row would otherwise be one.
 *   - a relative mouse: AVF's Mouse device (REL_X/REL_Y/REL_WHEEL, three buttons), AVFInput's boot mouse, while the app holds pointer
 *     capture (toggleCapture): macOS gets the mouse's own motion and applies its acceleration, and the pointer can push past the
 *     screen's edges (games, hot corners). Android shows no arrow and the touch screen still works, so the bar's button ends it.
 *
 * A touchpad's two-finger swipe (CLASSIFICATION_TWO_FINGER_SWIPE) becomes wheel steps, one per SWIPE_PIXELS of finger travel, in the
 * direction a real Mac's default (natural) scrolling gives. Horizontal scrolling has no way in: AVFInput's reports have one wheel and
 * ignore REL_HWHEEL (see the report). Writes are non-blocking, as GuestInput's.
 */
final class GuestPointer {
    private static final String TAG = "DarwinDroid";
    private static final int EV_SYN = 0, EV_KEY = 1, EV_REL = 2, EV_ABS = 3;
    private static final int SYN_REPORT = 0, ABS_X = 0x00, ABS_Y = 0x01, REL_X = 0x00, REL_Y = 0x01, REL_WHEEL = 0x08;
    private static final int BTN_LEFT = 0x110, BTN_RIGHT = 0x111, BTN_MIDDLE = 0x112;
    private static final int[] BUTTONS = {MotionEvent.BUTTON_PRIMARY, MotionEvent.BUTTON_SECONDARY, MotionEvent.BUTTON_TERTIARY};
    private static final int[] BUTTON_CODES = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
    private static final float SWIPE_PIXELS = 24;
    private static final int MULTI_FINGER_SWIPE = 4;   // MotionEvent.CLASSIFICATION_MULTI_FINGER_SWIPE, hidden in the SDK

    final int width;
    final int height;
    private ParcelFileDescriptor absolute, relative;          // this app's ends
    private ParcelFileDescriptor absoluteVm, relativeVm;      // the VM's ends, until createVm has them
    private final ByteBuffer events = ByteBuffer.allocate(8 * 32).order(ByteOrder.LITTLE_ENDIAN);
    private int absoluteButtons, relativeButtons;              // MotionEvent button bits as last sent
    private int lastX = -1, lastY = -1;
    private float wheel, swipeY, dx, dy;                       // fractions not yet sent
    private boolean swiping;
    private View focus;
    private int dropped;
    private long frames;

    GuestPointer(int width, int height) {
        this.width = width;
        this.height = height;
    }

    /** The two devices, for GuestInput.devices(). */
    InputDevice[] devices() throws IOException {
        ParcelFileDescriptor[] a = ParcelFileDescriptor.createSocketPair();
        ParcelFileDescriptor[] r = ParcelFileDescriptor.createSocketPair();
        absolute = a[0];
        absoluteVm = a[1];
        relative = r[0];
        relativeVm = r[1];
        nonBlocking(absolute.getFileDescriptor());
        nonBlocking(relative.getFileDescriptor());
        InputDevice.SingleTouch st = new InputDevice.SingleTouch();
        st.pfd = absoluteVm;
        st.width = width;
        st.height = height;
        st.name = "darwindroid pointer";
        InputDevice.Mouse m = new InputDevice.Mouse();
        m.pfd = relativeVm;
        return new InputDevice[] {InputDevice.singleTouch(st), InputDevice.mouse(m)};
    }

    void vmCreated() {
        closeQuietly(absoluteVm);
        closeQuietly(relativeVm);
        absoluteVm = relativeVm = null;
    }

    /**
     * Hover, scroll and button events of the VM's screen view come here, its arrow is hidden, and captured motion (toggleCapture)
     * goes to {@code focusView}, the view that has the keyboard focus.
     */
    void attach(View screen, View focusView, Supplier<Rect> shown) {
        focus = focusView;
        screen.setOnHoverListener((v, e) -> motion(e, shown.get()));
        screen.setOnGenericMotionListener((v, e) -> motion(e, shown.get()));
        screen.setPointerIcon(PointerIcon.getSystemIcon(screen.getContext(), PointerIcon.TYPE_NULL));
        focusView.setOnCapturedPointerListener((v, e) -> captured(e));
    }

    /** Pointer capture on or off; a line for the status bar. */
    String toggleCapture() {
        if (focus == null) return "mouse: no pointer devices (start the VM with --es pointer 1)";
        if (focus.hasPointerCapture()) {
            focus.releasePointerCapture();
            return "mouse: absolute (Android's pointer position)";
        }
        focus.requestFocus();
        focus.requestPointerCapture();
        return "mouse: captured, relative (the bar's Mouse button gives it back)";
    }

    private static void nonBlocking(FileDescriptor fd) throws IOException {
        try {
            int flags = Os.fcntlInt(fd, OsConstants.F_GETFL, 0);
            Os.fcntlInt(fd, OsConstants.F_SETFL, flags | OsConstants.O_NONBLOCK);
        } catch (ErrnoException e) {
            throw new IOException(e);
        }
    }

    private static void closeQuietly(ParcelFileDescriptor p) {
        try {
            if (p != null) p.close();
        } catch (IOException ignored) {
        }
    }

    private void put(int type, int code, int value) {
        if (events.remaining() >= 8) events.putShort((short) type).putShort((short) code).putInt(value);
    }

    private void flush(ParcelFileDescriptor to) {
        put(EV_SYN, SYN_REPORT, 0);
        events.flip();
        try {
            if (to != null) {
                while (events.hasRemaining()) {
                    if (Os.write(to.getFileDescriptor(), events) <= 0) break;
                }
            }
        } catch (ErrnoException | java.io.InterruptedIOException e) {
            if (dropped++ % 100 == 0) Log.w(TAG, "pointer event dropped: " + e.getMessage());
        } finally {
            events.clear();
        }
        if (frames++ == 0) Log.i(TAG, "pointer: first event to the VM");
    }

    /** True when the event is the mouse's (or touchpad's) and has gone to the VM; false leaves it to the touch screen. */
    synchronized boolean motion(MotionEvent e, Rect shown) {
        if (!e.isFromSource(android.view.InputDevice.SOURCE_MOUSE) || absolute == null) return false;
        int classification = e.getClassification();
        if (classification == MotionEvent.CLASSIFICATION_TWO_FINGER_SWIPE) {
            swipe(e);
            return true;
        }
        if (classification == MULTI_FINGER_SWIPE || classification == MotionEvent.CLASSIFICATION_PINCH) {
            return true;   // the touchpad's system gestures: nothing in macOS takes them from a mouse
        }
        if (shown == null || shown.isEmpty()) return true;
        int action = e.getActionMasked();
        int x = GuestDisplay.toGuest(e.getX(), shown.left, shown.width(), width);
        int y = GuestDisplay.toGuest(e.getY(), shown.top, shown.height(), height);
        if (x != lastX || y != lastY) {
            put(EV_ABS, ABS_X, x);
            put(EV_ABS, ABS_Y, y);
            lastX = x;
            lastY = y;
        }
        int buttons = action == MotionEvent.ACTION_CANCEL || action == MotionEvent.ACTION_HOVER_EXIT ? 0 : e.getButtonState();
        absoluteButtons = buttons(absoluteButtons, buttons);
        int steps = 0;
        if (action == MotionEvent.ACTION_SCROLL) {
            wheel += e.getAxisValue(MotionEvent.AXIS_VSCROLL);
            steps = (int) wheel;
            wheel -= steps;
        }
        if (steps != 0) put(EV_REL, REL_WHEEL, steps);
        if (events.position() > 0) flush(absolute);
        if (steps != 0) flush(absolute);   // the empty frame: AVFInput's next report is the wheel at 0
        return true;
    }

    private void swipe(MotionEvent e) {
        int action = e.getActionMasked();
        float y = e.getY();
        if (action == MotionEvent.ACTION_DOWN || !swiping) {
            swiping = true;
            swipeY = y;
            return;
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            swiping = false;
            return;
        }
        // Fingers up scroll the content up, as on a Mac with natural scrolling (its default): wheel away from the user.
        wheel += (swipeY - y) / SWIPE_PIXELS;
        swipeY = y;
        int steps = (int) wheel;
        if (steps == 0) return;
        wheel -= steps;
        put(EV_REL, REL_WHEEL, steps);
        flush(absolute);
        flush(absolute);
    }

    /** Motion while the app holds pointer capture: the mouse's own deltas (SOURCE_MOUSE_RELATIVE). */
    synchronized boolean captured(MotionEvent e) {
        if (relative == null) return false;
        if (!e.isFromSource(android.view.InputDevice.SOURCE_MOUSE_RELATIVE)) return true;   // a captured touchpad: absolute fingers
        for (int h = 0; h < e.getHistorySize(); h++) {
            dx += e.getHistoricalX(h);
            dy += e.getHistoricalY(h);
        }
        dx += e.getX();
        dy += e.getY();
        int ix = (int) dx, iy = (int) dy;
        dx -= ix;
        dy -= iy;
        if (ix != 0) put(EV_REL, REL_X, ix);
        if (iy != 0) put(EV_REL, REL_Y, iy);
        int action = e.getActionMasked();
        relativeButtons = buttons(relativeButtons, action == MotionEvent.ACTION_CANCEL ? 0 : e.getButtonState());
        if (action == MotionEvent.ACTION_SCROLL) {
            wheel += e.getAxisValue(MotionEvent.AXIS_VSCROLL);
            int steps = (int) wheel;
            wheel -= steps;
            if (steps != 0) put(EV_REL, REL_WHEEL, steps);
        }
        if (events.position() > 0) flush(relative);
        return true;
    }

    /** BTN_* events for the buttons that changed; the new state. */
    private int buttons(int old, int now) {
        for (int i = 0; i < BUTTONS.length; i++) {
            if (((old ^ now) & BUTTONS[i]) != 0) put(EV_KEY, BUTTON_CODES[i], (now & BUTTONS[i]) != 0 ? 1 : 0);
        }
        return now;
    }
}

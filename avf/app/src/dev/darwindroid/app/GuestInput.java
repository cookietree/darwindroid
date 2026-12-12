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
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The VM's touch screen and keyboard: crosvm --input multi-touch and keyboard devices (AVF's InputDevice), each reading
 * virtio-input events from a socket whose other end this class writes. An event is 8 bytes, little-endian: u16 type, u16 code,
 * s32 value, as the framework's VirtualMachine.writeEventsToSock writes them; the guest's AVFInput kext reads them from the
 * virtio-input queues. Touches use the framework's sequence too (slot, tracking ID, multi-touch and single-touch position, BTN_TOUCH,
 * SYN_REPORT), in the guest framebuffer's coordinates. Writes are non-blocking: an event the socket has no room for is dropped
 * rather than stall the UI thread.
 */
final class GuestInput {
    private static final String TAG = "DarwinDroid";
    private static final int EV_SYN = 0, EV_KEY = 1, EV_ABS = 3;
    private static final int SYN_REPORT = 0, BTN_TOUCH = 0x14a, ABS_X = 0x00, ABS_Y = 0x01;
    private static final int ABS_MT_SLOT = 0x2f, ABS_MT_POSITION_X = 0x35, ABS_MT_POSITION_Y = 0x36, ABS_MT_TRACKING_ID = 0x39;
    private static final int MAX_SLOTS = 10;   // crosvm's multi-touch device and AVFInput both track ten
    private static final int KEY_LEFTSHIFT = 42, KEY_BACKSPACE = 14;

    final int width;
    final int height;
    private ParcelFileDescriptor touch, keyboard;            // this app's ends
    private ParcelFileDescriptor touchVm, keyboardVm;        // the VM's ends, until createVm has them
    private final ByteBuffer events = ByteBuffer.allocate(8 * 64).order(ByteOrder.LITTLE_ENDIAN);
    private int dropped;
    private GuestPointer pointer;                            // a mouse's two devices (unless intent extra pointer=0), or null
    private final java.util.BitSet unsent = new java.util.BitSet();

    GuestInput(int width, int height) {
        this.width = width;
        this.height = height;
    }

    /** Before the VM starts: the mouse's devices go into devices() too. */
    void addPointer(GuestPointer p) {
        pointer = p;
    }

    /** The devices for VirtualMachineRawConfig.inputDevices. */
    InputDevice[] devices() throws IOException {
        ParcelFileDescriptor[] t = ParcelFileDescriptor.createSocketPair();
        ParcelFileDescriptor[] k = ParcelFileDescriptor.createSocketPair();
        touch = t[0];
        touchVm = t[1];
        keyboard = k[0];
        keyboardVm = k[1];
        nonBlocking(touch.getFileDescriptor());
        nonBlocking(keyboard.getFileDescriptor());
        InputDevice.MultiTouch mt = new InputDevice.MultiTouch();
        mt.pfd = touchVm;
        mt.width = width;
        mt.height = height;
        mt.name = "darwindroid touch screen";
        InputDevice.Keyboard kb = new InputDevice.Keyboard();
        kb.pfd = keyboardVm;
        InputDevice[] mine = {InputDevice.multiTouch(mt), InputDevice.keyboard(kb)};
        if (pointer == null) return mine;
        InputDevice[] more = pointer.devices();
        InputDevice[] all = java.util.Arrays.copyOf(mine, mine.length + more.length);
        System.arraycopy(more, 0, all, mine.length, more.length);
        return all;
    }

    /** After createVm: the service has its own copies of the VM's ends. */
    void vmCreated() {
        closeQuietly(touchVm);
        closeQuietly(keyboardVm);
        touchVm = keyboardVm = null;
        if (pointer != null) pointer.vmCreated();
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

    // ---- writing ----

    private void put(int type, int code, int value) {
        if (events.remaining() < 8) return;
        events.putShort((short) type).putShort((short) code).putInt(value);
    }

    private synchronized void flush(ParcelFileDescriptor to) {
        put(EV_SYN, SYN_REPORT, 0);
        events.flip();
        try {
            if (to != null) {
                while (events.hasRemaining()) {
                    if (Os.write(to.getFileDescriptor(), events) <= 0) break;
                }
            }
        } catch (ErrnoException | java.io.InterruptedIOException e) {
            if (dropped++ % 100 == 0) Log.w(TAG, "input event dropped: " + e.getMessage());
        } finally {
            events.clear();
        }
    }

    // ---- touch ----

    /** A touch on the view that shows the guest's framebuffer in {@code shown} (view coordinates). */
    synchronized void touch(MotionEvent e, Rect shown) {
        if (touch == null || shown == null || shown.isEmpty()) return;
        int action = e.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int i = e.getActionIndex();
                int slot = e.getPointerId(i);
                if (slot >= MAX_SLOTS) return;
                boolean down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN;
                if (action == MotionEvent.ACTION_DOWN) put(EV_KEY, BTN_TOUCH, 1);
                if (action == MotionEvent.ACTION_UP) put(EV_KEY, BTN_TOUCH, 0);
                put(EV_ABS, ABS_MT_SLOT, slot);
                put(EV_ABS, ABS_MT_TRACKING_ID, down ? slot : -1);
                position(e, i, shown);
                flush(touch);
                break;
            }
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < e.getPointerCount(); i++) {
                    int slot = e.getPointerId(i);
                    if (slot >= MAX_SLOTS) continue;
                    put(EV_ABS, ABS_MT_SLOT, slot);
                    put(EV_ABS, ABS_MT_TRACKING_ID, slot);
                    position(e, i, shown);
                }
                flush(touch);
                break;
            case MotionEvent.ACTION_CANCEL:
                for (int i = 0; i < e.getPointerCount(); i++) {
                    int slot = e.getPointerId(i);
                    if (slot >= MAX_SLOTS) continue;
                    put(EV_ABS, ABS_MT_SLOT, slot);
                    put(EV_ABS, ABS_MT_TRACKING_ID, -1);
                }
                put(EV_KEY, BTN_TOUCH, 0);
                flush(touch);
                break;
            default:
                break;
        }
    }

    private void position(MotionEvent e, int i, Rect shown) {
        int x = GuestDisplay.toGuest(e.getX(i), shown.left, shown.width(), width);
        int y = GuestDisplay.toGuest(e.getY(i), shown.top, shown.height(), height);
        put(EV_ABS, ABS_MT_POSITION_X, x);
        put(EV_ABS, ABS_MT_POSITION_Y, y);
        put(EV_ABS, ABS_X, x);
        put(EV_ABS, ABS_Y, y);
    }

    // ---- keyboard ----

    /**
     * A key press or release; false when there is no Linux key code for it. The volume keys stay the tablet's (they set the
     * volume of the guest's sound, GuestAudio, with macOS's own volume on top). The language key, if Android lets it through,
     * becomes Ctrl+Space (macOS's "previous input source"); keys with nothing to send are logged once each.
     */
    synchronized boolean key(KeyEvent e) {
        int k = e.getKeyCode();
        if (k == KeyEvent.KEYCODE_VOLUME_UP || k == KeyEvent.KEYCODE_VOLUME_DOWN || k == KeyEvent.KEYCODE_VOLUME_MUTE) return false;
        if (k == KeyEvent.KEYCODE_LANGUAGE_SWITCH && keyboard != null) {
            if (e.getAction() == KeyEvent.ACTION_DOWN && e.getRepeatCount() == 0) {
                for (int[] step : new int[][] {{29, 1}, {57, 1}, {57, 0}, {29, 0}}) {   // KEY_LEFTCTRL, KEY_SPACE
                    put(EV_KEY, step[0], step[1]);
                    flush(keyboard);
                }
            }
            return true;
        }
        int code = linuxKey(e);
        if (code == 0 && e.getAction() == KeyEvent.ACTION_DOWN && k >= 0 && !unsent.get(k)) {
            unsent.set(k);
            Log.i(TAG, "input: no guest key for " + KeyEvent.keyCodeToString(k) + " (scan code " + e.getScanCode() + ")");
        }
        if (code == 0 || keyboard == null) return false;
        int action = e.getAction();
        if (action == KeyEvent.ACTION_MULTIPLE) return false;
        int value = action == KeyEvent.ACTION_UP ? 0 : e.getRepeatCount() > 0 ? 2 : 1;
        put(EV_KEY, code, value);
        flush(keyboard);
        return true;
    }

    /** Text from the soft keyboard: each US-layout character as its key, with shift where it needs it. */
    synchronized void text(CharSequence s) {
        for (int i = 0; i < s.length(); i++) {
            int c = s.charAt(i);
            int code = charKey(c);
            if (code == 0) continue;
            boolean shift = (code & SHIFT) != 0;
            code &= ~SHIFT;
            if (shift) { put(EV_KEY, KEY_LEFTSHIFT, 1); flush(keyboard); }
            put(EV_KEY, code, 1);
            flush(keyboard);
            put(EV_KEY, code, 0);
            flush(keyboard);
            if (shift) { put(EV_KEY, KEY_LEFTSHIFT, 0); flush(keyboard); }
        }
    }

    synchronized void backspace(int count) {
        for (int i = 0; i < count; i++) {
            put(EV_KEY, KEY_BACKSPACE, 1);
            flush(keyboard);
            put(EV_KEY, KEY_BACKSPACE, 0);
            flush(keyboard);
        }
    }

    private static final int SHIFT = 0x10000;
    private static final String LETTERS = "abcdefghijklmnopqrstuvwxyz";
    private static final int[] LETTER_KEYS = {30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
    private static final String DIGITS = "1234567890", SHIFTED_DIGITS = "!@#$%^&*()";
    private static final String PUNCTUATION = "-=[]\\;'`,./", SHIFTED_PUNCTUATION = "_+{}|:\"~<>?";
    private static final int[] PUNCTUATION_KEYS = {12, 13, 26, 27, 43, 39, 40, 41, 51, 52, 53};

    private static int charKey(int c) {
        int at;
        if ((at = LETTERS.indexOf(c)) >= 0) return LETTER_KEYS[at];
        if ((at = LETTERS.indexOf(Character.toLowerCase(c))) >= 0) return LETTER_KEYS[at] | SHIFT;
        if ((at = DIGITS.indexOf(c)) >= 0) return 2 + at;
        if ((at = SHIFTED_DIGITS.indexOf(c)) >= 0) return (2 + at) | SHIFT;
        if ((at = PUNCTUATION.indexOf(c)) >= 0) return PUNCTUATION_KEYS[at];
        if ((at = SHIFTED_PUNCTUATION.indexOf(c)) >= 0) return PUNCTUATION_KEYS[at] | SHIFT;
        switch (c) {
            case ' ': return 57;
            case '\n': return 28;
            case '\t': return 15;
            default: return 0;
        }
    }

    /**
     * The Linux key code: a hardware keyboard's scan code is one already; the soft keyboard's key events have none, so its
     * Android key codes are translated.
     */
    private static int linuxKey(KeyEvent e) {
        int scan = e.getScanCode();
        if (scan > 0 && scan < 256) return scan;   // AVFInput's keyboard report has no usage for higher Linux codes
        int k = e.getKeyCode();
        if (k >= KeyEvent.KEYCODE_A && k <= KeyEvent.KEYCODE_Z) return LETTER_KEYS[k - KeyEvent.KEYCODE_A];
        if (k >= KeyEvent.KEYCODE_1 && k <= KeyEvent.KEYCODE_9) return 2 + (k - KeyEvent.KEYCODE_1);
        if (k >= KeyEvent.KEYCODE_F1 && k <= KeyEvent.KEYCODE_F10) return 59 + (k - KeyEvent.KEYCODE_F1);
        switch (k) {
            case KeyEvent.KEYCODE_0: return 11;
            case KeyEvent.KEYCODE_ENTER: return 28;
            case KeyEvent.KEYCODE_NUMPAD_ENTER: return 96;
            case KeyEvent.KEYCODE_DEL: return 14;
            case KeyEvent.KEYCODE_FORWARD_DEL: return 111;
            case KeyEvent.KEYCODE_TAB: return 15;
            case KeyEvent.KEYCODE_SPACE: return 57;
            case KeyEvent.KEYCODE_ESCAPE: return 1;
            case KeyEvent.KEYCODE_MINUS: return 12;
            case KeyEvent.KEYCODE_EQUALS: return 13;
            case KeyEvent.KEYCODE_LEFT_BRACKET: return 26;
            case KeyEvent.KEYCODE_RIGHT_BRACKET: return 27;
            case KeyEvent.KEYCODE_BACKSLASH: return 43;
            case KeyEvent.KEYCODE_SEMICOLON: return 39;
            case KeyEvent.KEYCODE_APOSTROPHE: return 40;
            case KeyEvent.KEYCODE_GRAVE: return 41;
            case KeyEvent.KEYCODE_COMMA: return 51;
            case KeyEvent.KEYCODE_PERIOD: return 52;
            case KeyEvent.KEYCODE_SLASH: return 53;
            case KeyEvent.KEYCODE_DPAD_UP: return 103;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 108;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 105;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 106;
            case KeyEvent.KEYCODE_MOVE_HOME: return 102;
            case KeyEvent.KEYCODE_MOVE_END: return 107;
            case KeyEvent.KEYCODE_PAGE_UP: return 104;
            case KeyEvent.KEYCODE_PAGE_DOWN: return 109;
            case KeyEvent.KEYCODE_INSERT: return 110;
            case KeyEvent.KEYCODE_SHIFT_LEFT: return 42;
            case KeyEvent.KEYCODE_SHIFT_RIGHT: return 54;
            case KeyEvent.KEYCODE_CTRL_LEFT: return 29;
            case KeyEvent.KEYCODE_CTRL_RIGHT: return 97;
            case KeyEvent.KEYCODE_ALT_LEFT: return 56;
            case KeyEvent.KEYCODE_ALT_RIGHT: return 100;
            case KeyEvent.KEYCODE_META_LEFT: return 125;
            case KeyEvent.KEYCODE_META_RIGHT: return 126;
            case KeyEvent.KEYCODE_CAPS_LOCK: return 58;
            case KeyEvent.KEYCODE_F11: return 87;
            case KeyEvent.KEYCODE_F12: return 88;
            default: return 0;
        }
    }
}

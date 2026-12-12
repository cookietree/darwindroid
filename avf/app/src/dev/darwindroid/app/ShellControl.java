// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.Paint;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.MotionEvent;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;

/**
 * Control over adb that works while the activity is stopped (screen off), as long as the app's process runs:
 *
 *   am broadcast -a dev.darwindroid.app.CONTROL -p dev.darwindroid.app --es console 'TEXT\r'      (as the activity's console extra)
 *       --es gpuserver PORT | --es gpuapps FIRST-LAST                                    (as the activity's extras)
 *       --es snap NAME            the guest framebuffer to files/snap-NAME.png (run-as dev.darwindroid.app cat files/snap-NAME.png)
 *       --es displaysnap NAME     the display the tablet's GPU shows (WS2: WindowServer composited in the app) to
 *                                 files/display-NAME.bmp, its last frame also while the screen is off (RemoteGpu.snap)
 *       --es tap X,Y              a touch in guest pixels
 *       --es drag X1,Y1,X2,Y2[,MS] a touch moved from one point to the other over MS (default 1000) milliseconds
 *
 * Senders must hold android.permission.DUMP, which the shell (adb) has and apps do not. Activity intents are held back while the
 * activity is stopped; broadcasts are not.
 */
final class ShellControl extends BroadcastReceiver {
    static final String ACTION = "dev.darwindroid.app.CONTROL";
    private static final String TAG = "DarwinDroid";

    /** What the receiver needs from the activity. */
    interface Host {
        void handleExtras(Intent intent);     // console, gpuserver, gpuapps
        GuestScreen screen();                 // null before the VM has a framebuffer
        void touch(MotionEvent e);            // in guest pixels
        File filesDir();
    }

    private final Host host;
    private final Handler main = new Handler(Looper.getMainLooper());

    private ShellControl(Host host) {
        this.host = host;
    }

    static ShellControl register(Context context, Host host) {
        ShellControl control = new ShellControl(host);
        context.registerReceiver(control, new IntentFilter(ACTION), android.Manifest.permission.DUMP, null,
                Context.RECEIVER_EXPORTED);
        return control;
    }

    @Override
    public void onReceive(Context context, Intent intent) {
        host.handleExtras(intent);
        String snap = intent.getStringExtra("snap");
        if (snap != null) {
            if (!snap.matches("[A-Za-z0-9_.-]{1,64}")) Log.w(TAG, "control: bad snap name " + snap);
            else new Thread(() -> snap(snap), "DarwinDroid-snap").start();
        }
        String displaySnap = intent.getStringExtra("displaysnap");
        if (displaySnap != null) {
            if (!displaySnap.matches("[A-Za-z0-9_.-]{1,64}")) Log.w(TAG, "control: bad displaysnap name " + displaySnap);
            else new Thread(() -> Log.i(TAG, "control: " + RemoteGpu.snap(new File(host.filesDir(), "display-" + displaySnap + ".bmp"))),
                    "DarwinDroid-displaysnap").start();
        }
        String tap = intent.getStringExtra("tap");
        if (tap != null) {
            int[] p = numbers(tap, 2, 2);
            if (p != null) drag(p[0], p[1], p[0], p[1], 50);
        }
        String drag = intent.getStringExtra("drag");
        if (drag != null) {
            int[] p = numbers(drag, 4, 5);
            if (p != null) drag(p[0], p[1], p[2], p[3], p.length > 4 ? p[4] : 1000);
        }
    }

    private static int[] numbers(String text, int min, int max) {
        String[] parts = text.split(",");
        if (parts.length < min || parts.length > max) {
            Log.w(TAG, "control: expected " + min + "-" + max + " numbers: " + text);
            return null;
        }
        int[] out = new int[parts.length];
        try {
            for (int i = 0; i < parts.length; i++) out[i] = Integer.parseInt(parts[i].trim());
        } catch (NumberFormatException e) {
            Log.w(TAG, "control: not a number: " + text);
            return null;
        }
        return out;
    }

    /** DOWN at the start, a MOVE about every 16 ms along the line, UP at the end; on the main thread, as real touches arrive. */
    private void drag(int x1, int y1, int x2, int y2, int ms) {
        long down = SystemClock.uptimeMillis() + 20;
        int steps = Math.max(1, ms / 16);
        main.postAtTime(() -> event(down, down, MotionEvent.ACTION_DOWN, x1, y1), down);
        for (int i = 1; i <= steps; i++) {
            long at = down + (long) ms * i / steps;
            float x = x1 + (x2 - x1) * (float) i / steps, y = y1 + (y2 - y1) * (float) i / steps;
            main.postAtTime(() -> event(down, at, MotionEvent.ACTION_MOVE, x, y), at);
        }
        long up = down + ms + 16;
        main.postAtTime(() -> event(down, up, MotionEvent.ACTION_UP, x2, y2), up);
        Log.i(TAG, "control: touch " + x1 + "," + y1 + " -> " + x2 + "," + y2 + " over " + ms + " ms");
    }

    private void event(long down, long at, int action, float x, float y) {
        MotionEvent e = MotionEvent.obtain(down, at, action, x, y, 0);
        try {
            host.touch(e);
        } finally {
            e.recycle();
        }
    }

    /** The guest writes B,G,R,X; ARGB_8888 memory is R,G,B,A: swap red and blue, as the drawing loop does. */
    private void snap(String name) {
        GuestScreen guest = host.screen();
        if (guest == null) {
            Log.w(TAG, "control: no framebuffer yet");
            return;
        }
        Bitmap raw = Bitmap.createBitmap(guest.width, guest.height, Bitmap.Config.ARGB_8888);
        // The guest's fourth byte is padding (B8G8R8X8), often 0: as alpha it made such pixels black in the snap (the boot screen's
        // logo and progress bar), while the screen, which draws the same bytes as opaque (drawLoop), showed them right.
        raw.setHasAlpha(false);
        ByteBuffer fb = guest.pixels.duplicate();
        fb.rewind();
        raw.copyPixelsFromBuffer(fb);
        Bitmap out = Bitmap.createBitmap(guest.width, guest.height, Bitmap.Config.ARGB_8888);
        Paint swap = new Paint();
        swap.setColorFilter(new ColorMatrixColorFilter(new ColorMatrix(new float[] {
                0, 0, 1, 0, 0,
                0, 1, 0, 0, 0,
                1, 0, 0, 0, 0,
                0, 0, 0, 0, 255})));
        new Canvas(out).drawBitmap(raw, 0, 0, swap);
        File file = new File(host.filesDir(), "snap-" + name + ".png");
        try (FileOutputStream o = new FileOutputStream(file)) {
            out.compress(Bitmap.CompressFormat.PNG, 100, o);
            Log.i(TAG, "control: snap " + file + " (frame " + guest.frames + ")");
        } catch (Exception e) {
            Log.w(TAG, "control: snap failed", e);
        } finally {
            raw.recycle();
            out.recycle();
        }
    }
}

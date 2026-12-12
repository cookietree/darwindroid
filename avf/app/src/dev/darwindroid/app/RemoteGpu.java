// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Activity;
import android.graphics.Rect;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.view.Gravity;
import android.view.PointerIcon;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.widget.FrameLayout;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.PrintWriter;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.Supplier;

/**
 * The remote GPU's app half, phase 1a of avf/docs/reports/gpu-app-renderer.md: on by default for the macOS VM on vsock port PORT
 * (MainActivity's intent extra gpuserver=0 turns it off, gpuserver=PORT moves it; WS2 part 5, WindowServer on the tablet's GPU by
 * default). Once the VM runs it connects to the guest's AF_VSOCK port (where avf-gpu-probe, or anything else linked with avf/gpu/remote/guest/nmb-remote.c,
 * listens) and hands the socket to libddgpu.so, which runs the guest's bridge calls on libnmb.so. One session at a time; after each
 * it connects again. Until something listens the connection is refused: it tries again every two seconds.
 *
 * The overlay is a SurfaceView over the VM's screen view (and under the console and the bar), made when the server starts and
 * shown only while a session lasts. As the debug overlay it sits in the bottom right corner and the guest's UG_PRESENT copies a texture
 * into it; a tap toggles a third or two thirds of the screen's width. While a session shows the guest's display (WS2 part 1: WindowServer
 * with avf-gpu-ws=2, the library's displaySize() not 0) it covers the guest's picture exactly (MainActivity's shown rectangle), takes no
 * touches (they reach the screen view under it, as before) and shows Android's arrow for a mouse: macOS's cursor is in the display
 * stream's tiles under it. When the session ends it hides, and the screen view's tiles show again.
 * Each line goes to logcat (tag DarwinDroid; the library logs as DarwinDroidGpu), to files/gpuserver.txt and to the status line.
 * The apps' pool (gpu-app-renderer.md, "The apps' Metal device"): app processes in the guest (Weather, Games: AVFRemoteMetal's apps.txt with
 * the boot argument avf-gpu-apps) each listen on the first free port of POOL_FIRST..POOL_LAST for their Metal device; startPool runs
 * a thread per port that connects whenever something listens there and serves that process's session next to WindowServer's (the
 * library keeps the overlay and the display for WindowServer's session). Those sessions have no overlay.
 * The screen off and on (WS2 part 5): the overlay's surface goes when the activity stops and comes back when it starts; meanwhile the
 * library answers the guest's presentations without it and keeps the last frame, which the new surface shows at once. snap writes
 * that frame to a file (ShellControl's displaysnap), with the screen on or off.
 */
final class RemoteGpu {
    /** WindowServer's default port (AVFRemoteMetal.mm with avf-gpu-ws=2 and no flag, or $AVF_GPU_PORT): served unless gpuserver=0. */
    static final int PORT = 5100;
    /** The apps' pool (AVFRemoteMetal.mm's kAppPortFirst..kAppPortLast, metal/apps.txt): served unless gpuapps=0. */
    static final int POOL_FIRST = 5101, POOL_LAST = 5104;
    private static final AtomicBoolean busy = new AtomicBoolean(), poolBusy = new AtomicBoolean();
    /** An app's first Metal call waits for its connection (5 s by default): a pool port tries every second. */
    private static final long POOL_RETRY_MS = 1000;
    private static final long RETRY_MS = 2000;
    private static volatile String loadError;

    static {
        try {
            System.loadLibrary("nmb");
            System.loadLibrary("ddgpu");
        } catch (Throwable e) {
            loadError = e.toString();
        }
    }

    /** One session on the connected socket: returns when the guest closes it; the caller closes fd. */
    private static native String serve(int fd, String cacheDir, String logPath);
    /** The overlay's surface, or null when it goes. */
    private static native void setSurface(android.view.Surface surface);
    /** The guest's display while a session shows it (width << 16 | height), else 0 (WS2 part 1). */
    private static native int displaySize();
    /** The display's last frame to a BMP file at path (none with null): a line that says which frame and whether it was written. */
    private static native String snapDisplay(String path);

    /** snapDisplay to file, or why not (WS2 part 5); any thread. */
    static String snap(File file) {
        if (loadError != null) return "displaysnap: libddgpu.so not loaded: " + loadError;
        try {
            return snapDisplay(file.getPath());
        } catch (UnsatisfiedLinkError e) {   // a libddgpu.so before WS2 part 5
            return "displaysnap: this libddgpu.so has no snapDisplay: " + e;
        }
    }

    private RemoteGpu() {}

    /** shown: where the guest's picture is in root (MainActivity's screen view fills root), for the overlay that shows the display. */
    static void start(Activity activity, FrameLayout root, VmRunner runner, int port, VmRunner.Listener listener, Supplier<Rect> shown) {
        if (port < 1024) {   // virtmgr refuses privileged ports
            listener.onState("gpuserver: port " + port + " not allowed (1024 or more)");
            return;
        }
        if (loadError != null) {
            listener.onState("gpuserver: libddgpu.so not loaded (was the APK built with GPU_LIBS?): " + loadError);
            return;
        }
        if (!busy.compareAndSet(false, true)) {
            listener.onState("gpuserver: already running");
            return;
        }
        Overlay overlay = new Overlay(activity, root, shown);
        File files = activity.getFilesDir();
        File cache = new File(files, "nmb-cache");
        cache.mkdirs();
        Thread t = new Thread(() -> {
            try {
                run(activity, overlay, runner, port, cache, new File(files, "gpuserver.txt"), listener);
            } finally {
                busy.set(false);
            }
        }, "darwindroid-gpuserver");
        t.setDaemon(true);
        t.start();
    }

    /**
     * The apps' pool (see the class comment): a thread per port of first..last, each connecting whenever an app process listens there
     * (every POOL_RETRY_MS; a refusal is not logged) and serving its session; once per process.
     */
    static void startPool(Activity activity, VmRunner runner, int first, int last, VmRunner.Listener listener) {
        if (first < 1024 || last < first || last - first >= 16) {
            listener.onState("gpuapps: ports " + first + "-" + last + " not allowed (1024 or more, at most 16)");
            return;
        }
        if (loadError != null) {
            listener.onState("gpuapps: libddgpu.so not loaded (was the APK built with GPU_LIBS?): " + loadError);
            return;
        }
        if (!poolBusy.compareAndSet(false, true)) {
            listener.onState("gpuapps: already running");
            return;
        }
        File files = activity.getFilesDir();
        File cache = new File(files, "nmb-cache");
        cache.mkdirs();
        File out = new File(files, "gpuserver.txt");
        PrintWriter file;
        try {
            file = new PrintWriter(new FileOutputStream(out, true), true);
        } catch (IOException e) {
            Log.e(MainActivity.TAG, "gpuapps: " + out, e);
            poolBusy.set(false);
            return;
        }
        Line log = text -> {
            Log.i(MainActivity.TAG, "gpuapps: " + text);
            synchronized (file) {
                file.println(text);
            }
            listener.onState("gpuapps: " + text);
        };
        log.line("the apps' pool: waiting for app processes on vsock ports " + first + "-" + last + " (" + new java.util.Date() + ")");
        for (int port = first; port <= last; port++) {
            final int p = port;
            Thread t = new Thread(() -> servePort(runner, p, cache, out, log), "darwindroid-gpuapps-" + port);
            t.setDaemon(true);
            t.start();
        }
    }

    /** One port of the apps' pool, for as long as the process lives. */
    private static void servePort(VmRunner runner, int port, File cache, File out, Line log) {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DISPLAY);
        for (;;) {
            ParcelFileDescriptor pfd = null;
            try {
                if (runner.isRunning()) pfd = runner.connectVsock(port);
            } catch (Exception e) {
                // Refused: no app process listens on this port now (the usual case).
            }
            if (pfd == null) {
                try {
                    Thread.sleep(POOL_RETRY_MS);
                } catch (InterruptedException e) {
                    return;
                }
                continue;
            }
            log.line("port " + port + ": an app process connected");
            String summary;
            try (ParcelFileDescriptor connection = pfd) {
                summary = serve(connection.getFd(), cache.getPath(), out.getPath());   // the library appends its lines too
            } catch (IOException e) {
                summary = "close: " + e;
            }
            log.line("port " + port + ": " + summary);
        }
    }

    /**
     * The overlay and its two places (see the class comment). On the UI thread; while a session lasts it looks every 200 ms whether the
     * session shows the display and where the guest's picture is, and moves accordingly.
     */
    private static final class Overlay implements Runnable {
        private final Activity activity;
        private final SurfaceView view;
        private final Supplier<Rect> shown;
        private final int width;
        private final View.OnClickListener toggle;
        private boolean watching;
        private Rect covered;   // the guest's picture while the overlay shows the display, else null (the corner)

        Overlay(Activity activity, FrameLayout root, Supplier<Rect> shown) {
            this.activity = activity;
            this.shown = shown;
            view = new SurfaceView(activity);
            view.setZOrderMediaOverlay(true);   // over the VM's screen (itself a SurfaceView), under the bar and the console
            view.setVisibility(View.GONE);
            width = activity.getResources().getDisplayMetrics().widthPixels;
            toggle = v -> {
                FrameLayout.LayoutParams p = (FrameLayout.LayoutParams) v.getLayoutParams();
                boolean big = p.width > width / 2;
                p.width = big ? width / 3 : width * 2 / 3;
                p.height = p.width * 10 / 16;
                v.setLayoutParams(p);
            };
            view.setOnClickListener(toggle);
            view.getHolder().addCallback(new SurfaceHolder.Callback() {
                @Override public void surfaceCreated(SurfaceHolder h) { setSurface(h.getSurface()); }
                @Override public void surfaceChanged(SurfaceHolder h, int format, int w, int hh) {}
                @Override public void surfaceDestroyed(SurfaceHolder h) { setSurface(null); }   // waits for a post in progress
            });
            // Right above the screen view: the console, the bar and its handle stay over it (a SurfaceView clears its rectangle in
            // the window for its surface, which would hide the views drawn before it).
            root.addView(view, Math.min(1, root.getChildCount()), corner());
        }

        private FrameLayout.LayoutParams corner() {
            FrameLayout.LayoutParams small = new FrameLayout.LayoutParams(width / 3, width / 3 * 10 / 16, Gravity.BOTTOM | Gravity.END);
            small.setMargins(0, 0, 24, 24);
            return small;
        }

        /** A session began: shown, and watching for the display. */
        void begin() {
            view.setVisibility(View.VISIBLE);
            watching = true;
            run();
        }

        /** The session ended: hidden, back in the corner. */
        void end() {
            watching = false;
            view.removeCallbacks(this);
            view.setVisibility(View.GONE);
            place(null);
        }

        @Override public void run() {
            if (!watching) return;
            Rect picture = displaySize() != 0 ? shown.get() : null;
            place(picture != null && !picture.isEmpty() ? picture : null);
            view.postDelayed(this, 200);
        }

        private void place(Rect picture) {
            if (picture == null ? covered == null : picture.equals(covered)) return;
            covered = picture == null ? null : new Rect(picture);
            if (picture == null) {
                view.setLayoutParams(corner());
                view.setOnClickListener(toggle);
                view.setPointerIcon(null);   // the screen view's: none, macOS draws its own
                return;
            }
            FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(picture.width(), picture.height(), Gravity.TOP | Gravity.START);
            p.setMargins(picture.left, picture.top, 0, 0);
            view.setOnClickListener(null);
            view.setClickable(false);   // touches and the mouse go on to the screen view (GuestInput, GuestPointer)
            view.setPointerIcon(PointerIcon.getSystemIcon(activity, PointerIcon.TYPE_ARROW));
            view.setLayoutParams(p);
        }
    }

    private static void run(Activity activity, Overlay overlay, VmRunner runner, int port, File cache, File out,
                            VmRunner.Listener listener) {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY);
        try (PrintWriter file = new PrintWriter(new FileOutputStream(out, true), true)) {
            Line log = text -> {
                Log.i(MainActivity.TAG, "gpuserver: " + text);
                file.println(text);
                listener.onState("gpuserver: " + text);
            };
            log.line("waiting for the guest on vsock port " + port + " (" + new java.util.Date() + ")");
            long nextReport = 0;
            for (;;) {
                ParcelFileDescriptor pfd = null;
                try {
                    if (runner.isRunning()) pfd = runner.connectVsock(port);
                } catch (Exception e) {
                    // Refused (nothing listens yet: the guest's vsock domain answers with a reset) or the VM not up yet.
                    if (System.currentTimeMillis() >= nextReport) {
                        Log.i(MainActivity.TAG, "gpuserver: port " + port + " not ready: " + e);
                        nextReport = System.currentTimeMillis() + 60_000;
                    }
                }
                if (pfd == null) {
                    try {
                        Thread.sleep(RETRY_MS);
                    } catch (InterruptedException e) {
                        return;
                    }
                    continue;
                }
                log.line("connected");
                activity.runOnUiThread(overlay::begin);
                String summary;
                try (ParcelFileDescriptor connection = pfd) {
                    summary = serve(connection.getFd(), cache.getPath(), out.getPath());   // the library appends its lines too
                } catch (IOException e) {
                    summary = "close: " + e;
                }
                activity.runOnUiThread(overlay::end);
                log.line(summary);
                nextReport = 0;
            }
        } catch (IOException e) {
            Log.e(MainActivity.TAG, "gpuserver: " + out, e);
        }
    }

    private interface Line {
        void line(String text);
    }
}

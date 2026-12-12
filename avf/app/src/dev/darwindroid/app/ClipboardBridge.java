// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.Uri;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.os.PersistableBundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Locale;

/**
 * The clipboard shared with the macOS guest (avf/docs/reports/clipboard.md): copy on one side, paste on the other, text and pictures.
 * Once the VM runs this connects to the guest's AF_VSOCK port 5410, where ddclipd (avf/clip, started by a LaunchDaemon in the Mac
 * user's session) listens, and
 *
 *   - puts what the guest copied on Android's clipboard: allowed at any time, also while another app is in front;
 *   - sends Android's clipboard to the guest. Since Android 10 an app can read the clipboard only while its window has the input
 *     focus, so it is read when the window gains the focus (MainActivity.onWindowFocusChanged), when the clipboard changes while
 *     it has the focus, and when a session starts.
 *
 * A clip that came from the guest is not sent back, and one already sent is not sent again: ClipPeer.Sync compares content, and
 * the clipboard's time stamp spares reading an unchanged clip at all (Android shows "pasted from clipboard" for every read of another
 * app's clip). A picture reaches Android's clipboard as a content URI (ClipboardProvider) and leaves it as PNG.
 *
 * On by default for the macOS VM: intent extra clip=0 turns it off, clip=PORT moves it. Lines go to logcat (tag DarwinDroid, "clip:")
 * and the main ones to the status line; they say formats and lengths, never what was copied. A session ends when either side
 * closes (the Mac user logging out, the guest shutting down); the app connects again every second, every five after three minutes.
 */
final class ClipboardBridge {
    private static final String LABEL = "macOS";
    private static ClipboardBridge instance;
    private static volatile boolean focused;

    private final Context context;
    private final VmRunner runner;
    private final int port;
    private final VmRunner.Listener listener;
    private final ClipboardManager clipboard;
    private final ClipboardManager.OnPrimaryClipChangedListener changed = () -> post("changed");
    private final HandlerThread worker = new HandlerThread("darwindroid-clip");
    private Handler handler;
    private Thread net;
    private volatile boolean stopped;
    private volatile ClipPeer.Session session;
    private volatile ParcelFileDescriptor connection;
    // The worker's: what the two clipboards agree on, and the time stamp of the Android clip last looked at.
    private ClipPeer.Sync sync = new ClipPeer.Sync();
    private long lastStamp;

    private ClipboardBridge(Context context, VmRunner runner, int port, VmRunner.Listener listener) {
        this.context = context.getApplicationContext();
        this.runner = runner;
        this.port = port;
        this.listener = listener;
        this.clipboard = context.getSystemService(ClipboardManager.class);
    }

    /** Starts (or moves to another port) the shared clipboard; extra clip=0 stops it. Called on the main thread. */
    static synchronized void start(Activity activity, VmRunner runner, Intent intent, VmRunner.Listener listener) {
        if (runner == null) return;
        String extra = intent.getStringExtra("clip");
        int port;
        try {
            port = extra != null ? Integer.parseInt(extra.trim()) : ClipPeer.PORT;
        } catch (NumberFormatException e) {
            listener.onState("clip: not a port: " + extra);
            return;
        }
        if (instance != null && instance.port == port && instance.runner == runner) return;
        stop();
        if (port == 0) return;
        if (port < 1024) {   // virtmgr refuses privileged ports
            listener.onState("clip: port " + port + " not allowed (1024 or more)");
            return;
        }
        focused = activity.hasWindowFocus();
        instance = new ClipboardBridge(activity, runner, port, listener);
        instance.begin();
    }

    static synchronized void stop() {
        ClipboardBridge b = instance;
        instance = null;
        if (b == null) return;
        b.stopped = true;
        b.clipboard.removePrimaryClipChangedListener(b.changed);
        ParcelFileDescriptor c = b.connection;
        try {
            if (c != null) c.close();   // ends the session's blocking read
        } catch (IOException ignored) {
        }
        if (b.net != null) b.net.interrupt();
        b.worker.quitSafely();
    }

    /** The activity's window gained or lost the input focus: with it the app may read Android's clipboard. */
    static void focus(boolean has) {
        focused = has;
        ClipboardBridge b;
        synchronized (ClipboardBridge.class) {
            b = instance;
        }
        if (has && b != null) b.post("focus");
    }

    private void begin() {
        worker.start();
        handler = new Handler(worker.getLooper());
        clipboard.addPrimaryClipChangedListener(changed);
        net = new Thread(this::netLoop, "darwindroid-clip-net");
        net.setDaemon(true);
        net.start();
    }

    private void line(String text, boolean status) {
        Log.i(MainActivity.TAG, "clip: " + text);
        if (status) listener.onState("clip: " + text);
    }

    private void post(String why) {
        if (!stopped) handler.post(() -> pull(why));
    }

    // ---- Android's clipboard to the guest (the worker thread) ----

    private void pull(String why) {
        ClipPeer.Session s = session;
        if (s == null || !focused) return;
        try {
            ClipDescription description = clipboard.getPrimaryClipDescription();
            if (description == null) return;   // empty, or Android refuses after all
            long stamp = description.getTimestamp();
            if (stamp != 0 && stamp == lastStamp) return;
            ClipData data = clipboard.getPrimaryClip();
            if (data == null || data.getItemCount() == 0) return;
            lastStamp = stamp;
            ClipData.Item item = data.getItemAt(0);
            Uri uri = item.getUri();
            if (uri != null && ClipboardProvider.AUTHORITY.equals(uri.getAuthority())) return;   // the guest's own picture
            ClipPeer.Clip clip = new ClipPeer.Clip();
            CharSequence text = item.getText();
            if (text != null && text.length() > 0) {
                byte[] bytes = text.length() <= s.maxPayload() ? text.toString().getBytes(StandardCharsets.UTF_8) : null;
                if (bytes == null || bytes.length > s.maxPayload()) {
                    line("text of " + (bytes != null ? bytes.length + " bytes" : text.length() + " characters") + " is over the limit ("
                            + s.maxPayload() + " bytes): not sent", false);
                } else {
                    clip.text = bytes;
                }
            }
            if (uri != null && s.takes(ClipPeer.FMT_PNG) && isImage(description, uri)) clip.png = readPng(uri, s.maxPayload());
            PersistableBundle extras = description.getExtras();
            clip.sensitive = extras != null && extras.getBoolean(ClipDescription.EXTRA_IS_SENSITIVE, false);
            if (clip.isEmpty() || !sync.shouldSend(clip)) return;
            if (s.send(clip)) line("to the guest (" + why + "): " + clip, false);
        } catch (IOException e) {
            line("sending failed: " + e, false);   // the reader ends the session
        } catch (RuntimeException e) {   // SecurityException from a clip's provider, and the like
            line("reading Android's clipboard failed: " + e.getClass().getSimpleName(), false);
        }
    }

    private boolean isImage(ClipDescription description, Uri uri) {
        if (description.hasMimeType("image/*")) return true;
        String type = context.getContentResolver().getType(uri);
        return type != null && type.startsWith("image/");
    }

    /** The picture behind a clip's URI as PNG, or null (too large, unreadable; logged). */
    private byte[] readPng(Uri uri, int limit) {
        byte[] bytes;
        try (InputStream in = context.getContentResolver().openInputStream(uri)) {
            if (in == null) return null;
            ByteArrayOutputStream all = new ByteArrayOutputStream();
            byte[] piece = new byte[64 << 10];
            for (int n; (n = in.read(piece)) > 0; ) {
                all.write(piece, 0, n);
                if (all.size() > limit) {
                    line("a picture of more than " + limit + " bytes is over the limit: not sent", false);
                    return null;
                }
            }
            bytes = all.toByteArray();
        } catch (IOException | RuntimeException e) {
            line("the clip's picture cannot be read: " + e.getClass().getSimpleName(), false);
            return null;
        }
        if (bytes.length > 8 && bytes[0] == (byte) 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') return bytes;
        try {   // JPEG, WebP and the like: the wire carries PNG only
            Bitmap bitmap = BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
            if (bitmap == null) {
                line("the clip's picture (" + bytes.length + " bytes) is in no format Android decodes: not sent", false);
                return null;
            }
            ByteArrayOutputStream png = new ByteArrayOutputStream();
            bitmap.compress(Bitmap.CompressFormat.PNG, 100, png);
            bitmap.recycle();
            if (png.size() > limit) {
                line("a picture of " + png.size() + " bytes as PNG is over the limit (" + limit + "): not sent", false);
                return null;
            }
            return png.toByteArray();
        } catch (OutOfMemoryError e) {
            line("a picture of " + bytes.length + " bytes is too large to convert to PNG: not sent", false);
            return null;
        }
    }

    // ---- the guest's clipboard to Android (the worker thread) ----

    private void apply(ClipPeer.Clip clip) {
        try {
            ArrayList<String> types = new ArrayList<>();
            CharSequence text = null;
            Uri uri = null;
            if (clip.text != null && clip.text.length > 0) {
                text = new String(clip.text, StandardCharsets.UTF_8);
                types.add(ClipDescription.MIMETYPE_TEXT_PLAIN);
            }
            if (clip.png != null && clip.png.length > 0) {
                uri = ClipboardProvider.store(context, clip.png);
                types.add("image/png");
            }
            ClipDescription description = new ClipDescription(LABEL, types.toArray(new String[0]));
            if (clip.sensitive) {   // Android then hides it in the clipboard's preview
                PersistableBundle extras = new PersistableBundle();
                extras.putBoolean(ClipDescription.EXTRA_IS_SENSITIVE, true);
                description.setExtras(extras);
            }
            // The change listener's pull runs on this thread after this, and finds the clip known.
            sync.applied(clip);
            clipboard.setPrimaryClip(new ClipData(description, new ClipData.Item(text, null, uri)));
            if (focused) {
                ClipDescription now = clipboard.getPrimaryClipDescription();
                if (now != null && LABEL.contentEquals(String.valueOf(now.getLabel()))) lastStamp = now.getTimestamp();
            }
            line("from the guest: " + clip, false);
        } catch (IOException | RuntimeException e) {
            line("setting Android's clipboard failed (" + clip + "): " + e, false);
        }
    }

    // ---- the connection ----

    private void netLoop() {
        line("waiting for ddclipd on vsock port " + port, false);
        long started = System.currentTimeMillis(), nextReport = 0;
        while (!stopped) {
            ParcelFileDescriptor pfd = null;
            try {
                if (runner.isRunning()) pfd = runner.connectVsock(port);
            } catch (Exception e) {
                // Refused: ddclipd does not listen yet (it starts when the Mac user's session does) or is not installed.
                if (System.currentTimeMillis() >= nextReport) {
                    line("port " + port + " not ready: " + e, false);
                    nextReport = System.currentTimeMillis() + 60_000;
                }
            }
            if (pfd == null) {
                if (!pause(System.currentTimeMillis() - started < 180_000 ? 1000 : 5000)) return;
                continue;
            }
            connection = pfd;
            long t0 = System.nanoTime();
            ClipPeer.Session s = new ClipPeer.Session(channel(pfd.getFileDescriptor()));
            String end;
            try {
                ClipPeer.Hello hello = s.handshake();
                line("connected: " + hello, true);
                handler.post(() -> {   // a new session knows nothing of the one before (the Mac user may have logged in anew)
                    sync = new ClipPeer.Sync();
                    lastStamp = 0;
                    session = s;
                    if (!hello.pending()) pull("connected");
                });
                s.run(clip -> handler.post(() -> apply(clip)));
                end = "closed";
            } catch (EOFException e) {
                end = "the guest closed the connection";
            } catch (IOException e) {
                end = stopped ? "stopped" : e.toString();
            }
            handler.post(() -> {
                if (session == s) session = null;
            });
            connection = null;
            try {
                pfd.close();
            } catch (IOException ignored) {
            }
            line(String.format(Locale.ROOT, "session ended after %.1f s (%s): %d clips to the guest, %d from it",
                    (System.nanoTime() - t0) / 1e9, end, s.clipsOut, s.clipsIn), true);
            started = System.currentTimeMillis();
            nextReport = 0;
            if (!pause(1000)) return;
        }
    }

    private boolean pause(long ms) {
        try {
            Thread.sleep(ms);
            return !stopped;
        } catch (InterruptedException e) {
            return false;
        }
    }

    private static ClipPeer.Channel channel(FileDescriptor fd) {
        return new ClipPeer.Channel() {
            @Override
            public int read(ByteBuffer buffer) throws IOException {
                try {
                    int n = Os.read(fd, buffer);
                    return n == 0 ? -1 : n;
                } catch (ErrnoException e) {
                    throw e.rethrowAsIOException();
                }
            }

            @Override
            public int write(ByteBuffer buffer) throws IOException {
                try {
                    return Os.write(fd, buffer);
                } catch (ErrnoException e) {
                    throw e.rethrowAsIOException();
                }
            }
        };
    }
}

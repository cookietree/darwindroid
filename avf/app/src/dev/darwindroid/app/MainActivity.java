// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ShortcutInfo;
import android.content.pm.ShortcutManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.os.Bundle;
import android.text.InputType;
import android.util.Log;
import android.view.Gravity;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.List;

/**
 * One screen: the guest's framebuffer (from the display stream), touches on it as the VM's touch screen and keys as its
 * keyboard (GuestInput), and the serial console as text over it (hidden at first), which keys can go to instead.
 */
public class MainActivity extends Activity implements VmRunner.Listener, GuestScreen.Listener {
    static final String TAG = "DarwinDroid";
    private static final int CONSOLE_KEEP = 16000;

    /** The process's one VM: a second activity must not start another on the same macos.img. */
    private static VmRunner current;

    private GuestScreen guest;
    private GuestInput input;
    private GuestPointer pointer;           // a mouse or touchpad as the VM's pointer (on unless intent extra pointer=0)
    private ShellControl control;
    private String label = "macOS VM";
    private volatile Rect shown;            // where the guest's picture is on the screen view
    private boolean keysToGuest = true;     // keys to the VM's keyboard, else to the serial console
    private volatile boolean dirty = true;
    private VmRunner runner;
    private SurfaceView screen;
    private TextView console;
    private TextView status;
    private LinearLayout bar;
    private KeyView keys;
    private final StringBuilder consoleText = new StringBuilder();
    private final Utf8Stream decoder = new Utf8Stream();
    private volatile boolean drawing;
    private Thread drawThread;
    private boolean uiPosted;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        screen = new SurfaceView(this);
        root.addView(screen, new FrameLayout.LayoutParams(-1, -1));

        console = new TextView(this);
        console.setTypeface(Typeface.MONOSPACE);
        console.setTextSize(11);
        console.setTextColor(0xffd0d0d0);
        console.setBackgroundColor(0xb0000000);
        console.setGravity(Gravity.BOTTOM);
        console.setPadding(12, 8, 12, 8);
        console.setVisibility(View.GONE);
        FrameLayout.LayoutParams cl = new FrameLayout.LayoutParams(-1, -1);
        cl.topMargin = 96;
        root.addView(console, cl);

        bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setBackgroundColor(0x80000000);
        status = new TextView(this);
        status.setTextColor(Color.WHITE);
        status.setPadding(16, 0, 16, 0);
        status.setGravity(Gravity.CENTER_VERTICAL);
        bar.addView(status, new LinearLayout.LayoutParams(0, -1, 1));
        bar.addView(button("Console", v -> console.setVisibility(
                console.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE)));
        bar.addView(button("Keyboard", v -> showKeyboard()));
        Button target = button(keysToGuest ? "Keys: macOS" : "Keys: console", null);
        target.setOnClickListener(v -> {
            keysToGuest = !keysToGuest;
            target.setText(keysToGuest ? "Keys: macOS" : "Keys: console");
        });
        bar.addView(target);
        bar.addView(button("Mouse", v -> onState(pointer != null ? pointer.toggleCapture() : "mouse: off (the VM was started with --es pointer 0)")));
        bar.addView(button("Ctrl-C", v -> send(new byte[] {3})));
        bar.addView(button("Files", v -> {   // the shared folder (TabletFiles): All files access, else its state
            if (TabletFiles.denied() != null) TabletFiles.openSettings(this);
            else onState(TabletFiles.state());
        }));
        bar.addView(button("Stop", v -> stopVm()));
        root.addView(bar, new FrameLayout.LayoutParams(-1, 96, Gravity.TOP));
        // The bar covers the guest's menu bar: it hides when the guest's screen comes up, and this handle on the left edge (where
        // macOS draws nothing by default) brings it back.
        Button handle = button("≡", v -> bar.setVisibility(bar.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE));
        handle.setAlpha(0.45f);
        root.addView(handle, new FrameLayout.LayoutParams(112, 112, Gravity.START | Gravity.CENTER_VERTICAL));

        keys = new KeyView(this);
        root.addView(keys, new FrameLayout.LayoutParams(1, 1));
        setContentView(root);
        keys.requestFocus();

        screen.setOnTouchListener((v, e) -> {
            if (pointer != null && pointer.motion(e, shown)) return true;
            if (input != null) input.touch(e, shown);
            return true;
        });
        screen.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder h) { startDrawing(h); }
            @Override public void surfaceChanged(SurfaceHolder h, int f, int w, int hh) {}
            @Override public void surfaceDestroyed(SurfaceHolder h) { stopDrawing(); }
        });
        publishShortcuts();
        // The OS library (OsLibraryActivity, avf/docs/bring-your-own-macos.md): the bar's Settings button, and when the user has to choose
        // among installed systems (no dir, firmware or boot extra), its list instead of this activity, which starts nothing then.
        if (OsLibraryActivity.attach(this, bar)) return;
        VmService.start(this);
        startVm();
        startRemoteGpu(getIntent(), true);
        startRemoteGpuApps(getIntent(), true);
        startGuestAudio(getIntent());
        startNet(getIntent());
        ClipboardBridge.start(this, current, getIntent(), this);   // the shared clipboard (avf/clip): extra clip=0|PORT
        startGuestPower(getIntent());
        startGuestCamera(getIntent());
        if (TabletFiles.denied() != null) onState(TabletFiles.state());
        control = ShellControl.register(this, new ShellControl.Host() {
            @Override public void handleExtras(Intent intent) { runOnUiThread(() -> MainActivity.this.handleExtras(intent)); }
            @Override public GuestScreen screen() { return guest; }
            @Override public void touch(android.view.MotionEvent e) {
                if (input != null && guest != null) input.touch(e, new Rect(0, 0, guest.width, guest.height));
            }
            @Override public File filesDir() { return getFilesDir(); }
        });
    }

    /**
     * The remote GPU's app half (RemoteGpu, libddgpu.so) for WindowServer (avf-gpu-ws=2: the guest's display composited and shown from
     * the tablet's GPU, the overlay laid over where the screen view draws the guest: shown), avf-gpu-probe or another nmb-remote client
     * in the guest. On by default for the macOS VM on vsock port 5100 (RemoteGpu.PORT; WS2 part 5, gpu-app-renderer.md "WS2 part 5"),
     * so that WindowServer's gate (with its boot argument avf-gpu-ws=2, without a flag) finds the app at every boot; without it the
     * guest composites on its CPU as before. Intent extra gpuserver=0 turns it off, gpuserver=PORT moves it. first: the activity's
     * own intent; a later one (onNewIntent, ShellControl) starts it only when it carries the extra, and cannot stop it once it runs
     * (it serves for as long as the process lives).
     */
    private void startRemoteGpu(Intent intent, boolean first) {
        String port = intent.getStringExtra("gpuserver");
        if (current == null || (port == null && !first)) return;
        try {
            int number = port == null ? RemoteGpu.PORT : Integer.parseInt(port.trim());
            if (number == 0) onState("gpuserver: off (gpuserver=0): WindowServer composites on the guest's CPU");
            else RemoteGpu.start(this, (FrameLayout) screen.getParent(), current, number, this, () -> shown);
        } catch (NumberFormatException e) {
            onState("gpuserver: not a port: " + port);
        }
    }

    /**
     * The apps' Metal device (gpu-app-renderer.md, "The apps' Metal device"): RemoteGpu's pool, a port for each app process in the guest that
     * AVFRemoteMetal gives the tablet's GPU (Weather, Games: its apps.txt, with the boot argument avf-gpu-apps), next to WindowServer's
     * port. On by default for the macOS VM on vsock ports 5101-5104 (RemoteGpu.POOL_FIRST..POOL_LAST); without it such an app waits 5 s
     * at its first Metal call and gets no device, as before. Intent extra gpuapps=0 turns it off, gpuapps=FIRST-LAST moves it. first
     * and a later intent as for gpuserver.
     */
    private void startRemoteGpuApps(Intent intent, boolean first) {
        String ports = intent.getStringExtra("gpuapps");
        if (current == null || (ports == null && !first)) return;
        if (ports != null && ports.trim().equals("0")) {
            onState("gpuapps: off (gpuapps=0): the apps on AVFRemoteMetal's list get no Metal device");
            return;
        }
        try {
            int from = RemoteGpu.POOL_FIRST, to = RemoteGpu.POOL_LAST;
            if (ports != null) {
                String[] range = ports.trim().split("-", 2);
                from = Integer.parseInt(range[0].trim());
                to = range.length > 1 ? Integer.parseInt(range[1].trim()) : from;
            }
            RemoteGpu.startPool(this, current, from, to, this);
        } catch (NumberFormatException e) {
            onState("gpuapps: not a port range: " + ports);
        }
    }

    /**
     * The guest's sound (GuestAudio, avf/audio): on by default for the macOS VM on vsock port 5200; intent extra audio=0 turns it off,
     * audio=PORT moves it, audiolatency=MS sets the jitter buffer (default 40).
     */
    private void startGuestAudio(Intent intent) {
        if (current == null) return;
        String port = intent.getStringExtra("audio");
        String latency = intent.getStringExtra("audiolatency");
        try {
            GuestAudio.start(this, current, port != null ? Integer.parseInt(port.trim()) : AudioPeer.PORT,
                    latency != null ? Integer.parseInt(latency.trim()) : 40, this);
        } catch (NumberFormatException e) {
            onState("audio: not a number: " + port + " / " + latency);
        }
    }

    /**
     * The guest's network (NetBridge, avf/net): on by default for the macOS VM on vsock port 5300; intent extra net=0 turns it off,
     * net=PORT moves it, netdebug=1 logs every TCP segment.
     */
    private void startNet(Intent intent) {
        if (current == null) return;
        String port = intent.getStringExtra("net"), debug = intent.getStringExtra("netdebug");
        try {
            NetBridge.start(this, current, port != null ? Integer.parseInt(port.trim()) : NetBridge.PORT,
                    debug != null && !debug.equals("0") ? NetBridge.FLAG_DEBUG : 0, this);
        } catch (NumberFormatException e) {
            onState("net: not a port: " + port);
        }
    }

    /** The tablet's battery as the Mac's (GuestPower, avf/power): on by default on vsock port 5400; power=0 off, power=PORT moves it. */
    private void startGuestPower(Intent intent) {
        if (current == null) return;
        String port = intent.getStringExtra("power");
        try {
            GuestPower.start(this, current, port != null ? Integer.parseInt(port.trim()) : GuestPower.PORT, this);
        } catch (NumberFormatException e) {
            onState("power: not a port: " + port);
        }
    }

    /** The tablet's camera as the Mac's "Tablet Camera" (GuestCamera, avf/camera): the front one by default; camera=back, camera=0 off. */
    private void startGuestCamera(Intent intent) {
        if (current == null) return;
        GuestCamera.start(this, current, intent.getStringExtra("camera"), this);
    }

    /**
     * The app icon's long-press menu: "Settings" (SettingsActivity). The app has one launcher icon; the settings also open from
     * the bar and from VmService's notification. A launcher shortcut starts with a cleared task, which is why SettingsActivity
     * has a task of its own (the manifest): this one, with a running macOS, is left alone.
     */
    private void publishShortcuts() {
        ShortcutManager shortcuts = getSystemService(ShortcutManager.class);
        if (shortcuts == null) return;
        ShortcutInfo settings = new ShortcutInfo.Builder(this, "settings")
                .setShortLabel("Settings")
                .setIntent(new Intent(Intent.ACTION_VIEW).setClass(this, SettingsActivity.class))
                .build();
        try {
            shortcuts.setDynamicShortcuts(List.of(settings));
        } catch (RuntimeException e) {   // refused: the bar and the notification still open the settings
            Log.w(TAG, "shortcuts: " + e);
        }
    }

    private Button button(String text, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setFocusable(false);
        b.setOnClickListener(l);
        return b;
    }

    /** am start -n dev.darwindroid.app/.MainActivity --es console 'TEXT': TEXT (\\r for Enter) to the running VM's serial console. */
    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleExtras(intent);
    }

    /** The extras of a later intent or of a ShellControl broadcast (which also arrives while the activity is stopped). */
    private void handleExtras(Intent intent) {
        String text = intent.getStringExtra("console");
        if (text != null) {
            send(text.replace("\\r", "\r").getBytes(StandardCharsets.UTF_8));
            onState("console: " + text);
        }
        startRemoteGpu(intent, false);
        startRemoteGpuApps(intent, false);
        if (intent.hasExtra("audio") || intent.hasExtra("audiolatency")) startGuestAudio(intent);
        GuestAudio.setMicSource(intent.getStringExtra("mic"));   // mic=0|voice|mic (avf/docs/reports/audio-mic.md)
        if (intent.hasExtra("net") || intent.hasExtra("netdebug")) startNet(intent);
        if (intent.hasExtra("clip")) ClipboardBridge.start(this, current, intent, this);
        if (intent.hasExtra("power")) startGuestPower(intent);
        if (intent.hasExtra("camera")) startGuestCamera(intent);
    }

    private void startVm() {
        if (current != null && current.isRunning()) {
            onState("a VM is already running in this process");
            return;
        }
        String dir = getIntent().getStringExtra("dir");
        String firmware = getIntent().getStringExtra("firmware");
        String boot = getIntent().getStringExtra("boot");
        // A system of the OS library (extra system=ID, or the only one installed) instead of the development folder: its directory,
        // firmware and boot disk. Never with a dir, firmware or boot extra, which keep meaning what they did.
        OsLibrary.Entry os = OsLibraryActivity.chosen(this);
        if (os != null) {
            dir = os.dir.getPath();
            firmware = os.firmware();
            boot = os.boot();
            label = os.manifest.title();
        }
        // The settings (SettingsActivity): without a cpus, memory, boot, firmware or dir extra, the saved cores and memory, as the
        // boot disk built for them (BootDisks). With any of those extras the start is as it was, and null here.
        final BootDisks.Profile saved = SettingsActivity.forStart(this, os);
        if (saved != null) boot = saved.file;
        // The defaults are the tested macOS setup (gp57): 6 GiB and four vCPUs, the boot disk built for them (vm4m6.dtb). With the
        // screen off Samsung keeps a foreground-service app on the four Cortex-A720 cores, where eight vCPUs took minutes to boot.
        int memory = getIntent().getIntExtra("memory", saved != null ? saved.memoryMib : 6144);
        // "host": one vCPU per host core with the host's topology (vm run --cpu-topology match_host), which the boot disk's
        // ADT must describe (make-avf-boot.py --cpu-regs all from that VM's FDT); a number: that many vCPUs.
        String cpusExtra = getIntent().getStringExtra("cpus");
        final int cpus = cpusExtra == null ? (saved != null ? saved.cpus : 4) : cpusExtra.equals("host") ? 0 : Integer.parseInt(cpusExtra);
        // A taskset mask (hex) for the VM's threads, e.g. 0f for the four Cortex-A720 cores; none by default.
        final String affinity = getIntent().getStringExtra("affinity");
        // The guest framebuffer (darwindroid.fb): the extra fb=WxH, else the settings' Display choice (Standard 1280x800, Sharp 2560x1600,
        // a HiDPI display in the guest: GuestDisplay), 1280x800 for a development start.
        int[] size = SettingsActivity.framebufferFor(this);
        int width = size[0], height = size[1];
        try {
            guest = new GuestScreen(width, height);
            input = new GuestInput(width, height);
            // A mouse or touchpad is the VM's pointer unless pointer=0: hover moves macOS's pointer before a click (a window's buttons
            // take the first click) and Android's arrow is hidden over the screen view, so one pointer shows, not two.
            String pointerExtra = getIntent().getStringExtra("pointer");
            if (pointerExtra == null || !pointerExtra.equals("0")) {
                pointer = new GuestPointer(width, height);
                input.addPointer(pointer);
                pointer.attach(screen, keys, () -> shown);
            }
            runner = new VmRunner(new File(dir != null ? dir : VmRunner.DEFAULT_DIR), guest, this,
                    new File(getFilesDir(), "console.txt"), input, this);
            current = runner;
            runner.tap = "1".equals(getIntent().getStringExtra("vmnet"));   // AVF's virtio-net + tethering (NetBridge's report)
            // edk2-display-tlbis.fd: the display firmware with patch 0002 (TLB invalidation), without which four vCPUs crashed in UEFI.
            final String fw = firmware != null ? firmware : "edk2-display-tlbis.fd";
            // boot-gui.img: the current kernel collection and trust cache for four vCPUs and 6 GiB, which the development setup copies
            // from its latest boot disk (`vm run` keeps boot.img; boot-display.img is the one-vCPU text-only screen).
            final String bootDisk = boot != null ? boot : "boot-gui.img";
            new Thread(() -> {
                try {
                    runner.start(fw, bootDisk, memory, cpus, affinity);
                } catch (Throwable e) {
                    Log.e(TAG, "VM start failed", e);
                    onState("start failed: " + e);
                }
            }, "darwindroid-start").start();
        } catch (Throwable e) {
            Log.e(TAG, "setup failed", e);
            onState("setup failed: " + e);
        }
    }

    /** For the settings and the library's list: whether this process's VM runs. */
    static boolean vmRunning() {
        VmRunner vm = current;
        return vm != null && vm.isRunning();
    }

    /** For the settings' "Shut down macOS": TEXT to the running VM's serial console; false when no VM runs. */
    static boolean consoleSend(String text) {
        VmRunner vm = current;
        if (vm == null || !vm.isRunning()) return false;
        vm.send(text.getBytes(StandardCharsets.UTF_8));
        return true;
    }

    private void stopVm() {
        if (runner != null) runner.stop();
    }

    private void send(byte[] b) {
        if (runner != null) runner.send(b);
    }

    private void showKeyboard() {
        keys.requestFocus();
        getSystemService(InputMethodManager.class).showSoftInput(keys, 0);
    }

    // ---- display ----

    private void startDrawing(SurfaceHolder holder) {
        if (guest == null) return;
        drawing = true;
        dirty = true;
        drawThread = new Thread(() -> drawLoop(holder), "darwindroid-draw");
        drawThread.start();
    }

    private void stopDrawing() {
        drawing = false;
        Thread t = drawThread;
        if (t != null) {
            try { t.join(500); } catch (InterruptedException ignored) {}
        }
    }

    private void drawLoop(SurfaceHolder holder) {
        Bitmap bitmap = Bitmap.createBitmap(guest.width, guest.height, Bitmap.Config.ARGB_8888);
        bitmap.setHasAlpha(false);   // the guest's fourth byte is padding (B8G8R8X8)
        // The guest writes B,G,R,X; ARGB_8888 memory is R,G,B,A: swap red and blue.
        Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
        paint.setColorFilter(new ColorMatrixColorFilter(new ColorMatrix(new float[] {
                0, 0, 1, 0, 0,
                0, 1, 0, 0, 0,
                1, 0, 0, 0, 0,
                0, 0, 0, 1, 0})));
        ByteBuffer fb = guest.pixels.duplicate();
        Rect dst = new Rect();
        while (drawing) {
            long t0 = System.nanoTime();
            if (!dirty) {
                try { Thread.sleep(16); } catch (InterruptedException e) { break; }
                continue;
            }
            dirty = false;
            fb.rewind();
            bitmap.copyPixelsFromBuffer(fb);
            Canvas c = holder.lockHardwareCanvas();
            if (c == null) break;
            // Fit the guest's 16:10 picture into the surface, centred (GuestDisplay.fit): 1:1 for Sharp (2560x1600) on the tablet.
            int[] fit = GuestDisplay.fit(c.getWidth(), c.getHeight(), guest.width, guest.height);
            dst.set(fit[0], fit[1], fit[2], fit[3]);
            // At a whole-number scale (1280x800 on the tablet's 2560x1600: 2x; Sharp: 1x) each guest pixel becomes a square of
            // screen pixels, which is sharp; filtering blurred every edge and all text. Other scales are filtered.
            paint.setFilterBitmap(GuestDisplay.filtered(dst.width(), dst.height(), guest.width, guest.height));
            Rect now = shown;
            if (now == null || !now.equals(dst)) shown = new Rect(dst);
            c.drawColor(Color.BLACK);
            c.drawBitmap(bitmap, null, dst, paint);
            holder.unlockCanvasAndPost(c);
            long ms = (System.nanoTime() - t0) / 1_000_000;
            try { Thread.sleep(Math.max(5, 33 - ms)); } catch (InterruptedException e) { break; }
        }
    }

    // ---- console ----

    @Override
    public void onConsole(byte[] data, int length) {
        String s = decoder.decode(data, length);
        synchronized (consoleText) {
            consoleText.append(s);
            if (consoleText.length() > CONSOLE_KEEP * 2) {
                consoleText.delete(0, consoleText.length() - CONSOLE_KEEP);
            }
            if (uiPosted) return;
            uiPosted = true;
        }
        console.postDelayed(() -> {
            String text;
            synchronized (consoleText) {
                uiPosted = false;
                int from = Math.max(0, consoleText.length() - CONSOLE_KEEP);
                text = consoleText.substring(from);
            }
            console.setText(text);
        }, 100);
    }

    @Override
    public void onMode(int width, int height) {
        onState("display " + width + "x" + height);
        dirty = true;
    }

    @Override
    public void onFrame() {
        dirty = true;
    }

    @Override
    public void onState(String state) {
        Log.i(TAG, "state: " + state);
        runOnUiThread(() -> {
            status.setText(label + ": " + state);
            if (state.matches("display \\d+x\\d+")) bar.setVisibility(View.GONE);
        });
    }

    /** On the screen: the guest's share requests may open Quick Share, and All files access may have changed in Settings. */
    @Override
    protected void onStart() {
        super.onStart();
        TabletFiles.shown(this);
        VmService.micUpgrade(this);
    }

    /** RECORD_AUDIO granted in GuestAudio's dialog: the service takes the microphone type now, while the app is on the screen. */
    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        VmService.micUpgrade(this);
    }

    @Override
    protected void onStop() {
        TabletFiles.hidden(this);
        super.onStop();
    }

    /** With the input focus the app may read Android's clipboard: ClipboardBridge sends it to the guest. */
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        ClipboardBridge.focus(hasFocus);
    }

    @Override
    protected void onDestroy() {
        if (control != null) unregisterReceiver(control);
        stopDrawing();
        GuestAudio.stop();
        ClipboardBridge.stop();
        GuestPower.stop();
        GuestCamera.stop();
        stopVm();
        VmService.stop(this);
        super.onDestroy();
    }

    // ---- keyboard: to the VM's keyboard, or to the serial console ----

    /** A key for the VM's keyboard, unless it is the soft navigation's Back (no scan code), which stays Android's. */
    private boolean guestKey(KeyEvent e) {
        if (!keysToGuest || input == null) return false;
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK && e.getScanCode() == 0) return false;
        return input.key(e);
    }

    private byte[] keyBytes(KeyEvent e) {
        int code = e.getKeyCode();
        switch (code) {
            case KeyEvent.KEYCODE_ENTER: case KeyEvent.KEYCODE_NUMPAD_ENTER: return new byte[] {'\r'};
            case KeyEvent.KEYCODE_DEL: return new byte[] {0x7f};
            case KeyEvent.KEYCODE_FORWARD_DEL: return "\u001b[3~".getBytes(StandardCharsets.US_ASCII);
            case KeyEvent.KEYCODE_TAB: return new byte[] {'\t'};
            case KeyEvent.KEYCODE_ESCAPE: return new byte[] {0x1b};
            case KeyEvent.KEYCODE_DPAD_UP: return "\u001b[A".getBytes(StandardCharsets.US_ASCII);
            case KeyEvent.KEYCODE_DPAD_DOWN: return "\u001b[B".getBytes(StandardCharsets.US_ASCII);
            case KeyEvent.KEYCODE_DPAD_RIGHT: return "\u001b[C".getBytes(StandardCharsets.US_ASCII);
            case KeyEvent.KEYCODE_DPAD_LEFT: return "\u001b[D".getBytes(StandardCharsets.US_ASCII);
            case KeyEvent.KEYCODE_MOVE_HOME: return "\u001b[H".getBytes(StandardCharsets.US_ASCII);
            case KeyEvent.KEYCODE_MOVE_END: return "\u001b[F".getBytes(StandardCharsets.US_ASCII);
            default: break;
        }
        if (e.isCtrlPressed() && code >= KeyEvent.KEYCODE_A && code <= KeyEvent.KEYCODE_Z) {
            return new byte[] {(byte) (code - KeyEvent.KEYCODE_A + 1)};
        }
        int ch = e.getUnicodeChar(e.getMetaState() & ~KeyEvent.META_CTRL_MASK);
        if (ch == 0 || (ch & KeyCharacterMap.COMBINING_ACCENT) != 0) return null;
        return new String(Character.toChars(ch)).getBytes(StandardCharsets.UTF_8);
    }


    /** A 1x1 focusable view that takes the hardware and the soft keyboard. */
    private final class KeyView extends View {
        KeyView(Context c) {
            super(c);
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            return true;
        }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo info) {
            info.inputType = InputType.TYPE_NULL;
            info.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_FLAG_NO_EXTRACT_UI;
            return new BaseInputConnection(this, false) {
                @Override
                public boolean commitText(CharSequence text, int newCursorPosition) {
                    if (keysToGuest && input != null) {
                        input.text(text);
                        return true;
                    }
                    String s = text.toString().replace('\n', '\r');
                    send(s.getBytes(StandardCharsets.UTF_8));
                    return true;
                }

                @Override
                public boolean deleteSurroundingText(int before, int after) {
                    if (keysToGuest && input != null) {
                        input.backspace(before);
                        return true;
                    }
                    for (int i = 0; i < before; i++) send(new byte[] {0x7f});
                    return true;
                }

                @Override
                public boolean sendKeyEvent(KeyEvent event) {
                    if (guestKey(event)) return true;
                    if (event.getAction() == KeyEvent.ACTION_DOWN) {
                        byte[] b = keyBytes(event);
                        if (b != null) send(b);
                    }
                    return true;
                }
            };
        }

        @Override
        public boolean onKeyDown(int keyCode, KeyEvent event) {
            if (guestKey(event)) return true;
            if (keyCode == KeyEvent.KEYCODE_BACK) return super.onKeyDown(keyCode, event);
            byte[] b = keyBytes(event);
            if (b == null) return super.onKeyDown(keyCode, event);
            send(b);
            return true;
        }

        @Override
        public boolean onKeyUp(int keyCode, KeyEvent event) {
            if (guestKey(event)) return true;
            return super.onKeyUp(keyCode, event);
        }
    }

    /** Decodes a UTF-8 byte stream across reads, dropping terminal escape sequences and CRs. */
    static final class Utf8Stream {
        private final byte[] pending = new byte[4];
        private int pendingLength;
        private int escape;   // 0 none, 1 after ESC, 2 inside CSI

        String decode(byte[] data, int length) {
            StringBuilder out = new StringBuilder(length);
            ByteBuffer raw = ByteBuffer.allocate(pendingLength + length);
            raw.put(pending, 0, pendingLength).put(data, 0, length).flip();
            pendingLength = 0;
            byte[] bytes = new byte[raw.remaining()];
            raw.get(bytes);
            int i = 0;
            while (i < bytes.length) {
                int b = bytes[i] & 0xff;
                if (escape == 1) { escape = (b == '[') ? 2 : 0; i++; continue; }
                if (escape == 2) { if (b >= 0x40 && b <= 0x7e) escape = 0; i++; continue; }
                if (b == 0x1b) { escape = 1; i++; continue; }
                if (b == '\r' || b == 0x07 || b == 0) { i++; continue; }
                if (b == 0x08) { if (out.length() > 0) out.setLength(out.length() - 1); i++; continue; }
                int n = b < 0x80 ? 1 : b >= 0xf0 ? 4 : b >= 0xe0 ? 3 : b >= 0xc0 ? 2 : 1;
                if (i + n > bytes.length) {
                    pendingLength = bytes.length - i;
                    System.arraycopy(bytes, i, pending, 0, pendingLength);
                    break;
                }
                out.append(new String(bytes, i, n, StandardCharsets.UTF_8));
                i += n;
            }
            return out.toString();
        }
    }
}

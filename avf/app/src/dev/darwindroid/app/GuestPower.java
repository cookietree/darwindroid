// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.BatteryManager;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.util.Log;

import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The tablet's battery and screen for the guest (avf/docs/reports/battery.md, avf/power/ddpower-wire.h). Once the VM runs it connects to
 * the guest's AF_VSOCK port 5400, where ddpowerd listens, and sends the battery whenever Android's sticky battery broadcast, Battery
 * Saver or the screen changes, and every 30 s while the battery discharges (the current behind macOS's time remaining). ddpowerd
 * shows it as the Mac's own battery and lets Low Power Mode follow Battery Saver.
 *
 * On by default for the macOS VM: intent extra power=0 turns it off, power=PORT moves it. Lines go to logcat (tag DarwinDroid, "power:").
 * The receivers live on the application context and go with stop(); the app connects again every 2 s while nothing listens.
 */
final class GuestPower {
    static final int PORT = 5400;
    private static final int MAGIC = 0x57505855, VERSION = 1;
    private static final int HELLO = 1, BATTERY = 2, SCREEN = 3;
    private static final int BATTERY_BYTES = 28, SCREEN_BYTES = 4;
    private static final long RETRY_MS = 2000, REFRESH_MS = 30_000;
    private static GuestPower instance;

    private final Context context;
    private final VmRunner runner;
    private final int port;
    private final VmRunner.Listener listener;
    private final BatteryManager batteries;
    private final PowerManager power;
    private final Object lock = new Object();
    private volatile boolean stopped;
    private volatile ParcelFileDescriptor connection;
    private Intent battery;              // the last ACTION_BATTERY_CHANGED
    private boolean changed = true;      // something to send
    private Thread thread;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent intent) {
            synchronized (lock) {
                if (Intent.ACTION_BATTERY_CHANGED.equals(intent.getAction())) battery = intent;
                changed = true;
                lock.notifyAll();
            }
        }
    };

    private GuestPower(Context context, VmRunner runner, int port, VmRunner.Listener listener) {
        this.context = context.getApplicationContext();
        this.runner = runner;
        this.port = port;
        this.listener = listener;
        this.batteries = this.context.getSystemService(BatteryManager.class);
        this.power = this.context.getSystemService(PowerManager.class);
    }

    /** Starts (or moves to another port) the battery link; port 0 stops it. */
    static synchronized void start(Context context, VmRunner runner, int port, VmRunner.Listener listener) {
        stop();
        if (port == 0) return;
        if (port < 1024) {
            listener.onState("power: port " + port + " not allowed (1024 or more)");
            return;
        }
        instance = new GuestPower(context, runner, port, listener);
        instance.begin();
    }

    static synchronized void stop() {
        GuestPower p = instance;
        if (p == null) return;
        instance = null;
        p.stopped = true;
        try {
            p.context.unregisterReceiver(p.receiver);
        } catch (IllegalArgumentException ignored) {
        }
        ParcelFileDescriptor c = p.connection;
        if (c != null) {
            try {
                c.close();
            } catch (IOException ignored) {
            }
        }
        synchronized (p.lock) {
            p.lock.notifyAll();
        }
        if (p.thread != null) p.thread.interrupt();
    }

    private void begin() {
        IntentFilter filter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        filter.addAction(Intent.ACTION_SCREEN_ON);
        filter.addAction(Intent.ACTION_SCREEN_OFF);
        filter.addAction(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
        // System broadcasts only; the battery one is sticky, so the current state arrives at once.
        Intent sticky = context.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        synchronized (lock) {
            if (sticky != null) battery = sticky;
        }
        thread = new Thread(this::run, "darwindroid-power");
        thread.start();
    }

    private void line(String text) {
        Log.i(MainActivity.TAG, "power: " + text);
    }

    private void run() {
        long nextReport = 0;
        while (!stopped) {
            ParcelFileDescriptor pfd = null;
            try {
                if (runner.isRunning()) pfd = runner.connectVsock(port);
            } catch (Exception e) {
                // Refused: ddpowerd is not up yet (or not installed), or the VM is not.
                if (System.currentTimeMillis() >= nextReport) {
                    line("port " + port + " not ready: " + e);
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
            connection = pfd;
            int sent = 0;
            String end = "stopped";
            try (FileOutputStream out = new FileOutputStream(pfd.getFileDescriptor())) {
                out.write(record(HELLO, ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putInt(MAGIC).putInt(VERSION)));
                line("connected to the guest's port " + port);
                listener.onState("power: battery shared with the guest");
                synchronized (lock) {
                    changed = true;
                }
                while (!stopped) {
                    Intent b;
                    synchronized (lock) {
                        if (!changed) {
                            lock.wait(discharging(battery) ? REFRESH_MS : 5 * REFRESH_MS);
                        }
                        changed = false;
                        b = battery;
                    }
                    if (stopped) break;
                    out.write(record(SCREEN, ByteBuffer.allocate(SCREEN_BYTES).order(ByteOrder.LITTLE_ENDIAN)
                            .put((byte) (power.isInteractive() ? 1 : 0)).put((byte) 0).put((byte) 0).put((byte) 0)));
                    if (b != null) out.write(record(BATTERY, battery(b)));
                    sent++;
                }
            } catch (InterruptedException e) {
                end = "interrupted";
            } catch (IOException e) {
                end = stopped ? "stopped" : e.toString();
            }
            connection = null;
            try {
                pfd.close();
            } catch (IOException ignored) {
            }
            line("session ended after " + sent + " updates (" + end + ")");
            nextReport = 0;
        }
    }

    private static boolean discharging(Intent b) {
        return b != null && b.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) == 0;
    }

    private static byte[] record(int type, ByteBuffer payload) {
        payload.flip();
        ByteBuffer r = ByteBuffer.allocate(8 + payload.remaining()).order(ByteOrder.LITTLE_ENDIAN);
        r.putInt(type).putInt(payload.remaining()).put(payload);
        return r.array();
    }

    /** struct uxp_battery from the sticky broadcast and BatteryManager's properties. */
    private ByteBuffer battery(Intent b) {
        int level = b.getIntExtra(BatteryManager.EXTRA_LEVEL, -1), scale = b.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
        int percent = level < 0 || scale <= 0 ? 0 : Math.round(level * 100f / scale);
        int plugged = b.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
        int current = batteries.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW);
        if (current == Integer.MIN_VALUE || current == 0) {
            current = Integer.MIN_VALUE;
        } else {
            // Android says microamperes, positive into the battery; some vendors give milliamperes, or the sign the other way.
            if (Math.abs(current) < 20_000) current *= 1000;
            if (plugged == 0 && current > 0) current = -current;
        }
        int charge = batteries.getIntProperty(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER);
        if (charge <= 0 || charge == Integer.MIN_VALUE) charge = -1;
        long full = batteries.computeChargeTimeRemaining();
        int cycles = Build.VERSION.SDK_INT >= 34 ? b.getIntExtra(BatteryManager.EXTRA_CYCLE_COUNT, -1) : -1;
        return ByteBuffer.allocate(BATTERY_BYTES).order(ByteOrder.LITTLE_ENDIAN)
                .put((byte) (b.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true) ? 1 : 0))
                .put((byte) Math.max(0, Math.min(100, percent)))
                .put((byte) b.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN))
                .put((byte) plugged)
                .put((byte) b.getIntExtra(BatteryManager.EXTRA_HEALTH, BatteryManager.BATTERY_HEALTH_UNKNOWN))
                .put((byte) (power.isPowerSaveMode() ? 1 : 0))
                .put((byte) 0).put((byte) 0)
                .putShort((short) b.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0))
                .putShort((short) b.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0))
                .putInt(current)
                .putInt(charge)
                .putInt(full > 0 ? (int) Math.min(Integer.MAX_VALUE, full / 1000) : -1)
                .putInt(cycles);
    }
}

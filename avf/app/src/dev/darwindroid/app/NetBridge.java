// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.File;
import java.io.IOException;

/**
 * The guest's network through the tablet's (avf/docs/reports/network-bridge.md). The macOS guest has no network device; ddnetd, a
 * root launchd daemon there, puts a utun interface's packets on AF_VSOCK port 5300 and publishes the utun as macOS's primary network
 * service. Once the VM runs this connects to that port and hands the socket to libddnet.so (avf/net/app), a user-space NAT that
 * ends the guest's TCP, UDP and ping at ordinary sockets of this app, so the guest's traffic leaves through whatever network the
 * tablet has (Wi-Fi, cellular, a VPN), and DNS goes through Android's resolver. The tablet's default network (ConnectivityManager)
 * goes to the guest: while there is none, macOS sees no network instead of connections that hang.
 *
 * On by default for the macOS VM: intent extra net=0 turns it off, net=PORT moves it, netdebug=1 logs every TCP segment. Lines go
 * to logcat (tag DarwinDroid "net:"; the library logs as DarwinDroidNet), files/net.txt, and the main ones to the status line. A session ends
 * when either side closes (ddnetd restarting, the guest shutting down); until ddnetd listens the connection is refused and this
 * tries again every second, every five after a minute.
 *
 * The same library serves the tablet's storage to the guest (TabletFiles: NFSv3 at the guest's 10.0.2.2:2049, its /Volumes/Tablet)
 * and takes the guest's share requests (POST /share to 10.0.2.2:8080, which call TabletFiles.share).
 */
final class NetBridge {
    static final int PORT = 5300;
    static final int FLAG_DEBUG = 2;   // libddnet: log every TCP segment
    private static NetBridge instance;
    private static volatile String loadError;

    static {
        try {
            System.loadLibrary("ddnet");
        } catch (Throwable e) {
            loadError = e.toString();
        }
    }

    /**
     * One session on the connected socket: returns when it ends (the caller closes fd); the summary line. filesRoot: the storage the
     * guest mounts (null: none), filesShadow: where macOS's metadata goes, filesDenied: why the app may not use the storage (null: it
     * may).
     */
    private static native String serve(int fd, String logPath, boolean up, String network, int flags, int mtu, String filesRoot,
                                       String filesShadow, String filesDenied);
    /** All files access changed (null: granted, else why not). */
    private static native void setFilesAccess(String denied);
    /** The tablet's default network changed: to the running session, if any. */
    private static native void setLink(boolean up, String network);
    /** Ends the running session. */
    private static native void stopSession();

    private final Context context;
    private final VmRunner runner;
    private final int port, flags;
    private final VmRunner.Listener listener;
    private final File log;
    private volatile boolean stopped, up;
    private volatile String network = "none";
    private ConnectivityManager.NetworkCallback callback;
    private Thread thread;

    private NetBridge(Context context, VmRunner runner, int port, int flags, VmRunner.Listener listener) {
        this.context = context.getApplicationContext();
        this.runner = runner;
        this.port = port;
        this.flags = flags;
        this.listener = listener;
        this.log = new File(context.getFilesDir(), "net.txt");
    }

    /** Starts (or moves to another port) the guest's network; port 0 stops it. */
    static synchronized void start(Context context, VmRunner runner, int port, int flags, VmRunner.Listener listener) {
        if (instance != null && instance.port == port && instance.flags == flags && instance.runner == runner) return;
        stop();
        if (port == 0) return;
        if (port < 1024) {   // virtmgr refuses privileged ports
            listener.onState("net: port " + port + " not allowed (1024 or more)");
            return;
        }
        if (loadError != null) {
            listener.onState("net: libddnet.so not loaded (was the APK built with it?): " + loadError);
            return;
        }
        instance = new NetBridge(context, runner, port, flags, listener);
        instance.begin();
    }

    static synchronized void stop() {
        NetBridge n = instance;
        instance = null;
        if (n == null) return;
        n.stopped = true;
        stopSession();
        if (n.callback != null) {
            try {
                n.context.getSystemService(ConnectivityManager.class).unregisterNetworkCallback(n.callback);
            } catch (RuntimeException ignored) {
            }
        }
        if (n.thread != null) n.thread.interrupt();
    }

    /** All files access may have changed (the activity came back to the front): to the file server. */
    static void filesAccess(String denied) {
        if (loadError == null) setFilesAccess(denied);
    }

    private void begin() {
        callback = new ConnectivityManager.NetworkCallback() {
            // For the default network, onAvailable is always followed by onCapabilitiesChanged.
            @Override public void onCapabilitiesChanged(Network n, NetworkCapabilities caps) { link(true, kind(caps)); }
            @Override public void onLost(Network n) { link(false, "none"); }
        };
        try {
            context.getSystemService(ConnectivityManager.class).registerDefaultNetworkCallback(callback);
        } catch (RuntimeException e) {   // no ACCESS_NETWORK_STATE: assume a network
            callback = null;
            up = true;
            network = "unknown";
            line("no network callback: " + e, true);
        }
        thread = new Thread(this::run, "darwindroid-net");
        thread.setDaemon(true);
        thread.start();
    }

    private void link(boolean nowUp, String name) {
        if (nowUp == up && name.equals(network)) return;
        up = nowUp;
        network = name;
        line("tablet network: " + name, true);
        setLink(nowUp, name);
    }

    private static String kind(NetworkCapabilities c) {
        if (c.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) return "vpn";
        if (c.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) return "wifi";
        if (c.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) return "cellular";
        if (c.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) return "ethernet";
        if (c.hasTransport(NetworkCapabilities.TRANSPORT_BLUETOOTH)) return "bluetooth";
        return "other";
    }

    private void line(String text, boolean status) {
        Log.i(MainActivity.TAG, "net: " + text);
        if (status) listener.onState("net: " + text);
    }

    private void run() {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DISPLAY);
        line("waiting for ddnetd on vsock port " + port, false);
        long started = System.currentTimeMillis(), nextReport = 0;
        while (!stopped) {
            ParcelFileDescriptor pfd = null;
            try {
                if (runner.isRunning()) pfd = runner.connectVsock(port);
            } catch (Exception e) {
                // Refused: ddnetd does not listen yet (the guest is booting) or is not installed.
                if (System.currentTimeMillis() >= nextReport) {
                    line("port " + port + " not ready: " + e, false);
                    nextReport = System.currentTimeMillis() + 60_000;
                }
            }
            if (pfd == null) {
                // Every second for the first three minutes: the guest's launchd starts ddnetd about two minutes into the boot.
                if (!pause(System.currentTimeMillis() - started < 180_000 ? 1000 : 5000)) return;
                continue;
            }
            line("connected to ddnetd; tablet network: " + (up ? network : "none"), true);
            String summary;
            try (ParcelFileDescriptor connection = pfd) {
                summary = serve(connection.getFd(), log.getPath(), up, network, flags, 0, TabletFiles.root().getPath(),
                        TabletFiles.shadow(context).getPath(), TabletFiles.denied());
            } catch (IOException e) {
                summary = "close: " + e;
            }
            line(summary, false);
            listener.onState("net: session ended");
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
}

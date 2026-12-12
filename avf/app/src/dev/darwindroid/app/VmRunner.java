// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.os.ParcelFileDescriptor;
import android.system.virtualizationservice.AssignedDevices;
import android.system.virtualizationservice.CpuOptions;
import android.system.virtualizationservice.CustomMemoryBackingFile;
import android.system.virtualizationservice.DiskImage;
import android.system.virtualizationservice.IVirtualMachine;
import android.system.virtualizationservice.IVirtualizationService;
import android.system.virtualizationservice.Partition;
import android.system.virtualizationservice.SharedPath;
import android.system.virtualizationservice.VirtualMachineConfig;
import android.system.virtualizationservice.VirtualMachineRawConfig;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * Starts the macOS VM the way avf/vm/xnu-macos.json describes it, through the AVF service binder
 * (the same call `vm run` makes). The serial console (ttyS0) comes back as a pair of pipes; the VM's
 * log console (hvc2) as a pipe that carries the display stream (GuestScreen). The kernel command line
 * asks the firmware for a framebuffer of the screen's size (edk2 patch 0002).
 */
final class VmRunner {
    interface Listener {
        void onConsole(byte[] data, int length);
        void onState(String state);
    }

    static final String DEFAULT_DIR = "/data/local/tmp/darwindroid";

    private final File dir;
    private final GuestScreen screen;
    private final GuestScreen.Listener screenListener;
    private final Listener listener;
    private final File consoleLog;
    private final GuestInput input;
    private IVirtualMachine vm;
    boolean tap;                     // AVF's virtio-net on a tethered TAP (networkSupported; intent extra vmnet=1): an experiment
    private OutputStream consoleIn;
    private volatile boolean running;

    VmRunner(File dir, GuestScreen screen, GuestScreen.Listener screenListener, File consoleLog, GuestInput input,
             Listener listener) {
        this.dir = dir;
        this.input = input;
        this.screen = screen;
        this.screenListener = screenListener;
        this.consoleLog = consoleLog;
        this.listener = listener;
    }

    private static ParcelFileDescriptor open(File f, boolean writable) throws IOException {
        return ParcelFileDescriptor.open(f, writable ? ParcelFileDescriptor.MODE_READ_WRITE
                : ParcelFileDescriptor.MODE_READ_ONLY);
    }

    private DiskImage disk(String name) throws IOException {
        DiskImage d = new DiskImage();
        d.image = open(new File(dir, name), true);
        d.writable = true;
        d.partitions = new Partition[0];
        return d;
    }

    /**
     * cpus 0: the host's topology (CpuTopology.matchHost), else that many vCPUs. affinity: a taskset mask (hex) for this thread
     * before the service is first asked for, which this app's virtmgr and so crosvm and its vCPU threads inherit; null: none.
     */
    void start(String firmware, String bootDisk, int memoryMib, int cpus, String affinity) throws Exception {
        VirtualMachineRawConfig raw = new VirtualMachineRawConfig();
        raw.name = "darwindroid_macos";
        raw.instanceId = new byte[64];
        raw.osName = "";   // not nullable in the service (the framework sends "" too)
        raw.kernel = open(new File(dir, firmware), false);   // edk2 as the "kernel", as in xnu-macos.json
        raw.pflash = new ParcelFileDescriptor[0];
        raw.disks = new DiskImage[] {disk(bootDisk), disk("macos.img")};
        raw.protectedVm = false;
        raw.memoryMib = memoryMib;
        raw.cpuOptions = new CpuOptions();
        raw.cpuOptions.cpuTopology = cpus > 0 ? CpuOptions.CpuTopology.cpuCount(cpus) : CpuOptions.CpuTopology.matchHost(true);
        raw.platformVersion = "~1.0";
        raw.devices = AssignedDevices.devices(new String[0]);
        raw.consoleInputDevice = "ttyS0";
        raw.sharedPaths = new SharedPath[0];
        raw.inputDevices = input.devices();
        raw.teeServices = new String[0];
        raw.hostServices = new String[0];
        // GenieZone takes one guest memory region per VM: shared memory (customMemoryBackingFiles) fails with EFAULT.
        raw.customMemoryBackingFiles = new CustomMemoryBackingFile[0];
        raw.params = "darwindroid.fb=" + screen.width + "x" + screen.height;
        launch(raw, affinity);
    }

    /** Creates and starts the VM of raw: the serial console as a pair of pipes, the log console (hvc2) as the display stream. */
    private void launch(VirtualMachineRawConfig raw, String affinity) throws Exception {
        if (tap) raw.networkSupported = true;
        ParcelFileDescriptor[] out = ParcelFileDescriptor.createPipe();
        ParcelFileDescriptor[] in = ParcelFileDescriptor.createPipe();
        ParcelFileDescriptor[] display = ParcelFileDescriptor.createPipe();
        if (affinity != null && !affinity.isEmpty()) setAffinity(affinity);
        IVirtualizationService service = serviceBinder();
        listener.onState("creating VM");
        vm = service.createVm(VirtualMachineConfig.rawConfig(raw), out[1], in[0], display[1], null);
        input.vmCreated();
        out[1].close();
        in[0].close();
        display[1].close();
        consoleIn = new ParcelFileDescriptor.AutoCloseOutputStream(in[1]);
        running = true;
        startConsoleReader(new ParcelFileDescriptor.AutoCloseInputStream(out[0]));
        startDisplayReader(new ParcelFileDescriptor.AutoCloseInputStream(display[0]));
        vm.start();
        listener.onState("started (cid " + vm.getCid() + ")");
        startStateWatcher();
    }

    /**
     * The framework's per-client service object. It owns this app's virtmgr connection, and when the
     * garbage collector frees it, virtmgr shuts down and kills the VM ("Shutdown requested", then SIGKILL
     * to crosvm). Holding only the binder is not enough: the first run died 12 s after start. It lives as
     * long as the process.
     */
    private static Object serviceHolder;

    /**
     * The per-client AVF service. android.system.virtualmachine.VirtualizationService is package-private
     * in the framework; getInstance() spawns this app's own virtmgr.
     */
    private static synchronized IVirtualizationService serviceBinder() throws Exception {
        Class<?> c = Class.forName("android.system.virtualmachine.VirtualizationService");
        java.lang.reflect.Method getInstance = c.getDeclaredMethod("getInstance");
        getInstance.setAccessible(true);
        Object service = getInstance.invoke(null);
        serviceHolder = service;
        java.lang.reflect.Method getBinder = c.getDeclaredMethod("getBinder");
        getBinder.setAccessible(true);
        return (IVirtualizationService) getBinder.invoke(service);
    }

    /** This thread's CPU affinity, by toybox taskset (the SDK has no sched_setaffinity); virtmgr is forked from it. */
    private void setAffinity(String mask) {
        int tid = android.os.Process.myTid();
        try {
            Process p = new ProcessBuilder("/system/bin/taskset", "-p", mask, String.valueOf(tid)).redirectErrorStream(true).start();
            String out = new String(p.getInputStream().readAllBytes()).trim();
            listener.onState("taskset " + mask + ": exit " + p.waitFor() + (out.isEmpty() ? "" : " (" + out.replace('\n', ' ') + ")"));
        } catch (IOException | InterruptedException e) {
            listener.onState("taskset failed: " + e.getMessage());
        }
    }

    private void startConsoleReader(InputStream stream) {
        Thread t = new Thread(() -> {
            byte[] buf = new byte[8192];
            try (OutputStream log = new FileOutputStream(consoleLog)) {
                int n;
                while ((n = stream.read(buf)) > 0) {
                    log.write(buf, 0, n);
                    log.flush();
                    listener.onConsole(buf, n);
                }
            } catch (IOException e) {
                listener.onState("console closed: " + e.getMessage());
            }
        }, "darwindroid-console");
        t.setDaemon(true);
        t.start();
    }

    private void startDisplayReader(InputStream stream) {
        Thread t = new Thread(() -> {
            try {
                screen.run(stream, screenListener);
            } catch (IOException e) {
                listener.onState("display stream: " + e.getMessage());
            }
        }, "darwindroid-display");
        t.setDaemon(true);
        t.start();
    }

    private void startStateWatcher() {
        Thread t = new Thread(() -> {
            String[] names = {"not started", "starting", "running", "ready", "finished", "dead"};
            int last = -1;
            while (running) {
                try {
                    int s = vm.getState();
                    if (s != last) {
                        last = s;
                        listener.onState(s >= 0 && s < names.length ? names[s] : "state " + s);
                    }
                    if (s >= 4) break;
                    Thread.sleep(1000);
                } catch (Exception e) {
                    listener.onState("VM gone: " + e.getMessage());
                    break;
                }
            }
            running = false;
        }, "darwindroid-state");
        t.setDaemon(true);
        t.start();
    }

    boolean isRunning() {
        return running;
    }

    /**
     * A stream socket to the guest's AF_VSOCK port (AVFVsock in the guest): AVF's IVirtualMachine.connectVsock, which
     * virtmgr connects for this app and hands over as a file descriptor. The guest must be listening; virtmgr refuses ports below 1024.
     */
    ParcelFileDescriptor connectVsock(int port) throws Exception {
        if (!running) throw new IllegalStateException("the VM is not running");
        return vm.connectVsock(port);   // vm is set before running (volatile) turns true
    }

    void send(byte[] bytes) {
        OutputStream o = consoleIn;
        if (o == null) return;
        try {
            o.write(bytes);
            o.flush();
        } catch (IOException e) {
            listener.onState("console input closed");
        }
    }

    void stop() {
        running = false;
        try {
            if (vm != null) vm.stop();
        } catch (Exception ignored) {
        }
    }
}

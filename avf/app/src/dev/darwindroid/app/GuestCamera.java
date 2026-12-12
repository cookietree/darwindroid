// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.display.DisplayManager;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Display;

import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.List;

/**
 * The tablet's camera as the Mac's "Tablet Camera" (avf/docs/reports/camera.md, avf/camera/ddcam-wire.h). Once the VM runs it
 * connects to the guest's AF_VSOCK port 5420, where the camera extension listens. The camera opens when the guest says a Mac app
 * streams and closes when it says none does (or the connection ends), so Android's camera indicator is on exactly then. CAMERA is
 * asked for the first time the guest wants the camera, as GuestAudio asks for the microphone.
 *
 * Pictures come from an ImageReader in the size the guest asked for, are packed to NV12 on the camera's thread and written by a
 * thread of their own. A picture that arrives while the one before is still waiting replaces it: the stream is never more than one
 * picture behind, however slow the vsock is.
 *
 * On by default for the macOS VM with the front camera: intent extra camera=back takes the other one, camera=0 turns it off.
 * Lines go to logcat (tag DarwinDroid, "camera:"). The app connects again every 2 s while nothing listens.
 */
final class GuestCamera {
    private static final long RETRY_MS = 2000, PERMISSION_RETRY_MS = 500;
    private static final int PERMISSION_REQUEST = 5420, PENDING = -1;
    private static GuestCamera instance;
    private static boolean permissionAsked;     // once per process: Android shows the dialog, the user answers

    private final Context context;
    private final Activity activity;            // for the CAMERA dialog; null when started without one
    private final VmRunner runner;
    private final boolean back;
    private final VmRunner.Listener listener;
    private final CameraManager cameras;
    private final Display display;
    private final HandlerThread cameraThread = new HandlerThread("darwindroid-camera2");
    private final Handler handler;
    private volatile boolean stopped;
    private volatile ParcelFileDescriptor connection;
    private Thread link, sender;

    // The camera's thread only.
    private CameraPeer.Session wantedBy;        // the session whose guest streams
    private CameraPeer.Request wanted;
    private int generation;                     // of the opening: callbacks of an earlier one are stale
    private CameraDevice device;
    private CameraCaptureSession capture;
    private ImageReader reader;
    private int sensorDegrees, facing, told = PENDING, sequence, turnChecked, turn;
    private Range<Integer> rate;
    private byte[] packing;
    private final Runnable retry = this::open;

    // Under frameLock: the picture waiting for the sender.
    private final Object frameLock = new Object();
    private byte[] waiting;
    private int waitingBytes, waitingSequence;
    private long waitingTime;
    private CameraPeer.Session waitingFor;
    private long sent, replaced, sendNs;

    private GuestCamera(Context context, VmRunner runner, boolean back, VmRunner.Listener listener) {
        this.context = context.getApplicationContext();
        this.activity = context instanceof Activity ? (Activity) context : null;
        this.runner = runner;
        this.back = back;
        this.listener = listener;
        this.cameras = this.context.getSystemService(CameraManager.class);
        this.display = this.context.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY);
        cameraThread.start();
        handler = new Handler(cameraThread.getLooper());
    }

    /** Starts the camera link, or starts it again with the other camera; which: null or front, back, 0 (off). */
    static synchronized void start(Context context, VmRunner runner, String which, VmRunner.Listener listener) {
        which = which == null ? "front" : which.trim();
        stop();
        if (which.equals("0")) return;
        if (!which.equals("front") && !which.equals("back")) {
            listener.onState("camera: not 0, front or back: " + which);
            return;
        }
        instance = new GuestCamera(context, runner, which.equals("back"), listener);
        instance.begin();
    }

    static synchronized void stop() {
        GuestCamera c = instance;
        if (c == null) return;
        instance = null;
        c.stopped = true;
        ParcelFileDescriptor pfd = c.connection;
        if (pfd != null) {
            try {
                pfd.close();   // ends the session's blocking read
            } catch (IOException ignored) {
            }
        }
        synchronized (c.frameLock) {
            c.frameLock.notifyAll();
        }
        c.link.interrupt();
        c.handler.post(() -> {
            c.want(null, null);
            c.cameraThread.quitSafely();
        });
    }

    private void begin() {
        line("waiting for the guest on vsock port " + CameraPeer.PORT + ", " + (back ? "back" : "front") + " camera");
        link = new Thread(this::linkLoop, "darwindroid-camera");
        link.setDaemon(true);
        link.start();
        sender = new Thread(this::sendLoop, "darwindroid-camera-send");
        sender.setDaemon(true);
        sender.start();
    }

    private void line(String text) {
        Log.i(MainActivity.TAG, "camera: " + text);
    }

    // ---- the connection ----

    private void linkLoop() {
        long nextReport = 0;
        while (!stopped) {
            ParcelFileDescriptor pfd = null;
            try {
                if (runner.isRunning()) pfd = runner.connectVsock(CameraPeer.PORT);
            } catch (Exception e) {
                // Refused: the camera extension is not up yet (or not installed), or the VM is not.
                if (System.currentTimeMillis() >= nextReport) {
                    line("port " + CameraPeer.PORT + " not ready: " + e);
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
            String end;
            CameraPeer.Session session = null;
            try (FileInputStream in = new FileInputStream(pfd.getFileDescriptor());
                    FileOutputStream out = new FileOutputStream(pfd.getFileDescriptor())) {
                final CameraPeer.Session s = session = new CameraPeer.Session(in, out);
                s.hello(tabletCameras());
                line("connected: protocol " + s.guestVersion);
                listener.onState("camera: the guest has the tablet's camera");
                s.run(new CameraPeer.Events() {
                    @Override public void onOpen(CameraPeer.Request r) { handler.post(() -> want(s, r)); }
                    @Override public void onClose() { handler.post(() -> want(s, null)); }
                });
                end = "ended";
            } catch (IOException | RuntimeException e) {
                end = stopped ? "stopped" : e.toString();
            }
            final CameraPeer.Session over = session;
            handler.post(() -> {
                if (wantedBy == over) want(null, null);   // the camera does not stay open for a guest that is gone
            });
            connection = null;
            try {
                pfd.close();
            } catch (IOException ignored) {
            }
            line("session ended (" + end + ")");
            nextReport = 0;
        }
    }

    /** CameraPeer.FRONT | BACK as the tablet has them; needs no permission. */
    private int tabletCameras() {
        int bits = 0;
        try {
            for (String id : cameras.getCameraIdList()) {
                Integer lens = cameras.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
                if (lens == null) continue;
                if (lens == CameraCharacteristics.LENS_FACING_FRONT) bits |= CameraPeer.FRONT;
                if (lens == CameraCharacteristics.LENS_FACING_BACK) bits |= CameraPeer.BACK;
            }
        } catch (CameraAccessException | RuntimeException e) {
            line("cannot list the cameras: " + e);
        }
        return bits;
    }

    private void sendLoop() {
        byte[] sending = null;
        try {
            while (!stopped) {
                CameraPeer.Session s;
                int bytes, number;
                long time;
                synchronized (frameLock) {
                    while (!stopped && waitingBytes == 0) frameLock.wait();
                    if (stopped) return;
                    byte[] spare = sending;
                    sending = waiting;
                    waiting = spare;   // the camera's thread packs the next picture into the buffer just sent
                    bytes = waitingBytes;
                    number = waitingSequence;
                    time = waitingTime;
                    s = waitingFor;
                    waitingBytes = 0;
                }
                long before = System.nanoTime();
                try {
                    s.sendFrame(time, number, sending, bytes);
                } catch (IOException e) {
                    // The link's thread ends the session when its read fails; closing makes sure it does.
                    ParcelFileDescriptor pfd = connection;
                    if (pfd != null) {
                        try {
                            pfd.close();
                        } catch (IOException ignored) {
                        }
                    }
                    continue;
                }
                synchronized (frameLock) {
                    sendNs += System.nanoTime() - before;
                    if (++sent % 300 == 0) {
                        line(sent + " frames sent, " + replaced + " replaced before they went, " + sendNs / 300 / 1000 + " us a frame, "
                                + bytes + " bytes each");
                        sendNs = 0;
                    }
                }
            }
        } catch (InterruptedException ignored) {
        }
    }

    // ---- the camera: everything below runs on the camera's thread ----

    /** The guest of session s streams as r says (or, with r null, no longer). */
    private void want(CameraPeer.Session s, CameraPeer.Request r) {
        handler.removeCallbacks(retry);
        closeCamera();
        if (wanted != null && r == null) {
            line("closed: " + sent + " frames sent, " + replaced + " replaced before they went");
        }
        wantedBy = r != null ? s : null;
        wanted = r;
        told = PENDING;
        if (r != null) {
            line("the guest wants " + r);
            synchronized (frameLock) {
                sent = replaced = sendNs = 0;
            }
            open();
        }
    }

    private void closeCamera() {
        generation++;
        if (capture != null) {
            try {
                capture.close();
            } catch (RuntimeException ignored) {
            }
            capture = null;
        }
        if (device != null) {
            device.close();
            device = null;
        }
        if (reader != null) {
            reader.close();
            reader = null;
        }
        synchronized (frameLock) {
            waitingBytes = 0;   // a picture not sent yet stays unsent
        }
    }

    /** The guest hears a status once, and the next time only when it changed. */
    private void tell(int status, String text) {
        if (told == status || wantedBy == null) return;
        told = status;
        line(text);
        if (status != CameraPeer.OK) listener.onState("camera: " + text);
        try {
            wantedBy.sendFormat(status, wanted, facing, turn == 180 ? 0 : turn);
        } catch (IOException ignored) {   // the link's thread ends the session
        }
    }

    private void again(int status, String text, long afterMs) {
        closeCamera();
        tell(status, text);
        handler.removeCallbacks(retry);
        handler.postDelayed(retry, afterMs);
    }

    private void open() {
        if (wanted == null || device != null) return;
        if (context.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            askPermission();
            again(CameraPeer.NO_PERMISSION, "the guest wants the camera: waiting for the CAMERA permission", PERMISSION_RETRY_MS);
            return;
        }
        final int opening = ++generation;
        try {
            String id = choose();
            if (id == null) {
                again(CameraPeer.NO_CAMERA, "no camera gives " + wanted.width + "x" + wanted.height, 10 * RETRY_MS);
                return;
            }
            reader = ImageReader.newInstance(wanted.width, wanted.height, ImageFormat.YUV_420_888, 3);
            reader.setOnImageAvailableListener(this::picture, handler);
            cameras.openCamera(id, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice d) {
                    if (opening != generation) {
                        d.close();
                        return;
                    }
                    device = d;
                    configure(opening);
                }

                @Override
                public void onDisconnected(CameraDevice d) {
                    d.close();
                    if (opening != generation) return;
                    device = null;
                    again(CameraPeer.BUSY, "the camera was taken away (another app, or the app went to the background)", RETRY_MS);
                }

                @Override
                public void onError(CameraDevice d, int error) {
                    d.close();
                    if (opening != generation) return;
                    device = null;
                    again(CameraPeer.BUSY, "the camera failed (error " + error + ")", RETRY_MS);
                }
            }, handler);
        } catch (CameraAccessException | RuntimeException e) {   // in use, disabled by policy, the permission went away
            again(CameraPeer.BUSY, "the camera did not open: " + e, RETRY_MS);
        }
    }

    /** The camera on the side the user chose (or, without one there, any) that gives the size; null when none does. */
    private String choose() throws CameraAccessException {
        String chosen = null;
        for (String id : cameras.getCameraIdList()) {
            CameraCharacteristics c = cameras.getCameraCharacteristics(id);
            Integer lens = c.get(CameraCharacteristics.LENS_FACING);
            StreamConfigurationMap map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            if (lens == null || map == null) continue;
            Size[] sizes = map.getOutputSizes(ImageFormat.YUV_420_888);
            boolean fits = false;
            if (sizes != null) {
                for (Size size : sizes) fits |= size.getWidth() == wanted.width && size.getHeight() == wanted.height;
            }
            boolean side = lens == (back ? CameraCharacteristics.LENS_FACING_BACK : CameraCharacteristics.LENS_FACING_FRONT);
            if (!fits || (chosen != null && !side)) continue;
            chosen = id;
            facing = lens == CameraCharacteristics.LENS_FACING_BACK ? CameraPeer.BACK : CameraPeer.FRONT;
            Integer degrees = c.get(CameraCharacteristics.SENSOR_ORIENTATION);
            sensorDegrees = degrees != null ? degrees : 0;
            // The steadiest rate that reaches what the guest asked for: [30, 30] before [15, 30].
            rate = null;
            Range<Integer>[] ranges = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
            if (ranges != null) {
                for (Range<Integer> r : ranges) {
                    if (r.getUpper() == wanted.fps && (rate == null || r.getLower() > rate.getLower())) rate = r;
                }
            }
            if (side) break;
        }
        return chosen;
    }

    private void configure(int opening) {
        try {
            OutputConfiguration output = new OutputConfiguration(reader.getSurface());
            device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, List.of(output), handler::post,
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession session) {
                            if (opening != generation) return;
                            capture = session;
                            try {
                                CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                                request.addTarget(reader.getSurface());
                                if (rate != null) request.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, rate);
                                session.setRepeatingRequest(request.build(), null, handler);
                            } catch (CameraAccessException | RuntimeException e) {
                                again(CameraPeer.BUSY, "the camera did not start: " + e, RETRY_MS);
                                return;
                            }
                            sequence = 0;
                            turnChecked = 0;
                            turn = turnNeeded();
                            tell(CameraPeer.OK, "open: " + (facing == CameraPeer.BACK ? "back" : "front") + " camera, " + wanted
                                    + (rate != null ? " (" + rate + ")" : "") + ", sensor at " + sensorDegrees + " degrees, turning "
                                    + turn);
                            if (turn % 180 != 0) line("the picture is sideways on this device (" + turn + " degrees): sent as it is");
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession session) {
                            if (opening != generation) return;
                            again(CameraPeer.BUSY, "the camera refused the " + wanted.width + "x" + wanted.height + " output", RETRY_MS);
                        }
                    }));
        } catch (CameraAccessException | RuntimeException e) {
            again(CameraPeer.BUSY, "the camera did not start: " + e, RETRY_MS);
        }
    }

    /** Degrees clockwise that make the sensor's picture upright on the screen as it is held now. */
    private int turnNeeded() {
        int screen = display != null ? display.getRotation() * 90 : 0;
        return facing == CameraPeer.FRONT ? (sensorDegrees + screen) % 360 : (sensorDegrees - screen + 360) % 360;
    }

    private void picture(ImageReader from) {
        Image image;
        try {
            image = from.acquireLatestImage();
        } catch (RuntimeException e) {   // the reader was closed under us
            return;
        }
        if (image == null) return;
        try {
            if (from != reader || capture == null || wanted == null || image.getWidth() != wanted.width
                    || image.getHeight() != wanted.height) {
                return;
            }
            if (turnChecked++ % 15 == 0) turn = turnNeeded();   // the tablet may be turned over while it streams
            int bytes = CameraPeer.frameBytes(wanted.width, wanted.height);
            if (packing == null || packing.length != bytes) packing = new byte[bytes];
            Image.Plane[] planes = image.getPlanes();
            CameraPeer.pack(planes[0].getBuffer(), planes[0].getRowStride(), planes[1].getBuffer(), planes[2].getBuffer(),
                    planes[1].getRowStride(), planes[1].getPixelStride(), wanted.width, wanted.height, turn == 180, packing);
            synchronized (frameLock) {
                if (waitingBytes != 0) replaced++;
                byte[] spare = waiting;
                waiting = packing;
                packing = spare;
                waitingBytes = bytes;
                waitingSequence = ++sequence;
                waitingTime = image.getTimestamp();
                waitingFor = wantedBy;
                frameLock.notifyAll();
            }
        } finally {
            image.close();
        }
    }

    private void askPermission() {
        synchronized (GuestCamera.class) {
            if (permissionAsked || activity == null) return;
            permissionAsked = true;
        }
        activity.runOnUiThread(() -> {
            try {
                activity.requestPermissions(new String[] {Manifest.permission.CAMERA}, PERMISSION_REQUEST);
            } catch (RuntimeException e) {
                line("cannot ask for CAMERA: " + e);
            }
        });
    }
}

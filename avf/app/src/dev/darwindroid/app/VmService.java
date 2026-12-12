// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.Manifest;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.graphics.drawable.Icon;
import android.os.IBinder;
import android.os.PowerManager;
import android.util.Log;

/**
 * A foreground service while a VM runs, so that Android keeps the app's process out of the cached-app freezer when the activity
 * is stopped (screen off, another app on top). A frozen process stops the VM: crosvm runs as the app's uid and is frozen with it.
 * It does no work itself; MainActivity starts it with the VM and stops it in onDestroy.
 *
 * Its notification is also the way to the app while the VM runs: a touch brings the guest's screen back, and the action
 * "Settings" opens SettingsActivity (MainActivity's bar, which has the same button, hides once the guest's display shows).
 *
 * The service also holds a partial wake lock. A foreground service does not keep the CPU on: with the screen off and no wake lock
 * Android suspends the whole SoC whenever nothing needs it, waking for ~0.1 s every 0.4 to 1.4 s, and the VM runs only in those
 * gaps while its clock keeps going (GPU phase 1b, 2026-12-07: the session spent 7.2 of 13.5 s suspended, the guest saw its display
 * ticks up to 1.44 s late and one readback take 1.5 s). The lock is honoured in Doze too, because the process is in the
 * foreground-service state. It costs battery while the VM runs, which is what a running VM asks for.
 *
 * Once RECORD_AUDIO is granted the service is also of the microphone type (gp56). Without it Android hands a background app's
 * AudioRecord zeros: with the screen off, "Tablet Microphone" recorded 3 s at -120 dBFS while the tablet's side said "recording".
 * Android lets a service take that type only while the app is in the foreground, so MainActivity asks again from onStart and after
 * the permission dialog (micUpgrade); if Android still refuses, the service stays special-use and the microphone works only while
 * the app is on the screen.
 *
 * The camera type follows the same rule with the CAMERA permission (GuestCamera, avf/docs/reports/camera.md): without it Android
 * takes the camera away from an app that is not on the screen.
 */
public final class VmService extends Service {
    private static final String CHANNEL = "vm";
    private static volatile boolean started, microphone, camera;   // the service runs; it has the microphone, the camera type
    private PowerManager.WakeLock wakeLock;

    static void start(Context context) {
        try {
            context.startForegroundService(new Intent(context, VmService.class));
        } catch (RuntimeException e) {   // ForegroundServiceStartNotAllowedException when the app is not in the foreground
            Log.w("DarwinDroid", "foreground service not started; the VM may be frozen while the app is in the background", e);
        }
    }

    static void stop(Context context) {
        started = false;
        context.stopService(new Intent(context, VmService.class));
    }

    /**
     * From the foreground: once RECORD_AUDIO or CAMERA is granted, start the running service again so that it takes the microphone
     * or camera type.
     */
    static void micUpgrade(Context context) {
        if (started && ((!microphone && micGranted(context)) || (!camera && cameraGranted(context)))) start(context);
    }

    private static boolean micGranted(Context context) {
        return context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    private static boolean cameraGranted(Context context) {
        return context.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        NotificationManager manager = getSystemService(NotificationManager.class);
        manager.createNotificationChannel(new NotificationChannel(CHANNEL, "Virtual machine", NotificationManager.IMPORTANCE_LOW));
        PendingIntent screen = PendingIntent.getActivity(this, 0,
                new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), PendingIntent.FLAG_IMMUTABLE);
        PendingIntent settings = PendingIntent.getActivity(this, 1,
                new Intent(this, SettingsActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK), PendingIntent.FLAG_IMMUTABLE);
        Notification notification = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setContentTitle("DarwinDroid")
                .setContentText("The virtual machine is running")
                .setOngoing(true)
                .setContentIntent(screen)
                .addAction(new Notification.Action.Builder(
                        Icon.createWithResource(this, android.R.drawable.ic_menu_preferences), "Settings", settings).build())
                .build();
        int types = ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE;
        boolean mic = false, cam = false;
        // With the camera type first, then as before it: a refusal of the camera must not cost the microphone.
        if (cameraGranted(this)) {
            int more = ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA | (micGranted(this) ? ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE : 0);
            try {
                startForeground(1, notification, types | more);
                cam = true;
                mic = micGranted(this);
            } catch (RuntimeException e) {   // as for the microphone below
                Log.w("DarwinDroid", "foreground service: no camera type (" + e.getMessage() + "); the camera works only on the screen");
            }
        }
        if (!cam && micGranted(this)) {
            try {
                startForeground(1, notification, types | ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE);
                mic = true;
            } catch (RuntimeException e) {   // SecurityException or ForegroundServiceTypeException: not allowed from the background
                Log.w("DarwinDroid", "foreground service: no microphone type (" + e.getMessage() + "); the microphone records only on the screen");
            }
        }
        if (!mic && !cam) startForeground(1, notification, types);
        if (mic != microphone || cam != camera || !started) {
            Log.i("DarwinDroid", "foreground service: " + (mic ? "special use and microphone" : "special use") + (cam ? " and camera" : ""));
        }
        microphone = mic;
        camera = cam;
        started = true;
        if (wakeLock == null) {
            wakeLock = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "DarwinDroid:vm");
            wakeLock.setReferenceCounted(false);
            wakeLock.acquire();
            Log.i("DarwinDroid", "partial wake lock held while the VM runs");
        }
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        started = microphone = camera = false;
        if (wakeLock != null) {
            wakeLock.release();
            wakeLock = null;
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}

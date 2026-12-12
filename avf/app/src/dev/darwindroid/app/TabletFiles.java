// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Environment;
import android.provider.Settings;
import android.util.Log;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.util.ArrayList;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The tablet's storage as the macOS guest's /Volumes/Tablet, and Quick Share for the guest's files (avf/docs/reports/tablet-files.md).
 * libddnet.so (ddfs.c) serves the shared storage (/storage/emulated/0) over NFSv3 at the guest's 10.0.2.2:2049; the app needs All
 * files access (MANAGE_EXTERNAL_STORAGE, which the user turns on in Settings: the bar's Files button opens the page) and, until it
 * has it, the server refuses the guest's mounts and says why. macOS's ._* and .DS_Store files go to files/appledouble, not to the
 * tablet's folders.
 *
 * The guest's "Send with tablet (Quick Share)" Quick Action puts its files in the shared folder and sends their paths (POST /share
 * to 10.0.2.2:8080); the library calls share with the absolute paths, and this opens Quick Share on them (which reaches Galaxy
 * devices and, with One UI 9, Apple devices) through ShareProvider's content URIs, or Android's share sheet if Quick Share does not
 * take them. Android lets only an app on the screen start an activity, so this needs the VM's screen in front.
 */
final class TabletFiles {
    static final String QUICK_SHARE = "com.samsung.android.app.sharelive";
    private static volatile Activity front;   // the visible MainActivity (onStart to onStop)

    private TabletFiles() {}

    /** The shared storage: /storage/emulated/0. */
    static File root() {
        return Environment.getExternalStorageDirectory();
    }

    /** Where macOS's metadata files (._*, .DS_Store) go instead of the tablet's folders. */
    static File shadow(Context context) {
        return new File(context.getFilesDir(), "appledouble");
    }

    /** null when the app may use the storage now, else why not (for the server's log and refusals). */
    static String denied() {
        return Environment.isExternalStorageManager() ? null
                : "DarwinDroid has no All files access (Settings > Apps > Special access > All files access, or the bar's Files button)";
    }

    /** The Settings page with this app's All files access switch. */
    static void openSettings(Activity activity) {
        try {
            activity.startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:" + activity.getPackageName())));
        } catch (ActivityNotFoundException e) {
            activity.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    /** One line for the status bar: what the guest sees. */
    static String state() {
        String why = denied();
        return why == null ? "files: the tablet's storage is the Mac's /Volumes/Tablet (All files access on)"
                : "files: off until All files access is on (tap Files) — " + why;
    }

    static void shown(Activity activity) {
        front = activity;
        NetBridge.filesAccess(denied());
    }

    static void hidden(Activity activity) {
        if (front == activity) front = null;
    }

    /**
     * From libddnet (POST /share from the guest), on its connection's thread: absolute paths of files in the shared storage, checked
     * there. Opens Quick Share (or the share sheet) on them and returns one line for the guest, "error: ..." when nothing opened.
     */
    static String share(String[] paths) {
        Activity activity = front;
        if (activity == null) return "error: the DarwinDroid screen is not in front on the tablet (Android lets only the app in front share)";
        String rootPath = root().getAbsolutePath();
        ArrayList<Uri> uris = new ArrayList<>();
        String type = null;
        for (String path : paths) {
            if (!path.startsWith(rootPath + "/")) return "error: not in the shared storage: " + path;
            uris.add(ShareProvider.uri(path.substring(rootPath.length() + 1)));
            type = commonType(type, ShareProvider.type(path));
        }
        if (uris.isEmpty()) return "error: no files";
        String what = paths.length == 1 ? new File(paths[0]).getName() : paths.length + " files";
        Intent send;
        if (uris.size() == 1) {
            send = new Intent(Intent.ACTION_SEND).putExtra(Intent.EXTRA_STREAM, uris.get(0));
        } else {
            send = new Intent(Intent.ACTION_SEND_MULTIPLE).putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
        }
        send.setType(type);
        ClipData clip = ClipData.newRawUri(what, uris.get(0));
        for (int i = 1; i < uris.size(); i++) clip.addItem(new ClipData.Item(uris.get(i)));
        send.setClipData(clip);
        send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);

        String[] answer = {"error: the tablet's screen did not answer"};
        CountDownLatch done = new CountDownLatch(1);
        activity.runOnUiThread(() -> {
            try {
                answer[0] = open(activity, send, what);
            } catch (RuntimeException e) {
                Log.w(MainActivity.TAG, "share failed", e);
                answer[0] = "error: " + e;
            }
            done.countDown();
        });
        try {
            if (!done.await(10, TimeUnit.SECONDS)) return "error: the tablet's screen did not answer in 10 s";
        } catch (InterruptedException e) {
            return "error: interrupted";
        }
        Log.i(MainActivity.TAG, "share: " + answer[0]);
        return answer[0];
    }

    /** Quick Share first; the system chooser when Quick Share is missing or refuses. On the UI thread. */
    private static String open(Activity activity, Intent send, String what) {
        String why;
        Intent quick = new Intent(send).setPackage(QUICK_SHARE);
        if (quick.resolveActivity(activity.getPackageManager()) != null) {
            try {
                activity.startActivity(quick);
                return "Quick Share opened on the tablet for " + what;
            } catch (ActivityNotFoundException | SecurityException e) {
                why = "Quick Share refused: " + e.getMessage();
            }
        } else {
            why = "no Quick Share (" + QUICK_SHARE + ") for this";
        }
        activity.startActivity(Intent.createChooser(send, "Send from the Mac: " + what));
        return "the tablet's share sheet opened for " + what + " (" + why + ")";
    }

    /** The intent's type: the files' type when they agree, image/* when only the top level does, else * / *. */
    private static String commonType(String sofar, String next) {
        if (sofar == null || sofar.equals(next)) return next;
        String a = sofar.substring(0, sofar.indexOf('/')), b = next.substring(0, next.indexOf('/'));
        return a.equals(b) ? a + "/*" : "*/*";
    }

    static String mimeOf(String name) {
        int dot = name.lastIndexOf('.');
        String type = dot < 0 ? null
                : MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase(Locale.ROOT));
        return type != null ? type : "application/octet-stream";
    }
}

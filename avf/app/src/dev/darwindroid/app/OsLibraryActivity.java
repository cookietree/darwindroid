// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * The OS library's screen (OsLibrary; avf/docs/bring-your-own-macos.md): the installed systems as a list (a touch boots one),
 * importing one from a folder, and removing one. MainActivity comes here first when the user has a choice to make (attach), and
 * the settings' "Import a system" opens it (SettingsActivity, which the bar's Settings button opens).
 *
 * Which system a start boots (decide):
 *   - any of the development extras dir, firmware or boot: none of the library's; MainActivity is as it was
 *   - extra system=ID: that system; system=dev: the development folder VmRunner.DEFAULT_DIR
 *   - extra library=1: this screen
 *   - the system chosen in the settings or last booted from this list (SettingsActivity.savedSystem), while it can boot
 *   - otherwise the candidates are the installed systems and, when its macos.img can be opened, the development folder:
 *     one candidate boots, more than one (or none at all) comes here.
 *
 * Importing reads a folder that holds manifest.json and the three files avf/disk/make-system.sh wrote:
 *   - one the user picks with Android's folder picker (ACTION_OPEN_DOCUMENT_TREE: the tablet's storage, a USB drive, an SD card),
 *     read as streams through the documents provider;
 *   - one that adb push put under the app's own folder of the shared storage (Android/data/dev.darwindroid.app/files/import/NAME) or
 *     under /data/local/tmp/darwindroid-import/NAME. After a finished import the app's own folder's copy is removed (it only took space).
 * The copy runs on a thread of the process, not of this activity: leaving the screen does not stop it, and coming back shows it.
 */
public class OsLibraryActivity extends Activity {
    private static final String TAG = "DarwinDroid";
    private static final int PICK_FOLDER = 1;
    /** Where adb push can put a system besides the app's own folder (the app reads the shell's files there, as it does DEFAULT_DIR's). */
    static final String SHELL_IMPORT_DIR = "/data/local/tmp/darwindroid-import";
    static final String SUPPORTED_ASSET = "supported-macos.json";

    /** The system this process last started a VM from (its id, or "dev"), which must not be removed under it. */
    private static volatile String booted;
    /** The one import of the process, running or finished and not yet shown. */
    private static volatile Job job;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private OsLibrary library;
    private LinearLayout rows;
    private TextView note;
    private LinearLayout progressBox;
    private ProgressBar progressBar;
    private TextView progressText;
    private Button cancel;

    // ---- what MainActivity asks ----

    static OsLibrary library(Context context) {
        return new OsLibrary(new File(context.getFilesDir(), "systems"));
    }

    private static final class Decision {
        boolean show;            // come to this screen instead of starting a VM
        OsLibrary.Entry entry;   // boot this one; null: the development folder and extras, as before the library
    }

    private static Decision decide(Activity activity) {
        Decision d = new Decision();
        Intent intent = activity.getIntent();
        if (intent.hasExtra("dir") || intent.hasExtra("firmware") || intent.hasExtra("boot")) return d;
        String system = intent.getStringExtra("system");
        if ("dev".equals(system)) return d;
        List<OsLibrary.Entry> installed = library(activity).list();
        if (system != null) {
            for (OsLibrary.Entry e : installed) {
                if (e.id().equals(system) && e.problem == null) d.entry = e;
            }
            d.show = d.entry == null;   // no such system (any more): the list says what there is
            return d;
        }
        if ("1".equals(intent.getStringExtra("library"))) {
            d.show = true;
            return d;
        }
        boolean dev = devFolderUsable();
        String saved = SettingsActivity.savedSystem(activity);
        if ("dev".equals(saved) && dev) return d;
        for (OsLibrary.Entry e : installed) {
            if (e.id().equals(saved) && e.problem == null) d.entry = e;
        }
        if (d.entry != null) return d;
        if (installed.isEmpty()) {
            d.show = !dev;   // nothing to boot at all: the screen says how to bring a system
        } else if (installed.size() == 1 && !dev && installed.get(0).problem == null) {
            d.entry = installed.get(0);
        } else {
            d.show = true;
        }
        return d;
    }

    /**
     * Whether the development folder has a system disk this app can open: by opening it, as VmRunner will, since a file of the
     * shell's that the app may read need not be one it may stat.
     */
    static boolean devFolderUsable() {
        try (InputStream in = new FileInputStream(new File(VmRunner.DEFAULT_DIR, OsManifest.DISK_NAME))) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * From MainActivity.onCreate, before it starts the VM: adds the bar's Settings button, and returns true when this screen was opened
     * in the activity's place (the activity has finished then and must start nothing); a touch on a system starts it again with
     * the extra system=ID.
     */
    static boolean attach(Activity activity, LinearLayout bar) {
        Button open = new Button(activity);
        open.setText("Settings");
        open.setAllCaps(false);
        open.setFocusable(false);   // as the bar's other buttons: the keyboard's focus stays with the guest
        open.setOnClickListener(v -> SettingsActivity.open(activity));
        bar.addView(open);
        if (!decide(activity).show) return false;
        activity.startActivity(new Intent(activity, OsLibraryActivity.class));
        activity.finish();
        return true;
    }

    /** From MainActivity.startVm: the library's system to boot, or null for the development folder and extras. */
    static OsLibrary.Entry chosen(Activity activity) {
        OsLibrary.Entry entry = decide(activity).entry;
        booted = entry != null ? entry.id() : "dev";
        return entry;
    }

    // ---- the screen ----

    /**
     * Android 15 lays apps out edge to edge (targetSdkVersion 35): VIEW's padding is the given one plus the status bar, the navigation
     * bar and a display cutout, so that the page does not run under them.
     */
    static void padForSystemBars(View view, int left, int top, int right, int bottom) {
        view.setPadding(left, top, right, bottom);
        view.setOnApplyWindowInsetsListener((v, insets) -> {
            Insets bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(left + bars.left, top + bars.top, right + bars.right, bottom + bars.bottom);
            return insets;
        });
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        library = library(this);
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setBackgroundColor(0xff101014);
        padForSystemBars(page, 48, 32, 48, 32);

        TextView title = text("macOS systems", 24, Color.WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        page.addView(title);
        note = text("", 14, 0xffb0b0b8);
        note.setPadding(0, 8, 0, 16);
        page.addView(note);

        ScrollView scroll = new ScrollView(this);
        rows = new LinearLayout(this);
        rows.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(rows);
        page.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));

        progressBox = new LinearLayout(this);
        progressBox.setOrientation(LinearLayout.VERTICAL);
        progressBox.setPadding(0, 16, 0, 16);
        progressText = text("", 14, Color.WHITE);
        progressBox.addView(progressText);
        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setMax(1000);
        progressBox.addView(progressBar, new LinearLayout.LayoutParams(-1, -2));
        progressBox.setVisibility(View.GONE);
        page.addView(progressBox);

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.END);
        buttons.addView(button("Import from a folder", v -> pickFolder()));
        buttons.addView(button("Import what adb pushed", v -> pickPushed()));
        cancel = button("Cancel the import", v -> {
            Job j = job;
            if (j != null) j.cancelled = true;
        });
        buttons.addView(cancel);
        buttons.addView(button("Close", v -> finish()));
        page.addView(buttons);
        setContentView(page);
    }

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
        handler.post(tick);
    }

    @Override
    protected void onPause() {
        handler.removeCallbacks(tick);
        super.onPause();
    }

    private TextView text(String s, int size, int color) {
        TextView v = new TextView(this);
        v.setText(s);
        v.setTextSize(size);
        v.setTextColor(color);
        return v;
    }

    private Button button(String label, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setOnClickListener(listener);
        return b;
    }

    private static String size(long bytes) {
        if (bytes < 0) return "?";
        return bytes >= 1L << 30 ? String.format(Locale.US, "%.1f GiB", bytes / (double) (1L << 30)) : (bytes >> 20) + " MiB";
    }

    /** The list again, from the directories. */
    private void refresh() {
        boolean importing = job != null && !job.finished;
        if (!importing) library.clean();
        rows.removeAllViews();
        List<OsLibrary.Entry> installed = library.list();
        for (OsLibrary.Entry e : installed) rows.addView(row(e));
        boolean dev = devFolderUsable();
        if (dev) {
            rows.addView(plainRow("Development folder", VmRunner.DEFAULT_DIR + " (images pushed by adb)",
                    v -> boot("dev"), null));
        }
        long free = library.root.getParentFile().getUsableSpace();
        String empty = installed.isEmpty() && !dev
                ? "No system is installed. Import the folder avf/disk/make-system.sh made on your PC (avf/docs/bring-your-own-macos.md). "
                : "Touch a system to boot it; it is then the one that starts until another is chosen here or in Settings. ";
        note.setText(empty + "Free space " + size(free) + "\n"
                + "macOS comes only from a restore image you obtained yourself. This app does not distribute macOS.");
    }

    private View row(OsLibrary.Entry e) {
        OsManifest m = e.manifest;
        String head = m != null ? m.title() + "  (" + e.id() + ")" : e.id();
        StringBuilder detail = new StringBuilder();
        if (m != null) {
            OsManifest.Part disk = m.parts.get("disk");
            detail.append(m.buildLine())
                    .append("  ·  disk ").append(size(disk.bytes))
                    .append(disk.allocated > 0 ? " (used when made " + size(disk.allocated) + ")" : "")
                    .append("  ·  verdict ").append(m.verdictStatus)
                    .append("\n").append("made ").append(m.created)
                    .append("  ·  imported ").append(m.imported);
        }
        if (e.problem != null) detail.append(detail.length() > 0 ? "\n" : "").append("Cannot boot: ").append(e.problem);
        return plainRow(head, detail.toString(), e.problem == null ? v -> boot(e.id()) : null, v -> confirmDelete(e));
    }

    private View plainRow(String head, String detail, View.OnClickListener onBoot, View.OnClickListener onDelete) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(24, 20, 24, 20);
        row.setBackgroundColor(0xff1c1c24);
        LinearLayout words = new LinearLayout(this);
        words.setOrientation(LinearLayout.VERTICAL);
        TextView h = text(head, 18, onBoot != null ? Color.WHITE : 0xff909098);
        words.addView(h);
        words.addView(text(detail, 13, 0xffb0b0b8));
        row.addView(words, new LinearLayout.LayoutParams(0, -2, 1));
        if (onBoot != null) {
            row.setOnClickListener(onBoot);
            row.addView(button("Boot", onBoot));
        }
        if (onDelete != null) row.addView(button("Remove", onDelete));
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(-1, -2);
        p.bottomMargin = 12;
        row.setLayoutParams(p);
        return row;
    }

    /**
     * Starts MainActivity on a task of its own with the extra system=ID, and keeps the choice for the starts without an extra.
     * Clearing the task ends a MainActivity that is still there, and its onDestroy stops its VM: one process runs one VM. A
     * running guest is therefore not replaced from here (an abrupt stop can damage its disk); the user shuts it down first.
     */
    private void boot(String id) {
        if (MainActivity.vmRunning()) {
            message("A virtual machine is running. Shut macOS down first (Apple menu > Shut Down, or Settings > Shut down macOS), then choose the system.");
            return;
        }
        SettingsActivity.saveSystem(this, id);
        startActivity(new Intent(this, MainActivity.class).putExtra("system", id)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK));
        finish();
    }

    /** Whether this process has started a VM (it may have ended since). */
    static boolean startedBefore() {
        return booted != null;
    }

    static boolean importing() {
        Job j = job;
        return j != null && !j.finished;
    }

    /** Why the system ID cannot be removed now, or null: it was booted in this run of the app, or an import runs. */
    static String cannotRemove(String id) {
        if (id.equals(booted)) {
            return "This system was booted in this run of the app. Close the app fully (swipe it from Recents), open it again and remove it then.";
        }
        Job j = job;
        return j != null && !j.finished ? "Nothing can be removed while an import runs." : null;
    }

    private void confirmDelete(OsLibrary.Entry e) {
        String why = cannotRemove(e.id());
        if (why != null) {
            message(why);
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle("Remove: " + e.id())
                .setMessage("This system's disk is removed with it: the accounts and files made inside that macOS are gone for good.")
                .setPositiveButton("Remove", (d, w) -> {
                    try {
                        library.delete(e.id());
                        SettingsActivity.forgetSystem(this, e.id());
                    } catch (IOException x) {
                        message(x.getMessage());
                    }
                    refresh();
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void message(String text) {
        new AlertDialog.Builder(this).setMessage(text).setPositiveButton("OK", null).show();
    }

    // ---- import ----

    private void pickFolder() {
        if (busy()) return;
        try {
            startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_FOLDER);
        } catch (RuntimeException e) {   // no documents UI on this device
            message(String.valueOf(e));
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_FOLDER || result != RESULT_OK || data == null || data.getData() == null) return;
        try {
            // The tree's document id, as "primary:Download/NAME": the path without the volume's id.
            String id = String.valueOf(data.getData().getLastPathSegment());
            startImport(new TreeSource(this, data.getData()), null, id.substring(id.indexOf(':') + 1));
        } catch (RuntimeException e) {   // the provider refused the listing
            message("Could not read the folder: " + e);
        }
    }

    /** The folders adb push filled: each directory with a manifest.json under the two import directories (or those themselves). */
    private List<File> pushed() {
        List<File> found = new ArrayList<>();
        File own = getExternalFilesDir(null);
        File ownImport = own != null ? new File(own, "import") : null;
        if (ownImport != null) ownImport.mkdirs();   // so that the place is there for adb push
        for (File base : new File[] {ownImport, new File(SHELL_IMPORT_DIR)}) {
            if (base == null) continue;
            if (new File(base, OsManifest.FILE).isFile()) found.add(base);
            File[] dirs = base.listFiles(File::isDirectory);
            if (dirs == null) continue;
            for (File dir : dirs) {
                if (new File(dir, OsManifest.FILE).isFile()) found.add(dir);
            }
        }
        return found;
    }

    private void pickPushed() {
        if (busy()) return;
        List<File> found = pushed();
        File own = getExternalFilesDir(null);
        if (found.isEmpty()) {
            message("No folder with a manifest.json. Push one from the PC:\n\n"
                    + "adb push SYSTEM_DIR " + (own != null ? new File(own, "import").getPath() : SHELL_IMPORT_DIR) + "/\n\n"
                    + "or " + SHELL_IMPORT_DIR + "/");
            return;
        }
        if (found.size() == 1) {
            startImport(new OsLibrary.Folder(found.get(0)), found.get(0), found.get(0).getPath());
            return;
        }
        String[] names = new String[found.size()];
        for (int i = 0; i < names.length; i++) names[i] = found.get(i).getPath();
        new AlertDialog.Builder(this).setTitle("Folder to import")
                .setItems(names, (d, which) -> startImport(new OsLibrary.Folder(found.get(which)), found.get(which), names[which]))
                .show();
    }

    private boolean busy() {
        Job j = job;
        if (j == null || j.finished) return false;
        message("An import is running already.");
        return true;
    }

    /** One import, on its own thread. folder: the pushed folder it reads, removed afterwards when it is the app's own; else null. */
    private static final class Job {
        final String label;
        volatile String part = "";
        volatile long done, total;
        volatile boolean cancelled, finished, shown;
        volatile String result;          // the installed system's id
        volatile List<String> refused;   // why not
        volatile String failed;          // or what went wrong

        Job(String label) {
            this.label = label;
        }
    }

    private void startImport(OsLibrary.Source source, File folder, String label) {
        String supported;
        try (InputStream in = getAssets().open(SUPPORTED_ASSET)) {
            supported = new String(in.readAllBytes(), StandardCharsets.UTF_8);
        } catch (IOException e) {
            message("supported-macos.json is not in this APK (avf/app/build.sh): " + e.getMessage());
            return;
        }
        final Job j = new Job(label);
        job = j;
        final OsLibrary lib = library;
        final File own = getExternalFilesDir(null);
        Thread thread = new Thread(() -> {
            try {
                OsLibrary.Entry entry = lib.importFrom(source, supported, false, new OsLibrary.Progress() {
                    @Override public void at(String part, long done, long total) {
                        j.part = part;
                        j.done = done;
                        j.total = total;
                    }
                    @Override public boolean cancelled() { return j.cancelled; }
                });
                j.result = entry.id();
                // The pushed copy under the app's own folder has done its work and takes as much space as the system does.
                if (folder != null && own != null && folder.getPath().startsWith(own.getPath())) {
                    File[] files = folder.listFiles();
                    if (files != null) {
                        for (File f : files) f.delete();
                    }
                    folder.delete();
                }
            } catch (OsLibrary.Refused e) {
                j.refused = e.reasons;
            } catch (OsLibrary.Cancelled e) {
                j.failed = "Cancelled.";
            } catch (IOException | RuntimeException e) {
                Log.e(TAG, "import failed", e);
                j.failed = String.valueOf(e);
            }
            j.finished = true;
        }, "darwindroid-import");
        thread.setDaemon(true);
        thread.start();
        handler.post(tick);
    }

    /** Shows the running import's progress twice a second, and its end once. */
    private final Runnable tick = new Runnable() {
        @Override public void run() {
            handler.removeCallbacks(this);
            Job j = job;
            boolean running = j != null && !j.finished;
            progressBox.setVisibility(running ? View.VISIBLE : View.GONE);
            cancel.setVisibility(running ? View.VISIBLE : View.GONE);
            // The copy takes minutes: the screen stays on for it, and with it the app in the foreground (a cached app is frozen).
            if (running) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            if (running) {
                progressBar.setProgress(j.total > 0 ? (int) (j.done * 1000 / j.total) : 0);
                progressText.setText("Importing: " + j.label + "  ·  " + j.part + "  " + size(j.done) + " / " + size(j.total)
                        + "  (keep this screen open)");
                handler.postDelayed(this, 500);
            } else if (j != null && !j.shown) {
                j.shown = true;
                refresh();
                if (j.result != null) {
                    message("Imported: " + j.result);
                } else if (j.refused != null) {
                    message("Not imported:\n\n" + String.join("\n", j.refused));
                } else {
                    message("The import failed: " + j.failed);
                }
            }
        }
    };

    /** The files directly inside a folder the user picked through the Storage Access Framework, read through its provider. */
    private static final class TreeSource implements OsLibrary.Source {
        private final Context context;
        private final Uri tree;
        private final Map<String, String> ids = new HashMap<>();   // display name -> document id
        private final Map<String, Long> sizes = new HashMap<>();

        TreeSource(Context context, Uri tree) {
            this.context = context.getApplicationContext();
            this.tree = tree;
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
            String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                    DocumentsContract.Document.COLUMN_SIZE, DocumentsContract.Document.COLUMN_MIME_TYPE};
            try (Cursor c = context.getContentResolver().query(children, columns, null, null, null)) {
                while (c != null && c.moveToNext()) {
                    if (DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(3)) || c.getString(1) == null) continue;
                    ids.put(c.getString(1), c.getString(0));
                    sizes.put(c.getString(1), c.isNull(2) ? -2L : c.getLong(2));   // a provider need not know a size
                }
            }
        }

        @Override
        public long size(String name) {
            Long size = sizes.get(name);
            return size == null ? -1 : size;
        }

        @Override
        public InputStream open(String name) throws IOException {
            String id = ids.get(name);
            if (id == null) throw new IOException(name + " is not in the folder");
            InputStream in = context.getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, id));
            if (in == null) throw new IOException("the provider did not open " + name);
            return in;
        }
    }
}

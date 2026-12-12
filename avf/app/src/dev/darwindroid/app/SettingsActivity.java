// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.system.ErrnoException;
import android.system.Os;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * The settings: which macOS starts (the OS library's systems and the development folder), with how many CPU cores and how much
 * memory (BootDisks: only the combinations the system has a boot disk for), the display (Standard or Sharp: GuestDisplay), and
 * shutting macOS down. The choices are kept in the shared preferences "settings" (system, cpus, memory_mib, display) and read when
 * a VM starts, so a change applies to the next start.
 *
 * It has no launcher icon of its own: it opens from the bar's Settings button, the app icon's long-press shortcut
 * (MainActivity.publishShortcuts) and an action on VmService's notification, because the bar of MainActivity hides once the
 * guest's display shows: the settings must be reachable while macOS runs, without ending it. It is a task of its own for that.
 *
 * Which start the saved choices apply to (forStart, framebufferFor): one without any of the extras cpus, memory, boot, firmware
 * and dir (and, for the display, fb).
 * A start with one of them is a development start and is exactly as it was before there were settings: cores, memory and boot
 * disk belong together, so a saved one is never mixed with a given one.
 *
 * This screen never stops a running VM: an abrupt stop can damage the guest's disk. "Shut down macOS" asks the guest to shut
 * itself down through its serial console.
 */
public class SettingsActivity extends Activity {
    private static final String PREFS = "settings";
    private static final String SYSTEM = "system", CPUS = "cpus", MEMORY = "memory_mib", DISPLAY = "display";
    /** The extras that make a start a development start, which the saved choices leave as it was. */
    private static final String[] DEVELOPMENT_EXTRAS = {"cpus", "memory", "boot", "firmware", "dir"};
    /** The saved system's name for the development folder VmRunner.DEFAULT_DIR, as in the intent extra system=dev. */
    static final String DEV = "dev";

    private final Handler handler = new Handler(Looper.getMainLooper());
    private OsLibrary library;
    private LinearLayout content;
    private boolean shownRunning;

    // ---- what the rest of the app asks ----

    private static SharedPreferences prefs(Context context) {
        return context.getSharedPreferences(PREFS, MODE_PRIVATE);
    }

    /** The system chosen here or last booted from the library's list: an id, DEV, or null when none was chosen. */
    static String savedSystem(Context context) {
        return prefs(context).getString(SYSTEM, null);
    }

    static void saveSystem(Context context, String id) {
        prefs(context).edit().putString(SYSTEM, id).apply();
    }

    /** The system ID was removed: it is no longer the chosen one. */
    static void forgetSystem(Context context, String id) {
        if (id.equals(savedSystem(context))) prefs(context).edit().remove(SYSTEM).apply();
    }

    static void open(Context context) {
        context.startActivity(new Intent(context, SettingsActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
    }

    private static boolean canOpen(File file) {
        try (InputStream in = new FileInputStream(file)) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * The development folder's profiles. Its files are the shell's: the app may open one it may not stat, and may not be allowed
     * to list the folder, so each is tried by opening it (and every name of the form, when there is no listing).
     */
    private static List<BootDisks.Profile> devProfiles() {
        File dir = new File(VmRunner.DEFAULT_DIR);
        return BootDisks.profiles(BootDisks.DEV_BOOT, null, dir.list(), name -> canOpen(new File(dir, name)));
    }

    private static List<BootDisks.Profile> profilesOf(OsLibrary.Entry os) {
        return os != null ? BootDisks.of(os) : devProfiles();
    }

    /**
     * From MainActivity.startVm, for a macOS start: the boot disk, cores and memory to start OS (null: the development folder)
     * with, from the saved choice; null when the intent has one of the extras that make it a development start, or the system has
     * no boot disk this app can see (MainActivity's own defaults apply then, as before).
     */
    static BootDisks.Profile forStart(Activity activity, OsLibrary.Entry os) {
        if (developmentStart(activity.getIntent())) return null;
        SharedPreferences p = prefs(activity);
        return BootDisks.choose(profilesOf(os), p.getInt(CPUS, BootDisks.DEFAULT_CPUS), p.getInt(MEMORY, BootDisks.DEFAULT_MEMORY_MIB));
    }

    private static boolean developmentStart(Intent intent) {
        for (String extra : DEVELOPMENT_EXTRAS) {
            if (intent.hasExtra(extra)) return true;
        }
        return false;
    }

    /** The saved Display choice: GuestDisplay.STANDARD (also when nothing was chosen) or GuestDisplay.SHARP. */
    static String savedDisplay(Context context) {
        return GuestDisplay.SHARP.equals(prefs(context).getString(DISPLAY, null)) ? GuestDisplay.SHARP : GuestDisplay.STANDARD;
    }

    /** From MainActivity.startVm, for a macOS start: the guest framebuffer {width, height} (GuestDisplay.framebuffer). */
    static int[] framebufferFor(Activity activity) {
        Intent intent = activity.getIntent();
        return GuestDisplay.framebuffer(intent.getStringExtra("fb"), developmentStart(intent), savedDisplay(activity));
    }

    // ---- the screen ----

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        library = OsLibraryActivity.library(this);
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(0xff101014);
        content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(48, 32, 48, 48);
        scroll.addView(content);
        OsLibraryActivity.padForSystemBars(scroll, 0, 0, 0, 0);
        setContentView(scroll);
    }

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
        handler.postDelayed(tick, 1000);
    }

    @Override
    protected void onPause() {
        handler.removeCallbacks(tick);
        super.onPause();
    }

    /** The screen again when the VM started or stopped while it shows (after "Shut down macOS", for one). */
    private final Runnable tick = new Runnable() {
        @Override public void run() {
            if (MainActivity.vmRunning() != shownRunning) refresh();
            handler.postDelayed(this, 1000);
        }
    };

    private TextView text(String s, int size, int color) {
        TextView v = new TextView(this);
        v.setText(s);
        v.setTextSize(size);
        v.setTextColor(color);
        return v;
    }

    private TextView note(String s) {
        TextView v = text(s, 14, 0xffb0b0b8);
        v.setPadding(0, 8, 0, 8);
        return v;
    }

    private void section(String title) {
        TextView v = text(title, 18, 0xff8ab4f8);
        v.setTypeface(Typeface.DEFAULT_BOLD);
        v.setPadding(0, 40, 0, 12);
        content.addView(v);
    }

    private Button button(String label, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setOnClickListener(listener);
        return b;
    }

    private LinearLayout line() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        return row;
    }

    private void message(String text) {
        new AlertDialog.Builder(this).setMessage(text).setPositiveButton("OK", null).show();
    }

    private static String size(long bytes) {
        return bytes >= 1L << 30 ? String.format(Locale.US, "%.1f GiB", bytes / (double) (1L << 30)) : (bytes >> 20) + " MiB";
    }

    /** The bytes DIR's files take on the tablet (a system disk is sparse: far less than its length), or -1. */
    private static long used(File dir) {
        File[] files = dir.listFiles();
        if (files == null) return -1;
        long bytes = 0;
        for (File f : files) {
            try {
                bytes += Os.stat(f.getPath()).st_blocks * 512;
            } catch (ErrnoException e) {
                return -1;
            }
        }
        return bytes;
    }

    /**
     * The system a start without extras boots, as OsLibraryActivity decides it: the saved one while it can boot, else the only
     * candidate; null when the app would show the library's list instead.
     */
    private String effective(List<OsLibrary.Entry> installed, boolean dev) {
        String saved = savedSystem(this);
        if (DEV.equals(saved) && dev) return DEV;
        List<String> usable = new ArrayList<>();
        for (OsLibrary.Entry e : installed) {
            if (e.problem == null) usable.add(e.id());
        }
        if (saved != null && usable.contains(saved)) return saved;
        if (installed.isEmpty()) return dev ? DEV : null;
        return installed.size() == 1 && !dev && usable.size() == 1 ? usable.get(0) : null;
    }

    private void refresh() {
        content.removeAllViews();
        TextView title = text("Settings", 24, Color.WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        content.addView(title);
        content.addView(note("Changes apply the next time macOS starts."));
        addState();

        List<OsLibrary.Entry> installed = library.list();
        boolean dev = OsLibraryActivity.devFolderUsable();
        String chosen = effective(installed, dev);
        OsLibrary.Entry chosenEntry = null;
        section("macOS");
        for (OsLibrary.Entry e : installed) {
            if (e.id().equals(chosen)) chosenEntry = e;
            content.addView(systemRow(e, e.id().equals(chosen)));
        }
        if (dev) {
            content.addView(row("Development folder", VmRunner.DEFAULT_DIR + " (images pushed by adb)", DEV.equals(chosen),
                    v -> choose(DEV), null));
        }
        if (installed.isEmpty() && !dev) {
            content.addView(note("No system is installed. Import the folder avf/disk/make-system.sh made on your PC "
                    + "(avf/docs/bring-your-own-macos.md)."));
        } else if (chosen == null) {
            content.addView(note("No system is chosen: DarwinDroid shows the list when it starts. Touch one to make it the one that starts."));
        }
        LinearLayout tools = line();
        tools.addView(button("Import a system…", v -> startActivity(new Intent(this, OsLibraryActivity.class))));
        tools.addView(note("   Free space " + size(library.root.getParentFile().getUsableSpace())));
        content.addView(tools);

        section("Virtual machine");
        if (chosen == null) content.addView(note("Choose a system first: the choices are the boot disks it has."));
        else addMachine(profilesOf(chosenEntry));

        section("Display");
        addDisplay();

        section("About");
        content.addView(note(about()));
    }

    /** Whether the VM runs, and what can be done about it from here. */
    private void addState() {
        shownRunning = MainActivity.vmRunning();
        LinearLayout row = line();
        row.setPadding(24, 12, 24, 12);
        row.setBackgroundColor(0xff1c1c24);
        String words;
        if (shownRunning) {
            words = "macOS is running.";
            row.addView(button("Back to macOS", v -> startActivity(new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))), 0);
            row.addView(button("Shut down macOS", v -> confirmShutdown()));
        } else if (OsLibraryActivity.startedBefore()) {
            // A second VM in the same process is not started from here: the parts that serve the guest (the GPU server among
            // them) stay bound to the first one for as long as the process lives. Nothing runs now, so the process can end.
            words = "macOS is not running. Quit DarwinDroid, then open it again to start macOS with these settings.";
            row.addView(button("Quit DarwinDroid", v -> quit()));
        } else {
            words = "macOS is not running.";
            row.addView(button("Start macOS", v -> {
                startActivity(new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK));
                finish();
            }));
        }
        row.addView(text(words, 15, Color.WHITE), 0, new LinearLayout.LayoutParams(0, -2, 1));
        content.addView(row);
    }

    private View systemRow(OsLibrary.Entry e, boolean chosen) {
        OsManifest m = e.manifest;
        String head = m != null ? m.title() + "  (" + e.id() + ")" : e.id();
        StringBuilder detail = new StringBuilder();
        if (m != null) {
            long used = used(e.dir);
            detail.append("Version ").append(m.version).append("  ·  Build: ").append(m.buildLine())
                    .append("  ·  Disk ").append(size(m.parts.get("disk").bytes))
                    .append(used >= 0 ? ", " + size(used) + " used on this tablet" : "");
        }
        if (e.problem != null) detail.append(detail.length() > 0 ? "\n" : "").append("Cannot boot: ").append(e.problem);
        return row(head, detail.toString(), chosen, e.problem == null ? v -> choose(e.id()) : null, v -> confirmRemove(e));
    }

    /** One system: a radio button that is on for the one that starts, its name and details, and Remove. */
    private View row(String head, String detail, boolean chosen, View.OnClickListener onChoose, View.OnClickListener onRemove) {
        LinearLayout row = line();
        row.setPadding(24, 16, 24, 16);
        row.setBackgroundColor(0xff1c1c24);
        RadioButton mark = new RadioButton(this);
        mark.setChecked(chosen);
        mark.setEnabled(onChoose != null);
        mark.setOnClickListener(onChoose);
        row.addView(mark);
        LinearLayout words = new LinearLayout(this);
        words.setOrientation(LinearLayout.VERTICAL);
        words.setPadding(16, 0, 0, 0);
        words.addView(text(head + (chosen ? "  —  starts next" : ""), 17, onChoose != null ? Color.WHITE : 0xff909098));
        words.addView(text(detail, 13, 0xffb0b0b8));
        row.addView(words, new LinearLayout.LayoutParams(0, -2, 1));
        if (onChoose != null) row.setOnClickListener(onChoose);
        if (onRemove != null) row.addView(button("Remove", onRemove));
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(-1, -2);
        p.bottomMargin = 12;
        row.setLayoutParams(p);
        return row;
    }

    private void choose(String id) {
        saveSystem(this, id);
        refresh();
    }

    private void confirmRemove(OsLibrary.Entry e) {
        String why = OsLibraryActivity.cannotRemove(e.id());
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
                        forgetSystem(this, e.id());
                    } catch (IOException x) {
                        message(x.getMessage());
                    }
                    refresh();
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    /** "CPU cores" and "Memory": one radio button for each value some boot disk has, the memory sizes that go with the chosen cores enabled. */
    private void addMachine(List<BootDisks.Profile> profiles) {
        SharedPreferences p = prefs(this);
        int wishCpus = p.getInt(CPUS, BootDisks.DEFAULT_CPUS), wishMemory = p.getInt(MEMORY, BootDisks.DEFAULT_MEMORY_MIB);
        BootDisks.Profile now = BootDisks.choose(profiles, wishCpus, wishMemory);
        if (now == null) {
            content.addView(note("This system has no boot disk the app can open."));
            return;
        }
        LinearLayout cores = line();
        cores.addView(text("CPU cores", 16, Color.WHITE), new LinearLayout.LayoutParams(260, -2));
        for (int c : BootDisks.cores(profiles)) {
            cores.addView(option(String.valueOf(c), c == now.cpus, true, BootDisks.choose(profiles, c, now.memoryMib)));
        }
        content.addView(cores);
        content.addView(note("With the screen off, Android keeps background apps on 4 cores, so 8 cores is faster only while the app is on the screen."));
        LinearLayout memory = line();
        memory.addView(text("Memory", 16, Color.WHITE), new LinearLayout.LayoutParams(260, -2));
        for (int m : BootDisks.memories(profiles)) {
            BootDisks.Profile with = BootDisks.find(profiles, now.cpus, m);
            memory.addView(option(BootDisks.memoryLabel(m), m == now.memoryMib, with != null, with));
        }
        content.addView(memory);
        StringBuilder words = new StringBuilder("Boot disk: " + now.file + ".");
        if (now.cpus != wishCpus || now.memoryMib != wishMemory) {
            words.append(" The saved choice (").append(wishCpus).append(" cores, ").append(BootDisks.memoryLabel(wishMemory))
                    .append(") has no boot disk in this system.");
        }
        words.append(profiles.size() == 1
                ? " This system has one boot disk, so there is nothing else to choose. Cores and memory are built into a boot disk; "
                    + "more choices come with boot disks named boot-c{CORES}-m{MIB}.img beside it."
                : " Cores and memory are built into a boot disk, so only the combinations this system has a boot disk for can be chosen.");
        content.addView(note(words.toString()));
    }

    private RadioButton option(String label, boolean on, boolean enabled, BootDisks.Profile gives) {
        RadioButton b = new RadioButton(this);
        b.setText(label);
        b.setTextSize(16);
        b.setTextColor(enabled ? Color.WHITE : 0xff707078);
        b.setChecked(on);
        b.setEnabled(enabled);
        b.setPadding(8, 0, 48, 0);
        b.setOnClickListener(v -> {
            prefs(this).edit().putInt(CPUS, gives.cpus).putInt(MEMORY, gives.memoryMib).apply();
            refresh();
        });
        return b;
    }

    /** "Display": Standard or Sharp, one radio button each (GuestDisplay). */
    private void addDisplay() {
        String now = savedDisplay(this);
        content.addView(displayOption(GuestDisplay.STANDARD, "Standard (1280 × 800)",
                "macOS draws 1280 × 800 pixels and the screen shows each one as 2 × 2.", now));
        content.addView(displayOption(GuestDisplay.SHARP, "Sharp (HiDPI, 2560 × 1600) — uses more CPU and battery",
                "macOS draws every pixel of the screen at twice the detail: the same size of windows and text, sharper. "
                        + "If macOS shows up small in the top-left corner, this system's boot disk is too old for Sharp: choose Standard.",
                now));
    }

    private View displayOption(String value, String label, String detail, String now) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.VERTICAL);
        row.setPadding(0, 4, 0, 8);
        RadioButton b = new RadioButton(this);
        b.setText(label);
        b.setTextSize(16);
        b.setTextColor(Color.WHITE);
        b.setChecked(value.equals(now));
        b.setOnClickListener(v -> {
            prefs(this).edit().putString(DISPLAY, value).apply();
            refresh();
        });
        row.addView(b);
        TextView words = note(detail);
        words.setPadding(72, 0, 0, 0);
        row.addView(words);
        return row;
    }

    private String about() {
        try {
            PackageInfo info = getPackageManager().getPackageInfo(getPackageName(), 0);
            return "DarwinDroid " + info.versionName + " (" + info.getLongVersionCode() + ")";
        } catch (PackageManager.NameNotFoundException e) {
            return "DarwinDroid";
        }
    }

    // ---- shutting down ----

    private void confirmShutdown() {
        new AlertDialog.Builder(this)
                .setTitle("Shut down macOS?")
                .setMessage("macOS shuts down at once, without asking its open apps: work that is not saved there is lost.")
                .setPositiveButton("Shut down", (d, w) -> {
                    // The guest's serial console is a root shell: the guest shuts itself down and its disk stays whole.
                    boolean sent = MainActivity.consoleSend("shutdown -h now\r");
                    message(sent ? "Asked macOS to shut down. If it still runs after a minute, use Shut Down in its Apple menu."
                            : "macOS is not running.");
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    /** Ends the app's process, so that the next start is a fresh one. Only when no VM runs and nothing is being imported. */
    private void quit() {
        if (MainActivity.vmRunning() || OsLibraryActivity.importing()) {
            message(MainActivity.vmRunning() ? "macOS is running." : "A system is being imported.");
            return;
        }
        VmService.stop(this);
        for (ActivityManager.AppTask task : getSystemService(ActivityManager.class).getAppTasks()) task.finishAndRemoveTask();
        System.exit(0);
    }
}

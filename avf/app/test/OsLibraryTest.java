// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Map;

/**
 * The OS library's manifest, verdict and import logic, and the settings' boot-disk matching (BootDisks), on a desktop JVM (avf/app/test/run.sh builds the fixtures and runs this):
 *
 *   OsLibraryTest SYSTEM_DIR SUPPORTED_JSON SCRATCH_DIR
 *
 * SYSTEM_DIR is a folder system-manifest.py wrote (a small made-up firmware, boot disk and gzip of a sparse disk, and two more
 * boot disks, boot-c8-m6144.img and boot-c4-m4096.img, in its boot_disks). Exits 1 at the
 * first check that fails.
 */
public final class OsLibraryTest {
    private static int checks;

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) {
            System.err.println("FAIL: " + what);
            System.exit(1);
        }
        System.out.println("ok    " + what);
    }

    private static final OsLibrary.Progress QUIET = new OsLibrary.Progress() {
        @Override public void at(String part, long done, long total) {}
        @Override public boolean cancelled() { return false; }
    };

    private static String read(File f) throws IOException {
        return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
    }

    private static void write(File f, String text) throws IOException {
        Files.write(f.toPath(), text.getBytes(StandardCharsets.UTF_8));
    }

    /** A copy of the system folder FROM as TO, with its manifest text changed by EDIT (old, new pairs). */
    private static File variant(File from, File to, String... edit) throws IOException {
        to.mkdirs();
        for (File f : from.listFiles()) Files.copy(f.toPath(), new File(to, f.getName()).toPath(), StandardCopyOption.REPLACE_EXISTING);
        String text = read(new File(to, OsManifest.FILE));
        for (int i = 0; i < edit.length; i += 2) {
            if (!text.contains(edit[i])) throw new IOException("fixture has no " + edit[i]);
            text = text.replace(edit[i], edit[i + 1]);
        }
        write(new File(to, OsManifest.FILE), text);
        return to;
    }

    private static List<String> refusedBy(OsLibrary library, File folder, String supported) throws IOException {
        try {
            library.importFrom(new OsLibrary.Folder(folder), supported, false, QUIET);
            return null;
        } catch (OsLibrary.Refused e) {
            return e.reasons;
        }
    }

    private static boolean leftovers(OsLibrary library) {
        File[] hidden = library.root.listFiles((d, n) -> n.startsWith("."));
        return hidden != null && hidden.length > 0;
    }

    /** The kilobytes FILE takes on the disk (du -k), or -1. */
    private static long allocatedKb(File file) {
        try {
            Process p = new ProcessBuilder("du", "-k", file.getPath()).start();
            String out = new String(p.getInputStream().readAllBytes(), StandardCharsets.UTF_8).trim();
            p.waitFor();
            return Long.parseLong(out.split("\\s+")[0]);
        } catch (Exception e) {
            return -1;
        }
    }

    private static String files(List<BootDisks.Profile> profiles) {
        StringBuilder s = new StringBuilder();
        for (BootDisks.Profile p : profiles) s.append(s.length() > 0 ? " " : "").append(p.cpus).append('/').append(p.memoryMib).append('=').append(p.file);
        return s.toString();
    }

    /** The settings' choices: which boot disks count, and which one a wish for cores and memory gets. */
    private static void bootDisks() {
        BootDisks.Profile named = BootDisks.parseName("boot-c8-m6144.img");
        check(named != null && named.cpus == 8 && named.memoryMib == 6144, "boot disks: boot-c8-m6144.img is 8 cores, 6144 MiB");
        for (String not : new String[] {"boot-gui.img", "boot-c0-m6144.img", "boot-c4-m6144.img.bak", "xboot-c4-m6144.img", "boot-c4-m.img", "boot-c4-m0512.img"}) {
            check(BootDisks.parseName(not) == null, "boot disks: " + not + " is not a profile's name");
        }
        check(BootDisks.memoryLabel(6144).equals("6 GB") && BootDisks.memoryLabel(5632).equals("5632 MB"), "boot disks: memory labels");

        String[] folder = {"manifest.json", "macos.img", "boot.img", "boot-c4-m6144.img", "boot-c8-m6144.img", "boot-c4-m4096.img", "boot-c8-m8192.img", "boot-c20-m4096.img"};
        HashSet<String> there = new HashSet<>(Arrays.asList(folder));
        List<BootDisks.Profile> profiles = BootDisks.profiles("boot.img", null, folder, there::contains);
        check(files(profiles).equals("4/6144=boot.img 8/6144=boot-c8-m6144.img 4/4096=boot-c4-m4096.img"),
                "boot disks: the system's own disk is 4 cores and 6144 MiB and keeps that combination; above 6144 MiB or 16 cores is left out: " + files(profiles));
        check(BootDisks.cores(profiles).equals(Arrays.asList(4, 8)) && BootDisks.memories(profiles).equals(Arrays.asList(4096, 6144)),
                "boot disks: the choices are 4 and 8 cores, 4096 and 6144 MiB");
        check(BootDisks.find(profiles, 8, 4096) == null && BootDisks.find(profiles, 8, 6144) != null,
                "boot disks: 8 cores with 4096 MiB is not a choice (no boot disk)");
        check(BootDisks.choose(profiles, 8, 6144).file.equals("boot-c8-m6144.img"), "boot disks: a wish that has a boot disk gets it");
        check(BootDisks.choose(profiles, 4, 4096).file.equals("boot-c4-m4096.img"), "boot disks: 4 cores, 4096 MiB");
        check(BootDisks.choose(profiles, 8, 4096).file.equals("boot-c8-m6144.img"), "boot disks: 8 cores with less memory than any 8-core disk gets the smallest 8-core one");
        check(BootDisks.choose(profiles, 4, 5120).file.equals("boot-c4-m4096.img"), "boot disks: between two sizes gets the one below");
        check(BootDisks.choose(profiles, 2, 6144).file.equals("boot.img"), "boot disks: a core count without a boot disk gets the system's own disk");
        BootDisks.Profile got = BootDisks.choose(profiles, 8, 4096);
        check(got.cpus == 8 && got.memoryMib == 6144, "boot disks: the VM gets the chosen disk's cores and memory, not the wish's");
        check(BootDisks.choose(BootDisks.profiles("boot.img", null, folder, name -> false), 4, 6144) == null, "boot disks: no disk that opens, no profile");

        // A folder that cannot be listed (the development folder: the shell's files) is asked for each name.
        HashSet<String> dev = new HashSet<>(Arrays.asList("boot-gui.img", "boot-c8-m6144.img", "boot-c4-m4096.img", "boot-c4-m6144.img"));
        List<BootDisks.Profile> unlisted = BootDisks.profiles(BootDisks.DEV_BOOT, null, null, dev::contains);
        check(files(unlisted).equals("4/6144=boot-gui.img 4/4096=boot-c4-m4096.img 8/6144=boot-c8-m6144.img"),
                "boot disks: without a listing the names are tried, boot-gui.img staying the 4-core, 6144 MiB one: " + files(unlisted));
        dev.remove("boot-gui.img");
        check(files(BootDisks.profiles(BootDisks.DEV_BOOT, null, null, dev::contains)).startsWith("4/4096=boot-c4-m4096.img 4/6144=boot-c4-m6144.img"),
                "boot disks: without boot-gui.img the named disks are the choices");

        // The manifest's list says what the system's own disk is for, and names disks whose file name does not.
        OsManifest.BootDisk own = new OsManifest.BootDisk(), other = new OsManifest.BootDisk(), gone = new OsManifest.BootDisk();
        own.cpus = 8; own.memoryMib = 6144; own.file = "boot.img";
        other.cpus = 2; other.memoryMib = 2048; other.file = "small.img";
        gone.cpus = 6; gone.memoryMib = 6144; gone.file = "missing.img";
        there.add("small.img");
        List<BootDisks.Profile> listed = BootDisks.profiles("boot.img", Arrays.asList(own, other, gone), folder, there::contains);
        check(files(listed).equals("8/6144=boot.img 2/2048=small.img 4/6144=boot-c4-m6144.img 4/4096=boot-c4-m4096.img"),
                "boot disks: the manifest's list describes the own disk, adds its entries that are there, then the named files: " + files(listed));
    }

    public static void main(String[] args) throws Exception {
        File system = new File(args[0]);
        String supported = read(new File(args[1]));
        File scratch = new File(args[2]);

        // ---- Json
        Object parsed = Json.parse("{\"a\": [1, -2.5, \"x\\n\\u00e9\\\"\", true, null], \"b\": {\"c\": 51541704704}}");
        Map<String, Object> object = Json.object(parsed);
        check(Json.number(Json.object(object, "b"), "c") == 51541704704L, "Json: a number beyond 32 bits");
        check(Json.array(object, "a").get(2).equals("x\né\""), "Json: string escapes");
        check(Json.parse(Json.write(parsed)).equals(parsed), "Json: write then parse gives the same value");
        boolean threw = false;
        try {
            Json.parse("{\"a\": 1,}");
        } catch (IllegalArgumentException e) {
            threw = true;
        }
        check(threw, "Json: a trailing comma is refused");

        // ---- the manifest and the verdict
        String text = read(new File(system, OsManifest.FILE));
        OsManifest manifest = OsManifest.parse(text);
        check(manifest.version.equals("27.2") && manifest.builds.get("os").equals("26B8125") && manifest.builds.get("kernel").equals("26B123"),
                "manifest: version and builds read (" + manifest.buildLine() + ")");
        check(manifest.refusals(supported, false).isEmpty(), "verdict: the supported builds are accepted");
        check(!OsManifest.parse(text.replace("26B8125", "26B9999")).refusals(supported, false).isEmpty(),
                "verdict: another os build of the same release is refused");
        check(!OsManifest.parse(text.replace("\"26B123\"", "\"26B124\"")).refusals(supported, false).isEmpty(),
                "verdict: another kernel build is refused");
        List<String> unknown = OsManifest.parse(text.replace("\"27.2\"", "\"28.0\"")).refusals(supported, false);
        check(unknown.size() == 1 && unknown.get(0).contains("not in the app's list"), "verdict: an unknown release is refused: " + unknown);
        check(!OsManifest.parse(text.replace("\"status\": \"supported\"", "\"status\": \"unknown-build\"")).refusals(supported, false).isEmpty(),
                "verdict: a manifest whose own verdict is not supported is refused");
        String testing = supported.replace("\"status\": \"supported\",", "\"status\": \"testing\",");
        check(!testing.equals(supported) && !manifest.refusals(testing, false).isEmpty() && manifest.refusals(testing, true).isEmpty(),
                "verdict: a release the list marks testing is refused, and accepted only when testing is allowed");
        check(!manifest.refusals(supported.replace("\"roles\": [\"kernel\"]", "\"roles\": [\"kernel\", \"other\"]"), false).isEmpty(),
                "verdict: a role the manifest has no build for is refused");
        for (String[] bad : new String[][] {{"\"id\": \"" + manifest.id + "\"", "\"id\": \"../escape\""}, {"\"boot.img\"", "\"a/boot.img\""},
                {"\"schema\": 1", "\"schema\": 2"}, {"\"name\": \"boot.img\"", "\"name\": \"macos.img\""}}) {
            threw = false;
            try {
                OsManifest.parse(text.replace(bad[0], bad[1]));
            } catch (IllegalArgumentException e) {
                threw = true;
            }
            check(!text.replace(bad[0], bad[1]).equals(text) && threw, "manifest: refused with " + bad[1]);
        }

        check(manifest.bootDisks.size() == 2 && manifest.bootDisks.get(0).cpus == 8 && manifest.bootDisks.get(0).memoryMib == 6144
                && manifest.bootDisks.get(0).file.equals("boot-c8-m6144.img") && manifest.moreBootDisks().size() == 2, "manifest: boot_disks read");
        String without = text.substring(0, text.indexOf(",\n \"boot_disks\"")) + "\n}\n";
        check(OsManifest.parse(without).bootDisks.isEmpty(), "manifest: one without boot_disks is read as before");
        for (String[] bad : new String[][] {{"\"file\": \"boot-c8-m6144.img\"", "\"file\": \"macos.img\""}, {"\"file\": \"boot-c8-m6144.img\"", "\"file\": \"../boot.img\""},
                {"\"cpus\": 8", "\"cpus\": 0"}, {"\"file\": \"boot-c8-m6144.img\"", "\"file\": \"edk2-test.fd\""}}) {
            threw = false;
            try {
                OsManifest.parse(text.replace(bad[0], bad[1]));
            } catch (IllegalArgumentException e) {
                threw = true;
            }
            check(!text.replace(bad[0], bad[1]).equals(text) && threw, "manifest: boot_disks refused with " + bad[1]);
        }

        bootDisks();

        // ---- import
        OsLibrary library = new OsLibrary(new File(scratch, "systems"));
        check(library.list().isEmpty(), "library: empty at first");
        OsLibrary.Entry entry = library.importFrom(new OsLibrary.Folder(system), supported, false, QUIET);
        check(entry.problem == null && entry.id().equals(manifest.id), "import: from the gzip, installed as " + entry.id());
        File disk = new File(entry.dir, OsManifest.DISK_NAME);
        OsManifest.Part part = manifest.parts.get("disk");
        check(disk.length() == part.bytes, "import: macos.img has the manifest's size (" + part.bytes + " bytes)");
        try (InputStream in = Files.newInputStream(disk.toPath())) {
            check(OsLibrary.copySparse(in, new File(scratch, "again.img"), part.bytes, "disk", QUIET).equals(part.sha256),
                    "import: macos.img has the manifest's SHA-256 when read back");
        }
        long kb = allocatedKb(disk);
        System.out.println("note  macos.img: " + (part.bytes >> 10) + " KiB long, " + kb + " KiB allocated on this file system");
        check(kb >= 0 && kb < (part.bytes >> 10) / 2, "import: macos.img is sparse here (less than half allocated)");
        check(entry.manifest.imported != null && entry.manifest.parts.get("disk").packed == null && entry.manifest.parts.get("disk").name.equals("macos.img"),
                "import: the stored manifest has the import date and no packed name");
        check(new File(entry.dir, entry.firmware()).isFile() && new File(entry.dir, entry.boot()).isFile(), "import: firmware and boot disk are there");
        List<BootDisks.Profile> installed = BootDisks.of(entry);
        check(files(installed).equals("4/6144=boot.img 8/6144=boot-c8-m6144.img 4/4096=boot-c4-m4096.img"),
                "import: the listed boot disks came along and are the system's choices: " + files(installed));
        check(Arrays.equals(Files.readAllBytes(new File(entry.dir, "boot-c8-m6144.img").toPath()), Files.readAllBytes(new File(system, "boot-c8-m6144.img").toPath())),
                "import: boot-c8-m6144.img is the source's, byte for byte");
        File fewer = variant(system, new File(scratch, "fewer"), "\"id\": \"" + manifest.id + "\"", "\"id\": \"fewer\"");
        new File(fewer, "boot-c4-m4096.img").delete();
        check(refusedBy(library, fewer, supported).get(0).contains("boot_disks") && library.find("fewer") == null, "import: a folder without a listed boot disk is refused");
        File swapped = variant(system, new File(scratch, "swapped"), "\"id\": \"" + manifest.id + "\"", "\"id\": \"swapped\"");
        byte[] disk8 = Files.readAllBytes(new File(swapped, "boot-c8-m6144.img").toPath());
        disk8[100] ^= 1;
        Files.write(new File(swapped, "boot-c8-m6144.img").toPath(), disk8);
        List<String> why = refusedBy(library, swapped, supported);
        check(why != null && why.get(0).contains("SHA-256") && library.find("swapped") == null && !leftovers(library),
                "import: a listed boot disk with another SHA-256 is refused and leaves nothing behind");
        check(library.list().size() == 1 && library.find(manifest.id) != null && library.find("../x") == null, "library: lists and finds it");
        List<String> again = refusedBy(library, system, supported);
        check(again != null && again.get(0).contains("installed already"), "import: the same id twice is refused");

        File other = variant(system, new File(scratch, "unsupported"), "\"id\": \"" + manifest.id + "\"", "\"id\": \"other\"", "26B8125", "26B9999");
        check(refusedBy(library, other, supported) != null && library.find("other") == null, "import: an unsupported build is refused, nothing installed");

        // A damaged disk: one byte of the gzip's data changed (the gzip's own check or the SHA-256 catches it).
        File damaged = variant(system, new File(scratch, "damaged"), "\"id\": \"" + manifest.id + "\"", "\"id\": \"damaged\"");
        byte[] gz = Files.readAllBytes(new File(damaged, part.packed).toPath());
        gz[gz.length / 2] ^= 0x55;
        Files.write(new File(damaged, part.packed).toPath(), gz);
        threw = false;
        try {
            library.importFrom(new OsLibrary.Folder(damaged), supported, false, QUIET);
        } catch (IOException e) {
            threw = true;
        }
        check(threw && library.find("damaged") == null && !leftovers(library), "import: a damaged gzip is not installed and leaves nothing behind");

        // The unpacked disk instead of the gzip, with a short one first.
        File raw = variant(system, new File(scratch, "raw"), "\"id\": \"" + manifest.id + "\"", "\"id\": \"raw\"");
        new File(raw, part.packed).delete();
        check(refusedBy(library, raw, supported).get(0).contains("not in this folder"), "import: a folder without the disk is refused");
        Files.copy(disk.toPath(), new File(raw, "macos.img").toPath());
        Files.write(new File(raw, "macos.img").toPath(), new byte[1], java.nio.file.StandardOpenOption.APPEND);
        check(refusedBy(library, raw, supported).get(0).contains("the manifest says"), "import: a disk of another size is refused before the copy");
        Files.copy(disk.toPath(), new File(raw, "macos.img").toPath(), StandardCopyOption.REPLACE_EXISTING);
        check(library.importFrom(new OsLibrary.Folder(raw), supported, false, QUIET).problem == null, "import: from the unpacked macos.img");

        File stopped = variant(system, new File(scratch, "stopped"), "\"id\": \"" + manifest.id + "\"", "\"id\": \"stopped\"");
        threw = false;
        try {
            library.importFrom(new OsLibrary.Folder(stopped), supported, false, new OsLibrary.Progress() {
                private boolean stop;
                @Override public void at(String p, long done, long total) { if (p.equals("disk")) stop = true; }
                @Override public boolean cancelled() { return stop; }
            });
        } catch (OsLibrary.Cancelled e) {
            threw = true;
        }
        check(threw && library.find("stopped") == null && !leftovers(library), "import: cancelling removes what was copied");

        // ---- a broken system shows as one, and removal
        new File(library.find("raw").dir, "boot.img").delete();
        check(library.find("raw").problem != null, "library: a system without its boot disk is listed with the problem");
        library.delete("raw");
        library.delete(manifest.id);
        check(library.list().isEmpty() && !leftovers(library), "library: removed");
        System.out.println(checks + " checks passed");
    }
}

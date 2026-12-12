// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * One system's manifest.json (avf/docs/bring-your-own-macos.md): what avf/disk/system-manifest.py wrote beside the files built
 * from the user's restore image, and what the OS library keeps in the system's directory.
 *
 *   {"schema": 1, "id": "macos-27.2-26B8125", "name": "macOS 27.2", "product_version": "27.2",
 *    "builds": {"os": "26B8125", "kernel": "26B123"},
 *    "verdict": {"status": "supported", "entry": "27.2", "checked": "2026-12-10T03:00:00Z"},
 *    "created": "2026-12-10T03:00:00Z",
 *    "files": {"firmware": {"name": "edk2-display.fd", "bytes": N, "sha256": HEX},
 *              "boot":     {"name": "boot.img", "bytes": N, "sha256": HEX},
 *              "disk":     {"name": "macos.img", "bytes": N, "allocated": N, "sha256": HEX,
 *                           "packed": "macos.img.gz", "packed_bytes": N}},
 *    "boot_disks": [{"cpus": 4, "memory_mib": 6144, "file": "boot-c4-m6144.img", "bytes": N, "sha256": HEX}, ...]}
 *
 * boot_disks is optional: more boot disks for the same macos.img, each built for one number of CPUs and one memory size (the
 * Apple device tree on a boot disk describes them, so a VM must be started with exactly those: BootDisks). bytes and sha256 are
 * optional in an entry and checked by the import when given. Without the list the system has its one files.boot disk.
 *
 * bytes and sha256 are those of the file as the VM opens it; "packed" names a gzip of it to import from instead (the disk is a
 * 48 GiB file of which less than half holds data). The verdict is the host's check of the restore image
 * (avf/disk/check-ipsw.py); refusals() does not rely on it and compares the builds with the app's own supported-macos.json.
 *
 * No Android class here: avf/app/test/OsLibraryTest.java runs this on a desktop JVM.
 */
final class OsManifest {
    static final String FILE = "manifest.json";
    static final String[] PARTS = {"firmware", "boot", "disk"};
    /** VmRunner opens the system disk by this name, whatever the manifest calls it. */
    static final String DISK_NAME = "macos.img";
    private static final String PLAIN_NAME = "[A-Za-z0-9][A-Za-z0-9._-]{0,63}";

    /** One of the three files. */
    static final class Part {
        String name;        // as stored in the library
        long bytes;
        long allocated;     // the disk's allocated bytes on the host that made it (what the import needs free), or -1
        String sha256;
        String packed;      // the gzip to import from, or null
        long packedBytes;
    }

    /** One entry of boot_disks. */
    static final class BootDisk {
        int cpus;
        int memoryMib;
        String file;
        long bytes;      // -1 when the manifest does not say
        String sha256;   // null when the manifest does not say
    }

    final Map<String, Object> json;
    final String id, name, version, created, imported;
    final Map<String, String> builds = new LinkedHashMap<>();   // role -> build
    final String verdictStatus, verdictEntry;
    final Map<String, Part> parts = new LinkedHashMap<>();
    final List<BootDisk> bootDisks = new ArrayList<>();
    private String bootDisksWrong;   // what malformed() says about boot_disks, found while reading it

    private OsManifest(Map<String, Object> json) {
        this.json = json;
        id = Json.string(json, "id");
        name = Json.string(json, "name");
        version = Json.string(json, "product_version");
        created = Json.string(json, "created");
        imported = Json.string(json, "imported");
        Map<String, Object> b = Json.object(json, "builds");
        if (b != null) {
            for (Map.Entry<String, Object> e : b.entrySet()) {
                if (e.getValue() instanceof String) builds.put(e.getKey(), (String) e.getValue());
            }
        }
        Map<String, Object> verdict = Json.object(json, "verdict");
        verdictStatus = Json.string(verdict, "status");
        verdictEntry = Json.string(verdict, "entry");
        Map<String, Object> files = Json.object(json, "files");
        for (String part : PARTS) {
            Map<String, Object> f = Json.object(files, part);
            if (f == null) continue;
            Part p = new Part();
            p.name = Json.string(f, "name");
            p.bytes = Json.number(f, "bytes");
            p.allocated = Json.number(f, "allocated");
            p.sha256 = Json.string(f, "sha256");
            p.packed = Json.string(f, "packed");
            p.packedBytes = Json.number(f, "packed_bytes");
            parts.put(part, p);
        }
        Object list = json.get("boot_disks");
        if (list != null && !(list instanceof List)) bootDisksWrong = "boot_disks is not a list";
        for (Object o : Json.array(json, "boot_disks")) {
            Map<String, Object> d = Json.object(o);
            BootDisk disk = new BootDisk();
            disk.cpus = (int) Math.min(Json.number(d, "cpus"), Integer.MAX_VALUE);
            disk.memoryMib = (int) Math.min(Json.number(d, "memory_mib"), Integer.MAX_VALUE);
            disk.file = Json.string(d, "file");
            disk.bytes = Json.number(d, "bytes");
            disk.sha256 = Json.string(d, "sha256");
            if (!plainName(disk.file)) bootDisksWrong = "a boot_disks entry's file is not a plain file name";
            else if (disk.cpus < 1 || disk.memoryMib < 1) bootDisksWrong = "boot_disks: " + disk.file + " needs cpus and memory_mib";
            else if (d.containsKey("bytes") && disk.bytes <= 0) bootDisksWrong = "boot_disks: " + disk.file + ".bytes is not a size";
            else if (disk.sha256 != null && !disk.sha256.matches("[0-9a-f]{64}")) bootDisksWrong = "boot_disks: " + disk.file + ".sha256 is not a SHA-256 in hex";
            bootDisks.add(disk);
        }
    }

    /** The manifest in TEXT; IllegalArgumentException when it is not one this app reads. */
    static OsManifest parse(String text) {
        Map<String, Object> json = Json.object(Json.parse(text));
        if (json == null) throw new IllegalArgumentException("manifest.json: not an object");
        if (Json.number(json, "schema") != 1) throw new IllegalArgumentException("manifest.json: not schema 1");
        OsManifest m = new OsManifest(json);
        String wrong = m.malformed();
        if (wrong != null) throw new IllegalArgumentException("manifest.json: " + wrong);
        return m;
    }

    static boolean plainName(String name) {
        return name != null && name.matches(PLAIN_NAME);
    }

    /** What is missing or not allowed in the manifest itself, or null. File names are plain: they become paths in the library. */
    private String malformed() {
        if (!plainName(id)) return "id must be 1 to 64 of A-Z a-z 0-9 . _ - and not start with one of . _ -";
        if (version == null) return "no product_version";
        if (builds.isEmpty()) return "no builds";
        for (String part : PARTS) {
            Part p = parts.get(part);
            if (p == null) return "no files." + part;
            if (!plainName(p.name)) return "files." + part + ".name is not a plain file name";
            if (p.packed != null && !plainName(p.packed)) return "files." + part + ".packed is not a plain file name";
            if (p.bytes <= 0) return "files." + part + ".bytes is missing";
            if (p.sha256 == null || !p.sha256.matches("[0-9a-f]{64}")) return "files." + part + ".sha256 is not a SHA-256 in hex";
        }
        if (parts.get("firmware").name.equals(parts.get("boot").name)) return "firmware and boot have the same name";
        for (String part : new String[] {"firmware", "boot"}) {
            String n = parts.get(part).name;
            if (n.equals(DISK_NAME) || n.equals(FILE)) return "files." + part + ".name is taken (" + n + ")";
        }
        if (bootDisksWrong != null) return bootDisksWrong;
        for (BootDisk b : bootDisks) {
            if (b.file.equals(DISK_NAME) || b.file.equals(FILE) || b.file.equals(parts.get("firmware").name)) {
                return "boot_disks: the name " + b.file + " is taken";
            }
        }
        return null;
    }

    String title() {
        return name != null ? name : "macOS " + version;
    }

    /** "os 26B8125, kernel 26B123". */
    String buildLine() {
        StringBuilder s = new StringBuilder();
        for (Map.Entry<String, String> e : builds.entrySet()) s.append(s.length() > 0 ? ", " : "").append(e.getKey()).append(' ').append(e.getValue());
        return s.toString();
    }

    /**
     * The bytes the import writes: the disk's allocated part (all of it when the host did not say), the two small files, and the
     * further boot disks whose size the manifest gives (the others are within the import's margin).
     */
    long bytesNeeded() {
        Part disk = parts.get("disk");
        long d = disk.allocated > 0 && disk.allocated <= disk.bytes ? disk.allocated : disk.bytes;
        long more = 0;
        for (BootDisk b : moreBootDisks()) more += Math.max(b.bytes, 0);
        return d + parts.get("firmware").bytes + parts.get("boot").bytes + more;
    }

    /** The boot_disks entries that are files of their own: not files.boot again, and each file once. */
    List<BootDisk> moreBootDisks() {
        List<BootDisk> more = new ArrayList<>();
        List<String> seen = new ArrayList<>();
        seen.add(parts.get("boot").name);
        for (BootDisk b : bootDisks) {
            if (seen.contains(b.file)) continue;
            seen.add(b.file);
            more.add(b);
        }
        return more;
    }

    /**
     * Why this system must not be installed, by the app's own supported-macos.json (SUPPORTED: its text; the file's status values
     * and roles are described in it): empty when its release is in the list as "supported" (or "testing" with allowTesting) and
     * every role's build is the one the list names. The reasons are for the user, in English: they name builds and versions.
     *
     * A build the list does not name is refused, not warned about: the kernel collection was linked against one build's kexts and
     * the Metal plugin's hooks are keyed to one build's shared cache (avf/docs/reports/macos-versions.md).
     */
    List<String> refusals(String supported, boolean allowTesting) {
        List<String> reasons = new ArrayList<>();
        Map<String, Object> list = Json.object(Json.parse(supported));
        if (list == null || Json.number(list, "schema") != 1) {
            reasons.add("the app's supported-macos.json is not schema 1");
            return reasons;
        }
        if (verdictStatus != null && !verdictStatus.equals("supported") && !(allowTesting && verdictStatus.equals("testing"))) {
            reasons.add("the manifest's own verdict is \"" + verdictStatus + "\" (check-ipsw.py did not accept the restore image)");
        }
        List<String> known = new ArrayList<>();
        Map<String, Object> entry = null;
        for (Object o : Json.array(list, "entries")) {
            Map<String, Object> e = Json.object(o);
            if (e == null) continue;
            if ("supported".equals(Json.string(e, "status"))) known.add(String.valueOf(Json.string(e, "product_version")));
            if (version.equals(Json.string(e, "product_version")) && entry == null) entry = e;
        }
        if (entry == null) {
            reasons.add("macOS " + version + " is not in the app's list (supported: " + (known.isEmpty() ? "none" : String.join(", ", known)) + ")");
            return reasons;
        }
        String status = Json.string(entry, "status");
        if (!"supported".equals(status) && !(allowTesting && "testing".equals(status))) {
            reasons.add("the app's list marks macOS " + version + " as " + status);
        }
        int roles = 0;
        for (Object o : Json.array(entry, "builds")) {
            Map<String, Object> item = Json.object(o);
            String build = Json.string(item, "build");
            for (Object r : Json.array(item, "roles")) {
                String role = String.valueOf(r);
                roles++;
                String have = builds.get(role);
                if (have == null) reasons.add("the manifest names no build for the role " + role + " (the list: " + build + ")");
                else if (!have.equals(build)) reasons.add(role + " is build " + have + "; the app's list names " + build + " for macOS " + version);
            }
        }
        if (roles == 0) reasons.add("the app's list names no builds for macOS " + version);
        return reasons;
    }

    /**
     * The manifest as the library keeps it: the files under the names the VM opens (no "packed" left: the import unpacked them),
     * the disk's name DISK_NAME, and when it was imported.
     */
    String installedText(String importedAt) {
        Map<String, Object> copy = new LinkedHashMap<>(json);
        Map<String, Object> files = new LinkedHashMap<>();
        for (String part : PARTS) {
            Map<String, Object> f = new LinkedHashMap<>(Json.object(Json.object(json, "files"), part));
            f.remove("packed");
            f.remove("packed_bytes");
            if (part.equals("disk")) f.put("name", DISK_NAME);
            files.put(part, f);
        }
        copy.put("files", files);
        copy.put("imported", importedAt);
        return Json.write(copy);
    }
}

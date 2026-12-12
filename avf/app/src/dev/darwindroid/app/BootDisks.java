// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.TreeSet;
import java.util.function.Predicate;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * The CPU and memory choices of one system: its boot disks.
 *
 * The number of CPUs and the memory size are built into a boot disk: its Apple device tree is made from the VM's device tree (the
 * /cpus nodes, the interrupt controller's redistributor range, /memory). A VM started with fewer CPUs or less memory than its boot
 * disk describes hangs or crashes, so the two are not free numbers: a profile is one boot disk with the CPUs and memory it was
 * built for, and the settings offer only the profiles that exist.
 *
 * Where a system's profiles come from, the first one to name a combination keeping it:
 *   1. the system's own boot disk (the manifest's files.boot; boot-gui.img in the development folder), which is what a start
 *      without settings uses. It is for DEFAULT_CPUS and DEFAULT_MEMORY_MIB unless the manifest's boot_disks or its name says
 *      otherwise.
 *   2. the manifest's boot_disks entries whose file is there
 *   3. the files named boot-c{CPUS}-m{MIB}.img in the system's folder
 *
 * A profile above MAX_MEMORY_MIB is left out: the hypervisor refuses a guest that large.
 *
 * No Android class here: avf/app/test/OsLibraryTest.java runs this on a desktop JVM.
 */
final class BootDisks {
    /** What MainActivity starts without settings or extras, and what a boot disk that does not say is taken to be for. */
    static final int DEFAULT_CPUS = 4, DEFAULT_MEMORY_MIB = 6144;
    static final int MAX_MEMORY_MIB = 6144;
    static final int MAX_CPUS = 16;
    /** The development folder's boot disk when no other is asked for (MainActivity). */
    static final String DEV_BOOT = "boot-gui.img";
    private static final Pattern NAME = Pattern.compile("boot-c([1-9][0-9]?)-m([1-9][0-9]{2,4})\\.img");

    static final class Profile {
        final int cpus;
        final int memoryMib;
        final String file;

        Profile(int cpus, int memoryMib, String file) {
            this.cpus = cpus;
            this.memoryMib = memoryMib;
            this.file = file;
        }

        @Override
        public String toString() {
            return cpus + " cores, " + memoryLabel(memoryMib) + " (" + file + ")";
        }
    }

    private BootDisks() {
    }

    /** "6 GB" for whole gigabytes, else "5632 MB": what the Memory choice shows. */
    static String memoryLabel(int mib) {
        return mib % 1024 == 0 ? (mib / 1024) + " GB" : mib + " MB";
    }

    /** The profile the file name boot-c{CPUS}-m{MIB}.img stands for, or null when NAME is not of that form. */
    static Profile parseName(String name) {
        Matcher m = NAME.matcher(name);
        return m.matches() ? new Profile(Integer.parseInt(m.group(1)), Integer.parseInt(m.group(2)), name) : null;
    }

    private static boolean offered(Profile p) {
        return p.cpus >= 1 && p.cpus <= MAX_CPUS && p.memoryMib >= 1 && p.memoryMib <= MAX_MEMORY_MIB;
    }

    private static void add(List<Profile> profiles, Profile p) {
        if (p == null || !offered(p) || find(profiles, p.cpus, p.memoryMib) != null) return;
        for (Profile have : profiles) {
            if (have.file.equals(p.file)) return;   // one file is for one combination: the first description of it stands
        }
        profiles.add(p);
    }

    /**
     * The profiles of a system: OWN is its own boot disk (null when it has none that can be opened), LISTED the manifest's
     * boot_disks (null without a manifest), NAMES the folder's file names when it can be listed (else null), and THERE says
     * whether a file can be opened. A folder that cannot be listed is asked for every name of the form (candidates).
     */
    static List<Profile> profiles(String own, List<OsManifest.BootDisk> listed, String[] names, Predicate<String> there) {
        List<Profile> profiles = new ArrayList<>();
        if (own != null && there.test(own)) {
            Profile described = null;
            if (listed != null) {
                for (OsManifest.BootDisk b : listed) {
                    if (own.equals(b.file) && described == null) described = new Profile(b.cpus, b.memoryMib, own);
                }
            }
            if (described == null) described = parseName(own);
            if (described == null) described = new Profile(DEFAULT_CPUS, DEFAULT_MEMORY_MIB, own);
            add(profiles, described);
        }
        if (listed != null) {
            for (OsManifest.BootDisk b : listed) {
                if (there.test(b.file)) add(profiles, new Profile(b.cpus, b.memoryMib, b.file));
            }
        }
        for (String name : names != null ? names : candidates()) {
            Profile p = parseName(name);
            if (p != null && there.test(name)) add(profiles, p);
        }
        return profiles;
    }

    /** Every name a folder that cannot be listed is asked for: 1 to MAX_CPUS CPUs, memory in steps of 512 MiB up to the limit. */
    static String[] candidates() {
        List<String> names = new ArrayList<>();
        for (int cpus = 1; cpus <= MAX_CPUS; cpus++) {
            for (int mib = 1024; mib <= MAX_MEMORY_MIB; mib += 512) names.add("boot-c" + cpus + "-m" + mib + ".img");
        }
        return names.toArray(new String[0]);
    }

    /** The profiles of an installed system (its folder is the app's own and can be listed). */
    static List<Profile> of(OsLibrary.Entry entry) {
        if (entry.manifest == null) return new ArrayList<>();
        return profiles(entry.boot(), entry.manifest.bootDisks, entry.dir.list(), name -> new File(entry.dir, name).isFile());
    }

    static Profile find(List<Profile> profiles, int cpus, int memoryMib) {
        for (Profile p : profiles) {
            if (p.cpus == cpus && p.memoryMib == memoryMib) return p;
        }
        return null;
    }

    /**
     * The profile for the wish CPUS and MEMORYMIB: that combination when it has a boot disk; else, of the profiles with that many
     * CPUs, the largest memory not above the wish (the smallest when all are above); else the system's first profile, its own
     * boot disk. Null only when there is no profile at all. Whatever comes back is safe to start: the VM gets the CPUs and
     * memory of the profile, not of the wish.
     */
    static Profile choose(List<Profile> profiles, int cpus, int memoryMib) {
        Profile exact = find(profiles, cpus, memoryMib);
        if (exact != null) return exact;
        Profile below = null, above = null;
        for (Profile p : profiles) {
            if (p.cpus != cpus) continue;
            if (p.memoryMib <= memoryMib && (below == null || p.memoryMib > below.memoryMib)) below = p;
            if (p.memoryMib > memoryMib && (above == null || p.memoryMib < above.memoryMib)) above = p;
        }
        if (below != null) return below;
        if (above != null) return above;
        return profiles.isEmpty() ? null : profiles.get(0);
    }

    /** The CPU counts that have a boot disk, ascending: the "CPU cores" choices. */
    static List<Integer> cores(List<Profile> profiles) {
        TreeSet<Integer> set = new TreeSet<>();
        for (Profile p : profiles) set.add(p.cpus);
        return new ArrayList<>(set);
    }

    /** The memory sizes that have a boot disk with any CPU count, ascending: the "Memory" choices (find tells which go with a count). */
    static List<Integer> memories(List<Profile> profiles) {
        TreeSet<Integer> set = new TreeSet<>();
        for (Profile p : profiles) set.add(p.memoryMib);
        return new ArrayList<>(set);
    }
}

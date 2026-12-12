// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.time.Instant;
import java.time.temporal.ChronoUnit;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.zip.GZIPInputStream;

/**
 * The OS library: the systems the user built from their own restore image (avf/docs/bring-your-own-macos.md), one directory each
 * under ROOT (the app's files/systems, which is on /data itself, not behind the shared storage's FUSE, and which no other app and
 * no backup reads):
 *
 *   ROOT/ID/manifest.json     OsManifest: version, builds, verdict, the three files' sizes and hashes, dates
 *   ROOT/ID/FIRMWARE.fd       the edk2 firmware VmRunner gives the VM as its "kernel"
 *   ROOT/ID/BOOT.img          the boot disk (kernel collection, trust cache, ADT), made for this macos.img's System volume
 *   ROOT/ID/boot-cN-mM.img    more boot disks for the same macos.img, for N CPUs and M MiB of memory (BootDisks), when there are any
 *   ROOT/ID/macos.img         the system disk, sparse
 *   ROOT/.incoming-ID/        an import that has not finished; it becomes ROOT/ID by one rename, or is removed
 *
 * The boot disks and the system disk are always handled together: the ADT on the boot disk holds the System volume's UUID.
 *
 * Importing copies from a Source (a folder on the tablet, or one the user picked through the Storage Access Framework) and
 * keeps the disk sparse without the source's help: every 64 KiB block that is all zeros is skipped, not written, the way
 * avf/disk/sparse-write.c does it on the device (a content stream has no holes to ask about, and a gzip has none at all). The
 * SHA-256 of what was read, zeros included, must be the manifest's before the system appears in the library.
 *
 * No Android class here: avf/app/test/OsLibraryTest.java runs this on a desktop JVM.
 */
final class OsLibrary {
    /** Where an import reads from: the files of one folder, by name. */
    interface Source {
        /** The file's size, -1 when there is no such file, -2 when it is there and its size is not known. */
        long size(String name);

        InputStream open(String name) throws IOException;
    }

    interface Progress {
        /** PART (firmware, boot, disk) is DONE of TOTAL bytes along, counted as the VM will see the file (holes included). */
        void at(String part, long done, long total);

        boolean cancelled();
    }

    /** The import was not allowed or its files are not what the manifest says; reasons has one line each. */
    static final class Refused extends IOException {
        final List<String> reasons;

        Refused(List<String> reasons) {
            super(String.join("; ", reasons));
            this.reasons = reasons;
        }

        Refused(String reason) {
            this(Collections.singletonList(reason));
        }
    }

    static final class Cancelled extends IOException {
        Cancelled() {
            super("cancelled");
        }
    }

    /** One installed system. */
    static final class Entry {
        final File dir;
        final OsManifest manifest;   // null when manifest.json could not be read
        final String problem;        // why it cannot boot, or null

        Entry(File dir, OsManifest manifest, String problem) {
            this.dir = dir;
            this.manifest = manifest;
            this.problem = problem;
        }

        String id() {
            return dir.getName();
        }

        String firmware() {
            return manifest.parts.get("firmware").name;
        }

        String boot() {
            return manifest.parts.get("boot").name;
        }
    }

    static final int BLOCK = 1 << 16;            // sparse-write.c's block: a hole is a whole all-zero block
    private static final int CHUNK = 16 * BLOCK;
    private static final byte[] ZERO = new byte[BLOCK];
    private static final String INCOMING = ".incoming-";
    /** Free space kept beyond what the manifest says the files take: the file system's own metadata, and the console logs. */
    static final long MARGIN = 512L << 20;

    final File root;

    OsLibrary(File root) {
        this.root = root;
    }

    /** The installed systems, by id. A directory whose manifest or files are not right is listed with its problem. */
    List<Entry> list() {
        List<Entry> entries = new ArrayList<>();
        File[] dirs = root.listFiles(File::isDirectory);
        if (dirs == null) return entries;
        Arrays.sort(dirs);
        for (File dir : dirs) {
            if (dir.getName().startsWith(".")) continue;
            entries.add(read(dir));
        }
        return entries;
    }

    Entry find(String id) {
        if (!OsManifest.plainName(id)) return null;
        File dir = new File(root, id);
        return dir.isDirectory() ? read(dir) : null;
    }

    private static Entry read(File dir) {
        OsManifest manifest;
        try {
            manifest = OsManifest.parse(new String(readAll(new File(dir, OsManifest.FILE)), StandardCharsets.UTF_8));
        } catch (IOException | IllegalArgumentException e) {
            return new Entry(dir, null, "manifest.json: " + e.getMessage());
        }
        for (String part : OsManifest.PARTS) {
            OsManifest.Part p = manifest.parts.get(part);
            File f = new File(dir, p.name);
            if (!f.isFile()) return new Entry(dir, manifest, p.name + " is missing");
            if (f.length() != p.bytes) return new Entry(dir, manifest, p.name + " is " + f.length() + " bytes, not " + p.bytes);
        }
        return new Entry(dir, manifest, null);
    }

    private static byte[] readAll(File file) throws IOException {
        if (file.length() > (1 << 20)) throw new IOException("too large for a manifest");
        try (InputStream in = new FileInputStream(file)) {
            return in.readAllBytes();
        }
    }

    /** Removes the system ID with its disk: everything the guest wrote to it goes too. */
    void delete(String id) throws IOException {
        if (!OsManifest.plainName(id)) throw new IOException("not a system id: " + id);
        File dir = new File(root, id);
        // Out of the list first, by one rename: a removal that stops half way must not leave a system that looks installed.
        File gone = new File(root, INCOMING + "deleted-" + id);
        removeTree(gone);
        if (dir.exists() && !dir.renameTo(gone)) throw new IOException("could not remove " + dir);
        removeTree(gone);
    }

    /** Removes what imports (and removals) that did not finish left behind. Not while an import runs. */
    void clean() {
        File[] left = root.listFiles((dir, name) -> name.startsWith(INCOMING));
        if (left == null) return;
        for (File f : left) removeTree(f);
    }

    private static void removeTree(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) removeTree(child);
        }
        file.delete();
    }

    /**
     * Installs the system whose manifest.json and files SOURCE holds. Refused before anything is copied when the manifest is not
     * one, the app's list (SUPPORTED: supported-macos.json's text) does not name its builds as supported, a system of that id is
     * installed already, a file is missing or has another size than the manifest says, or the space is short; and after the copy
     * when a file's size or SHA-256 is not the manifest's. Whatever was written is removed again unless the import finished.
     */
    Entry importFrom(Source source, String supported, boolean allowTesting, Progress progress) throws IOException {
        if (source.size(OsManifest.FILE) == -1) throw new Refused("no manifest.json in this folder (it is written by avf/disk/make-system.sh)");
        OsManifest manifest;
        try (InputStream in = source.open(OsManifest.FILE)) {
            byte[] text = in.readNBytes((1 << 20) + 1);
            if (text.length > (1 << 20)) throw new Refused("manifest.json is too large to be one");
            manifest = OsManifest.parse(new String(text, StandardCharsets.UTF_8));
        } catch (IllegalArgumentException e) {
            throw new Refused(e.getMessage());
        }
        List<String> reasons = manifest.refusals(supported, allowTesting);
        if (!reasons.isEmpty()) throw new Refused(reasons);
        File target = new File(root, manifest.id);
        if (target.exists()) throw new Refused("a system with the id " + manifest.id + " is installed already: remove it first (its disk goes with it)");

        // Which file each part comes from, checked before the first byte is copied.
        String[] from = new String[OsManifest.PARTS.length];
        long total = 0;
        for (int i = 0; i < from.length; i++) {
            OsManifest.Part p = manifest.parts.get(OsManifest.PARTS[i]);
            total += p.bytes;
            if (p.packed != null && source.size(p.packed) != -1) {
                from[i] = p.packed;
                long size = source.size(p.packed);
                if (size >= 0 && p.packedBytes > 0 && size != p.packedBytes) reasons.add(p.packed + " is " + size + " bytes; the manifest says " + p.packedBytes);
            } else if (source.size(p.name) != -1) {
                from[i] = p.name;
                long size = source.size(p.name);
                if (size >= 0 && size != p.bytes) reasons.add(p.name + " is " + size + " bytes; the manifest says " + p.bytes);
            } else {
                reasons.add((p.packed != null ? p.packed + " or " : "") + p.name + " is not in this folder");
            }
        }
        // The further boot disks the manifest lists (BootDisks) come along: a listed one that is not there is a folder gone wrong.
        List<OsManifest.BootDisk> more = manifest.moreBootDisks();
        for (OsManifest.BootDisk b : more) {
            long size = source.size(b.file);
            if (size == -1) reasons.add(b.file + " is in the manifest's boot_disks and not in this folder");
            else if (size >= 0 && b.bytes > 0 && size != b.bytes) reasons.add(b.file + " is " + size + " bytes; the manifest says " + b.bytes);
        }
        if (!reasons.isEmpty()) throw new Refused(reasons);
        root.mkdirs();
        long free = root.getUsableSpace(), need = manifest.bytesNeeded() + MARGIN;
        if (free < need) throw new Refused("not enough free space: " + (need >> 20) + " MiB needed, " + (free >> 20) + " MiB free");

        File incoming = new File(root, INCOMING + manifest.id);
        removeTree(incoming);
        if (!incoming.mkdirs()) throw new IOException("could not create " + incoming);
        boolean done = false;
        try {
            long before = 0;
            for (int i = 0; i < from.length; i++) {
                String part = OsManifest.PARTS[i];
                OsManifest.Part p = manifest.parts.get(part);
                String name = part.equals("disk") ? OsManifest.DISK_NAME : p.name;
                final long base = before, sum = total;
                Progress partProgress = new Progress() {
                    @Override public void at(String ignored, long doneBytes, long ofBytes) { progress.at(part, base + doneBytes, sum); }
                    @Override public boolean cancelled() { return progress.cancelled(); }
                };
                String sha256;
                try (InputStream raw = source.open(from[i]);
                     InputStream in = from[i].equals(p.packed) ? new GZIPInputStream(new BufferedInputStream(raw, CHUNK), BLOCK) : raw) {
                    sha256 = copySparse(in, new File(incoming, name), p.bytes, part, partProgress);
                }
                if (!sha256.equals(p.sha256)) {
                    throw new Refused(from[i] + " does not have the manifest's SHA-256 (damaged in transfer, or not the file the manifest was written for)");
                }
                before += p.bytes;
            }
            for (OsManifest.BootDisk b : more) {
                if (progress.cancelled()) throw new Cancelled();
                String sha256;
                long size;
                try (InputStream in = source.open(b.file)) {
                    File out = new File(incoming, b.file);
                    sha256 = copyPlain(in, out);
                    size = out.length();
                }
                if (b.bytes > 0 && size != b.bytes) throw new Refused(b.file + " is " + size + " bytes; the manifest says " + b.bytes);
                if (b.sha256 != null && !sha256.equals(b.sha256)) throw new Refused(b.file + " does not have the manifest's SHA-256");
            }
            String now = Instant.now().truncatedTo(ChronoUnit.SECONDS).toString();
            try (FileOutputStream out = new FileOutputStream(new File(incoming, OsManifest.FILE))) {
                out.write(manifest.installedText(now).getBytes(StandardCharsets.UTF_8));
                out.getFD().sync();
            }
            if (!incoming.renameTo(target)) throw new IOException("could not move the system into the library");
            done = true;
        } finally {
            if (!done) removeTree(incoming);
        }
        return read(target);
    }

    /**
     * Copies IN to the new file OUT, which must come to exactly BYTES bytes, and returns the SHA-256 (hex) of what was read. A
     * 64 KiB block of zeros at a 64 KiB boundary is not written: the file system leaves a hole there, and the file's length is set
     * at the end. More than BYTES stops the copy at once (a gzip can unpack to anything).
     */
    static String copySparse(InputStream in, File out, long bytes, String part, Progress progress) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        byte[] buffer = new byte[CHUNK];
        long at = 0;
        try (RandomAccessFile file = new RandomAccessFile(out, "rw")) {
            file.setLength(0);
            for (;;) {
                if (progress.cancelled()) throw new Cancelled();
                int have = in.readNBytes(buffer, 0, CHUNK);   // full chunks, so that blocks stay on 64 KiB boundaries
                if (have == 0) break;
                if (at + have > bytes) throw new Refused(out.getName() + " is longer than the manifest's " + bytes + " bytes");
                digest.update(buffer, 0, have);
                // Runs of blocks that hold data go out in one write each; the zero blocks between them are only skipped over.
                int run = -1;
                for (int block = 0; block < have; block += BLOCK) {
                    int length = Math.min(BLOCK, have - block);
                    boolean zero = Arrays.equals(buffer, block, block + length, ZERO, 0, length);
                    if (!zero && run < 0) run = block;
                    if (run >= 0 && (zero || block + length == have)) {
                        int end = zero ? block : block + length;
                        file.seek(at + run);
                        file.write(buffer, run, end - run);
                        run = -1;
                    }
                }
                at += have;
                progress.at(part, at, bytes);
            }
            if (at != bytes) throw new Refused(out.getName() + " is " + at + " bytes; the manifest says " + bytes);
            file.setLength(bytes);   // a file that ends in a hole
            file.getFD().sync();
        }
        StringBuilder hex = new StringBuilder();
        for (byte b : digest.digest()) hex.append(String.format("%02x", b));
        return hex.toString();
    }

    /** Copies IN to the new file OUT as it is (a boot disk is small and has no holes worth keeping); the SHA-256 (hex) of it. */
    private static String copyPlain(InputStream in, File out) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        byte[] buffer = new byte[CHUNK];
        try (FileOutputStream file = new FileOutputStream(out)) {
            for (int have; (have = in.read(buffer)) > 0; ) {
                digest.update(buffer, 0, have);
                file.write(buffer, 0, have);
            }
            file.getFD().sync();
        }
        StringBuilder hex = new StringBuilder();
        for (byte b : digest.digest()) hex.append(String.format("%02x", b));
        return hex.toString();
    }

    /** A folder of the tablet's file system (adb push put the files there). */
    static final class Folder implements Source {
        final File dir;

        Folder(File dir) {
            this.dir = dir;
        }

        @Override
        public long size(String name) {
            File f = new File(dir, name);
            return f.isFile() ? f.length() : -1;
        }

        @Override
        public InputStream open(String name) throws IOException {
            return new FileInputStream(new File(dir, name));
        }
    }
}

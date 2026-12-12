<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Spotlight in the guest finds nothing: a kernel without /.vol (2026-12-10)

> This is a cleaned copy of the project's working notes.

Method: no tablet, adb or WSL was used. Two pieces of evidence were read.
- the Spotlight status from gp48 phase I and a 30-minute error log (run logs are not published)
- the fsid lookups collected in gp49s (`avf/tools/fsid-probe`; run logs are not published)

Metadata.framework (mds), SpotlightIndex and CarbonCore of this Mac (macOS 26.3.1) were disassembled to work out what the failing calls do. The disassembly is not in the repository.

For xnu, public xnu-12377.121.6 was read. The k27 kernel's configuration file (`config/MASTER.arm64.bcm2837`) was rebuilt in a work folder by applying patches 0001, 0007, 0036 and 0046 of macOS-DroidVM 524d27b on top. These four are the only patches that change this file.

Assumptions are marked **(assumed)**.

## Verdict

**Cause: the k27 kernel is built without CONFIG_VOLFS.** So the path `/.vol/FSID/ID` does not resolve on any mount.
- The macOS configurations (`MASTER.arm64.MacOSX`, `MASTER.x86_64`) have `config_volfs` in FILESYS_BASE.
- The iOS-family configuration `MASTER.arm64.bcm2837` that k27 uses does not.
- The only code CONFIG_VOLFS turns on is in `bsd/vfs/vfs_lookup.c`: the part where namei turns `/.vol/FSID/ID` into the object's real path.
- Without this code, `/.vol/...` is looked up as an ordinary path, and since the root has no `.vol`, the result is ENOENT.

gp49s looks exactly like this.
- In the guest, even `/.vol/FSID/2` (the volume's root) gives ENOENT on every mount.
- `fsgetpath(FSID, 2)` with the same ids answers on all of them.
- On the Mac, both answer for every APFS mount.

fsgetpath does not go through the volfs code. So the fact that it works means the rest (the mount's `MNTK_PATH_FROM_ID`, `VFS_VGET`, `build_path`) is intact.

Spotlight names files by (volume device id, object id) and opens them as `/.vol/DEV/ID`.
- mds's `_oidParentForOid` asks for the parent that way. In gp48 it failed 2630 times in 30 minutes.
- The crawler opens directories that way **(assumed: path format seen in the disassembly, no error log)**.
- mds_stores uses the same parent lookup when it builds the path of a result (`computePathFS … parent:0`).

So less gets indexed, and what is indexed cannot be returned as a path. This matches `mdfind` giving 0.

**Fix: kernel patch 0010** (`avf/patches/xnu-12377/0010-k27-CONFIG_VOLFS-on-Spotlight-s-.vol-paths.patch`).
- One line that adds `config_volfs` to FILESYS_BASE in `MASTER.arm64.bcm2837`.
- The same approach as 0036 (`config_firmlinks`) and 0046 (`config_searchfs`, `config_file_leases`) in the k27 series.

**Confidence**
- Cause of /.vol being off: high (about 95%). The source and the shape of gp49s match point by point.
- Whether 0010 alone makes `mdfind` find things: medium (about 70%). Two open parts remain.
  - whether the failure to reopen index files (item 3 in section 2) is a separate problem
  - whether the refusal of creates with a class, because the Data volume has no content protection (section 2.1), also hits Spotlight

  The next run (section 5) decides.

**The ctlbyfsid ENOENT on the root is not fixed.** It is stock xnu behavior and harmless (section 1.2).

## 1. The failing calls, one by one

### 1.1 `fd_create_sibling_protected` (mds_stores, SpotlightIndex)

Log: `Open failed on <private> child of 9 with error 2` (15 times).

This function opens an index file under a directory fd (9 here). The system call depends on the protection class.
- **Class 0**: `openat(dirfd, name, flags, 0600)`
- **Other classes**: `pthread_fchdir_np(dirfd)` (changes the thread's working directory), then `open_dprotected_np(name, flags, class, 0, 0600)`
- After opening, it guards the fd with `change_fdguard_np`.

The callers pass flags `0x202` (O_RDWR|O_CREAT), `0x602` (…|O_TRUNC) and `0` (O_RDONLY), and class 0 or 3 (C).

What ENOENT means depends on the flags.
- Opening without O_CREAT: the file does not exist.
- Opening with O_CREAT: the directory does not exist.

In gp48 it appeared when the index was **reopened** (09:44:23). Right after it came `header pread error` and `invalid header size 0`, which means the file was missing or empty.

The kernel-side conditions are met.
- `open_dprotected_np` needs CONFIG_PROTECT, and the bcm2837 configuration has `config_protect`.
- `__pthread_fchdir` is in every configuration.

So this error is taken to mean not that the kernel cannot do the system call, but that **the file is not there** **(assumed)**.

For reference, this Mac also logs `DiskStore bringup failed for spindle 1 with error code -1` (7 times on 2026-12-07 to 08). So this line alone cannot be taken as abnormal.

### 1.2 `sysctl_queryfs` (mds)

Log: `sysctl_queryfs failed: No such file or directory` (7 times).

`-[MDSDisk updateLowDiskSpace]` calls it. What it does:
- It gives sysctl `vfs.generic.ctlbyfsid` a `struct vfsidctl`. The fsid is the disk's statfs `f_fsid` (a field of MDSDisk), and the op is `VFS_CTL_QUERY`.
- What it gets back is `vq_flags` of `struct vfsquery` (VQ_LOWDISK and others).

In gp49s, ENOENT happens **only for the root mount (/dev/disk2s1, fsid 16777222,25)**. The cause is the CONFIG_MACF check in `sysctl_vfs_ctlbyfsid` (bsd/vfs/vfs_subr.c).
1. It finds the mount (`mount_list_lookupby_fsid(…, withref=1)`). This succeeds.
2. It asks the MAC policy about the vnode the mount covers (`vfs_vnodecovered`).
3. If there is no covered vnode, the result is ENOENT. The root mount covers nothing, so for the root this is always the case.

The root's iterref is fine. getfsstat lists the root with the same reference-taking lookup.

This line does not appear on this Mac **(assumed reason)**. The Mac's `/` is a sealed snapshot, so `mdutil -s /` says `Index is read-only.`, and mds seems not to ask about that disk's free space. The guest's `/` is a writable System volume (`Indexing enabled.`), so mds asks.

The result is harmless. When the query fails, mds treats the disk as "not low on space".

### 1.3 `_oidParentForOid` (mds, SpotlightIndex)

Log: `stat succeeded, getattrlist returned error 2 for 1152921500311879708` (2630 times). That oid is `0x0FFFFFFF0000001C`, an object on the System volume.

This function first asks for the parent id (`ATTR_CMN_PARENTID`) with `getattrlist` on the path `/.vol/device id/oid`. If that gives ENOENT,
it gets the same object's path with `fsgetpath_ext` and `stat`s it; if that stat succeeds, it logs this line. In other words, "the object exists, but through /.vol it
cannot be found".

That is exactly the shape to expect from a kernel with volfs off.

### 1.4 `FileIDTreeGetVRefNumForDevice(-394347094)` (mds, CarbonCore)

Log: `returned -36` (2 times, the first at 09:41:00).

It asks CarbonCore's FileIDTree server over RPC. The call looks up a volume record by device id. -36 is ioErr.

`-394347094` is `0xe87ebdaa`. It matches no APFS mount fsid in gp49s.

The devfs fsid is a hash of a kernel address (`VM_KERNEL_ADDRHASH`), so it changes every boot and can be negative. In the gp49s boot it was `0x194344f4`. So this is taken to be **the devfs of the gp48 boot** **(assumed)**.

devfs has no file ids, and `/.vol` does not work for it on the Mac either. It is a side issue unrelated to indexing. In the next run it will be matched against the devfs fsid that `fs-probe mounts` prints in the same boot.

## 2. What is our fault, and what comes first

| Call | Our fault? | Fix |
|---|---|---|
| `/.vol` paths (`_oidParentForOid`, crawler, `computePathFS`) | **Yes. config_volfs is missing from the kernel configuration** | 0010 |
| `ctlbyfsid` ENOENT on the root | No. The same in every xnu with CONFIG_MACF | None (harmless) |
| `fd_create_sibling_protected` ENOENT, header 0 | Not known yet. It may be the result of the first indexing stalling on the /.vol failure **(assumed)**, or a separate problem with protection class C files (AKS, `-apfs_shared_datavolume`) | `fs-probe dp` and `store` in section 5 decide |
| `FileIDTreeGetVRefNumForDevice` -36 | Probably not. Taken to be devfs **(assumed)** | None |

The staging (`stage-avf-disk.py`, `stage-guest.py`) does not touch Spotlight's files. gp48's `.Spotlight-V100` was created by mds at the first boot, at 09:41.

**Order in gp48** (all within the same 30 minutes after the first boot)
1. 09:41:00 FileIDTree -36
2. 09:41:43 `sysctl_queryfs` ENOENT
3. 09:44:23 index reopen fails. `fd_create_sibling` ENOENT → `header pread error` → `invalid header size 0` → `reverseStoreUpdateState err:22` → `Closing index from failed open` → `DiskStore bringup failed for spindle 1`
4. From 09:44:31, `_oidParentForOid` 2630 times
5. 09:45:47 `store.updates` unlink fails
6. 09:49:59 `computePathFS … parent:0`

In the log, 1 and 2 come first. But both are side issues unrelated to indexing.

The first failure that actually matters for indexing is /.vol. The crawler's failing `opendir("/.vol/…")` leaves no error log, so it does not show in the log order **(assumed)**. 3 is likely its result.

### 2.1 A second clue: the Data volume has no content protection (gp49t)

A line seen during gp49t's pkg install. The guest kernel printed it many times.

`apfs_is_valid_class:2477: disk2s2 rejecting class open (class 6) because we're not content protected`

The Data volume (disk2s2) is mounted without `protect`. gp49s's flags `0x4909000` also lack `MNT_CPROTECT` (0x80).

**What APFS does** (disassembly of APFS in the guest KC, `apfs_is_valid_class` and its callers)
- When a file is created and the vnode_attr carries a protection class, it calls this check.
- xnu's `open_dprotected_np` passes the class **only with O_CREAT**. Opening an existing file has nothing to do with the class.
- If the container-side "content protection" mark is off, a create with a class is refused and that line is printed. The exceptions are narrow (some cases of classes 1, 2, 6).
- That create fails with **ENOTSUP (45)**. On a protected volume, a wrong class gives EINVAL (22).
- This mark is state inside APFS, not a mount flag. So a mount option such as `-o protect` does not turn it on.

**Difference from this Mac** (tested this time)
- Even on an APFS disk image without `protect` (hdiutil, no FileVault), creates with classes 3 and 4 succeed. `F_GETPROTECTIONCLASS` is 3.
- HFS+ and FAT images ignore the class and succeed (-1).
- So **on a Mac it is hard to find an APFS volume where a create with a class gives ENOTSUP.** The guest container's state is unusual.
- The cause is taken to be how the seed image was made, or AppleKeyStore, which APFS consults when it mounts the container (here the `sheng-aks` emulation) **(assumed)**.

**The class Spotlight uses**
- When SpotlightIndex creates an index file, it passes class 3 if the index's mark (a byte that comes from the flags of `data_map_new_init`) is on, and 0 (a plain `openat`) otherwise. What turns this mark on was not traced to the end.
- In gp48 the **first** error of `fd_create_sibling_protected` is `error 2` (ENOENT) at 09:44:23. A class refusal would have given 45.
- When Store-V2 was created at 09:41, this function had no errors.
- So gp48's Spotlight **did not stop first on a class refusal.** But a 45 may have been mixed into the 15 counted lines (since the numbers were folded into N).

**Which comes first**: /.vol. Content protection is a separate gap. The damage visible now is on the side that creates files with class 6 (pkg install). In the run after 0010, these two tell whether Spotlight is hit too.
- whether the console has `rejecting class open (class 3)` or `(class 4)` at mds_stores times
- whether the E log has `fd_create_sibling_protected … with error 45`

**Possible fixes**
1. **Make the Data volume content-protected**: one staging flag will not do it.
   - The APFS container must be mounted in the protected state.
   - For that, the volume's format, or what APFS asks AppleKeyStore when it mounts the container (keybag, class keys), must be right **(assumed)**.
   - This means remaking the seed image and work on the `sheng-aks` side. It is large and risky. Not recommended for Spotlight alone.
2. **Drop the class in the kernel** (candidate 0011 if it becomes necessary; not written yet)
   - In xnu's create path (`vn_create`), clear `va_dataprotect_class` in the vnode_attr if the target mount lacks `MNT_CPROTECT`.
   - Then a create with a class succeeds without the class, as on HFS+ or FAT. It is a few lines, and pkg install's class 6 refusals go away too.
   - Cost: a program that believes it set a class actually gets a file without one. This VM does not encrypt files separately with class keys, so no protection is lost **(assumed)**.
   - `F_SETPROTECTIONCLASS` and the class in setattrlist are different paths and need a separate look.
3. **Make Spotlight use an unprotected open**: short of patching Apple's binaries, the class is chosen by SpotlightIndex itself (the mark above). The only thing that can be changed on our side is 2.

## 3. Patch 0010

`avf/patches/xnu-12377/0010-k27-CONFIG_VOLFS-on-Spotlight-s-.vol-paths.patch` (git am format, From `avf <avf@localhost>`)

```
-#  FILESYS_BASE =   [ devfs fifo … config_firmlinks config_searchfs config_file_leases ]
+#  FILESYS_BASE =   [ devfs fifo … config_firmlinks config_searchfs config_file_leases config_volfs ]
```

**What changes**
- doconf adds `-DCONFIG_VOLFS` to each component's `CONFIG_DEFINES`.
- That brings in three parts of `vfs_lookup.c`.
  - the `/.vol/` translation before namei (`vfs_getrealpath_with_vp`)
  - the ENOENT retry after the lookup
  - the cross-check between the translated vnode and the vnode found
- No other file uses CONFIG_VOLFS.
- What that code calls (`mount_lookupby_volfsid`, `VFS_ROOT`, `VFS_VGET`, `build_path`, `vnode_ref_ext`) is in every configuration.
- The exported symbols do not change, so the kext and KC sides stay as they are.

**Why this is the smallest change**
- `MNTK_PATH_FROM_ID` is already on. Who turns it on:
  - at mount time, `mount_common` (vfs_syscalls.c)
  - for the root, `vfs_mountroot` (vfs_subr.c)
  - both turn it on based on `VOL_CAP_FMT_PATH_FROM_ID`, which the file system reports through `vfs_getattr`.
- APFS calls no separate KPI for this. There is no room for a KPI we do not export to get in the way.
- The evidence is that fsgetpath worked on every APFS mount in gp49s. `vnode_getfromid` accepts only mounts with `MNTK_PATH_FROM_ID`.
- So the only thing missing from the kernel is the namei translation.

**About the build**
- `MASTER.arm64.bcm2837` is a dependency of doconf. So even an incremental build regenerates the generated Makefile.
- `.CFLAGS` changes, so every object of the bsd component is recompiled. It takes longer than usual.
- The kernel code grows by about 1 to 2 KB **(assumed)**. 0009 added more code than that, and the kc27 layout had no problem.

**Checked on the Mac**: `git am` applies cleanly to the rebuilt `MASTER.arm64.bcm2837` (public xnu-12377.121.6 + 0001, 0007, 0036, 0046). In the k27 tree on WSL, `build.sh patches` does the same.

## 4. Test tool `avf/tools/fsprobe`

`fs-probe.c` repeats Spotlight's file system calls one by one and notes which explanation the kernel's answer fits.
- Lines start with `ok  `, `FAIL` or `info`.
- The last line is always `fs-probe MODE: PASS|FAIL checks=N failed=M`.
- The exit status is 0 or 1, and 2 for wrong usage.

| Mode | What it does |
|---|---|
| `mounts` | For each mount from getfsstat, notes fsid, st_dev, cprotect/rootfs, path-from-id, vol-groups. Then does getattrlist on `/.vol/FSID/2`, ctlbyfsid `VFS_CTL_QUERY`, and `fsgetpath(FSID,2)`. Only APFS mounts are judged; the rest are info. A ctlbyfsid ENOENT on the root is accepted as stock behavior and noted as `(the root mount: no covered vnode, as in stock xnu)`. |
| `paths [PATH…]` | Does stat, statfs and getattrlist (with and without REALDEV), then the two steps of `_oidParentForOid`. For directories it also does `opendir("/.vol/DEV/INO")`, like the crawler. The default is 12 paths. |
| `oid DEV OID…` | Does the same two steps with any device id (negative and hex allowed). |
| `dp [DIR]` | Creates files like `fd_create_sibling_protected` with protection classes 0, 3, 4. Writes 4 KiB with pwrite+fsync, ftruncates to 64 KiB, writes 48 KiB through mmap and msyncs. Closes, reopens read-only and compares. Then replaces the file with an O_TRUNC shadow file through rename and reopens it. On an unprotected volume, a create with a class that gives ENOTSUP is noted as info, not as a failure (section 2.1). |
| `store DIR` | For each file up to two levels down, looks at the size, `F_GETPROTECTIONCLASS` and the first 8 bytes. Counts empty files and files whose header is all zeros. |
| `all` | All of the above. store runs only if the Data volume's `.Spotlight-V100/Store-V2` exists. |

Build with `build.sh OUT`. It produces `OUT/fsprobe/fs-probe-arm64` and `-arm64e`, ad hoc signed. Stage them like `avf/tools/asidtest`.

**Mac test** `avf/tools/fsprobe/run-test.sh`: **PASS (24 checks)**. It runs the arm64e, arm64 and ASan/UBSan builds in turn.
- `mounts` is ok on `/`, and `paths` is PASS.
- The `/.vol` getattrlist of `Calculator.app` is ok.
- `dp` class 3 is ok.
- `oid` with the root device id and the inode of `/System/Applications` is ok. The Mac also answers System volume inodes of the form `0x0FFFFFFF…` with the Data device id.
- The guest's negative device id (`oid -394347094 0x0FFFFFFF0000001C`) is FAIL, noted as `the device id is negative`.
- `store` on the index directory it creates gives `3 files, 1 empty, 1 with an all-zero header, 0 not openable`.
- A wrong mode gives exit status 2.

On this Mac, `mdutil -t / <inode of Calculator.app>` and `mdutil -t 16777234 <the same inode>` both give `/System/Applications/Calculator.app`. `mdfind -count "kMDItemContentType == com.apple.application-bundle"` gives 308. These are the baselines for the guest.

## 5. Next run (gp50): the 0010 kernel

On top of gp49. **Only the kernel (KC) and fs-probe change.** The app, libnmb.so and the GPU bundle stay as they are.

**1. Mac, build**

```sh
avf/tools/fsprobe/run-test.sh            # last line "run-test: PASS (24 checks; …)"
avf/tools/fsprobe/build.sh OUT           # OUT/fsprobe/fs-probe-arm64, fs-probe-arm64e
```

Move `OUT/fsprobe` to `/opt/darwindroid/macOS-DroidVM/out/fsprobe` on WSL (as with asidtest).

**2. WSL, build 0010**

```sh
bash /opt/darwindroid/avf/k27/build.sh patches   # "apply 0010-k27-CONFIG_VOLFS-on-Spotlight-s-.vol-paths.patch" (0001~0009 are "have")
bash /opt/darwindroid/avf/k27/build.sh kernel
grep -c -- -DCONFIG_VOLFS /opt/darwindroid/macOS-DroidVM/out/k27/obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/Makefile   # 1
ls -l /opt/darwindroid/macOS-DroidVM/out/k27/obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/vfs_lookup.o                  # just now
bash /opt/darwindroid/avf/k27/build.sh kc
```

- If grep gives 0, doconf did not run again. Delete the generated Makefile (`rm …/bsd/DEVELOPMENT/Makefile`) and build the kernel again.
- If `nm /opt/darwindroid/macOS-DroidVM/out/k27/kernel-k27.macho | grep -c vfs_getrealpath_with_vp` gives 1, it is certain. 0 is not a failure either (it is a static function and can be inlined into namei).

**3. WSL, deploy (VM stopped)**: add the new KC and fs-probe to the usual redeploy. If `EXTRA_STAGE` or `--gpu-bundle` (gp49's `…/metal`) is already in use, append to it.

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/gpu/remote/stage-guest.py /opt/darwindroid/macOS-DroidVM/out/fsprobe/fs-probe-arm64e /opt/darwindroid/macOS-DroidVM/out/fsprobe/fs-probe-arm64 macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/fsprobe'
```

Use the same disk as gp49. Starting with gp49's index still in place is right for this check. Let `mdutil -E` rebuild it.

**4. Guest (console).** The helpers are the same as for gp49; only the file names say gp50. Three rules to keep:
- Do not use single quotes inside commands.
- Do not run `log show` in the console foreground. Collect logs only with `bglog`.
- In the console, write `$` as `\$` (so that the shell on the adb side does not expand it first).

```sh
C() { adb shell am broadcast -a dev.darwindroid.app.CONTROL -p dev.darwindroid.app --es console "'$1\r'"; }
U='launchctl asuser 501 sudo -u \#501 -H'
bglog() { C "(log show --last $2m --style compact --predicate \"$3\" > /tmp/gp50-log-$1.txt 2>&1; echo LOGDONE >> /tmp/gp50-log-$1.txt) < /dev/null > /dev/null 2>&1 & echo started"; }
bglogi() { C "(log show --info --debug --last $2m --style compact --predicate \"$3\" > /tmp/gp50-log-$1.txt 2>&1; echo LOGDONE >> /tmp/gp50-log-$1.txt) < /dev/null > /dev/null 2>&1 & echo started"; }
F=/usr/local/bin/fs-probe-arm64e
```

- **A. Kernel and /.vol** (after logging in, once the GUI is up)

  ```sh
  C "uname -v | cut -c1-120"                                   # build time of the new kernel
  C "stat -f \"%N %d %i\" / /System/Volumes/Data /System/Applications/Calculator.app"
  C "ls -d /.vol/16777223/2 /.vol/16777222/2"                  # if the device numbers differ from the stat above, use those
  C "mdutil -t / \$(stat -f %i /System/Applications/Calculator.app)"
  C "$F mounts > /tmp/gp50-fs-mounts.txt 2>&1; tail -12 /tmp/gp50-fs-mounts.txt | cut -c1-260"
  C "$F paths > /tmp/gp50-fs-paths.txt 2>&1; grep -a -E \"^FAIL|PASS|FAIL checks\" /tmp/gp50-fs-paths.txt | cut -c1-300"
  ```

- **B. Log level.** Before `mdutil -E`, make Spotlight keep its info and debug messages (as root; the console is root).

  ```sh
  C "log config --subsystem com.apple.spotlightindex --mode level:debug,persist:debug; log config --subsystem com.apple.spotlightserver --mode level:debug,persist:debug; echo ok"
  ```

- **C. Rebuild the index and search**

  ```sh
  C "mdutil -s -a | head -20"
  C "mdutil -E / /System/Volumes/Data; echo erased"
  # wait 10 minutes (the screen can be off; keep the tablet on the charger)
  C "mdfind -count \"kMDItemContentType == com.apple.application-bundle\"; mdfind -count -name Calculator"
  C "$U mdfind -count -name Calculator"
  C "mdutil -s -a | head -20; mdutil -L /System/Volumes/Data | head -40"
  # if 0, wait 20 more minutes and run the same three lines once more
  ```

- **D. Index files and protection classes**

  ```sh
  C "$F store /System/Volumes/Data/.Spotlight-V100/Store-V2 > /tmp/gp50-fs-store.txt 2>&1; tail -4 /tmp/gp50-fs-store.txt | cut -c1-260"
  C "$F dp > /tmp/gp50-fs-dp.txt 2>&1; grep -a -E \"^FAIL|^ok   dp class|dp: \" /tmp/gp50-fs-dp.txt | cut -c1-260"
  C "$F all > /tmp/gp50-fs-all.txt 2>&1; tail -1 /tmp/gp50-fs-all.txt"
  ```

- **E. Logs collected in the background** (within 15 minutes after starting C. Info logs are large, so keep the time span short)

  ```sh
  bglog E 30 "(process == \\\"mds\\\" OR process == \\\"mds_stores\\\" OR process BEGINSWITH \\\"mdworker\\\") AND messageType == error"
  bglogi I 15 "process == \\\"mds_stores\\\" AND (subsystem == \\\"com.apple.spotlightindex\\\")"
  bglogi S 15 "process == \\\"mds\\\" AND (subsystem == \\\"com.apple.spotlightserver\\\" OR subsystem == \\\"com.apple.spotlightindex\\\")"
  # a few minutes later, check whether they have finished
  C "tail -1 /tmp/gp50-log-E.txt; tail -1 /tmp/gp50-log-I.txt; tail -1 /tmp/gp50-log-S.txt"
  C "wc -l /tmp/gp50-log-E.txt /tmp/gp50-log-I.txt /tmp/gp50-log-S.txt"
  ```

- **F. Crashes and jetsam**

  ```sh
  C "ls -lt /Library/Logs/DiagnosticReports | grep -a -i -E \"mds|mdworker|Jetsam\" | head -10"
  ```

- **G. Restore the log level**

  ```sh
  C "log config --subsystem com.apple.spotlightindex --reset; log config --subsystem com.apple.spotlightserver --reset; echo ok"
  ```

- **Collect**
  - `/tmp/gp50-fs-*.txt`
  - `/tmp/gp50-log-E.txt`, `-I.txt`, `-S.txt` (when the last line is `LOGDONE`)
  - the console output of A and C
  - the reports found in F

  Counting E's error log with the numbers folded into N, as for gp48, makes the comparison easy.

## 6. Expected lines and how to read them

- **A**
  - `ls -d` prints the two paths as they are. With the current kernel it was `No such file or directory`.
  - `mdutil -t` answers `/System/Applications/Calculator.app`.
  - `fs-probe mounts`: all APFS mounts are `ok`, with `/.vol/FSID/2 ok`.
    - `/` gives `ctlbyfsid ENOENT(2) (the root mount: no covered vnode, as in stock xnu)`.
    - devfs and nfs are `info`.
    - The last line is `fs-probe mounts: PASS`.
  - `fs-probe paths: PASS`. `path /System/Applications/Calculator.app: getattrlist /.vol/16777223/0xfffffff… parent 0x…` is ok.
- **C**
  - `mdfind -count` (app bundles) is greater than 0. This Mac gives 308; the guest has fewer apps, so it gives less.
  - `-name Calculator` is 1 or more.
  - `mdutil -s` gives `Indexing enabled.`.
- **E**: the error log must **not** have `_oidParentForOid … error 2` or `computePathFS … parent:0`. `sysctl_queryfs failed` and FileIDTree -36 may remain (sections 1.2, 1.4).
- **D**
  - In `store`, `empty` and `all-zero header` are 0. While the index is being rebuilt, there may be a few.
  - The first line of `dp` is `(no MNT_CPROTECT)` (section 2.1). Class 0 is ok.
  - Classes 3 and 4 are expected as `info dp class 3: create ENOTSUP(45): the volume is not content protected, so APFS refuses a create with a class`. At the same time the console prints `rejecting class open (class 3)`. This is not counted as a failure.
  - If classes 3 and 4 are ok, the guest container is in the protected state, and the judgment in section 2.1 changes.
- **Console**: while mds_stores runs, there must be **no** `rejecting class open (class 3)` or `(class 4)` (apart from the lines caused by fs-probe's dp). If there are, Spotlight is also hit by class refusals (fix 2 in section 2.1).

| Observed | Meaning | Next |
|---|---|---|
| `/.vol` ok in A, mdfind > 0 in C | The cause was volfs, and 0010 fixes it | Done. Find an app once with the Spotlight window (⌘Space) |
| `/.vol` still ENOENT in A | Not the new kernel, or doconf did not run again | The time in `uname -v`, the grep on WSL (section 5, step 2). Delete the Makefile and rebuild |
| A ok, but C still 0 after 30 minutes | A separate problem on the index side | The `_SIOpenIndex`, `fd_create_sibling`, `data_map` lines in E-I. `store` and `dp` from D |
| A ok but C 0, the console has mds_stores' `rejecting class open (class 3)`, and E has `with error 45` | Spotlight is hit by refused creates with a class (section 2.1) | Write 0011 (drop the class for unprotected mounts in the create path) |
| `dp` class 3 in D FAILs at a step other than ENOTSUP (mmap, reopen and so on) | Protection class C files break in the guest (AKS side) | All of `/tmp/gp50-fs-dp.txt`. Look at it together with the boot argument `sheng-aks-sls` |
| Files with a zero header remain in D's `store` | Index writes do not reach the disk (mmap/msync path) | Compare with the mmap lines of `dp`. File names and classes in the `store` lines |
| `_oidParentForOid` remains in E | It asks with another device id (negative or other) | `$F oid DEV OID` with the oid from that line. If it says `the device id is negative`, find that device in `mounts` |

## 7. What remains

- **Effect of 0010**: must be checked on the tablet (section 5). It will be built once WSL is back.
- **Index reopen failure (1.1)**: if it remains after 0010, look at it separately with D and E-I.
- **Content protection (section 2.1)**
  - Why the guest APFS container is not in the protected state (seed image or AKS) needs its own investigation.
  - If Spotlight or pkg install gets hit by it, 0011 (dropping the class) is the small fix.
  - The ENOTSUP path could not be reproduced on the Mac. The Mac's APFS images accept classes. So fs-probe's info line appears only in the guest.
- **FileIDTree's device id**: check with A's `mounts` whether it matches the devfs fsid of the same boot.
- **File system options only in the macOS configurations, not in bcm2837**: `config_appledouble`, `nullfs`, `config_mnt_suid`, `quota`, `config_mount_vm` and others. They have nothing to do with this symptom, so they were not put into 0010. If the same kind of symptom comes up again, look at this list first.

## Files

| File | Contents |
|---|---|
| `avf/patches/xnu-12377/0010-k27-CONFIG_VOLFS-on-Spotlight-s-.vol-paths.patch` | New file. config_volfs in FILESYS_BASE of the bcm2837 configuration |
| `avf/tools/fsprobe/fs-probe.c` | New file. Guest test that repeats Spotlight's file system calls one by one |
| `avf/tools/fsprobe/build.sh` | New file. arm64 and arm64e builds |
| `avf/tools/fsprobe/run-test.sh` | New file. Mac test (24 checks) |
| `spotlight.md` | This report |

## 8. gp50 results (2026-12-10; run logs are not published)

The gp49 disk was booted with the kernel that includes 0010. The screen was off.

- Kernel: the date in `uname` is still December 5, because the incremental build did not regenerate the version string. That it is the new kernel is shown by
  `/.vol` opening.
- `/.vol/16777221/2` resolves to `/System/Volumes/Data`, and Calculator's file id to the app's path (in gp49s all of these gave ENOENT).
- fs-probe: `paths` 12, `dp` 3, `all` 22 checks, all PASS. `store` opened all 91 index files.
- Spotlight
  - Right after `mdutil -E /`: 310 apps, 1 hit for Calculator.
  - 12 minutes later: 320 apps, 3 hits for Calculator. Index files appeared under `Store-V2`.
  - 18 minutes later and after a reboot: the same 320 and 3.
- `apfs_is_valid_class ... rejecting class open (class 6)` still appears in the kernel log, but it does not affect the index. fs-probe `dp` also
  passes. 0011 will not be written.
- `/Volumes/Tablet` (NFS) is "Indexing disabled". Not indexing NFS shares is the macOS default, so it is left as is.

What remains: the items in section 7 are unchanged. Spotlight itself is closed with this.

<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Tablet folder and Quick Share: using tablet storage from the macOS guest and sending to Apple devices (2026-12-07)

> This document is a copy of the project's working notes, edited for publication.

Investigation and tests were done on a Mac only. The tablet, adb and WSL were not used. The AVF shared-folder path was checked by static reading of the AOSP sources (`VirtualMachineRawConfig.aidl`,
`SharedPath.aidl`, `crosvm.rs` in virtualizationmanager, sepolicy `crosvm.te`). The guest side was checked against the kext
matching data in the guest image and the comments in `avf/kext`. Assumptions are marked **(assumed)**.

## Verdict

**Path B was chosen and built.** macOS mounts an NFSv3 server inside the app as `/Volumes/Tablet`.
- The server is C code inside `libddnet.so` (`avf/net/app/ddfs.c`). It runs on the app's 127.0.0.1, and the NAT connects it to the guest's **10.0.2.2:2049**.
  It exports the tablet's whole shared storage, `/storage/emulated/0`. Download, DCIM and files received through Quick Share are all visible.
- The app uses the **All files access** (MANAGE_EXTERNAL_STORAGE) permission. The user opens the settings screen with the app's **Files** button and turns it on. SAF does not fit, because it cannot pick Download or
  the storage root (section 3).
- On the guest, a root LaunchDaemon mounts the folder when the server answers, and checks again every 10 seconds.
- **Path A (AVF virtio-fs) is mostly open on the host side but blocked on the guest side.** Apple's virtio-fs driver attaches on top of IOPCIDevice.
  This VM has no IOPCIDevice. That is the same reason AVFVirtioBlock and AVFVsock were written separately. Writing our own transport and VFS kext would add thousands of lines of
  kernel code (section 1).

**The Quick Share bridge was built.** In Finder, right-click a file and choose **Quick Actions > Send with tablet (Quick Share)**.
- If the file is outside `/Volumes/Tablet`, it is first copied to `Download/From Mac/`. Folders are sent as .zip.
- The app sends `ACTION_SEND` to Quick Share (`com.samsung.android.app.sharelive`). If Quick Share does not take it, the app opens the Android share sheet.
- The receiving iPhone, Mac or Galaxy device is picked on the tablet's screen. The result comes back as a macOS notification.

**Tests.**
- The test that really mounts on a Mac with macOS's own NFS client: **39/39 PASS**. It is the same client as the guest's. Large files, renames,
  Korean names, extended attributes, `tablet-share` and the Quick Action were checked.
- The full Linux NAT test: **31/31 PASS** as well. It includes 3 new `files-*` tests.
- The APK build and the aarch64 compile were checked. Nothing has run on the tablet yet (section 7).

**gp38 follow-up: why the mount failed and what was fixed (section 11).**
- The app side worked. The mount failed with `mount_nfs: Loading com.apple.filesystems.nfs status = 0xdc008001`.
- The cause: the boot kernel collection (KC) of this VM has no NFS client kext. On Apple silicon, file system kexts exist only inside the KC.
  The `nfs.kext` on disk is a bundle without an executable.
- Simply adding it to the keep list does not work. Our kernel's `__TEXT_EXEC` is larger than Apple's kernel and overlaps the end of the nfs code.
  `com.apple.kext.triggers` (which nfs uses), smbfs and webdav overlap it entirely.
- **Fix:** the new `avf/k27/kc-move-text.py` runs before the KC is built. It moves the code of the overlapping kexts to free space below the kernel and fixes everything that
  points to that code. Patch 0006 adds nfs, smbfs and webdav to the keep list and makes `kc-build27.py` run this script first.
- **Only the kernel collection and the boot image need rebuilding.** The disk, the kernel and the APK stay as they are (section 11.4).
- Checked on a Mac by comparing LLVM disassembly and by a full kc-build run. In gp39 the tablet booted with this KC and `/Volumes/Tablet`
  was mounted. Writes run at about 20 MB/s, reads at about 36–43 MB/s (section 12).

## 1. Path A: AVF virtio-fs

Host (Android) side:

| Question | Answer | Evidence |
|---|---|---|
| Does the raw config accept shared paths? | Yes. `VirtualMachineRawConfig.sharedPaths` (`SharedPath[]`) | `VirtualMachineRawConfig.aidl`. Our stub has the field too |
| `SharedPath` fields | `sharedPath`, `hostUid`/`hostGid`, `guestUid`/`guestGid`, `mask`, `tag`, `socketPath`, `socketFd` (nullable), `appDomain` | `SharedPath.aidl` |
| Who runs the device | With `appDomain=false`, virtmgr starts `crosvm device fs --socket=… --tag=… --shared-dir=… --cfg ugid_map='guestUid guestGid hostUid hostGid mask /' --disable-sandbox --skip-pivot-root=true`. The VM's crosvm gets `--vhost-user-fs socket,tag=` | `run_virtiofs` in `crosvm.rs` |
| `appDomain=true` | The app starts the crosvm fs device itself and passes only the socket fd. sepolicy allows running `crosvm_exec` only for crosvm, virtualizationmanager and `vmlauncher_app` (the system Terminal app). A sideloaded app cannot use this path | neverallow in `crosvm.te` |
| Host path and uid | virtmgr and the crosvm it starts run as the app's uid. To reach `/storage/emulated/0` (FUSE), the app needs All files access **(assumed)**. `ugid_map` maps the guest uid to that uid | `crosvm.te`: `allow crosvm fuse:file/dir`, `mnt_user_file:dir search` |
| sepolicy flag | The allow rules above sit inside the `RELEASE_AVF_SUPPORT_CUSTOM_VM_WITH_PARAVIRTUALIZED_DEVICES` block. The display and GPU allow rules are in the same block, so it is taken to be on for this device **(assumed: not checked against the device sepolicy)** | `crosvm.te` |
| Device the guest sees | One virtio-fs PCI function (1af4:105a) takes one more slot. Slot numbers of existing devices may shift | Same problem as section 1 of the network report ([network-bridge.md](network-bridge.md)) |

Guest (macOS) side:
- The macOS 27.2 guest has `mount_virtiofs` and the virtio-fs driver in AppleVirtIO.kext. The matching chain is:
  virtio-fs driver → `AppleVirtIOTransport` ← `AppleVirtIOPCITransport` ← `IOPCIDevice` (vendor 0x1af4).
- This VM has no IOPCIDevice at all. The PCI host of AVF crosvm is `pci-host-cam-generic` (0x2E000000, not ECAM), it has no MSI, and
  no IOPCIFamily bridge attaches to it. That is why the disk got its own `AVFVirtioBlock` and vsock its own `AVFVsock`. The two drivers
  attach directly to `/arm-io/pcie`, read the CAM config space and poll. The header comment of `AVFVsock.cpp` gives the same reason: AppleVirtIOSocket
  attaches to AppleVirtIOTransport on top of IOPCIDevice, and this VM has no such nub, so it cannot start. Apple's virtio-fs driver cannot start for the same
  reason.
- Imitating `AppleVirtIOTransport` is blocked too. It is a private class with no documented ABI or vtable. It may break when macOS changes.
  This time `avf/kext` was left unchanged.
- The cost of building it on our own transport:
  1. A CAM-polling virtio transport like AVFVsock: existing code can be reused (a few hundred lines).
  2. A VFS kext that speaks FUSE messages (virtio-fs uses the FUSE protocol): it needs lookup, getattr, readdir, read/write, create, rename, remove, setattr,
     xattr, UBC (page cache) and mmap integration, vnode lifetime and locking. That is thousands of lines of kernel code with a risk of panics. The VFS KPI of the k27 kernel also
     needs checking. A polling transport is also worse for latency and CPU. It is weeks of work **(assumed)**.
- Conclusion: B, which uses the NFS client macOS already has, is much cheaper. It adds no device and no kernel code.

## 2. Path B: choosing the protocol

| | WebDAV (`webdav.fs`) | SMB2 (`smbfs`) | **NFSv3 (`nfs.fs`)** |
|---|---|---|---|
| Large files | On open, the whole file is fetched into a local cache; on close, the whole file is PUT. No partial writes **(assumed: known webdavfs behavior)** | Good | Good. 64-bit offsets, 128 KiB partial reads/writes, UNSTABLE writes and COMMIT |
| Writes | A server without LOCK is mounted read-only. Class 2 locking must be implemented | Good | Good |
| Renames | MOVE. Moving folders is the server's job | Good | One RENAME |
| Server size | HTTP and XML (PROPFIND, PROPPATCH, LOCK) | Large. Needs NEGOTIATE, SESSION_SETUP (NTLMSSP authentication), signing, CREATE contexts, oplock/lease, dozens of QUERY_INFO classes and compound requests. Samba is GPLv3, so it cannot be bundled with this project, and it is also heavy to run on Android | Small. Stateless RPC (the 22 NFS procedures of RFC 1813 + MOUNT), AUTH_SYS, XDR. **1,700 lines of C** |
| CPU | XML parsing, HTTP per request | Medium | Low. Fixed-size XDR |
| macOS side | User-space daemon | Kernel | Kernel, mature. The `nfc` option converts Korean names to NFC (the name form Android uses) |
| Weaknesses | | | No extended attributes, so macOS creates `._*` files (solved with a shadow tree, section 4). Locks are local only (`locallocks`) |

NFSv3 was chosen. It covers everything Finder needs (read/write, renames, large files, low CPU), and its server is the smallest.

## 3. Storage permission: All files access (MANAGE_EXTERNAL_STORAGE)

**Why it was chosen.**
- Since Android 11, SAF (`ACTION_OPEN_DOCUMENT_TREE`) cannot pick the storage root, Download, Android/data or Android/obb. Files received through Quick Share and
  AirDrop land in Download. With SAF they cannot be shown to macOS.
- With SAF, every operation is a binder round trip through ContentResolver (JNI from C). A rename or move changes the document ID, which then no longer matches the NFS
  handle.
- With All files access, the C server uses plain POSIX calls (open, pread, pwrite, rename …) on `/storage/emulated/0`. Android's FUSE
  keeps the MediaProvider index in sync. Files are scanned when closed, so they show up in Gallery and My Files **(assumed)**.
- It is a sideloaded app, so Play policy restrictions do not apply.

**How the user turns it on.**
1. Open the top bar with the **≡** handle on the app's left edge.
2. Tap the **Files** button. Without the permission, the Android settings screen with the "All files access" switch for DarwinDroid opens directly
   (`ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION`).
3. Turn the switch on and go back.

It can also be reached from the Settings app: Settings > Apps > Special access > All files access > DarwinDroid. Menu names differ slightly between One UI
versions **(assumed)**.

**What the app does.**
- When the app comes back on screen (`onStart`), it checks the permission again and tells the server. The log shows `files: access to the storage: granted`. The guest
  mounts again within 30 seconds.
- Without the permission, the server refuses MOUNT with "access denied" and logs the reason, at most one line per 10 minutes. The app's status line
  shows `files: off until All files access is on (tap Files) — …`.
- If the permission is turned off, new mounts are refused. After that, Android restarts the app or FUSE refuses access **(assumed)**.
- Android/data and Android/obb stay hidden even with this permission (Android rule). Opening those folders in Finder gives a permission error.

## 4. Structure

```
macOS guest                                              tablet app (dev.darwindroid.app), libddnet.so
 Finder, cp, apps
   │ /Volumes/Tablet  (nfs: vers=3, tcp, nfc, soft)
 macOS NFS client ── TCP 10.0.2.2:2049 ──▶ NAT (ddnet.c) ──▶ 127.0.0.1:<random port>  ddfs.c (NFSv3 + MOUNT v3)
   mount: darwindroid-tablet-mount (LaunchDaemon)                           │ open / pread / pwrite / rename …
                                                                   /storage/emulated/0   (All files access)
                                                                   files/appledouble     (._*, .DS_Store)
 Finder Quick Action "Send with tablet (Quick Share)"
   │ /usr/local/bin/tablet-share --notify FILE…
   │   ├ file outside the mount → copied to Download/From Mac/ (folders as .zip)
   │   └ POST /share (list of paths) ── TCP 10.0.2.2:8080 ──▶ NAT test service → JNI → TabletFiles.share(String[])
   │                                                       content:// URI from ShareProvider + read permission
   ◀── one-line answer (notification) ─────────────────────  ACTION_SEND(_MULTIPLE) → Quick Share, else the share sheet
```

**Server (`ddfs.c`).**
- Handles are 16 bytes: `UXF1`, boot ID, node ID. The root (ID 1) stays valid across app processes. Other handles stay valid while the app process
  lives. They survive a reopened NetBridge session (ddnetd restart, dropped link).
- The node table is keyed by path. A rename moves the subtree along with it. A delete removes the node.
- Writes are UNSTABLE plus COMMIT (fsync). There is a cache of 32 file descriptors. A descriptor unused for 2 seconds is closed, and MediaProvider scans the file at that point.
  Reads go up to 1 MiB; the preferred size is 128 KiB.
- READDIR/READDIRPLUS have a directory listing cache (4 entries, 10 seconds). On each connection, 4 threads handle requests concurrently.
- macOS metadata (`._*`, `.DS_Store`) goes to a shadow tree in the app-private `files/appledouble`.
  - It is hidden from the listings of the real folders.
  - When a folder is deleted or renamed, its shadow follows.
  - Finder tags, extended attributes and quarantine stay there. Tablet apps do not see them.
- Whether the root ignores case is measured at start and reported through PATHCONF. It appears in the first log line. `/storage/emulated/0` probably ignores
  case **(assumed)**.
- Attributes: mode 0755 for folders, 0644 for files. The owner is the caller's uid/gid (AUTH_SYS), so the macOS user sees the files as their own. ACCESS allows
  everything (execute only for folders). Symbolic links, hard links and mknod are not supported (NOTSUPP).
- Retransmitted EXCLUSIVE CREATE requests are remembered. A file deleted while open is renamed by the client to a `.nfs*` name and disappears when closed.

**NAT(`ddnet.c`).**
- A SYN the guest sends to 10.0.2.2:2049 is connected to the server port on 127.0.0.1. If there is no server, the NAT sends RST and logs the reason.
- `POST /share` was added to the test service (8080). The body holds paths relative to the shared folder, one per line, at most 64.
  `ddfs_path` checks each path: no `..`, inside the root, a regular file, not a shadow name.
- The statistics (SIGUSR1, `ddnet-test stats`) gain a `files: …` line.

**JNI(`ddnet-android.c`).**
- `JNI_OnLoad` keeps a reference to the `TabletFiles` class, because native threads cannot find app classes.
- `serve` gained the `filesRoot`, `filesShadow` and `filesDenied` arguments. `setFilesAccess` is new.
- Share requests arrive on a connection thread of the test service. So waiting for the UI thread does not stall the NAT.

**Quick Share(`TabletFiles.java`, `ShareProvider.java`).**
- It opens only while the app's screen is visible (`onStart` to `onStop`). Android blocks apps that are not on screen from starting activities. If the app is not on screen, the answer is
  `error: the DarwinDroid screen is not in front …`.
- The URI is `content://dev.darwindroid.app.files/<path>`. The provider is not exported and grants only read permission, per URI. query answers only `DISPLAY_NAME` and
  `SIZE`. The MIME type comes from the extension.
- One file uses `ACTION_SEND`, several use `ACTION_SEND_MULTIPLE`. The intent carries ClipData and `FLAG_GRANT_READ_URI_PERMISSION` and
  is sent with `setPackage("com.samsung.android.app.sharelive")`. The manifest has `<queries>` for package visibility.
- If Quick Share does not accept the intent or `startActivity` throws, `Intent.createChooser` opens the share sheet. The answer includes the reason.

**Guest.**
- `tablet-share` (bash) steps:
  1. Check the mount.
  2. Files inside the mount are used as they are. Files outside are copied to `Download/From Mac/` with `cp -X`. If the same content is already there, it is reused; if the name
     matches but the content differs, the copy is named `name 2.ext`. Folders (including packages such as .app) become a .zip made with `ditto`.
  3. Convert the paths from NFD to NFC (`iconv -f UTF-8-MAC`).
  4. POST with `curl`.
  5. Show the answer as a notification and problems as an alert.
- Quick Action: an Automator service workflow that `stage-ddnetd.py` writes directly with plistlib. A single "Run Shell Script" action takes files and folders
  (`public.item`) as arguments. No Apple files were copied.
- `darwindroid-tablet-mount` (sh, root LaunchDaemon) steps:
  1. Probe the server with `nc -z 10.0.2.2 2049`.
  2. If it answers, `mount_nfs -o vers=3,tcp,port=2049,mountport=2049,noresvport,locallocks,nfc,soft,intr,timeo=50,retrans=6,rsize=131072,wsize=131072,rdirplus,acdirmin=1,acdirmax=5`
     is run.
  3. Check again every 10 seconds, or every 30 seconds after a refusal.
  With `acdirmax=5`, files created on the tablet (files received through Quick Share, photos) show up in Finder within 5 seconds.
- Receiving: when an iPhone or Mac sends to the tablet by AirDrop, Quick Share receives it and saves it in Download. On One UI this is usually
  `Download/Quick Share`. In macOS it appears under `/Volumes/Tablet/Download/…`.

## 5. Mac tests

### 5.1 With the macOS NFS client: `avf/net/test/files-mac-test.sh` — 39/39 PASS

Test method:
- `files-host.c` runs the server on its own.
- This Mac's `mount_nfs` mounts it without sudo, with almost the same options as the guest (`noresvport`).
- `/share` is received by a Python stand-in. The stand-in checks that each path is a file inside the server folder and is in NFC.

| Item | Result |
|---|---|
| 256 MB write / read (an uncached file written next to the server) | 1242–1545 MB/s / 757–1287 MB/s, range over several runs (loopback, so not tablet figures) |
| 4 concurrent writes | 128 MB, 897–1533 MB/s, content matches |
| `mkdir -p`, renaming files and folders, rename over an existing file, case-only rename | PASS |
| Korean names (created as NFD) | Stored as NFC on the server, read back through the mount |
| Append, truncate, set modification time, delete while open | PASS |
| Extended attributes, `._*`, `.DS_Store` | Go to the shadow tree, follow renames, are deleted with the folder, hidden from listings |
| Listing 2,500 entries, creating 300 (0.7 ms each), `rm -r` | PASS |
| Files created next to the server are visible, `df`, `ditto` source tree comparison | PASS |
| `tablet-share` | Copies outside files, zips folders, leaves files inside the mount as they are, reuses the copy on a resend, ` 2` for the same name with different content, fails for a missing file |
| Quick Action | The bundle made by the generator function in `stage-ddnetd.py` passes `plutil -lint`, and running it with `/usr/bin/automator` sends a share request for the file |

Checked separately:
- Server without the permission (`ddfs_allow(0, …)`): `mount_nfs` ended with `Permission denied` (exit 13) both times, and the log had only one line.
  After the permission was granted, the mount worked.
- Copying a quarantined file onto the mount with `copyfile(COPYFILE_ALL)` (the API Finder copies use) succeeds. The attributes go to a shadow `._`
  file. `cp` (no options) and `ditto` warn with EPERM when they try to carry `com.apple.provenance`, but the copy works. That is why the script uses `cp -X`.
- Observation: Automator's shell script action starts with an empty environment. The test override values were put inside the command.

### 5.2 Linux NAT test: `avf/net/test/run-linux-test.sh` — 31/31 PASS

Run with a QEMU Linux guest, the real `ddnetd` and the real NAT. The 28 existing network tests still pass. 3 new tests:
- `files-mount`: the guest sends MOUNT MNT to 10.0.2.2:2049 and gets a `UXF1` handle.
- `files-share`: `POST /share` → share callback → `would share 1 file: share-me.txt`.
- `files-share-outside`: `../share-me.txt` is refused with `error: … Invalid argument`.

After the last server fix, a rerun with `ONLY=files` gave 10/10 PASS.

### 5.3 Build check

- `ddnet-android.c`, `ddnet.c`, `ddfs.c`: compiled with aarch64 musl clang and `-Wall -Wextra -Werror -Wshadow`. Instead of the Android headers, JNI
  stubs were used. The NDK build is done in WSL.
- APK: `avf/app/build.sh` (output in a temporary folder). The manifest gained the permission, `<queries>` and the provider. `javap` confirmed that the three JNI descriptors
  (`serve`, `setFilesAccess`, `TabletFiles.share`) match the C side.

## 6. Build and deployment

**1. WSL (user builder).** Sync the avf tree to `/opt/darwindroid/avf` as usual, then run:

```sh
bash /opt/darwindroid/avf/net/app/build-app-lib.sh
# → "libddnet.so: N bytes, NEEDED: …", last line /opt/darwindroid/net-out/arm64-v8a/libddnet.so
bash /opt/darwindroid/avf/net/guest/build-guest.sh     # ddnetd did not change. If it is already built, this can be skipped
```

- `build-app-lib.sh` now includes `ddfs.c` too. The check of exported functions now also covers `JNI_OnLoad` and
  `Java_dev_darwindroid_app_NetBridge_setFilesAccess`.

**2. WSL, deployment (VM stopped).** The commands are the same as for the network. Append to the `EXTRA_STAGE` and `--gpu-bundle` already in use.

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/net/guest/stage-ddnetd.py /opt/darwindroid/macOS-DroidVM/out/avf-net/guest/ddnetd macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/avf-net/guest'
```

- New output line:
  `tablet folder: /usr/local/libexec/darwindroid-tablet-mount (LaunchDaemon /Library/LaunchDaemons/dev.darwindroid.tablet-mount.plist, log /var/log/darwindroid-tablet-mount.log) mounts /Volumes/Tablet; /usr/local/bin/tablet-share; Quick Action /Library/Services/Send with tablet (Quick Share).workflow`
- The scripts and the Quick Action need no trust cache. `/bin/sh` and `/bin/bash` run them (same as `ddnet-test`).
- `--no-files` installs without the folder-related files. `--remove` removes these too.

**3. Mac, APK.** Same as before. Copy `libddnet.so` from WSL to `avf/out/net/arm64-v8a/`, then build.

```sh
NET_LIBS=avf/out/net/arm64-v8a avf/app/build.sh
# → "app: packaged libddnet.so from avf/out/net/arm64-v8a", "app: …/darwindroid.apk"
```

- `avf/app/build.sh` was not changed. New Java files are picked up from `src/` automatically.

**4. Tablet.**
1. Install as usual and start the VM.
2. ≡ → **Files** → turn on "All files access" and go back (section 3).
3. Once turned on, it stays on across updates.

## 7. What to check on the tablet

1. **Server start.** Look at the app log (`files/net.txt` or logcat tag DarwinDroidNet).
   - Right after ddnetd connects: `files: NFSv3 server for /storage/emulated/0 on 127.0.0.1:N (the guest's 10.0.2.2:2049), case-… names, macOS metadata in …/files/appledouble`
   - Without the permission, `files: DarwinDroid has no All files access …` appears, and each mount attempt logs `files: mount of / refused: …` (one line per 10 minutes).
2. **Mount.** The guest's `/var/log/darwindroid-tablet-mount.log` shows `mounted at /Volumes/Tablet`, and the app log shows `files: mounted / (uid 0)`
   (root does the mount; file requests come with the user's uid).
   - **Tablet** should appear under Locations in the Finder sidebar. If not, turn on Finder > Settings > Sidebar > "Connected servers".
   - If the VM started without the permission, the mount should happen within 30 seconds after the permission is turned on.
3. **Finder test.**
   - Open DCIM/Camera and Download.
   - Copy a 1 GB file in both directions.
   - Create, rename and delete a folder. It is a network volume, so Finder may warn that the item will be "deleted immediately".
   - Create a file with a Korean name.
   - Copy a file downloaded with Safari (quarantined) with Finder. If an error appears, record its text.
   - Check that the copied files and photos appear in the tablet's My Files app and Gallery.
4. **Speed.** Run `sudo ddnet-test files` on the guest console.
   - It prints the mount state, the port, the mount log, and the 64 MiB write/read speed with a match check (`same`). Each step prints a line when it starts,
     and stops when it exceeds its time limit (300 seconds for write and read) (section 12.2).
   - vsock runs at 184 MiB/s guest→app, so tens of MB/s up to 100 MB/s is expected **(assumed)**.
   - The statistics in the same output gain `files: serving, … calls, … MB read, … MB written`.
5. **Sending with Quick Share.** Set AirDrop on the iPhone to "Everyone for 10 Minutes".
   1. In macOS Finder, right-click a file and choose Quick Actions > **Send with tablet (Quick Share)**. If it is missing from the Quick Actions list, turn it on under
      "Customize…".
   2. The Quick Share sheet should appear on the tablet screen, above the VM screen. Pick the iPhone.
   3. A macOS notification should show `Quick Share opened on the tablet for NAME`. The first time, macOS may ask to allow osascript notifications and file access.
   4. If Quick Share refuses, the share sheet opens and the notification adds `the tablet's share sheet opened for … (Quick Share refused: …)`. Record
      this text.
   5. The app log shows `share: 1 file, first /storage/emulated/0/Download/From Mac/…: …`.
   6. Also try one folder and several files. A folder goes as .zip, several files go with `SEND_MULTIPLE`.
6. **Receiving.** Send an AirDrop from the iPhone to the tablet. The file Quick Share received should appear within 5 seconds in `/Volumes/Tablet/Download/Quick Share/` (or
   Download).
7. **App in the background.** Put another app in front and run the Quick Action. The alert should show "the DarwinDroid screen is not in front".

## 8. Remaining issues and limits

- **Security.** Anything running as the user in the guest can read and delete the tablet's whole shared storage. To stop that, turn off All files access.
  New mounts are then refused. To stop it on the guest side only, run `sudo launchctl bootout system/dev.darwindroid.tablet-mount` and then eject.
- Eject in Finder works, but the volume is mounted again 10 seconds later (intended behavior).
- Symbolic and hard links are not supported. Android/data and Android/obb are not visible.
- Finder tags and extended attributes live in the app data (`files/appledouble`). Clearing the app data loses them, and tablet apps do not see them.
- Handles are valid while the app process lives. When the app process changes, the VM restarts too, so in practice this is not a problem.
- Sharing works only while the app's screen is visible. Split screen counts as visible, so it works there.
- `tablet-share` converts paths to NFC before sending. Sharing a file stored on the tablet under an NFD name (rare) may fail with "No such file".
- If Quick Share has several `ACTION_SEND` activities, Android may show a chooser within that package **(assumed)**.
- It does not depend on the network in System Settings. If the app network (ddnetd) drops, the soft mount gives I/O errors after about 30 seconds. Once reconnected, it keeps working.

## 9. Files

| File | Contents |
|---|---|
| `avf/net/app/ddfs.c`, `ddfs.h` (new) | NFSv3 + MOUNT v3 server |
| `avf/net/app/ddnet.c`, `ddnet.h` | Connects 2049 to the server, `POST /share`, statistics line, server start and permission |
| `avf/net/app/ddnet-android.c` | `JNI_OnLoad`, new `serve` arguments, `setFilesAccess`, `TabletFiles.share` call |
| `avf/net/app/build-app-lib.sh` | Includes `ddfs.c` and checks two more exported functions |
| `avf/net/ddnet-wire.h` | `UN_FILES_PORT 2049` |
| `avf/app/src/dev/darwindroid/app/TabletFiles.java`, `ShareProvider.java` (new) | Permission, settings screen, Quick Share, content URI |
| `avf/app/src/dev/darwindroid/app/NetBridge.java`, `MainActivity.java` | New native signatures, **Files** button, `onStart`/`onStop` |
| `avf/app/AndroidManifest.xml` | `MANAGE_EXTERNAL_STORAGE`, Quick Share `<queries>`, provider |
| `avf/net/guest/tablet-mount.sh`, `tablet-share.sh` (new) | Mount daemon script, share command |
| `avf/net/guest/stage-ddnetd.py` | Installs the two scripts above, the LaunchDaemon and the Quick Action (`--no-files`, `--remove`) |
| `avf/net/guest/ddnet-test.sh` | `files` mode. gp39 follow-up: measures with dd and `/usr/bin/time`, no purge, a time limit per step (section 12.2) |
| `avf/net/test/files-host.c`, `files-mac-test.sh` (new) | Mac test |
| `avf/net/test/host-main.c`, `run-linux-test.sh`, `guest-init.sh` | `--files` and the `files-*` tests in the Linux test |
| `avf/k27/kc-move-text.py` (new, gp38 follow-up) | KC preprocessing that moves kext code overlapping the kernel (section 11.2) |
| `avf/patches/macos-droidvm/0006-k27-keep-network-file-system-clients.patch` (new, gp38 follow-up) | nfs, smbfs, webdav in `configs/kc-keep.txt`. `k27/kc-build27.py` runs the script above first |
| `avf/k27/build.sh` (gp38 follow-up) | One line that installs the script above into `k27/` of the macOS-DroidVM tree |

Not changed: `avf/app/build.sh`, `avf/gpu/**`, `avf/metal/*`, `avf/kext/*`. The gp38 follow-up did not change `avf/net/**` or `avf/app/**`
either.

## 10. Open-source check

- Every new file is licensed BSD-2-Clause-Patent (SPDX header). No code was borrowed.
- No Apple material was included. The Quick Action is generated by our code (`quick_action` in `stage-ddnetd.py`). The keys in it are Automator-format
  identifiers, and the system action is referenced only by its path (`/System/Library/Automator/Run Shell Script.action`).
- The files and this report contain no local paths, LAN addresses or task IDs. `10.0.2.2` is the NAT's fixed virtual address.
- gp38 follow-up: `kc-move-text.py` is BSD-2-Clause-Patent too. Patch 0006 changes macOS-DroidVM (BSD-2-Clause-Patent) files.
  - Apple material is not put in the repository. At build time the script reads the kc27 that `product.py inputs` fetched, the same as kc-build.
  - Instruction encodings follow the public formats of the Arm architecture manual. The behavior of `mount_nfs` was checked by reading Apple open source (NFS project, `utils/utils.c`)
    and nothing more. No code was taken from it.

## 11. gp38 follow-up: putting the NFS kext into the kernel collection

The guest checks could not be run directly (the VM exists only on the tablet). The evidence is these four:
- gp38 console excerpts and logs
- `kmutil inspect` on this Mac
- Static analysis of the macOS 27.2 (26B123) vma2 kernel collection
- Offline builds run on a Mac

### 11.1 Cause

- When `getvfsbyname("nfs")` fails, `mount_nfs` calls `KextManagerLoadKextWithIdentifier("com.apple.filesystems.nfs")`.
  If that fails, it prints `Loading com.apple.filesystems.nfs status = 0x%x` and exits (`load_nfs_kext` in `utils/utils.c` of Apple open source NFS-343).
  - `0xdc008001` is `kOSKextReturnInternalError` (libkern, kext subsystem, code 1). It is taken to mean that kernelmanagerd found no code to load **(assumed)**.
  - `Cannot unlink /private/var/tmp/nfsclient_kext.tmp` is a cleanup warning from the same failure. The load failed, so the file was never created.
  - The "7 connections, 0 calls" the server saw are `tablet-mount.sh` probing the port with `nc -z` every 30 seconds. `mount_nfs` stopped before sending any RPC.
- macOS on Apple silicon keeps all Apple kexts only inside the boot KC. `kmutil inspect` on this Mac confirmed that nfs, smbfs, webdav and autofs are in the boot
  KC. `/System/Library/KernelCollections/*.kc` are for x86_64 only.
  - The `nfs.kext` on disk is a bundle with only an Info.plist. The autofs warning on the console ("codeless kext bundle") is the same case.
  - So **there is no way to load more kexts from disk.** They have to be in the KC.
- kc-build makes our KC from the vma2 KC, keeping only `configs/kc-keep.txt`, DiskImages, the libraries of the native kexts and the kexts they depend on (50 kexts).
  nfs was not among them.
- **Adding a line to the keep list is not enough.** Inside the KC, the `__TEXT_EXEC` of the k27 kernel (`k27/segaddrs.sh`) starts lower than Apple's kernel
  and reaches down into the space of discarded kexts.

  | kext | Overlap with the kernel code |
  |---|---|
  | `com.apple.filesystems.nfs` | The end of its code overlaps |
  | `com.apple.kext.triggers` (library of nfs, smbfs and autofs) | Overlaps entirely |
  | `com.apple.filesystems.smbfs` | Overlaps entirely |
  | `com.apple.filesystems.webdav` | Overlaps entirely |

  - kc-build does not check for this overlap. The kernel code overwrites the kext code. Also, the kc-build step that fixes branches in kext code can end up changing the
    kernel code at that location.
  - Upstream hit the same problem with tmpfs (`k27/TODO.md`: kernelmanagerd panicked at `_start` while loading tmpfs, "not possible, needs relayout").
- **The console's "staged kext" path cannot be used.** The upstream boot loader (`docs/drivers/kexts.md`) has a protocol (revision 2) that passes kext bundles (plist and executable) to the
  loader. But the DarwinBoot in use now refuses requests that contain staged kexts.
  - arm64 XNU also has no kxld to link kexts at boot.
  - The nfs.kext on disk has no executable to pass either. "0 staged kext(s)" means this feature is not used.
- The "AppleImage4: caller not entitled" from `kmutil` is a permission problem of kmutil itself. It is taken to be unrelated to this issue **(assumed)**.

### 11.2 Fix: moving the overlapping kext code below the kernel

**New `avf/k27/kc-move-text.py`.** Patch 0006 makes `k27/kc-build27.py` run it before building the KC. It takes the same arguments as
kc-build27.py. The result is `out/k27/kc27-moved.bin`, and kc-build builds the KC from it.
1. It picks the kexts to keep the same way kc-build does, and finds the kexts that overlap segments of `kernel-k27.macho`.
   - Only `__TEXT_EXEC` can be moved. If another segment overlaps, the build stops.
2. It picks the highest free space below the kernel's `__TEXT_EXEC`, inside the KC's `__TEXT_EXEC` (where native kext code goes).
   - It avoids the space of the kernel, of kept kexts and of kexts that native kexts replace.
   - The move distance is a multiple of 16 KiB (the offset within a page stays the same).
   - A discarded kext that occupied that space gives it up: it is zeroed and its segment size is set to 0. That way kc-build does not touch the moved code when it removes
     the discarded kexts.
3. It fixes everything that points to the moved code.
   - PC-relative instructions in the moved code (b/bl, b.cond, cbz, tbz, adr, ldr literal, adrp) that point outside it are rewritten to point to the same place.
     In practice these were only adrp to its own `__TEXT`, `__DATA` and `__DATA_CONST`.
   - For an adrp on a page that mixes moved code and unchanged bytes, the real target is found through its pair (add/ldr/str), and the decision is made from that.
   - Chained pointers (format 8) that point to the moved code: vtables, function pointers, `__auth_got` of other kexts, start/stop in `kmod_info`.
   - The kext headers (segment and section addresses, file offsets), symbol values, `LC_FUNCTION_STARTS`.
4. If even one place cannot be decided, the build stops. Examples: a branch to something that is not a symbol (it may be data in code), an adrp whose pair
   cannot be found, a jump table based on a table that stays in place.
   - The jump tables of these kexts are the hardened kind. The table is inside `__text` and entries are relative to an adr in the code, so they move intact.

**Patch 0006** (`avf/patches/macos-droidvm/`, applied by build.sh):
- Adds `com.apple.filesystems.nfs`, `.smbfs` and `.webdav` to `configs/kc-keep.txt`. The dependency kexts `com.apple.kext.triggers` and
  `com.apple.kec.Compression` come along. The kept kexts go from 50 to 55.
- `k27/kc-build27.py` runs `k27/kc-move-text.py` first. If that file is missing or fails, no KC is built.
- `avf/k27/build.sh` only gained one line that installs the script into `k27/` of the tree.

**Results on the vma2 KC (27.2)** (addresses and sizes inside Apple's KC are not listed):

| kext | Move distance (16 KiB pages) | adrp rewritten | Symbols moved |
|---|---|---|---|
| nfs | −3 | 3375 | 1031 |
| smbfs | −217 | 11799 | 802 |
| webdav | −94 | 305 | 66 |
| triggers | −39 | 170 | 34 |

- 311 chained pointers were retargeted.
- The discarded kexts that gave up space are the code of acfs, lifs and mcx.alr. With `MACOS_USB_PCI=1`, lifs is kept, so another space is picked. That configuration
  was run too.
- About 19 MiB remains below the kernel for native kexts.
- nfs has an IOKit personality (IOResources, `IOResourceMatch` IOBSD), so **it loads by itself at boot.** So `mount_nfs` does not need to load the
  kext. smbfs and webdav have no personality, so they load when `mount_smbfs` or `mount_webdav` asks for them.

### 11.3 Checks on a Mac

| Check | Result |
|---|---|
| The code before and after the move was disassembled with LLVM (`llvm-objdump`) and compared instruction by instruction. For PC-relative instructions, the target addresses were compared (for adrp, the real target through its pair) | **0 mismatches** over nfs 163,784, smbfs 137,540, webdav 6,466 and triggers 2,869 instructions. All non-PC-relative instructions are byte-identical |
| Chained pointers: set of locations, targets, signing fields (diversity, key, next) | Same locations. Only those that pointed into moved code got new targets. Signing fields unchanged |
| Headers, symbols, function-start lists | Section addresses and file offsets changed by the move distance. Function starts: nfs 1003, triggers 35, with the first address at the new place |
| The patched `kc-build27.py` run to the end in a tree at upstream commit (524d27b). The kernel was a stand-in: a Mach-O (no code) with the vma2 kernel symbols in the k27 layout. Native kexts left out (their objects are in WSL) | `kc-move-text: wrote …`, `wrote out/k27/kc-k27.bin`. In the output the moved code is byte-identical, and 3322 pointers of the five kexts carry over to the same targets. No overlap with kernel segments |
| Same method as `build.sh` (`git apply` of 0001–0006 in order on the files at HEAD) | All applied |

Not checked:
- The real `kernel-k27.macho` and the native kext objects are in WSL, so the real KC was not built. The move location may change with
  the kernel size. The script recomputes and checks it on every build.
- Booting and mounting on the tablet are still to come.

### 11.4 What to rebuild: only the kernel collection and the boot image

**The disk (System, Data) is not rebuilt.** The `nfs.kext` bundle, `mount_nfs` and `nfs.fs` are already on the System volume.
The `tablet-mount` daemon and `tablet-share` were installed in gp38. The kernel (`kernel-k27.macho`), the native kexts and the APK also stay as they are.

1. **WSL (user builder).** Sync the avf tree to `/opt/darwindroid/avf` as usual, then run:

   ```sh
   bash /opt/darwindroid/avf/k27/build.sh kc
   # → "patched configs/kc-keep.txt (0001-… … 0006-k27-keep-network-file-system-clients.patch )", and a k27/kc-build27.py line of the same form
   # → "kc-move-text: wrote out/k27/kc27-moved.bin", "wrote out/k27/kc-k27.bin: …"
   grep -E 'kc-move-text|keeping' /opt/darwindroid/macOS-DroidVM/out/k27/kc-build.log | cut -c1-160
   # → "… nfs __TEXT_EXEC … -> …", the same for smbfs, webdav, triggers (four lines), "keeping 55 kexts: …"
   ```

   - If it fails, look for the `kc-move-text: …: cannot move …` line in `kc-build.log`. In that case no KC is built.
2. **Boot image.** Rebuild only the boot image (boot-gui.img) with the same `BOOT_ARGS` as gp38 and put it on the tablet. Only the KC changed.
   `EXTRA_STAGE` (disk staging) does not need to run again.
3. **Reverting.** Deleting `avf/patches/macos-droidvm/0006-…patch` alone is not enough, because build.sh rewrites only the files the patches
   touch. After deleting the patch, also revert the two files in the tree and rebuild the KC.

   ```sh
   git -C /opt/darwindroid/macOS-DroidVM checkout -- configs/kc-keep.txt k27/kc-build27.py
   bash /opt/darwindroid/avf/k27/build.sh kc
   ```

### 11.5 What to check on the tablet (with the new boot image)

1. **Boot.** The console should reach login as usual. If nfs or triggers shows up in a panic backtrace, keep the panic text and revert with step 3 of
   section 11.4.
2. **kext.** Run the following in a guest terminal.

   ```sh
   kmutil showloaded 2>/dev/null | grep -i -e nfs -e triggers   # com.apple.filesystems.nfs, com.apple.kext.triggers, even before the mount
   lsvfs | grep nfs                                             # an nfs line
   ```

3. **Mount.** `/var/log/darwindroid-tablet-mount.log` should show `mounted at /Volumes/Tablet` within 30 seconds. The app log
   should show `files: mounted / (uid 0)`, and the server's call count should not be 0. Then go through section 7 as written.
4. **SMB and WebDAV (optional).** In Finder, use ⌘K to connect to `smb://SERVER/SHARE` or `https://…` (WebDAV).
   - After that, `kmutil showloaded | grep -e smbfs -e webdav` should show the matching kext.
   - SMB may be blocked on the user-space side, for example by NetAuth **(assumed)**. In that case, record the error text.

### 11.6 Other paths without a kext

- In macOS 27, NFS, SMB and WebDAV mounts all go through kernel VFS kexts. No way to do the same mounts without a kext was found.
  - FSKit is not a kext-free path. It needs `com.apple.filesystems.lifs` (we keep it only with `MACOS_USB_PCI=1`), and
    no FSKit module for network file systems is included **(assumed)**.
- If this method fails on the tablet, the proposed order is:
  1. Relayout the kernel (`k27/kc27-layout.py`, `segaddrs.sh`) so that the kernel code avoids the space of these kexts. The kernel must be relinked,
     and upstream judged this path hard.
  2. A File Provider extension. An app extension that needs no kext, shows up in Finder's Locations and downloads files on demand. A large piece of new work
     on top of our HTTP.
  3. A sync daemon. Copies between a local folder and the app over HTTP. Simple, but not a live mount.
- `k27/kc27-layout.py` is not a build step. It does not know about this move, so running it again reports these kexts as overlaps (CONFLICT).

## 12. gp39 results and the `ddnet-test files` hang

### 12.1 Confirmed on the tablet (gp39)

- The KC build matched the moves computed on the Mac: nfs −3, smbfs −217, webdav −94, triggers −39 pages, 311 chained pointers, 55 kexts.
- Boot was normal. The console showed `nfs_kext_start: successfully loaded NFS kext`. `kmutil showloaded` lists
  `com.apple.kext.triggers` and `com.apple.filesystems.nfs`, and `lsvfs` lists nfs.
- The mount job logged `mounted at /Volumes/Tablet` about 1 minute after boot. The app log shows `files: mounted / (uid 0)`.
  `ls /Volumes/Tablet` shows the 19 entries of the storage.
- dd results, measured as root:

  | Size | Write | Read |
  |---|---|---|
  | 8 MiB | 13.6 MB/s | 42.9 MB/s |
  | 64 MiB | 19.5 MB/s | 35.8 MB/s |

  - Reads also came from the tablet. From the guest cache they would be hundreds of MB/s or more.
  - Writes are lower than the expectation in section 7 (tens of MB/s up to 100 MB/s). The next step is to see where the time goes with the app-side statistics (`files: serving …`).
- User 501 can create and read files (the owner shows as galaxy/staff). `rm -rf` of the test folder also works.
- Still to do: Finder sidebar, sending with Quick Share, receiving by AirDrop (items 3, 5 and 6 of section 7). These need the screen on and hands-on testing.
- 2026-12-12: `tablet-share /tmp/…txt` from the console answered `Quick Share opened on the tablet for …`, so the guest → app → Quick Share
  path works. Right after it, adb over Wi-Fi dropped and did not come back within 2 minutes (cause not known), so the sheet itself was not
  inspected. Delivery to a device is still untested.

### 12.2 Where `ddnet-test files` hung and what was fixed

- Symptom: it printed the header, the mount line and the mount job line, then nothing for more than 300 seconds. The 64 MB test result line never came.
- In that stretch, the old code did the following in order and printed nothing in between. Nothing in it waited on a pipe or on app HTTP.
  `head -c 64000000 /dev/urandom`, time with `perl`, write with `cp -X`, `purge`, read with `cat`, `cmp`.
- **The main suspect is `purge` (assumed).** As root, `vfs_purge` (xnu `vfs_syscalls.c`) flushes and invalidates every vnode of every mount.
  Then `vm_purge_filebacked_pagers()` empties all file-backed VM pagers as well.
  - In this VM, WindowServer, the GPU plugins and the shared cache then have to be read from disk again. That is not something a test should do.
  - The Mac test (section 5.1) did not run as root, so `purge` ended at once with EPERM. So this step was never tested.
  - The manual dd measurement did not have this step, so it finished in a few seconds.
- How to check: the hung run leaves `Download/.ddnet-test-<pid>` on the tablet (it never got to `rm`). The old script wrote 64000000
  bytes.
  - If the leftover file is 64000000 bytes, `cp` finished and the hang came after it (`purge` or `cat`).
  - If it is smaller, the hang was during `cp`. If there is no file, it was before that (random data or `perl`).
  - When the new script finds this file, it prints its size and deletes it.
- Fix (`avf/net/guest/ddnet-test.sh`):
  - `purge` was removed. When a file opened for writing is closed, Apple's NFS client sends the remaining data and drops the attribute cache (`nfs_vnop_close`).
    On the next open it asks the server again and clears the cache if the file changed (`nfs_vnop_open`). So the read-back comes from the tablet. The gp39 dd
    read speed is the evidence.
  - Writes and reads use `dd bs=1m`, timed with `/usr/bin/time -p`. That includes the transfer at close. `perl` and `cp` are not used.
  - Each step prints a line when it starts (`64 MiB of random data …`, `writing it to …`, `reading it back`).
  - Each step has a time limit: 40 seconds for the folder check, 60 for random data, 300 for write and read, 60 for delete. On timeout it prints
    something like `  write: still running after 300 s, stopped`, stops `time` and the `dd` under it, and moves on. The mount is `soft,intr`, so
    NFS calls also take signals.
  - Result line: `= files: 64 MiB written in S s = R MB/s, read in S s = R MB/s, same`. On failure it prints dd's error and `write FAILED` or
    `read FAILED`.
  - `TABLET_MNT` can point to another folder (for tests).
- Checked on a Mac (our NFS server + macOS NFS client, same mount options as the guest).
  - It runs to the end and prints `same`. It finds the leftover file, prints its size and deletes it, and deletes the test file too.
  - With the server stopped (SIGSTOP) and the limit cut to 4 seconds: both write and read gave `still running after 4 s, stopped` and status 124,
    and no `dd` was left behind.
  - Without root, the old `purge` step could not be reproduced on the Mac.

### 12.3 Installing: no disk rebuild needed

- From the next disk staging (`stage-ddnetd.py`) on, the new script is installed as `/usr/local/bin/ddnet-test`.
- To put it on the current disk right away, move it through the tablet folder. For example, put it in the tablet's Download with Quick Share or USB. Then run
  the following in the guest.

  ```sh
  sudo install -m 755 /Volumes/Tablet/Download/ddnet-test.sh /usr/local/bin/ddnet-test
  sudo ddnet-test files
  ```

- The first run of the new script prints the size of the file left by the earlier hung run and deletes it.

### 12.4 Cleanup

- `avf/k27/__pycache__`, created by the syntax check (`py_compile`), was deleted. The `.gitignore` at the repository root has `__pycache__/`.
- If the tree is moved with rsync, pass `--exclude __pycache__`.

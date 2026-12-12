<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Guest network: the macOS guest on the internet through the tablet's connection (2026-12-07)

> This document is a copy of the project's working notes, edited for publication.

Investigation and tests were done on a Mac only. The tablet, adb and WSL were not used. The AVF network path was checked by static reading of the AVF binaries, frameworks and
sepolicy pulled from the device earlier. utun was checked in the public XNU source (`bsd/net/if_utun.c`, `bsd/conf/files`). **(assumed)** marks
assumptions.

## Verdict

**The tablet test can go ahead.** The path is utun over AF_VSOCK plus a user-space NAT inside the app.
- Guest: the root launchd daemon `ddnetd` opens utun and waits on vsock port **5300**. It publishes utun to configd as the primary network service.
- App: `NetBridge.java` connects to that port. `libddnet.so` (our C code) takes the socket. This NAT terminates the guest's TCP, UDP and ping on the app's
  plain sockets. DNS goes to the Android resolver (`android_res_nsend`). So guest traffic leaves through the tablet's default network.
  Wi-Fi, cellular, VPN and private DNS all apply as they are.
- Mac end-to-end test: **22/22 PASS**. It used a Linux guest (QEMU, HVF, virtio-serial instead of vsock) with the same `ddnetd` and the same NAT.
  Download 507 MB/s, upload 543 MB/s, round-trip latency p50 102 µs, p99 128 µs. With 2% of packets dropped in each direction it is still 22/22 PASS.
- On the tablet the bottleneck is not the NAT but vsock (guest→app 184 MiB/s, RTT about 175 µs, measured with vsockbench) and the tablet's own line. The goal of "tens of
  MB/s, no noticeable latency" leaves a large margin **(assumed)**.

**Fix after gp30 (section 11).** The timeouts and slow pages in gp30 were congestion collapse caused by the NAT's fixed 50 ms retransmission timer. They were fixed with RTT measurement, a congestion window
and small queues. A guest console test, `ddnet-test`, was added.

**AVF's real network device (tap + tethering) exists on this device, but it is not simpler.** The macOS side would need its own virtio-net PCI driver.
Drivers are `avf/kext` work, so this was not done this time. Only an experiment switch (`--es vmnet 1`) to open that path was added. Test with a Linux guest first
(section 8, step 11).

**Nothing shows up in the network list of System Settings.** There is no Wi-Fi icon either. Instead, apps and the system see `utunN` as the primary interface.
Safari, curl and App Store go out this way. Details are in section 5.

## 1. Facts checked first

| Question | Answer | Evidence |
|---|---|---|
| Can AVF provide a real network device? | The device has a path. But there is no macOS driver, so it cannot be used now | Table below |
| vsock ports in use | 5000 vsockbench, 5100 range remote GPU, 5200 audio (on by default). **5300 is new** | Each report, `NetBridge.PORT`, `UN_DEFAULT_PORT`. virtmgr refuses ports below 1024 |
| Does the guest kernel provide utun? | Yes **(assumed)**. Only root can open it | XNU `bsd/conf/files`: `if_utun.c` and `kern_control.c` are `optional networking`, and this option is on in every kernel configuration. `if_utun.c`: `CTL_FLAG_PRIVILEGED /* Require root */`. Our kernel is built from public XNU, so it is taken to be the same. Checked by the `interface utunN` line in tablet step 1 |
| Can root publish a service to configd? | Yes **(assumed)**. configd runs in the base image, and root processes can write `State:` keys | The dictionary to be written was checked on a Mac with `--dry-run` (section 3). The actual registration is confirmed only by the `service … published` and `primary service: … (this one)` lines in tablet step 1 |

AVF tap path (static analysis, device binaries):

| Link | What was seen on the device |
|---|---|
| Configuration | The `VirtualMachineRawConfig.networkSupported` field exists. `vm run -n` does not copy it into the raw config, so the app must turn it on itself |
| tap creation | virtmgr → `virtualizationservice.createTapInterface`. It checks the INTERNET and USE_CUSTOM_VIRTUAL_MACHINE permissions. vmnic creates `avf_tap_*` |
| Outside connection | system_server `VirtualizationSystemService$TetheringService.enableVmTethering` → `TetheringManager.startTethering(TETHERING_VIRTUAL=7)`. Android does the tethering NAT and DHCP |
| sepolicy | virtmgr and crosvm started by `untrusted_app` can use `tun_device` and the vmnic fd **(assumed: whether this applies to sideloaded apps shows only on the tablet)** |
| Guest | crosvm adds a virtio-net PCI device. The macOS image has no driver for this device. Porting an upstream driver needs a license check first. Adding the device shifts PCI slot numbers and may affect existing devices (GPU, input, vsock) **(assumed)** |

Conclusion: the tap path needs the kernel driver, the tethering permission and the slot problem all solved. The vsock path uses only the existing AVFVsock. So the vsock path
was built. If the tap path opens up, Android tethering would be used without the NAT. The configd part of `ddnetd` then becomes unnecessary as well.

## 2. Structure

```
macOS guest                                    tablet app (dev.darwindroid.app)
 Safari, curl, App Store, mDNSResponder
        │ IPv4 packets                           NetBridge.java  (default network callback, reconnect)
 utunN  10.0.2.15 → 10.0.2.2, MTU 16384                │ fd from connectVsock(5300)
        │                                       libddnet.so  single-threaded epoll
 ddnetd (root, launchd KeepAlive)  ── vsock ──▶  TCP termination · UDP full-cone · ICMP echo · DNS
   configd: State:/Network/Service/<UUID>          │ plain sockets (SOCK_STREAM, SOCK_DGRAM, ping socket)
                                                  android_res_nsend ─ tablet default network ─▶ internet
```

| Item | Value |
|---|---|
| Addresses | Guest 10.0.2.15, gateway 10.0.2.2, DNS 10.0.2.3, /24. The NAT itself answers ping for the gateway and DNS |
| TCP to the gateway | RST. Forwarding to the tablet's 127.0.0.1 (`host_loopback`) exists but is turned off in the app |
| MTU, MSS | 16384, MSS 16344. One packet fits in one vsock record |
| TCP | The NAT terminates the guest-side TCP. It sends SYN-ACK only after Android `connect()` succeeds, and RST if it fails. So connection refusals and timeouts in the guest match reality. It uses window scale 3 (256 KiB), accepts SACK, queues out-of-order segments, and has fast retransmit, RTO 50 ms~4 s and zero-window probes |
| UDP | One socket per guest port (full-cone). Closed after 120 seconds idle. DF is honored per datagram. If a large datagram is blocked with `EMSGSIZE`, ICMP frag-needed is returned |
| DNS | 10.0.2.3:53 UDP → `android_res_nsend(NETWORK_UNSPECIFIED)`. On failure it returns SERVFAIL; if the answer is larger than the MTU, TC. TCP DNS gets RST (the resolver asks again over UDP) |
| ICMP | Echo only. Uses Android's ping socket (`SOCK_DGRAM, IPPROTO_ICMP`) |
| Disconnection | When the tablet has no default network, the guest withdraws the service. So macOS sees "no network" instead of hanging connections. The same happens when the session ends |
| Limits | IPv4 only. Connections into the guest (servers) and IP fragments are not handled. Concurrent TCP 4096, UDP 1024, DNS 256 |

**Why the NAT was written from scratch, and licensing.** All new code is ours, under SPDX BSD-2-Clause-Patent. No code was imported, so the APK needs no added
notices.
- lwIP (BSD-3-Clause): a complete stack built for lossy links. Its own memory pools and callback structure make it hard to apply "close the guest window when the app socket blocks"
  backpressure. A notice file would also have to be added.
- libslirp (BSD-3-Clause, some files under other licenses): needs glib, and a notice file would also have to be added.
- gVisor netstack, tun2socks (Apache-2.0, Go): the runtime is large and grows the APK by megabytes.
- The link here is vsock, so it is lossless and in order. TCP termination, UDP and DNS are all that is needed. 2,000 lines of C were enough. On a Mac
  the host test runs as is (the same code uses kqueue and epoll).

## 3. Wire format and configd

It is in `avf/net/ddnet-wire.h`. A record on vsock is a `{uint16 type, uint16 flags, uint32 length}` header plus a body.

| type | Direction | Body |
|---|---|---|
| 1 HELLO | Both | magic `UXN1`, version, mtu, guest, gateway and DNS addresses, flags (1 link up, 2 host_loopback, 4 registered), name, info string |
| 2 PACKET | Both | One IPv4 packet |
| 3 LINK | App→guest | Tablet default network present/absent, kind (`wifi`, `cellular`, `vpn`, `ethernet`, …) |
| 4 LOG | Guest→app | One guest log line (shows in the app log as `guest: …`) |

The guest writes at most 64 KiB at a time. AVFVsock sends one write in one go, and on ENOBUFS sends nothing. So `ddnetd`
retries, backing off from 50 µs up to 5 ms.

The dictionary published to configd (output of `ddnetd --dry-run`, Mac):

```
State:/Network/Service/6F3C1C2A-7E1B-4F5A-9C2D-554E584E4554/IPv4 = {
    Addresses = ("10.0.2.15"); DestAddresses = ("10.0.2.2"); InterfaceName = utun9;
    OverridePrimary = 1; Router = "10.0.2.2"; SubnetMasks = ("255.255.255.0");
}
State:/Network/Service/6F3C1C2A-7E1B-4F5A-9C2D-554E584E4554/DNS = { ServerAddresses = ("10.0.2.3"); }
State:/Network/Service/6F3C1C2A-7E1B-4F5A-9C2D-554E584E4554/Proxies = { ExceptionsList = ("*.local", "169.254/16"); FTPPassive = 1; }
utun9: inet 10.0.2.15 --> 10.0.2.2 netmask 0xffffff00 mtu 16384; route add -net 10.0.2.0/24 10.0.2.2
```

- It is written with session keys (`kSCDynamicStoreUseSessionKeys`). When `ddnetd` dies, configd deletes the keys, so no stale service remains.
- With `OverridePrimary = 1`, this service stays primary even when other services appear.
- After 1.5 seconds, it reads `PrimaryService` and the default route from `State:/Network/Global/IPv4` and logs them. If configd did not set the default route,
  `ddnetd` sets it itself and removes it when it withdraws the service.

## 4. Mac host test

```sh
avf/net/test/run-linux-test.sh            # default work folder avf/out/net-test
DROP=50 avf/net/test/run-linux-test.sh    # ddnetd drops one in every 50 in each direction (2%)
ONLY=get,put DEBUG=1 avf/net/test/run-linux-test.sh   # pick tests; the NAT logs every TCP segment
```

Requirements: QEMU (hvf), Homebrew LLVM (static aarch64 Linux binaries), Apple clang (host side). The Alpine v3.21 aarch64 kernel and `tun.ko` are
downloaded by the script. The guest is Linux. The Linux branch of `ddnetd` uses `/dev/net/tun` instead of utun, the default route and `/etc/resolv.conf` instead of configd, and
virtio-serial instead of vsock. Packet and record handling is the same code as the macOS branch. The host-side NAT is the app's `ddnet.c` as is, running on
kqueue. DNS goes to the test server.

| Test | No loss | 2% loss in each direction |
|---|---|---|
| link: default route, MTU, nameserver | PASS | PASS |
| ping gateway / internet 1.1.1.1 (the Mac's line) | 0.44 ms / 4.4 ms | 0.54 ms / 4.5 ms |
| DNS name, NXDOMAIN | PASS | PASS |
| get 64 MB (app→guest) | 507 MB/s | 174 MB/s |
| put 64 MB (guest→app) | 543 MB/s | 518 MB/s |
| echo 2000 round trips | p50 102 µs, p99 128 µs | p50 374 µs, p99 222 ms (Linux RTO) |
| half-close, banner first, connection refused | PASS | PASS |
| par 8×16 MB | 471 MB/s | 52 MB/s |
| many 300 connections | 0.6 ms each, 0 failures | 94 ms each, 0 failures |
| udp 1~8000 B | 700/700 | 672/700 |
| echo after 5 s idle, slow (4 KiB receive buffer, zero-window probes), slowput | PASS | PASS |
| internet DNS, HTTP, ping (the Mac's line) | PASS | PASS |
| link down → default route gone, up → back | PASS | PASS |

The NAT summary at the end is `tcp 0 open (319 opened, 1 refused, 1 resets, 0 timeouts, …)`. No connections leak. Even at 14% loss (`DROP=7`), all finished
transfers were byte-identical. The only failures were test timeouts.

Fixed during testing:
- The NAT dropped out-of-order segments. Linux took this as reordering, fell back to RTO, and uploads stalled. So an out-of-order queue and SACK were added.
- A lost fast retransmit waited for the 200 ms RTO. So the minimum RTO was lowered to 50 ms, and during recovery a resend goes out after 10 ms.
- Fully duplicate segments ending at `rcv_nxt` got no ACK, which stalled Nagle. Now old data is always ACKed too.

Not visible on a Mac: the real behavior of utun and configd, AVFVsock's ENOBUFS and real speed, `android_res_nsend`, Doze and screen off, System Settings and
App Store. All of these are checked in section 8.

## 5. What macOS sees (System Settings)

| Where | What shows |
|---|---|
| System Settings > Network | Our service is **not in the list.** The list shows only `Setup:` services, and we write only to `State:`. There is no network hardware, so there are no Wi-Fi or Ethernet entries either **(assumed: an empty list, or only "Not Connected" entries)** |
| Menu bar, Control Center | The Wi-Fi icon and Wi-Fi tile are missing or off, because there is no Wi-Fi chip. It is the same whether the tablet is on Wi-Fi or cellular |
| `scutil --nwi`, `route get default` | `utunN` is the primary interface, with address 10.0.2.15 and gateway 10.0.2.2 |
| Apps (NWPathMonitor, Network.framework) | Path status satisfied, interface type `other`, not expensive. IPv4 only |
| Safari, curl, App Store, Software Update | Work like on an ordinary network **(assumed: App Store is taken not to care about the path type. Section 8, step 9)** |
| What does not work | AirDrop, Handoff, nearby devices, Wi-Fi-based location, finding LAN devices with Bonjour (there is no LAN), connections into the guest |

To show up in System Settings, a `Setup:` service would have to be created with `SCPreferences`. Then the settings stay in the image, and the service remains
after `ddnetd` dies. This was not done this time.

## 6. High-traffic daemons

By default, `stage-ddnetd.py` turns off automatic updates and automatic downloads. They can be turned back on in System Settings > General > Software Update > Automatic
updates. `--keep-updates` leaves them untouched.

| File | Keys (all false) |
|---|---|
| `/Library/Preferences/com.apple.SoftwareUpdate.plist` | `AutomaticCheckEnabled`, `AutomaticDownload`, `AutomaticallyInstallMacOSUpdates`, `ConfigDataInstall`, `CriticalUpdateInstall` |
| `/Library/Preferences/com.apple.commerce.plist` | `AutoUpdate`, `AutoUpdateRestartRequired` (App Store apps) |

Other processes that can use a lot are listed below. They were not touched. After the first boot, look at them for real with `nettop` and decide.

| Process | What it downloads | Size |
|---|---|---|
| `softwareupdated` | macOS updates (off with the settings above) | GB |
| `storedownloadd`, `appstoreagent` | App Store app updates (off with the settings above) | Per app |
| `mobileassetd` | Languages, dictation, Siri, Apple Intelligence models, fonts | Several GB **(assumed)** |
| `idleassetsd` | Screen saver and wallpaper (Aerial) videos | Hundreds of MB to GB |
| `cloudd`, `bird`, `cloudphotod` | iCloud Drive, Photos (only when signed in) | Depends on the account |
| `nsurlsessiond` | Background downloads of various apps | Varies |
| `Safari` (Safe Browsing), Spotlight suggestions, `parsecd` | Lists and suggestions | Small |

```sh
sudo nettop -P -L 1 -J bytes_in,bytes_out | sort -t, -k2 -nr | head   # cumulative bytes per process
```

## 7. Files

| File | Lines | Meaning |
|---|---|---|
| `avf/net/ddnet-wire.h` | 72 | Wire format (shared by both sides) |
| `avf/net/guest/ddnetd.c` | 960 | Guest daemon. macOS: utun, configd, AF_VSOCK. Linux: for tests (tun, virtio-serial) |
| `avf/net/guest/build-guest.sh` | 28 | Builds for arm64e in WSL (LLVM clang + `scripts/apple-ld.py`) |
| `avf/net/guest/stage-ddnetd.py` | 136 | Puts the daemon, the LaunchDaemon and the update settings into the image |
| `avf/net/app/ddnet.c`, `ddnet.h` | 1997, 40 | NAT (shared by the app and the Mac test) |
| `avf/net/app/ddnet-android.c` | 135 | JNI, logcat and file log, `android_res_nsend` |
| `avf/net/app/build-app-lib.sh` | 34 | Builds `libddnet.so` with the WSL NDK |
| `avf/net/test/*` | 890 | Mac end-to-end test (QEMU Linux guest, test server, test programs) |
| `avf/app/src/dev/darwindroid/app/NetBridge.java` | 182 | New file. Connect, reconnect, default network callback |
| `avf/app/src/dev/darwindroid/app/MainActivity.java` | +20 | `startNet()`, extra `net`, `netdebug`, `vmnet` |
| `avf/app/src/dev/darwindroid/app/VmRunner.java` | +2 | With `tap`, `raw.networkSupported = true` |
| `avf/app/stubs/…/VirtualMachineRawConfig.java` | +1 | `networkSupported` field (stub for compiling) |
| `avf/app/AndroidManifest.xml` | +3 | `INTERNET`, `ACCESS_NETWORK_STATE` |
| `avf/app/build.sh` | +14 | **One appended block.** Packages `libddnet.so` if present (below) |

The only change to `avf/app/build.sh` is one block appended after zipalign. No existing line was changed. If `$NET_LIBS` (default
`$AVF_WORK/net/arm64-v8a`) contains `libddnet.so`, it is packaged uncompressed and zipaligned again with 16 KiB alignment. If not, the APK is the same as before.
If `NET_LIBS` is given but the file is missing, the build stops. `avf/gpu/**`, `avf/metal/*` and `avf/kext/*` were not touched.

## 8. Build and deployment

**1. WSL (user builder).** Sync the avf tree to `/opt/darwindroid/avf` as usual, then run:

```sh
bash /opt/darwindroid/avf/net/app/build-app-lib.sh
# → "libddnet.so: N bytes, NEEDED: libandroid.so liblog.so libc.so …", last line /opt/darwindroid/net-out/arm64-v8a/libddnet.so
bash /opt/darwindroid/avf/net/guest/build-guest.sh
# → /opt/darwindroid/macOS-DroidVM/out/avf-net/guest/ddnetd
```

- Both use `-Werror`. `build-app-lib.sh` also checks that the SONAME and the three JNI functions are exported.
- `guest/` holds only one Mach-O. So with `--gpu-bundle …/guest`, its CDHash goes into the trust cache.

**2. WSL, deployment (VM stopped).** Add two values to the usual redeployment. If `EXTRA_STAGE` (audio, GPU) or `--gpu-bundle` is already in use, append
to it.

```sh
EXTRA_STAGE='python3 /opt/darwindroid/avf/net/guest/stage-ddnetd.py /opt/darwindroid/macOS-DroidVM/out/avf-net/guest/ddnetd macos-stage.img'
BOOT_ARGS='… --gpu-bundle /opt/darwindroid/macOS-DroidVM/out/avf-net/guest'
```

- Output: `ddnetd: /usr/local/libexec/ddnetd, LaunchDaemon /Library/LaunchDaemons/dev.darwindroid.ddnetd.plist (port 5300, log /var/log/ddnetd.log)`,
  then `/Library/Preferences/com.apple.SoftwareUpdate.plist: AutomaticCheckEnabled=false, …`, `/Library/Preferences/com.apple.commerce.plist: AutoUpdate=false, AutoUpdateRestartRequired=false`.
- Everything is owned by root. Executables are 755, the rest 644. The daemon is root, KeepAlive, `ProcessType Interactive`.
- A rebuild changes the CDHash. Then redo both steps.
- To leave automatic updates as they are, use `stage-ddnetd.py --keep-updates …`. To change the port, pass `--port N` and give the app `--es net N`.
- To remove it, use `EXTRA_STAGE='python3 /opt/darwindroid/avf/net/guest/stage-ddnetd.py --remove macos-stage.img'` (the update settings stay).
  Or run `launchctl bootout system/dev.darwindroid.ddnetd` on the guest console.

**3. Mac, APK.** Copy `/opt/darwindroid/net-out/arm64-v8a/libddnet.so` from WSL to `avf/out/net/arm64-v8a/`, then build.

```sh
NET_LIBS=avf/out/net/arm64-v8a avf/app/build.sh
# → "app: packaged libddnet.so from avf/out/net/arm64-v8a", "app: …/darwindroid.apk"
```

**4. Tablet.** Install and start the VM as usual. Networking is on by default for the macOS VM (port 5300). INTERNET is a normal permission, so
Android does not ask for it separately.

| extra | Default | Meaning |
|---|---|---|
| `net` | `5300` | vsock port. `0` turns it off. Sending another value while the VM is running reconnects with that value |
| `netdebug` | none | `1` makes the NAT log every TCP segment (slow; only for troubleshooting) |
| `vmnet` | none | `1` turns on `networkSupported` when the VM is created (AVF tap experiment, step 11). Read only when the VM is created |

## 9. Tablet test plan

Guest commands are typed into the console shell (root). They can also be sent with `--es console 'COMMAND\r'`. App-side lines are viewed with:

```sh
logcat -v time -s DarwinDroid:V DarwinDroidNet:V AndroidRuntime:E | grep -E 'net:|DarwinDroidNet'
run-as dev.darwindroid.app cat files/net.txt
```

The guest log is read with `cat /var/log/ddnetd.log`. Important guest lines also reach the app log as `guest: …`.

| # | What to do | Line that decides PASS | If it fails |
|---|---|---|---|
| 1 | Boot | Guest: `ddnetd 1 starting (27.2), port 5300`, `interface utunN`, `listening on vsock port 5300`, `app connected`, `utunN: 10.0.2.15 -> 10.0.2.2, dns 10.0.2.3, mtu 16384 (asked 16384); app: …`, `service 6F3C1C2A-… published in configd for utunN (tablet network: wifi)`, `primary service: 6F3C1C2A-… (this one); default route: utunN`. App: `net: connected to ddnetd; tablet network: wifi`, DarwinDroidNet `session: guest 10.0.2.15, gateway 10.0.2.2, dns 10.0.2.3, mtu 16384, dns via the system resolver` | No log: `launchctl print system/dev.darwindroid.ddnetd`, trust cache (`--gpu-bundle`). `connect(utun): … (root is needed)` means utun is blocked. If `vsock port 5300: … (trying again)` keeps repeating, AVFVsock. With `NOT this one` or `default route added through utunN`, record that line as is (it may still work) |
| 2 | `scutil --nwi` | The first line of the IPv4 list is `utunN`, `address : 10.0.2.15`, and at the end `Network interfaces: utunN` | Empty means the configd registration failed. See the `configd:` lines of step 1 |
| 3 | `scutil --dns; route -n get default` | `nameserver[0] : 10.0.2.3`(utunN), `gateway: 10.0.2.2`, `interface: utunN` | |
| 4 | `ping -c 3 10.0.2.2; ping -c 3 1.1.1.1` | Both `3 packets received`. The second takes less than 2 ms longer than the tablet's own ping | If only the second fails, the app's `icmp: no ping socket` line (only ping fails; continue) |
| 5 | `dscacheutil -q host -a name apple.com` | An `ip_address:` line appears. The app's 30-second statistics show `dns N queries (N answers, 0 failed)` | If `failed` grows in the app statistics, `android_res_nsend`. Keep `files/net.txt`, without `netdebug` |
| 6 | `curl -sS -o /dev/null -w '%{http_code} %{time_connect} %{speed_download}\n' https://www.apple.com/` | `200`, connect time similar to the tablet browser (around 0.1 s) | |
| 7 | Speed | `curl -sS -o /dev/null -w '%{speed_download}\n' 'https://speed.cloudflare.com/__down?bytes=200000000'`: 10 MB/s or more (`10000000`), or similar to the tablet's own speed test. `networkQuality -v`: shows Uplink/Downlink capacity and Responsiveness | If slow, look at the `fast retransmits` and `timeouts` values in the app statistics and `app slow` and `vsock refusals` in the guest statistics |
| 8 | Safari | apple.com and a news site open. 1080p video does not stall. No stutter while scrolling | |
| 9 | App Store | The front page (Today, app lists) opens. Download one free app (optional, only if the Apple Account accepts a sign-in from the VM) | If the front page says "Not Connected", record it together with the output of step 2 |
| 10 | Change the tablet network | Turn off the tablet's Wi-Fi (no cellular) → guest `tablet network down (none)`, `service withdrawn from configd (the tablet has no network): macOS sees no network`, `scutil --nwi` is empty. Turn Wi-Fi on → `tablet network up (wifi)`, `service … published`, step 6 works again within 5 seconds. With cellular, it only changes to `tablet network up (cellular)` | |
| 11 | Restart | `launchctl kickstart -k system/dev.darwindroid.ddnetd` → app `net: session ended`, within 2 seconds `net: connected …`, step 6 works again. App side: `am start -n dev.darwindroid.app/.MainActivity --es net 0` → guest `session ended after N s: …`, `--es net 5300` → reconnects | |
| 12 | Screen off | Start `curl -o /dev/null 'https://speed.cloudflare.com/__down?bytes=2000000000'` and turn the screen off for 2 minutes → when it is turned on, curl is still running or has finished. No `session ended` in the guest log in between | If turning the screen off drops the connection, record it together with whether the app was a foreground service at that time (existing wake lock setting) |
| 13 | Updates off | `defaults read /Library/Preferences/com.apple.SoftwareUpdate` shows `AutomaticDownload = 0;` and so on. During the first 10 minutes, `softwareupdated` stays below a few MB in `sudo nettop -P -L 1 -J bytes_in,bytes_out` | If a process downloads a lot, record its name and bytes (to fix the table in section 6) |
| 14 | Long run | 30 minutes of video. App 30-second statistics `… 0 timeouts …`, `dropped: … no space 0 …`, guest 60-second statistics `dropped: utun full 0` | |
| 15 | AVF tap experiment (optional, `linux=1`) | `am start -n dev.darwindroid.app/.MainActivity --es linux 1 --es vmnet 1` → the VM starts. In the Linux guest, `ls /sys/class/net` shows `eth0`. No `createTapInterface` or tethering exception in logcat | If the VM does not start or a SecurityException appears, record that line (the tap path is closed to sideloaded apps). Do not give `vmnet` to the macOS VM |

Only the tablet can show the following:
- Whether the kernel lets root open utun, whether configd accepts a `State:`-only service as primary, and whether configd sets the default route.
- What System Settings and the menu bar actually show, and whether App Store accepts a path of kind `other`.
- AVFVsock's real throughput and ENOBUFS frequency, and the latency when the guest vCPUs are busy (dragging windows, glass effect).
- `android_res_nsend` and the behavior with private DNS and over VPN, Doze and screen off.
- Whether a sideloaded app can create a VM with `networkSupported` (step 15).

## 10. Open-source check

- All new files are SPDX BSD-2-Clause-Patent (except `.md`). No code was imported, so the APK needs no added notices. The new block in `build.sh`
  adds no notices either.
- Apple material: only public SDK headers and framework names are used, for compiling and linking. The image gets only one binary of ours and three plists.
- The test scripts download public Alpine packages at run time. They are not put in the repository.
- The files and the report contain no personal paths, LAN addresses or task IDs. The only paths are the repository's WSL convention (`/opt/darwindroid/…`). The only addresses are
  10.0.2.0/24 inside the guest and a public test address (1.1.1.1).

## 11. Reading gp30 and the gp31 fixes (2026-12-07)

The gp30 results (tablet logs, not published) were read, and the problems were fixed. Again, testing was done on a Mac only. The fixed files are in this tree.

### 11.1 Verdict

- **The cause is the NAT's TCP retransmission timer, not vsock flow control.** The old NAT did not measure RTT and fixed the timer at 50 ms.
  When the link round trip went above 50 ms, the timer fired for every large flow. Each time it resent the whole unacknowledged window (up to 256 KiB), and during
  recovery it resent again every 10 ms. There was no congestion window either. The resent bytes filled the queue and made the round trip even longer. That is congestion collapse.
- **vsock was an amplifier, not the cause.** The app-side vsock sends at most 256 KiB ahead of the fwd_cnt the guest last reported
  (`host buf_alloc 262144, at most 262144 outstanding`: this means the limit was reached at some point). Behind this limit sat the old NAT's 2 MiB output
  queue. At 8 MB/s, 2 MiB is 260 ms. The old timer started counting when a segment was put in the queue. So the time spent waiting in the queue alone
  exceeded 50 ms. Nothing was dropped. The guest read what it received in time (at close, `received 915059645`, `guest fwd_cnt 915059069`,
  a 576-byte difference). The guest `ddnetd` also showed `utun full 0`, `app slow 0`, `vsock refusals 0`.
- **curl 17 s.** The 0.73 s connect time is the SYN-ACK waiting behind resent data of other flows **(assumed)**. The old NAT served flows waiting for their
  turn in LIFO order. The 16 s for the body is the same queue and runaway timer. Safari and App Store staying empty is taken to have the same cause **(assumed)**.
  Dozens of connections were in this state at the same time.
- **`proto` is not IPv6.** The guest `ddnetd` already drops IPv6 at utun (guest `not IPv4 0`). The old `proto` counted non-echo
  ICMP and IP protocols other than TCP/UDP/ICMP. The most common case is taken to be ICMP port unreachable sent by the guest: the answer to late UDP replies (QUIC, DNS)
  that arrive after the socket was already closed **(assumed)**. The new NAT counts `icmp`, `ipv6` and `proto` separately, and logs one line for each ICMP
  type and protocol number it sees for the first time.
- **N7 `down 0 B/s` is a URL problem.** `speed.cloudflare.com/__down?bytes=100000000` returns 403 (checked on a Mac; up to 50 MB it returns
  200). The new test uses 20 MB.
- **The fixed NAT**, in a Mac reproduction (link 8 MB/s, latency 5 ms): timeouts 161 → 0, fast retransmits 5128 → 0. Bytes sent for the same data:
  382.6 MB → 280.9 MB. Parallel download: 4.6 → 8.0 MB/s (the link limit). Echo p99 during a download: 141.8 → 66.0 ms. On an unthrottled
  link: 28/28 PASS.

### 11.2 What the counters mean

| gp30 line | Meaning | gp31 line |
|---|---|---|
| App `guest 1.3 MB in` | IP bytes the NAT received from the guest: the guest's uploads, the guest's ACKs, DNS queries, ping | `from guest 1.3 MB in N packets` |
| App `/ 864.8 MB out` | IP bytes the NAT sent to the guest. Downloads and bytes the NAT **sent again** are mixed, and the old line cannot separate them. In the Mac reproduction, the resent share was 36~75% | `to guest X MB in N packets (Y MB of it sent again)`. The real amount on the internet side is `sockets A MB in / B MB out` |
| App `(9607 / 62298 packets)` | Packet counts for the two directions above | Same line |
| App `timeouts` | Number of times the NAT's retransmission timer fired (counted per flow) | Same meaning. One line for each flow's first timeout |
| App `resets` | RSTs the NAT sent to the guest | `resets sent`. A reason line for each RST |
| App `probes` | Window probes the NAT sent while the guest window was 0 | `window probes` |
| App `proto` | 11.1 | `icmp`, `ipv6`, `proto` |
| AVFVsock `received 915059645 bytes` | Bytes the guest received from the app on that connection (including the 8-byte record headers). Same direction as the app's `out`. The 864.8 MB at 13:00:37 plus what was added until the kickstart (13:02:25) | Unchanged |
| AVFVsock `33164 credit requests and 2951 updates` | Each time the app uses half of the window, the driver requests a CREDIT_UPDATE in the guest domain. It goes out only when there is a new fwd_cnt | Unchanged |
| Guest `to app` / `from app` | Packets and MB the guest sent to / received from the app | Adds `in N reads; utun writes T ms in all, longest U us; … (ENOBUFS N)` |

The direction is download. How much of the 864.8 MB was real download is shown by the `sent again` and `open:` lines of gp31 and by `nettop`.

### 11.3 Reading the timeouts

In the app's 30-second statistics, timeouts jumped when large transfers started. At 12:56:37: 3.0 MB, 0 timeouts. At 12:57:07: 11.5 MB, 113.
At 12:57:37, 205 MB had gone in 30 seconds, and the count was 613. Over 4.5 minutes: 1454 on 124 connections. This is the shape of a loaded round trip
exceeding a fixed timer.

Three things made the round trip exceed 50 ms:
1. The old NAT's own 2 MiB output queue (11.1).
2. vsock credit. After sending 256 KiB, the app waits for the guest's CREDIT_UPDATE. The driver requests it at intervals that start at 25 µs and double up to
   `avf-vsock-idle-ms`.
3. Guest-side delay. macOS delays ACKs by up to 100 ms **(assumed)**. When the vCPUs are busy with display work, even more.

The same shape was reproduced on a Mac. A test-only switch in the guest `ddnetd` throttled the link to 8 MB/s and added latency (`-R 8 -L 5`, `-L 40`).
The old NAT produced thousands of timeouts and fast retransmits and resent bytes. The new NAT produced none (11.6).

### 11.4 What was fixed

**NAT(`avf/net/app/ddnet.c`).**
- RTT is measured (RFC 6298: srtt, rttvar, Karn). RTO = srtt + 4·rttvar, 150 ms~4 s, initial value 300 ms.
- The timer starts after a segment is actually written to vsock. While the segment sits in the NAT queue, the timer is deferred.
- A congestion window (Reno) was added. On a timeout, cwnd drops to one segment and ssthresh to half of the bytes in flight. Only cwnd's worth is resent, not the
  whole window. On a fast retransmit, cwnd drops to ssthresh. After that, slow start and congestion avoidance grow it.
- The data queue toward the guest was cut to 256 KiB (`OUT_DATA_LIMIT`; before, the whole 2 MiB buffer). Flows take turns sending 64 KiB each
  (FIFO, round robin). Short requests and SYN-ACKs no longer wait long behind large downloads.
- Duplicate ACKs that arrive while the guest window is 0 are not counted toward fast retransmit. Answers to window probes caused false retransmits.
- Resend interval during recovery: fixed 10 ms → rtt + 2·rttvar (at least 20 ms). Window probe start: based on rtt (at least 50 ms).
- Logging was added. At most 30 lines per statistics period; beyond that, `N connection lines not logged` is appended to the statistics line.
  - A flow's first timeout, and when the same segment is resent more than three times: `tcp A:P (guest port G): timeout N after M ms, B bytes in flight, guest window W, rtt R ms (var V), Q KB queued to the guest`
  - At close (flows with 1 MB or more, or with retransmits): `tcp A:P (guest port G) closed after T s: X MB down, Y MB up, Z MB sent again (N timeouts, M fast), rtt R ms (min to max)`
  - A reason for each RST: `RST to the guest: too many connections`, `connect: …`, `the remote end: …`, `no such connection (a late segment: …)`, etc.
  - Once for each kind seen for the first time: `guest ICMP type T code C to … dropped …`, `guest IP protocol N to … dropped …`
- New statistics line format: `tcp N open (… opened, … refused, … resets sent; … timeouts, … fast retransmits, … window probes, … out of order from the guest; rtt R ms on average, M at most), udp …, dns …, icmp …, to guest X MB in N packets (Y MB of it sent again), from guest …, sockets A MB in / B MB out, dropped: icmp, ipv6, proto, bad, addr, frag, no space, limit, too big`
- Test service: TCP 8080 on the gateway 10.0.2.2 (`UN_TEST_PORT`). `GET /down?bytes=N` returns N zero bytes (up to 4 GiB).
  `POST /up` answers with one line giving the bytes received and the time (`received N of N bytes in T ms (R MB/s)`). Other requests get one line. Without the internet,
  it measures only the link (NAT, vsock, guest). It runs on an ephemeral 127.0.0.1 port inside the app and cannot be reached from outside. Gateway ports other
  than 8080 get RST as before.
- `UN_STATS`: when the guest asks, the NAT sends its statistics and the 8 open connections with the most downloaded bytes (`open: …`) to the guest log.

**Guest (`avf/net/guest/ddnetd.c`, `ddnetd 2`).**
- On `SIGUSR1`, it writes its own statistics and sends `UN_STATS` to the app. The app's answer is logged in `/var/log/ddnetd.log` as `app: …`.
- The statistics line gained the vsock read count, the utun write time (total, maximum) and ENOBUFS. The first utun write error is logged as a line.
- The thread QoS was raised to user-interactive.
- Test-only `-R MBPS` (limits the rate of receiving from the app) and `-L MS` (delays received records) were added. They are used only to imitate a slow link on a Mac.
  The LaunchDaemon does not use them.

**Tests.**
- `avf/net/guest/ddnet-test.sh`: guest console test (11.5). `stage-ddnetd.py` installs it as `/usr/local/bin/ddnet-test` (755).
- The Mac test gained `mixed` (200 echoes and 50 connections while two downloads run) and `local` (20 MB download and upload through the test service).
  `DDARGS='-R 8 -L 5'` passes arguments to ddnetd.

**App.**
- `NetBridge.java`: reconnects every second for the first 3 minutes (before: 1 minute). In gp30, ddnetd came up about 2 minutes after boot. One line.
- `test_service` field in `ddnet.h`, turned on by `ddnet-android.c`, version `ddnet 2 (android)`.
- `avf/app/build.sh`, `avf/gpu/**`, `avf/metal/*` and `avf/kext/*` were not touched.

### 11.5 Guest console test `ddnet-test`

```sh
sudo ddnet-test            # all 20: local, net, stats
sudo ddnet-test local      # link only: the app's test service 10.0.2.2:8080
sudo ddnet-test net 20     # internet: 20 short HTTPS fetches, 20 MB download and upload
sudo ddnet-test stats      # ddnetd and app statistics, open connections, AVFVsock counters
```

Lines starting with `=` are results.
- `local`: `= local down, 1 stream: HTTP 200, 20.0 MB in T s = R MB/s`, `= local down, 4 streams: …`, `= local up: …`,
  `= local short fetches: 20 fetches, total min / median / max s (min / median / max), 0 not 200 or 204`.
- `net`: one line per fetch, `HTTP 200  dns  tcp  tls  first  total  B  URL` (seconds, from the start). It rotates through four URLs:
  `www.apple.com/library/test/success.html`, `www.google.com/generate_204`, `www.cloudflare.com/cdn-cgi/trace`,
  `captive.apple.com/hotspot-detect.html`. Then `= short HTTPS fetches: …`, `= internet down: …`, `= internet up: …`
  (`speed.cloudflare.com`, 20 MB).
- `stats`: the `ddnetd: to app …`, `app: tcp N open (…)` and `app: open: …` lines, and `Statistics` and `Connections` from `ioreg -r -c AVFVsock`.

On a Mac, `net 4` gave a short-HTTPS median of 0.020 s, download 13.1 MB/s and upload 16.5 MB/s (the Mac's line, for reference).
`local` was checked on a Mac by calling the same test service directly with curl (20 MB download, 20 MB upload with and without `Expect: 100-continue`).

### 11.6 Mac test results

Slow link (guest `ddnetd -R 8 -L 5`: app→guest 8 MB/s, latency 5 ms). The old NAT is gp30's `app/` as is; the guest side is the same.

| | Old NAT (gp30) | New NAT |
|---|---|---|
| par 8 × 16 MB | 4.6 MB/s | **8.0 MB/s** |
| mixed-get 2 × 64 MB | 3.9 + 3.9 MB/s | 4.0 + 4.0 MB/s |
| mixed-echo p50 / p99 / max | 65.8 / 141.8 / 164.5 ms | 65.8 / **66.0 / 66.1** ms |
| mixed-many 50 | 86.4 ms each | 85.4 ms each |
| Timeouts / fast retransmits | 161 / 5128 | **0 / 0** |
| Bytes sent to the guest | 382.6 MB | **280.9 MB** (280.1 MB received from sockets + headers) |
| RSTs sent to the guest | 113 | 0 |
| Flow rtt | (not measured) | average 47 ms, maximum 75 ms |

`-R 8 -L 40` (measured earlier): old NAT 4.2 MB/s, 220 timeouts, 6275 fast retransmits, 351.2 MB sent for 200 MB. New NAT 7.9 MB/s, 0, 0,
250.2 MB (sockets 249.4 MB).

The echo p50 of 66 ms during downloads is the link queue: the time to drain the windows of two flows, 256 KiB each = 512 KiB, at 8 MB/s. On the tablet the internet
line is usually the bottleneck, so this queue forms there instead **(assumed)**.

Unthrottled link: **28/28 PASS**. Download 482 MB/s, upload 537 MB/s, parallel 586 MB/s, echo p50 106 µs, p99 129 µs, mixed-echo p99 436 µs,
local-down 400 MB/s, local-up 526 MB/s, 0 timeouts, 0 bytes resent.

2% packet loss in each direction (`DROP=50`): **28/28 PASS**. Of 408.7 MB sent, 10.0 MB was resent (2.4%, matching the drop rate), 239 timeouts, 556 fast
retransmits. The slowest is `slow` (4 KiB receive buffer, 8 MB) at 17.1 s, because every loss waits for the 150 ms RTO floor.

### 11.7 Build and deployment (gp31)

Same as section 8. Only the differences are listed.
- If the WSL tree is still at gp30, bring it in line with this tree (including the new file `avf/net/guest/ddnet-test.sh`). A lost execute bit
  does not matter, because `stage-ddnetd.py` installs it as 755.
- Rerun `build-app-lib.sh` and `build-guest.sh`. The CDHash of `ddnetd` changes, so pass `--gpu-bundle …/guest` again too.
  `ddnet-test` is a shell script, so it needs no trust cache.
- `stage-ddnetd.py` looks for `ddnet-test.sh` in the same folder. `; test: /usr/local/bin/ddnet-test` is appended to the end of its output.
  `--remove` removes it too.
- APK: `NET_LIBS=… avf/app/build.sh` with the new `libddnet.so`. `NetBridge.java` changed too.
- Check: app log `guest: … app: ddnet 2 (android)`, guest log `ddnetd 2 starting`, app `session: … test service on the gateway's port 8080`.

### 11.8 What to check in gp31

| # | What to do | What to look at |
|---|---|---|
| 1 | Boot, wait 1 minute | The check lines from 11.7. App `net: connected to ddnetd` within 2 seconds after guest `listening on vsock port 5300` |
| 2 | `sudo ddnet-test local` | `local down` with 1 and 4 streams, `local up`. These are the values of the link itself. If they are far below vsockbench (guest→app 184 MiB/s), look at `rtt` and `utun writes` in `stats`. The median of `local short fetches` |
| 3 | `sudo ddnet-test net` | `tcp`, `tls`, `total` of the 20 short HTTPS fetches. Fine if similar to the tablet browser (Mac 0.02 s). Compare `internet down`/`up` with the tablet's own speed test |
| 4 | `sudo ddnet-test stats` | `timeouts`, `fast retransmits`, `rtt R ms on average, M at most`, `(Y MB of it sent again)` in `app: tcp …`. Criteria: resent bytes below 1% of `to guest`, and timeouts do not grow while idle |
| 5 | Safari apple.com, a news site, App Store front page | Whether they open. Then `ddnet-test stats` again. The `timeout N after …`, `RST to the guest: …`, `guest ICMP type …`, `guest IP protocol …` lines in the app log |
| 6 | `sudo nettop -P -L 1 -x -J bytes_in,bytes_out` | Names of processes with many bytes (fix the table in section 6). Match them against the `open:` lines of `stats` |
| 7 | Record | The whole `ddnet-test all` output, `files/net.txt`, `/var/log/ddnetd.log` |

### 11.9 Remaining issues

- **Window of 256 KiB per flow (`DOWN_CAP`).** When the guest has not acknowledged 256 KiB of a flow, the NAT stops reading that flow's socket. So one flow is
  capped at 256 KiB / (NAT↔guest rtt). At an rtt of 46 ms that is 5.5 MB/s. Whether to raise it will be decided from the `rtt` values of gp31.
- **2 minutes after boot.** In gp30, ddnetd came up about 2 minutes after boot. The cause (launchd order, other daemons) was not examined. The app-side fix
  only removes the extra delay of up to 5 seconds after that.
- **Queue delay when the link is the bottleneck.** During a download, short requests wait for the sum of windows / link speed (the 66 ms in 11.6). It does not occur
  when the internet line is the bottleneck **(assumed)**.
- How much of the 864.8 MB was real download versus resent, and what the 264 `proto` packets were, will be checked with the new lines in gp31.

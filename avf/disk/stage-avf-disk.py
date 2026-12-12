#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-FileCopyrightText: 2026 UniXNU contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Put settings into the Data volume of the AVF macOS disk (make-avf-disk.py's macos.img), in place. Run on the WSL host as the build
user (sudo: losetup, mount with WS/sources/linux-apfs-rw/apfs.ko):

    stage-avf-disk.py [--console-shell] [--setup-done] [--disable-job LABEL]... [--enable-job LABEL]... [--gpu-bundle BUNDLE]...
                      [--default D:KEY=VALUE]... [--timezone ZONE]
                      [--user NAME:PASSWORD [--auto-login] [--wallpaper PICTURE]] IMAGE

IMAGE is a macos.img with its disk.json beside it (the partition's place and the volumes' indexes). Each option replaces what an
earlier run of the same option wrote.

--console-shell: /Library/LaunchDaemons/com.avf.console-shell.plist, a root shell on the console. The VM has no network (no SSH);
  the kernel's console is the 16550 (serial=3: output, and input polled every 16 ms into the console tty), which `vm run --console-in`
  feeds from a pipe (avf/vm/run.sh shell). The job runs zsh under script(1): a pseudo-terminal whose session the shell leads, so
  Ctrl-C reaches a running command (a launchd job has no controlling terminal, and /dev/console does not become one by opening it),
  and line editing works. launchd starts it again when it exits.
--setup-done: /var/db/.AppleSetupDone (no Setup Assistant), as macOS-DroidVM's stage-gpu-plugin.py --setup-done, with its managed
  SkipSetupItems (a user's first login skips Setup Assistant's per-user panes) and the keyboard type of AVFInput's keyboard (virtio
  vendor 0x1af4, product 0x1052: ANSI), which Keyboard Setup Assistant would otherwise ask the user to identify, and diskarbitrationd's
  DADisableUnreadableNotification (the FAT boot disk is not readable to macOS and DA said so at every login), and powerd's sleep
  timers at 0 on AC and on battery (never: display sleep turned DroidVMDisplay off about two minutes after a shell-only boot and locked the screen, whose
  Aerial video then kept WindowServer and VTDecoderXPCService busy; the image's system sleep timer was 1 minute), and for the account
  of uid 501 the screen saver's idle time at 0 (never; its ByHost preferences, as defaults -currentHost writes them).
--disable-job: LABEL into launchd's overrides (/var/db/com.apple.xpc.launchd/disabled.plist), as stage-gpu-plugin.py --disable-job.
--enable-job: LABEL as enabled (false) in the same overrides, as stage-gpu-plugin.py --enable-job: a daemon the base disk's seed
  turned off. A label given to both options ends up enabled.
--timezone: /etc/localtime to ZONE (such as Asia/Seoul), as `systemsetup -settimezone` writes it: /var/db/timezone/zoneinfo/ZONE
  (macOS links that directory at boot; ZONE is checked in the asset or the System volume's /usr/share/zoneinfo.default; a link
  straight into zoneinfo.default is replaced by America/Los_Angeles at the first boot, gp47). The image's own is
  America/Los_Angeles, and the VM has no location for automatic time zone; the clock (UTC from the RTC) is right either way.
--gpu-bundle: a Metal plugin bundle (avf/metal/build.sh) into /Library/GPUBundles, the first directory IOGPU looks in for
  <MetalPluginName>.bundle; root-owned. Its Mach-O files must be in the boot's trust cache too (make-avf-boot.py --gpu-bundle).
--default: KEY in /Library/Preferences/D.plist, the any-user preferences of domain D (.GlobalPreferences: every application), merged
  into what is there. VALUE true/false is a boolean, digits an integer, anything else a string. ~D is domain D of the --user account
  (its ~/Library/Preferences), ~root/D the one of root. ~com.apple.universalaccess:reduceTransparency=false undoes an old
  workaround: =true once kept QuartzCore's CPU renderer off backdrop (blur) layers, on which it asserted, but AVFSoftMetal's
  CoreAnimation option 11 avoids that assert now, and Reduce Transparency gives an opaque grey menu bar (SkyLight's CoreUI
  backstop) where a MacBook's is clear. A value staged once stays in the image. ~com.apple.WindowManager:StandardHideWidgets=true
  and StageManagerHideWidgets=true hide the desktop's widgets (Desktop & Dock, Show Widgets; WindowManager.framework's keys), whose
  People widget never rendered in the VM (a gray placeholder: its sandbox could not read its database).
--user: a local administrator account NAME (uid 501, primary group staff) with PASSWORD, as System Settings makes one: its record in
  /var/db/dslocal (ShadowHashData SALTED-SHA512-PBKDF2), a member of admin, an empty /Users/NAME with .skipbuddy (the first login
  skips MiniBuddy, the new account's Setup Assistant, which upstream saw never finish with every pane skipped, so that the workspace
  never started), and the per-user Setup Assistant marked as seen. The disk has no account of its own (Setup Assistant never ran: --setup-done).
--auto-login: log NAME in at startup (loginwindow's autoLoginUser and /etc/kcpassword), for the GUI before there is any input.
--wallpaper: PICTURE (a file on the disk, such as '/System/Library/Desktop Pictures/Mac Blue.heic') as NAME's desktop on every display
  and space: WallpaperAgent's store, as System Settings writes it for a still picture. The factory choice ("default": dynamic, then
  Aerial) turned the CPU-composited desktop white once WallpaperAgent switched from its first still.
"""
import argparse
import contextlib
import hashlib
import json
import os
import plistlib
import subprocess
import tempfile
import urllib.parse
import uuid
from datetime import datetime, timezone
from pathlib import Path, PurePosixPath

CONSOLE_JOB = 'Library/LaunchDaemons/com.avf.console-shell.plist'
SETUP_DONE = 'private/var/db/.AppleSetupDone'
SETUP_SKIP = 'Library/Managed Preferences/com.apple.SetupAssistant.managed.plist'
# stage-gpu-plugin.py's SETUP_SKIP_ITEMS (macOS-DroidVM 524d27b).
SETUP_SKIP_ITEMS = ['Accessibility', 'AdditionalPrivacySettings', 'Appearance', 'AppleID', 'AppStore', 'Biometric', 'Diagnostics',
                    'DisplayTone', 'EnableLockdownMode', 'FileVault', 'iCloudDiagnostics', 'iCloudStorage', 'Intelligence', 'Location',
                    'OSShowcase', 'Privacy', 'Restore', 'Safety', 'ScreenTime', 'Siri', 'SoftwareUpdate', 'TermsOfAddress', 'TextSize',
                    'TOS', 'TouchIDPrompt', 'UnlockWithWatch', 'Wallpaper', 'Welcome']
KEYBOARD_TYPE = 'Library/Preferences/com.apple.keyboardtype.plist'
KEYBOARD_TYPES = {'4178-6900-0': 40}   # "product-vendor-0": AVFInput's keyboard is ANSI (type 40)
# diskarbitrationd's own preferences (SCPreferences, DiskArbitration's DASupport.m DAPreferenceListRefresh): the boot disk is FAT with
# no partition table and its probe fails, so after login DA said "The disk you attached was not readable" (DAStage.c, _DAUnitIsUnreadable).
DA_PREFS = 'Library/Preferences/SystemConfiguration/com.apple.DiskArbitration.diskarbitrationd.plist'
# powerd's settings (pmset -a displaysleep 0 sleep 0 disksleep 0 writes them here). Both profiles: AVFBattery reports the tablet's
# battery, so an unplugged tablet puts macOS on Battery Power, whose image defaults (display 2 min, system 1 min) locked the screen.
POWER_PREFS = 'Library/Preferences/com.apple.PowerManagement.plist'
NO_SLEEP = {'Display Sleep Timer': 0, 'System Sleep Timer': 0, 'Disk Sleep Timer': 0}
# The screen saver's per-host preferences; the host is the IOPlatformUUID, which XNU derives from the ADT's unique-chip-id
# (make-avf-adt.py's default 47554e5941480001; ioreg -rd1 -c IOPlatformExpertDevice).
PLATFORM_UUID = '66100739-F40C-579A-BF62-00C3F65A3177'
SCREENSAVER_HOST = f'Library/Preferences/ByHost/com.apple.screensaver.{PLATFORM_UUID}.plist'
LAUNCHD_DISABLED = 'private/var/db/com.apple.xpc.launchd/disabled.plist'
LOCALTIME = 'private/etc/localtime'
GPU_BUNDLES = 'Library/GPUBundles'
PREFERENCES = 'Library/Preferences'
DSLOCAL = 'private/var/db/dslocal/nodes/Default'
KCPASSWORD = 'private/etc/kcpassword'
KCPASSWORD_KEY = bytes([0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F])   # loginwindow's obfuscation of /etc/kcpassword
USER_UID, STAFF_GID = 501, 20
# The per-user Setup Assistant's panes, marked as seen (its com.apple.SetupAssistant domain) so the first login goes to the desktop.
SETUP_SEEN = ['DidSeeAccessibility', 'DidSeeActivationLock', 'DidSeeAppearanceSetup', 'DidSeeApplePaySetup', 'DidSeeAvatarSetup',
              'DidSeeCloudSetup', 'DidSeeIntelligence', 'DidSeePrivacy', 'DidSeeScreenTime', 'DidSeeSiriSetup', 'DidSeeSyncSetup',
              'DidSeeSyncSetup2', 'DidSeeTouchIDSetup', 'DidSeeTrueTone', 'DidSeeiCloudLoginForStorageServices', 'DidSeeTermsOfAddress',
              'DidSeeWallpaperSetup', 'SkipFirstLoginOptimization']
# WallpaperAgent's store of the user's choices (its keys are WallpaperAgent's strings; the layout is what macOS 27.2 wrote in the VM).
WALLPAPER_STORE = 'Library/Application Support/com.apple.wallpaper/Store/Index.plist'
WALLPAPER_IMAGE = 'com.apple.wallpaper.choice.image'   # the provider of a still picture
BANNER = 'echo; echo "[avf] console shell: macOS $(/usr/bin/sw_vers -productVersion) ($(/usr/bin/sw_vers -buildVersion)), $(/bin/date)"'


def sudo(*command, **options):
    return subprocess.run(['sudo', *map(str, command)], check=True, **options)


def put(path, data, mode='644'):
    sudo('mkdir', '-p', path.parent)
    sudo('tee', path, input=data, stdout=subprocess.DEVNULL)
    sudo('chown', '0:0', path)
    sudo('chmod', mode, path)


def console_job():
    return plistlib.dumps({
        'Label': 'com.avf.console-shell',
        'ProgramArguments': ['/bin/sh', '-c', BANNER + '; exec /usr/bin/script -q /dev/null /bin/zsh -il'],
        'RunAtLoad': True,
        'KeepAlive': True,
        'ThrottleInterval': 5,
        'StandardInPath': '/dev/console',
        'StandardOutPath': '/dev/console',
        'StandardErrorPath': '/dev/console',
        'UserName': 'root',
        'EnvironmentVariables': {'HOME': '/var/root', 'USER': 'root', 'LOGNAME': 'root', 'SHELL': '/bin/zsh', 'TERM': 'vt100',
                                 'PATH': '/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin'},
    }, fmt=plistlib.FMT_XML)


def preference(text):
    domain, sep, rest = text.partition(':')
    key, eq, value = rest.partition('=')
    if not (sep and eq and domain and key):
        raise argparse.ArgumentTypeError(f'{text}: not DOMAIN:KEY=VALUE')
    parsed = {'true': True, 'false': False}.get(value.lower(), int(value) if value.lstrip('-').isdigit() else value)
    return domain, key, parsed


def account(text):
    name, sep, password = text.partition(':')
    if not (sep and name.isalnum() and name[0].isalpha() and name.islower() and password):
        raise argparse.ArgumentTypeError(f'{text}: not NAME:PASSWORD (NAME lower-case letters and digits)')
    return name, password


def picture(text):
    path = PurePosixPath(text)
    if not path.is_absolute():
        raise argparse.ArgumentTypeError(f'{text}: not an absolute path (as the VM sees it)')
    return path


def zone_name(text):
    parts = text.split('/')
    if not all(part and all(c.isalnum() or c in '_+-' for c in part) and part not in ('.', '..') for part in parts):
        raise argparse.ArgumentTypeError(f'{text}: not a time zone name (Area/City)')
    return text


def stage_timezone(mount, loop, layout, place, zone):
    """/etc/localtime to ZONE, written as `systemsetup -settimezone` writes it; returns what it now says.

    The link always goes through /var/db/timezone/zoneinfo, which macOS makes at every boot (to the time zone asset, or to the
    System volume's /usr/share/zoneinfo.default when there is none). gp47: a link straight to /usr/share/zoneinfo.default/ZONE was
    replaced at the first boot (UpdateSettingsTool's UpdateTimeZone) by America/Los_Angeles; the systemsetup form stayed (gp47t)."""
    asset = mount / 'private/var/db/timezone/zoneinfo'
    link = subprocess.run(['sudo', 'readlink', str(asset)], capture_output=True, text=True).stdout.strip()
    resolved = (mount / 'private' / link.lstrip('/')) if link.startswith('/var/') else (asset.parent / link) if link else None
    if resolved is None or not exists(resolved / zone):
        with system_volume(loop, layout, place) as system:
            if not exists(system / 'usr/share/zoneinfo.default' / zone):
                raise SystemExit(f'{zone}: not a time zone on the disk')
    target = f'/var/db/timezone/zoneinfo/{zone}'
    before = subprocess.run(['sudo', 'readlink', str(mount / LOCALTIME)], capture_output=True, text=True).stdout.strip()
    sudo('ln', '-sfn', target, mount / LOCALTIME)
    return f'/{LOCALTIME} -> {target} (was {before or "missing"})'


def read(path):
    data = subprocess.run(['sudo', 'cat', str(path)], capture_output=True).stdout
    return plistlib.loads(data) if data else None


def exists(path):
    return subprocess.run(['sudo', 'test', '-e', str(path)]).returncode == 0


@contextlib.contextmanager
def system_volume(loop, layout, place):
    """The System volume, mounted read-only in a directory of its own in place."""
    with tempfile.TemporaryDirectory(prefix='system-', dir=str(place)) as system:
        sudo('mount', '-t', 'apfs', '-o', f'ro,vol={layout["system"]["index"]}', loop, system)
        try:
            yield Path(system)
        finally:
            sudo('umount', system)


def os_version(system):
    """ProductVersion and ProductBuildVersion of the System volume."""
    version = read(system / 'System/Library/CoreServices/SystemVersion.plist')
    return version['ProductVersion'], version['ProductBuildVersion']


def setup_assistant_state(version, build):
    """Setup Assistant's record of what it showed for this OS: without it, it runs again after login ("How Do You Connect?")."""
    return {**{key: True for key in SETUP_SEEN}, 'LastSeenCloudProductVersion': version, 'LastSeenBuddyBuildVersion': build,
            'LastSeenDiagnosticsProductVersion': version, 'LastSeenSiriProductVersion': version,
            'LastPreLoginTasksPerformedVersion': version, 'LastPreLoginTasksPerformedBuild': build}


def add_user(mount, name, password, version, build):
    """The account's directory record, admin membership, home and Setup Assistant state."""
    users = mount / DSLOCAL / 'users'
    record = users / f'{name}.plist'
    existing = read(record)
    generated = existing['generateduid'][0] if existing else str(uuid.uuid4()).upper()
    salt = os.urandom(32)
    iterations = 45000
    entropy = hashlib.pbkdf2_hmac('sha512', password.encode(), salt, iterations, 128)
    shadow = plistlib.dumps({'SALTED-SHA512-PBKDF2': {'entropy': entropy, 'iterations': iterations, 'salt': salt}},
                            fmt=plistlib.FMT_BINARY)
    put(record, plistlib.dumps({
        'name': [name], 'realname': [name], 'uid': [str(USER_UID)], 'gid': [str(STAFF_GID)], 'home': [f'/Users/{name}'],
        'shell': ['/bin/zsh'], 'generateduid': [generated], 'passwd': ['********'],
        'authentication_authority': [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>'], 'ShadowHashData': [shadow],
    }, fmt=plistlib.FMT_BINARY), mode='600')
    admin_path = mount / DSLOCAL / 'groups/admin.plist'
    admin = read(admin_path)
    if name not in admin.get('users', []):
        admin['users'] = admin.get('users', []) + [name]
    if generated not in admin.get('groupmembers', []):
        admin['groupmembers'] = admin.get('groupmembers', []) + [generated]
    put(admin_path, plistlib.dumps(admin, fmt=plistlib.FMT_BINARY), mode='600')
    home = mount / 'Users' / name
    for folder in ('', 'Desktop', 'Documents', 'Downloads', 'Library', 'Library/Preferences', 'Movies', 'Music', 'Pictures', 'Public'):
        sudo('mkdir', '-p', home / folder)
    put(home / '.skipbuddy', b'')
    setup = home / 'Library/Preferences/com.apple.SetupAssistant.plist'
    put(setup, plistlib.dumps(setup_assistant_state(version, build), fmt=plistlib.FMT_BINARY))
    system_setup = mount / PREFERENCES / 'com.apple.SetupAssistant.plist'   # the pre-login tasks' record is the system's
    values = read(system_setup) or {}
    values.update({'LastPreLoginTasksPerformedVersion': version, 'LastPreLoginTasksPerformedBuild': build})
    put(system_setup, plistlib.dumps(values, fmt=plistlib.FMT_BINARY))
    sudo('chown', '-R', f'{USER_UID}:{STAFF_GID}', home)
    sudo('chmod', '755', home)
    sudo('chmod', '700', home / 'Desktop', home / 'Documents', home / 'Downloads', home / 'Library', home / 'Movies',
         home / 'Music', home / 'Pictures')
    return generated


def auto_login(mount, name, password):
    plain = password.encode() + b'\0'
    plain += b'\0' * (-len(plain) % 12)
    put(mount / KCPASSWORD, bytes(b ^ KCPASSWORD_KEY[i % len(KCPASSWORD_KEY)] for i, b in enumerate(plain)), mode='600')
    path = mount / PREFERENCES / 'com.apple.loginwindow.plist'
    values = read(path) or {}
    values.update({'autoLoginUser': name, 'autoLoginUserUID': USER_UID})
    # loginwindow had set autoLoginUserScreenLocked (seen 2026-12-06 after a session ended): the user is logged in at startup, but
    # behind the lock screen, which wants the password.
    values.pop('autoLoginUserScreenLocked', None)
    put(path, plistlib.dumps(values, fmt=plistlib.FMT_BINARY))


def wallpaper_index(picture, now=None):
    """WallpaperAgent's Index.plist with the still PICTURE on every display and space: the factory store's shape (AllSpacesAndDisplays
    and SystemDefault linked to one entry, no per-display or per-space entries), with the choice System Settings writes for a picture
    instead of the factory's "default" provider. Linked presumably makes it the Idle (screen saver) wallpaper too; that is off."""
    # plistlib writes a naive datetime as UTC; an aware one fails on the Python of older hosts (before 3.13's aware_datetime).
    now = (now or datetime.now(timezone.utc)).astimezone(timezone.utc).replace(tzinfo=None, microsecond=0)
    # The picture's URL as Swift's URL encodes itself ({"relative": "file:///System/Library/Desktop%20Pictures/..."}); quote, not
    # PurePath.as_uri, which Python 3.14 deprecates.
    url = 'file://' + urllib.parse.quote(str(picture))
    configuration = plistlib.dumps({'type': 'systemDesktopPicture', 'url': {'relative': url}}, fmt=plistlib.FMT_BINARY)
    entry = {'Content': {'Choices': [{'Configuration': configuration, 'Files': [], 'Provider': WALLPAPER_IMAGE}],
                         'EncodedOptionValues': '$null', 'Shuffle': '$null'},
             'LastSet': now, 'LastUse': now}
    return plistlib.dumps({'AllSpacesAndDisplays': {'Type': 'linked', 'Linked': entry}, 'Displays': {}, 'Spaces': {},
                           'SystemDefault': {'Type': 'linked', 'Linked': entry}}, fmt=plistlib.FMT_BINARY)


def stage_wallpaper(mount, name, picture):
    home = mount / 'Users' / name
    path = home / WALLPAPER_STORE
    store = path.parent
    put(path, wallpaper_index(picture))   # 644, as WallpaperAgent writes it
    # put() made the folders as root; WallpaperAgent (the user) replaces the file in Store. Modes as macOS makes them.
    sudo('chown', f'{USER_UID}:{STAFF_GID}', store.parent.parent, store.parent, store, path)
    sudo('chmod', '700', store.parent.parent)
    sudo('chmod', '755', store.parent, store)
    return '/' + str(path.relative_to(mount))


def no_screen_saver(mount):
    """idleTime 0 in the screen saver's ByHost preferences of the uid 501 account(s) on the volume."""
    homes = []
    for name in subprocess.run(['sudo', 'ls', str(mount / 'Users')], capture_output=True, text=True).stdout.split():
        home = mount / 'Users' / name
        if subprocess.run(['sudo', 'stat', '-c', '%u', str(home)], capture_output=True, text=True).stdout.strip() == str(USER_UID):
            path = home / SCREENSAVER_HOST
            put(path, plistlib.dumps({'idleTime': 0}, fmt=plistlib.FMT_BINARY), mode='600')
            sudo('chown', f'{USER_UID}:{STAFF_GID}', path.parent, path)
            homes.append('/' + str(path.relative_to(mount)))
    return homes


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--console-shell', action='store_true')
    parser.add_argument('--setup-done', action='store_true')
    parser.add_argument('--disable-job', metavar='LABEL', action='append', default=[])
    parser.add_argument('--enable-job', metavar='LABEL', action='append', default=[])
    parser.add_argument('--gpu-bundle', metavar='BUNDLE', type=Path, action='append', default=[])
    parser.add_argument('--default', metavar='D:KEY=VALUE', type=preference, action='append', default=[])
    parser.add_argument('--user', metavar='NAME:PASSWORD', type=account)
    parser.add_argument('--auto-login', action='store_true')
    parser.add_argument('--wallpaper', metavar='PICTURE', type=picture)
    parser.add_argument('--timezone', metavar='ZONE', type=zone_name)
    parser.add_argument('image', type=Path)
    args = parser.parse_args()
    if args.auto_login and not args.user:
        parser.error('--auto-login needs --user')
    if args.wallpaper and not args.user:
        parser.error('--wallpaper needs --user')
    ws = Path(os.environ.get('WS', '/opt/darwindroid/macOS-DroidVM'))
    image = args.image.resolve()
    layout = json.loads((image.parent / 'disk.json').read_text())
    partition = layout['partition']

    if subprocess.run(['grep', '-q', '^apfs ', '/proc/modules']).returncode:
        sudo('insmod', ws / 'sources/linux-apfs-rw/apfs.ko')
    loop = subprocess.check_output(['sudo', 'losetup', '--find', '--show', '--offset', str(partition['offset']), '--sizelimit',
                                    str(partition['bytes']), str(image)], text=True).strip()
    try:
        with tempfile.TemporaryDirectory(prefix='stage-', dir=str(image.parent)) as scratch:
            mount = Path(scratch)
            sudo('mount', '-t', 'apfs', '-o', f'readwrite,vol={layout["data"]["index"]}', loop, mount)
            try:
                if args.console_shell:
                    put(mount / CONSOLE_JOB, console_job())
                    print('console shell:', '/' + CONSOLE_JOB)
                if args.setup_done:
                    put(mount / SETUP_DONE, b'')
                    put(mount / SETUP_SKIP, plistlib.dumps({'SkipSetupItems': SETUP_SKIP_ITEMS}, fmt=plistlib.FMT_XML))
                    put(mount / KEYBOARD_TYPE, plistlib.dumps({'keyboardtype': KEYBOARD_TYPES}, fmt=plistlib.FMT_XML))
                    put(mount / DA_PREFS, plistlib.dumps({'DADisableUnreadableNotification': True}, fmt=plistlib.FMT_XML))
                    power = read(mount / POWER_PREFS) or {}
                    for profile in ('AC Power', 'Battery Power'):
                        power[profile] = {**power.get(profile, {}), **NO_SLEEP}
                    put(mount / POWER_PREFS, plistlib.dumps(power, fmt=plistlib.FMT_XML))
                    print('setup done:', '/' + SETUP_DONE, '/' + SETUP_SKIP, '/' + KEYBOARD_TYPE, '/' + DA_PREFS, '/' + POWER_PREFS)
                if args.disable_job or args.enable_job:
                    disabled = mount / LAUNCHD_DISABLED
                    seed = subprocess.run(['sudo', 'cat', str(disabled)], capture_output=True).stdout
                    labels = {**(plistlib.loads(seed) if seed else {}), **{label: True for label in args.disable_job},
                              **{label: False for label in args.enable_job}}
                    put(disabled, plistlib.dumps(labels, fmt=plistlib.FMT_XML))
                    print('disabled jobs:', ', '.join(sorted(label for label, off in labels.items() if off)) or 'none')
                    if args.enable_job:
                        print('enabled jobs:', ', '.join(sorted(args.enable_job)))
                for bundle in args.gpu_bundle:
                    bundle = bundle.resolve()
                    if not (bundle / 'Contents/Info.plist').is_file():
                        raise SystemExit(f'{bundle}: not a bundle (Contents/Info.plist)')
                    target = mount / GPU_BUNDLES / bundle.name
                    sudo('rm', '-rf', target)
                    sudo('mkdir', '-p', target.parent)
                    sudo('cp', '-r', bundle, target)
                    sudo('chown', '-R', '0:0', target)
                    sudo('chmod', '-R', 'u=rwX,go=rX', target)
                    sudo('chmod', '755', *[target / f.relative_to(bundle) for f in bundle.rglob('*') if f.is_file() and os.access(f, os.X_OK)])
                    print('gpu bundle:', '/' + str(target.relative_to(mount)))
                if args.user:
                    name, password = args.user
                    with system_volume(loop, layout, image.parent) as system:
                        version, build = os_version(system)
                        # The picture is on the System volume, or on this one if under a firmlink (/Library, /Users...); a
                        # missing one would leave the store pointing at nothing.
                        if args.wallpaper and not any(exists(root / args.wallpaper.relative_to('/')) for root in (system, mount)):
                            raise SystemExit(f'{args.wallpaper}: not on the disk')
                    print(f'user {name}: uid {USER_UID}, admin, {add_user(mount, name, password, version, build)} (macOS {version} {build})')
                    if args.auto_login:
                        auto_login(mount, name, password)
                        print(f'auto login: {name}')
                    if args.wallpaper:
                        print(f'wallpaper: {args.wallpaper} in', stage_wallpaper(mount, name, args.wallpaper))
                if args.timezone:
                    print('time zone:', stage_timezone(mount, loop, layout, image.parent, args.timezone))
                if args.setup_done:
                    print('screen saver off:', ', '.join(no_screen_saver(mount)) or 'no account of uid 501 yet')
                for domain in dict.fromkeys(domain for domain, _, _ in args.default):
                    owner = None
                    if domain.startswith('~root/'):
                        path = mount / 'private/var/root' / PREFERENCES / f'{domain[6:]}.plist'
                    elif domain.startswith('~'):
                        if not args.user:
                            raise SystemExit(f'{domain}: a user domain needs --user')
                        path, owner = mount / 'Users' / args.user[0] / PREFERENCES / f'{domain[1:]}.plist', f'{USER_UID}:{STAFF_GID}'
                    else:
                        path = mount / PREFERENCES / f'{domain}.plist'
                    values = read(path) or {}
                    values.update({key: value for d, key, value in args.default if d == domain})
                    put(path, plistlib.dumps(values, fmt=plistlib.FMT_BINARY), mode='600' if owner else '644')
                    if owner:
                        sudo('chown', owner, path)
                    print(f'defaults {domain}:', ', '.join(f'{k}={v}' for d, k, v in args.default if d == domain))
            finally:
                sudo('umount', mount)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install the guest half of the network link (build-guest.sh, avf/docs/reports/network-bridge.md) on the Data volume of the AVF
macOS disk, in place, the way avf/audio/stage-guest.py stages the sound. Run on the WSL host as the build user (sudo: losetup, mount
with WS/sources/linux-apfs-rw/apfs.ko), with the VM stopped:

    stage-ddnetd.py [--port PORT] [--keep-updates] [--no-files] DDNETD IMAGE
    stage-ddnetd.py --remove IMAGE

DDNETD is build-guest.sh's OUT/guest/ddnetd. IMAGE is a macos.img (or the redeploy's macos-stage.img) with its disk.json beside it.

    ddnetd       -> /usr/local/libexec/ddnetd
    a LaunchDaemon -> /Library/LaunchDaemons/dev.darwindroid.ddnetd.plist  (ddnetd -p PORT as root, kept alive, log /var/log/ddnetd.log)
    ddnet-test.sh -> /usr/local/bin/ddnet-test  (the console test beside this script: sudo ddnet-test [all|local|net|stats])

the tablet's folder (avf/docs/reports/tablet-files.md; --no-files leaves these out):

    tablet-mount.sh -> /usr/local/libexec/darwindroid-tablet-mount, LaunchDaemon /Library/LaunchDaemons/dev.darwindroid.tablet-mount.plist
                       (as root, kept alive: mounts the app's NFS server at /Volumes/Tablet, log /var/log/darwindroid-tablet-mount.log)
    tablet-share.sh -> /usr/local/bin/tablet-share  (tablet-share FILE...: Quick Share on the tablet)
    a Quick Action  -> /Library/Services/Send with tablet (Quick Share).workflow  (Finder: right-click > Quick Actions; it runs
                       tablet-share --notify on the selected files)

and, unless --keep-updates, the automatic downloads that would otherwise pull gigabytes through the tablet's connection turn off:

    /Library/Preferences/com.apple.SoftwareUpdate.plist  AutomaticCheckEnabled, AutomaticDownload, AutomaticallyInstallMacOSUpdates,
                                                         ConfigDataInstall, CriticalUpdateInstall = false
    /Library/Preferences/com.apple.commerce.plist        AutoUpdate, AutoUpdateRestartRequired = false (App Store apps)

(the other keys of those files stay; System Settings > General > Software Update > Automatic Updates turns them back on). Everything
root-owned: executables 755, the rest 644. /usr/local is a firmlink into the Data volume. PORT (default 5300) must match the app's
"net" extra. --remove takes the binary and the job out again (the preferences stay). The binary's CDHash must be in the boot's trust
cache too (make-avf-boot.py --gpu-bundle OUT/guest); the scripts and the Quick Action need nothing there. --remove takes ddnet-test
and the tablet's folder pieces out as well.
"""
import argparse
import json
import os
import plistlib
import subprocess
import tempfile
import uuid
from pathlib import Path

BINARY = 'usr/local/libexec/ddnetd'
JOB = 'Library/LaunchDaemons/dev.darwindroid.ddnetd.plist'
TEST = 'usr/local/bin/ddnet-test'
TEST_SOURCE = Path(__file__).resolve().with_name('ddnet-test.sh')
LOG = '/var/log/ddnetd.log'
HERE = Path(__file__).resolve().parent
MOUNT = 'usr/local/libexec/darwindroid-tablet-mount'
MOUNT_JOB = 'Library/LaunchDaemons/dev.darwindroid.tablet-mount.plist'
MOUNT_LOG = '/var/log/darwindroid-tablet-mount.log'
SHARE = 'usr/local/bin/tablet-share'
QUICK_ACTION_NAME = 'Send with tablet (Quick Share)'
QUICK_ACTION = f'Library/Services/{QUICK_ACTION_NAME}.workflow'
FILES_SOURCES = {MOUNT: HERE / 'tablet-mount.sh', SHARE: HERE / 'tablet-share.sh'}
MACHO = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')
UPDATES = {
    'Library/Preferences/com.apple.SoftwareUpdate.plist': {
        'AutomaticCheckEnabled': False,
        'AutomaticDownload': False,
        'AutomaticallyInstallMacOSUpdates': False,
        'ConfigDataInstall': False,
        'CriticalUpdateInstall': False,
    },
    'Library/Preferences/com.apple.commerce.plist': {
        'AutoUpdate': False,
        'AutoUpdateRestartRequired': False,
    },
}


def quick_action(command, name=QUICK_ACTION_NAME):
    """The Finder Quick Action (an Automator Services workflow) that runs COMMAND with the selected files and folders as its
    arguments: {path in the bundle: bytes}. One "Run Shell Script" action; written here, not copied from anywhere."""
    ids = {k: str(uuid.uuid5(uuid.NAMESPACE_URL, f'darwindroid:quick-action:{name}:{k}')).upper() for k in ('action', 'input', 'output')}
    parameters = {'COMMAND_STRING': command + ' "$@"', 'CheckedForUserDefaultShell': True, 'inputMethod': 1, 'shell': '/bin/bash',
                  'source': ''}
    arguments = {str(i): {'default value': default, 'name': key, 'required': '0', 'type': '0', 'uuid': str(i)}
                 for i, (key, default) in enumerate([('inputMethod', 0), ('CheckedForUserDefaultShell', False), ('source', ''),
                                                     ('COMMAND_STRING', ''), ('shell', '/bin/sh')])}
    action = {
        'AMAccepts': {'Container': 'List', 'Optional': True, 'Types': ['com.apple.cocoa.string']},
        'AMActionVersion': '2.0.3',
        'AMApplication': ['Automator'],
        'AMParameterProperties': {key: {} for key in parameters},
        'AMProvides': {'Container': 'List', 'Types': ['com.apple.cocoa.string']},
        'ActionBundlePath': '/System/Library/Automator/Run Shell Script.action',
        'ActionName': 'Run Shell Script',
        'ActionParameters': parameters,
        'BundleIdentifier': 'com.apple.RunShellScript',
        'CFBundleVersion': '2.0.3',
        'CanShowSelectedItemsWhenRun': False,
        'CanShowWhenRun': True,
        'Category': ['AMCategoryUtilities'],
        'Class Name': 'RunShellScriptAction',
        'InputUUID': ids['input'],
        'Keywords': ['Shell', 'Script', 'Command', 'Run', 'Unix'],
        'OutputUUID': ids['output'],
        'UUID': ids['action'],
        'UnlocalizedApplications': ['Automator'],
        'arguments': arguments,
        'isViewVisible': 1,
    }
    document = {
        'AMApplicationBuild': '534',
        'AMApplicationVersion': '2.10',
        'AMDocumentVersion': '2',
        'actions': [{'action': action, 'isViewVisible': 1}],
        'connectors': {},
        'workflowMetaData': {
            'applicationBundleIDsByPath': {},
            'applicationPaths': [],
            'inputTypeIdentifier': 'com.apple.Automator.fileSystemObject',
            'outputTypeIdentifier': 'com.apple.Automator.nothing',
            'presentationMode': 15,
            'processesInput': False,
            'serviceInputTypeIdentifier': 'com.apple.Automator.fileSystemObject',
            'serviceOutputTypeIdentifier': 'com.apple.Automator.nothing',
            'serviceProcessesInput': False,
            'systemImageName': 'NSActionTemplate',
            'useAutomaticInputType': False,
            'workflowTypeIdentifier': 'com.apple.Automator.servicesMenu',
        },
    }
    info = {'NSServices': [{
        'NSBackgroundColorName': 'background',
        'NSIconName': 'NSActionTemplate',
        'NSMenuItem': {'default': name},
        'NSMessage': 'runWorkflowAsService',
        'NSSendFileTypes': ['public.item'],
    }]}
    return {'Contents/Info.plist': plistlib.dumps(info, fmt=plistlib.FMT_XML),
            'Contents/document.wflow': plistlib.dumps(document, fmt=plistlib.FMT_XML)}


def sudo(*command):
    subprocess.run(['sudo', *map(str, command)], check=True)


def install(source, target, mode):
    sudo('mkdir', '-p', target.parent)
    sudo('cp', source, target)
    sudo('chown', '0:0', target)
    sudo('chmod', mode, target)


def install_bytes(data, target, mode, scratch_dir):
    with tempfile.NamedTemporaryFile('wb', suffix='.plist', dir=scratch_dir, delete=False) as f:
        f.write(data)
    try:
        install(f.name, target, mode)
    finally:
        os.unlink(f.name)


def main():
    parser = argparse.ArgumentParser(usage='%(prog)s [--port PORT] [--keep-updates] [--no-files] DDNETD IMAGE | --remove IMAGE',
                                     description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5300)
    parser.add_argument('--keep-updates', action='store_true')
    parser.add_argument('--remove', action='store_true')
    parser.add_argument('--no-files', action='store_true')
    parser.add_argument('paths', nargs='+', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.remove != (len(args.paths) == 1) or len(args.paths) > 2:
        parser.error('give DDNETD IMAGE, or --remove IMAGE')
    if not 1024 <= args.port <= 65535:
        parser.error('the port must be 1024..65535 (virtmgr refuses lower vsock ports)')
    image = Path(args.paths[-1]).resolve()
    binary = None if args.remove else Path(args.paths[0]).resolve()
    if binary and binary.read_bytes()[:4] not in MACHO:
        raise SystemExit(f'{binary}: not a Mach-O file (run build-guest.sh)')
    for source in [TEST_SOURCE] + ([] if args.no_files else list(FILES_SOURCES.values())):
        if binary and not source.is_file():
            raise SystemExit(f'{source}: missing (it ships beside this script)')

    ws = Path(os.environ.get('WS', '/opt/darwindroid/macOS-DroidVM'))
    layout = json.loads((image.parent / 'disk.json').read_text())
    partition = layout['partition']
    if subprocess.run(['grep', '-q', '^apfs ', '/proc/modules']).returncode:
        sudo('insmod', ws / 'sources/linux-apfs-rw/apfs.ko')
    loop = subprocess.check_output(['sudo', 'losetup', '--find', '--show', '--offset', str(partition['offset']), '--sizelimit',
                                    str(partition['bytes']), str(image)], text=True).strip()
    try:
        with tempfile.TemporaryDirectory(prefix='stage-', dir=str(image.parent)) as scratch:
            root = Path(scratch)
            sudo('mount', '-t', 'apfs', '-o', f'readwrite,vol={layout["data"]["index"]}', loop, scratch)
            try:
                sudo('rm', '-f', root / BINARY, root / JOB, root / TEST, root / MOUNT, root / MOUNT_JOB, root / SHARE)
                sudo('rm', '-rf', root / QUICK_ACTION)
                if args.remove:
                    print(f'removed /{BINARY}, /{JOB}, /{TEST}, /{MOUNT}, /{MOUNT_JOB}, /{SHARE}, /{QUICK_ACTION}')
                    return
                install(binary, root / BINARY, '755')
                install(TEST_SOURCE, root / TEST, '755')
                if not args.no_files:
                    for target, source in FILES_SOURCES.items():
                        install(source, root / target, '755')
                    install_bytes(plistlib.dumps({
                        'Label': 'dev.darwindroid.tablet-mount',
                        'ProgramArguments': ['/' + MOUNT],
                        'RunAtLoad': True,
                        'KeepAlive': True,
                        'ThrottleInterval': 10,
                        'StandardOutPath': MOUNT_LOG,
                        'StandardErrorPath': MOUNT_LOG,
                    }, fmt=plistlib.FMT_XML), root / MOUNT_JOB, '644', str(image.parent))
                    for part, data in quick_action('/' + SHARE + ' --notify').items():
                        install_bytes(data, root / QUICK_ACTION / part, '644', str(image.parent))
                    sudo('chmod', '-R', 'u=rwX,go=rX', root / QUICK_ACTION)
                    print(f'tablet folder: /{MOUNT} (LaunchDaemon /{MOUNT_JOB}, log {MOUNT_LOG}) mounts /Volumes/Tablet; '
                          f'/{SHARE}; Quick Action /{QUICK_ACTION}')
                job = plistlib.dumps({
                    'Label': 'dev.darwindroid.ddnetd',
                    'ProgramArguments': ['/' + BINARY, '-p', str(args.port)],
                    'RunAtLoad': True,
                    'KeepAlive': True,
                    'ThrottleInterval': 5,
                    'ProcessType': 'Interactive',   # not throttled as a background job: it carries every packet
                    'StandardOutPath': LOG,
                    'StandardErrorPath': LOG,
                }, fmt=plistlib.FMT_XML)
                install_bytes(job, root / JOB, '644', str(image.parent))
                print(f'ddnetd: /{BINARY}, LaunchDaemon /{JOB} (port {args.port}, log {LOG}); test: /{TEST}')
                if args.keep_updates:
                    return
                for path, keys in UPDATES.items():
                    target = root / path
                    current = {}
                    if target.is_file():
                        current = plistlib.loads(subprocess.check_output(['sudo', 'cat', str(target)]))
                    current.update(keys)
                    install_bytes(plistlib.dumps(current, fmt=plistlib.FMT_BINARY), target, '644', str(image.parent))
                    print(f'/{path}: ' + ', '.join(f'{k}=false' for k in keys))
            finally:
                sudo('umount', scratch)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()

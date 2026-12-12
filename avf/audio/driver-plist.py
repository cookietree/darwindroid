#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Write DarwinDroidAudio.driver's Contents/Info.plist (guest/DarwinDroidAudio.c, avf/docs/reports/audio-bluetooth.md):

    driver-plist.py OUT.plist [PORT]

coreaudiod's driver host loads a bundle from /Library/Audio/Plug-Ins/HAL whose CFPlugInTypes name the AudioServerPlugIn type
(443ABAB8-E7B3-491A-B985-BEB9187030DB, kAudioServerPlugInTypeUUID in AudioServerPlugIn.h) and calls the factory function named in
CFPlugInFactories. AudioServerPlugIn_Network asks the host's sandbox for network access: the plug-in's fallback reaches ddaudio-relay
over TCP on 127.0.0.1. DarwinDroidAudioPort is the vsock port (and the relay's), 5200 unless given.
"""
import plistlib
import sys

AUDIO_SERVER_PLUGIN_TYPE = '443ABAB8-E7B3-491A-B985-BEB9187030DB'
FACTORY = '21E8A30F-32E6-47B4-8DE8-0E1594A03FBB'   # this plug-in's own factory UUID


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    port = int(sys.argv[2]) if len(sys.argv) == 3 else 5200
    with open(sys.argv[1], 'wb') as f:
        plistlib.dump({
            'CFBundleIdentifier': 'dev.darwindroid.audio',
            'CFBundleExecutable': 'DarwinDroidAudio',
            'CFBundleName': 'DarwinDroidAudio',
            'CFBundlePackageType': 'BNDL',
            'CFBundleVersion': '1',
            'CFBundleShortVersionString': '1',
            'CFBundleSupportedPlatforms': ['MacOSX'],
            'LSMinimumSystemVersion': '14.0',
            'CFPlugInFactories': {FACTORY: 'DarwinDroidAudio_Create'},
            'CFPlugInTypes': {AUDIO_SERVER_PLUGIN_TYPE: [FACTORY]},
            'AudioServerPlugIn_Network': True,
            'DarwinDroidAudioPort': port,
        }, f, fmt=plistlib.FMT_XML)


if __name__ == '__main__':
    main()

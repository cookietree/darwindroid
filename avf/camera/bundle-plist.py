#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Write DarwinDroidCamera.systemextension's Contents/Info.plist (guest/DarwinDroidCamera.m, avf/docs/reports/camera.md):

    bundle-plist.py OUT.plist

CoreMediaIO's extension code reads the CMIOExtension dictionary of the process's main bundle: CMIOExtensionMachServiceName is the
Mach service the extension listens on for its clients. The launchd job (stage-guest.py) must offer a service of the same name and
name the same bundle identifier in its launch event.
"""
import plistlib
import sys

IDENTIFIER = 'dev.darwindroid.camera'     # the bundle, the Mach service and the launchd job's label


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    with open(sys.argv[1], 'wb') as f:
        plistlib.dump({
            'CFBundleIdentifier': IDENTIFIER,
            'CFBundleExecutable': 'DarwinDroidCamera',
            'CFBundleName': 'DarwinDroidCamera',
            'CFBundleDisplayName': 'Tablet Camera',
            'CFBundlePackageType': 'SYSX',
            'CFBundleInfoDictionaryVersion': '6.0',
            'CFBundleVersion': '1',
            'CFBundleShortVersionString': '1',
            'CFBundleSupportedPlatforms': ['MacOSX'],
            'LSMinimumSystemVersion': '14.0',
            'CMIOExtension': {'CMIOExtensionMachServiceName': IDENTIFIER},
            'NSSystemExtensionUsageDescription': "Shows the tablet's camera to Mac apps.",
        }, f, fmt=plistlib.FMT_XML)


if __name__ == '__main__':
    main()

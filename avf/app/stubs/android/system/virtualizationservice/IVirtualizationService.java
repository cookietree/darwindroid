// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Compile-time stub of a hidden AVF class (framework-virtualization.jar on the device's boot class path). Not packaged:
// the app links against the real class at run time. Only the members the app uses.
package android.system.virtualizationservice;

public interface IVirtualizationService {
    IVirtualMachine createVm(VirtualMachineConfig config, android.os.ParcelFileDescriptor consoleOut,
            android.os.ParcelFileDescriptor consoleIn, android.os.ParcelFileDescriptor osLog,
            android.os.ParcelFileDescriptor dumpDt) throws android.os.RemoteException;
}

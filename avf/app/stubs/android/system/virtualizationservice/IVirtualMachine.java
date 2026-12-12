// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Compile-time stub of a hidden AVF class (framework-virtualization.jar on the device's boot class path). Not packaged:
// the app links against the real class at run time. Only the members the app uses.
package android.system.virtualizationservice;

public interface IVirtualMachine {
    int getCid() throws android.os.RemoteException;
    int getState() throws android.os.RemoteException;
    void start() throws android.os.RemoteException;
    void stop() throws android.os.RemoteException;
    android.os.ParcelFileDescriptor connectVsock(int port) throws android.os.RemoteException;
}

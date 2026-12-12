// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Compile-time stub of a hidden AVF class (framework-virtualization.jar on the device's boot class path). Not packaged:
// the app links against the real class at run time. Only the members the app uses.
package android.system.virtualizationservice;

public class VirtualMachineRawConfig {
    public String name;
    public byte[] instanceId;
    public String osName;
    public android.os.ParcelFileDescriptor kernel;
    public android.os.ParcelFileDescriptor initrd;
    public String params;
    public android.os.ParcelFileDescriptor bootloader;
    public android.os.ParcelFileDescriptor[] pflash;
    public DiskImage[] disks;
    public boolean protectedVm;
    public int memoryMib;
    public CpuOptions cpuOptions;
    public String platformVersion;
    public AssignedDevices devices;
    public String consoleInputDevice;
    public SharedPath[] sharedPaths;
    public InputDevice[] inputDevices;
    public boolean balloon;
    public boolean hugePages;
    public String[] teeServices;
    public String[] hostServices;
    public CustomMemoryBackingFile[] customMemoryBackingFiles;
    public boolean networkSupported;
}

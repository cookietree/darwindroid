// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Compile-time stub of a hidden AVF class (framework-virtualization.jar on the device's boot class path). Not packaged:
// the app links against the real class at run time. Only the members the app uses.
package android.system.virtualizationservice;

public class CpuOptions {
    public CpuTopology cpuTopology;
    public static class CpuTopology {
        public static CpuTopology cpuCount(int count) { throw new RuntimeException("stub"); }
        public static CpuTopology matchHost(boolean v) { throw new RuntimeException("stub"); }
    }
}

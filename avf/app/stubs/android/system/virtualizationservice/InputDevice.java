// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0
// Compile-time stub of a hidden AVF class (framework-virtualization.jar on the device's boot class path). Not packaged:
// the app links against the real class at run time. Only the members the app uses.
package android.system.virtualizationservice;

/** The AIDL union InputDevice.aidl: crosvm's --input devices, each reading virtio-input events from a socket. */
public class InputDevice {
    public static class MultiTouch {
        public android.os.ParcelFileDescriptor pfd;
        public int width;
        public int height;
        public String name;
    }

    public static class Keyboard {
        public android.os.ParcelFileDescriptor pfd;
    }

    public static class SingleTouch {
        public android.os.ParcelFileDescriptor pfd;
        public int width;
        public int height;
        public String name;
    }

    public static class Mouse {
        public android.os.ParcelFileDescriptor pfd;
    }

    public static InputDevice multiTouch(MultiTouch value) { throw new UnsupportedOperationException("stub"); }

    public static InputDevice keyboard(Keyboard value) { throw new UnsupportedOperationException("stub"); }

    public static InputDevice singleTouch(SingleTouch value) { throw new UnsupportedOperationException("stub"); }

    public static InputDevice mouse(Mouse value) { throw new UnsupportedOperationException("stub"); }
}

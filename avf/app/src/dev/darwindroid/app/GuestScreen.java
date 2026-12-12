// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The app's copy of the guest's framebuffer, kept up to date from the display stream (avf/app/README.md):
 * the guest's AVFDisplayLink kext writes 16-byte little-endian headers, each followed by its payload,
 * to the VM's log console (hvc2), which AVF hands the app as a pipe.
 *
 *   u32 magic, u16 x, u16 y, u16 w, u16 h, u32 length
 *   'UXM1'  mode: w x h is the guest's framebuffer size; no payload
 *   'UXT1'  tile: w*h pixels B8G8R8X8, rows packed; length = w*h*4
 *   'UXF1'  end of a frame's tiles; no payload
 */
final class GuestScreen {
    static final int MAGIC_MODE = 0x314d5855;   // "UXM1"
    static final int MAGIC_TILE = 0x31545855;   // "UXT1"
    static final int MAGIC_FRAME = 0x31465855;  // "UXF1"

    interface Listener {
        void onMode(int width, int height);
        void onFrame();
    }

    final int width;
    final int height;
    final ByteBuffer pixels;   // B8G8R8X8, stride width*4
    volatile long frames;
    volatile long resyncs;

    GuestScreen(int width, int height) {
        this.width = width;
        this.height = height;
        pixels = ByteBuffer.allocateDirect(width * height * 4).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static void readFully(InputStream in, byte[] b, int off, int len) throws IOException {
        while (len > 0) {
            int n = in.read(b, off, len);
            if (n < 0) throw new IOException("display stream closed");
            off += n;
            len -= n;
        }
    }

    private static int u16(byte[] b, int at) { return (b[at] & 0xff) | (b[at + 1] & 0xff) << 8; }
    private static int u32(byte[] b, int at) { return u16(b, at) | u16(b, at + 2) << 16; }

    /** Reads the stream until it ends. A header that makes no sense is skipped byte by byte until a known magic. */
    void run(InputStream in, Listener listener) throws IOException {
        byte[] header = new byte[16];
        byte[] row = new byte[width * 4];
        readFully(in, header, 0, 16);
        while (true) {
            int magic = u32(header, 0);
            int x = u16(header, 4), y = u16(header, 6), w = u16(header, 8), h = u16(header, 10);
            int length = u32(header, 12);
            boolean ok;
            if (magic == MAGIC_MODE) {
                ok = length == 0;
                if (ok) listener.onMode(w, h);
            } else if (magic == MAGIC_FRAME) {
                ok = length == 0;
                if (ok) { frames++; listener.onFrame(); }
            } else if (magic == MAGIC_TILE) {
                ok = w > 0 && h > 0 && x + w <= width && y + h <= height && length == w * h * 4;
                if (ok) {
                    for (int r = 0; r < h; r++) {
                        readFully(in, row, 0, w * 4);
                        ByteBuffer dst = pixels.duplicate();
                        dst.position(((y + r) * width + x) * 4);
                        dst.put(row, 0, w * 4);
                    }
                }
            } else {
                ok = false;
            }
            if (ok) {
                readFully(in, header, 0, 16);
            } else {
                resyncs++;
                System.arraycopy(header, 1, header, 0, 15);
                readFully(in, header, 15, 1);
            }
        }
    }
}

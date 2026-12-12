// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The app's half of the guest's camera (GuestCamera) without Android: the wire records of avf/camera/ddcam-wire.h (Session) and
 * the packing of a camera picture's planes into the wire's NV12 (pack). Only java.io and java.nio, so avf/camera/test runs it on a
 * desktop JVM against a host build of the guest's DarwinDroidCamera.
 */
final class CameraPeer {
    static final int PORT = 5420, MAGIC = 0x4d435855, VERSION = 1, MAX_RECORD = 8 << 20, MAX_SIDE = 4096;
    static final int HELLO = 1, OPEN = 2, CLOSE = 3, FORMAT = 4, FRAME = 5;
    static final int NV12 = 1;
    static final int FRONT = 1, BACK = 2;
    static final int OK = 0, NO_PERMISSION = 1, NO_CAMERA = 2, BUSY = 3;

    private CameraPeer() {}

    /** What the guest asks for with OPEN. */
    static final class Request {
        int width, height, fps, codec, facing;

        @Override
        public String toString() {
            return width + "x" + height + " at " + fps + " fps";
        }
    }

    /** From the guest, on the thread that runs Session.run. */
    interface Events {
        void onOpen(Request request);   // a Mac app streams: open the camera

        void onClose();                 // none does any more: close it
    }

    /** The NV12 bytes of a picture. */
    static int frameBytes(int width, int height) {
        return width * height * 3 / 2;
    }

    /** One connection. Sends may come from any thread; run reads on its caller's. */
    static final class Session {
        private final InputStream in;
        private final OutputStream out;
        private final Object sending = new Object();
        private final byte[] head = new byte[8 + 16];   // a FRAME's header and struct uxcam_frame
        int guestVersion, guestCodecs;

        Session(InputStream in, OutputStream out) {
            this.in = in;
            this.out = out;
        }

        /** Our HELLO and the guest's answer. cameras: FRONT | BACK as the tablet has them. */
        void hello(int cameras) throws IOException {
            send(HELLO, ints(MAGIC, VERSION, cameras, NV12));
            ByteBuffer h = record(new int[1]);
            if (h == null || h.remaining() < 8 || h.getInt() != MAGIC) throw new IOException("not the guest's hello");
            guestVersion = h.getInt();
            guestCodecs = h.remaining() >= 8 ? h.getInt(12) : NV12;
        }

        /** Reads the guest's records until the connection ends (an IOException, also for a clean close). */
        void run(Events events) throws IOException {
            int[] type = new int[1];
            for (;;) {
                ByteBuffer body = record(type);
                if (type[0] == OPEN) {
                    Request r = new Request();
                    r.width = field(body, 0);
                    r.height = field(body, 4);
                    r.fps = field(body, 8);
                    r.codec = field(body, 12);
                    r.facing = field(body, 16);
                    if (r.width <= 0 || r.height <= 0 || r.width > MAX_SIDE || r.height > MAX_SIDE || (r.width | r.height) % 2 != 0) {
                        throw new IOException("the guest asks for " + r.width + "x" + r.height);
                    }
                    if (r.fps <= 0) r.fps = 30;
                    events.onOpen(r);
                } else if (type[0] == CLOSE) {
                    events.onClose();
                }   // anything else: a newer guest's record, skipped
            }
        }

        void sendFormat(int status, Request request, int facing, int turned) throws IOException {
            send(FORMAT, ints(status, request.width, request.height, request.fps, NV12, facing, turned));
        }

        /** One picture: length bytes of NV12 as the last format said. Blocks until the guest has room for all of it. */
        void sendFrame(long timeNs, int sequence, byte[] picture, int length) throws IOException {
            synchronized (sending) {
                ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN).putInt(FRAME).putInt(16 + length).putLong(timeNs).putInt(sequence)
                        .putInt(0);
                out.write(head);
                out.write(picture, 0, length);
            }
        }

        private void send(int type, ByteBuffer payload) throws IOException {
            ByteBuffer r = ByteBuffer.allocate(8 + payload.remaining()).order(ByteOrder.LITTLE_ENDIAN);
            r.putInt(type).putInt(payload.remaining()).put(payload);
            synchronized (sending) {
                out.write(r.array());
            }
        }

        private static ByteBuffer ints(int... values) {
            ByteBuffer b = ByteBuffer.allocate(4 * values.length).order(ByteOrder.LITTLE_ENDIAN);
            for (int v : values) b.putInt(v);
            b.flip();
            return b;
        }

        /** A field of a record that may be shorter than we know it: what is missing is zero. */
        private static int field(ByteBuffer body, int offset) {
            return body.limit() >= offset + 4 ? body.getInt(offset) : 0;
        }

        private ByteBuffer record(int[] type) throws IOException {
            byte[] header = new byte[8];
            readFully(header);
            ByteBuffer h = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
            type[0] = h.getInt();
            int length = h.getInt();
            if (length < 0 || length > 4096) throw new IOException("a record of " + length + " bytes from the guest");
            byte[] body = new byte[length];
            readFully(body);
            return ByteBuffer.wrap(body).order(ByteOrder.LITTLE_ENDIAN);
        }

        private void readFully(byte[] into) throws IOException {
            for (int have = 0; have < into.length;) {
                int n = in.read(into, have, into.length - have);
                if (n < 0) throw new EOFException("closed by the guest");
                have += n;
            }
        }
    }

    /**
     * A camera picture's three planes (android.media.Image, YUV_420_888: any row stride, chroma pixel stride 1 or 2) as the wire's
     * NV12 in out: width rows of the Y plane, then the Cb and Cr samples interleaved. turn180 gives the picture upside down and
     * mirrored, which is a half turn: for a tablet held the other way up. The buffers' positions are left alone.
     */
    static void pack(ByteBuffer y, int yRowStride, ByteBuffer cb, ByteBuffer cr, int chromaRowStride, int chromaPixelStride,
            int width, int height, boolean turn180, byte[] out) {
        ByteBuffer yy = y.duplicate(), bb = cb.duplicate(), rr = cr.duplicate();
        int y0 = yy.position(), b0 = bb.position(), r0 = rr.position();
        for (int row = 0; row < height; row++) {
            yy.position(y0 + row * yRowStride);
            int to = (turn180 ? height - 1 - row : row) * width;
            yy.get(out, to, width);
            if (turn180) reverse(out, to, width, 1);
        }
        int half = height / 2, pairs = width / 2, base = width * height;
        byte[] line = new byte[chromaPixelStride == 2 ? width : pairs];
        for (int row = 0; row < half; row++) {
            int to = base + (turn180 ? half - 1 - row : row) * width;
            if (chromaPixelStride == 2) {
                // Each plane has its samples at every other byte; what lies between is the device's business (usually the other
                // plane, in either order), so Cb is copied in bulk to the even places and Cr is put on the odd ones after it. The
                // last row of a plane may end right after its last sample.
                bb.position(b0 + row * chromaRowStride);
                bb.get(out, to, Math.min(width, bb.remaining()));
                rr.position(r0 + row * chromaRowStride);
                rr.get(line, 0, Math.min(width, rr.remaining()));
                for (int i = 0; i < pairs; i++) out[to + 2 * i + 1] = line[2 * i];
            } else {
                bb.position(b0 + row * chromaRowStride);
                bb.get(line, 0, pairs);
                for (int i = 0; i < pairs; i++) out[to + 2 * i] = line[i];
                rr.position(r0 + row * chromaRowStride);
                rr.get(line, 0, pairs);
                for (int i = 0; i < pairs; i++) out[to + 2 * i + 1] = line[i];
            }
            if (turn180) reverse(out, to, width, 2);
        }
    }

    /** Reverses the order of the groups of `group` bytes in out[from, from + length). */
    private static void reverse(byte[] out, int from, int length, int group) {
        for (int a = from, b = from + length - group; a < b; a += group, b -= group) {
            for (int i = 0; i < group; i++) {
                byte t = out[a + i];
                out[a + i] = out[b + i];
                out[b + i] = t;
            }
        }
    }
}

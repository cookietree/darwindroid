// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.EOFException;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;

/**
 * The app's half of the shared clipboard (ClipboardBridge) without Android: the wire records of avf/clip/ddclip-wire.h (Session)
 * and the memory of what both sides already have (Sync). Only java.nio and java.security, so avf/clip/test runs it on a desktop JVM
 * against a host build of the guest's ddclipd.
 */
final class ClipPeer {
    static final int PORT = 5410, VERSION = 1, MAX_PAYLOAD = 16 << 20;
    static final int HELLO = tag('U', 'X', 'C', 'H'), APP_HELLO = tag('U', 'X', 'C', 'h'), CLIP = tag('U', 'X', 'C', 'C');
    static final int FMT_TEXT = 1, FMT_PNG = 2;
    static final int FORMATS = 1 << FMT_TEXT | 1 << FMT_PNG;
    static final int CLIP_MORE = 1, CLIP_SENSITIVE = 2;
    static final int HELLO_PENDING = 1;

    private ClipPeer() {}

    static int tag(char a, char b, char c, char d) {
        return a | b << 8 | c << 16 | d << 24;
    }

    /** A connected stream socket (the vsock connection in the app, a SocketChannel in the test). */
    interface Channel {
        int read(ByteBuffer buffer) throws IOException;    // -1 at the end
        int write(ByteBuffer buffer) throws IOException;
    }

    /** One clipboard content in the formats of the wire; a format it does not have is null. */
    static final class Clip {
        byte[] text;   // UTF-8
        byte[] png;
        boolean sensitive;

        boolean isEmpty() {
            return (text == null || text.length == 0) && (png == null || png.length == 0);
        }

        /** What tells one content from another: SHA-256 over both formats. */
        byte[] hash() {
            try {
                MessageDigest d = MessageDigest.getInstance("SHA-256");
                for (byte[] part : new byte[][] {text, png}) {
                    int n = part != null ? part.length : 0;
                    d.update(new byte[] {(byte) n, (byte) (n >> 8), (byte) (n >> 16), (byte) (n >> 24)});
                    if (n > 0) d.update(part);
                }
                return d.digest();
            } catch (NoSuchAlgorithmException e) {
                throw new IllegalStateException(e);
            }
        }

        /** For the log: formats and lengths, never the content. */
        @Override
        public String toString() {
            return "text " + (text != null ? text.length : 0) + " bytes, PNG " + (png != null ? png.length : 0) + " bytes"
                    + (sensitive ? ", sensitive" : "");
        }
    }

    /**
     * What the tablet's clipboard and the guest's last agreed on. Android does not say who set its clipboard, so the app compares
     * content: a clip read from Android goes to the guest only when it differs from what was last sent or received.
     */
    static final class Sync {
        private byte[] last;

        /** A clip read from the tablet's clipboard: true when the guest does not have it yet (and it is then taken as sent). */
        synchronized boolean shouldSend(Clip clip) {
            byte[] h = clip.hash();
            if (Arrays.equals(h, last)) return false;
            last = h;
            return true;
        }

        /** A clip from the guest went onto the tablet's clipboard. */
        synchronized void applied(Clip clip) {
            last = clip.hash();
        }
    }

    interface Events {
        /** A whole clip from the guest (never empty). */
        void onClip(Clip clip);
    }

    static final class Hello {
        int version, flags, maxPayload, formats;

        boolean pending() {
            return (flags & HELLO_PENDING) != 0;
        }

        @Override
        public String toString() {
            return "protocol " + version + ", formats 0x" + Integer.toHexString(formats) + ", at most " + maxPayload + " bytes a record"
                    + (pending() ? ", a clip from the guest follows" : "");
        }
    }

    /** One connection: the guest's HELLO, ours, then clips either way until one side closes. */
    static final class Session {
        private final Channel channel;
        private final ByteBuffer header = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
        private final Object writeLock = new Object();
        private int peerFormats, peerMax = MAX_PAYLOAD;
        long clipsIn, clipsOut;

        Session(Channel channel) {
            this.channel = channel;
        }

        private void readFully(ByteBuffer b) throws IOException {
            while (b.hasRemaining()) if (channel.read(b) < 0) throw new EOFException();
        }

        private void writeFully(ByteBuffer b) throws IOException {
            while (b.hasRemaining()) channel.write(b);
        }

        /** The next record's header (type, length, format, flags in `header`); the length is checked against the limit. */
        private int readHeader() throws IOException {
            header.clear();
            readFully(header);
            int length = header.getInt(4);
            if (length < 0 || length > MAX_PAYLOAD) {
                throw new IOException("a record of " + (length & 0xffffffffL) + " bytes is over the limit (" + MAX_PAYLOAD + ")");
            }
            return length;
        }

        private byte[] readPayload(int length) throws IOException {
            byte[] bytes = new byte[length];
            readFully(ByteBuffer.wrap(bytes));
            return bytes;
        }

        private void writeRecord(int type, int format, int flags, byte[] payload) throws IOException {
            ByteBuffer h = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
            h.putInt(type).putInt(payload.length).putInt(format).putInt(flags).flip();
            writeFully(h);
            writeFully(ByteBuffer.wrap(payload));
        }

        /** Reads the guest's HELLO and answers it. */
        Hello handshake() throws IOException {
            int length = readHeader();
            if (header.getInt(0) != HELLO || length < 16) throw new IOException("not ddclipd's HELLO");
            ByteBuffer b = ByteBuffer.wrap(readPayload(length)).order(ByteOrder.LITTLE_ENDIAN);
            Hello hello = new Hello();
            hello.version = b.getInt();
            hello.flags = b.getInt();
            hello.maxPayload = b.getInt();
            hello.formats = b.getInt();
            if (hello.version != VERSION) throw new IOException("the guest speaks protocol " + hello.version + ", this speaks " + VERSION);
            peerFormats = hello.formats;
            peerMax = Math.min(MAX_PAYLOAD, hello.maxPayload);
            ByteBuffer mine = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
            mine.putInt(VERSION).putInt(0).putInt(MAX_PAYLOAD).putInt(FORMATS);
            synchronized (writeLock) {
                writeRecord(APP_HELLO, 0, 0, mine.array());
            }
            return hello;
        }

        boolean takes(int format) {
            return (peerFormats & 1 << format) != 0;
        }

        int maxPayload() {
            return peerMax;
        }

        /** Sends a clip in the formats the guest takes; false when nothing of it could go. Any thread. */
        boolean send(Clip clip) throws IOException {
            byte[] text = clip.text != null && clip.text.length > 0 && clip.text.length <= peerMax && takes(FMT_TEXT) ? clip.text : null;
            byte[] png = clip.png != null && clip.png.length > 0 && clip.png.length <= peerMax && takes(FMT_PNG) ? clip.png : null;
            if (text == null && png == null) return false;
            int flags = clip.sensitive ? CLIP_SENSITIVE : 0;
            synchronized (writeLock) {
                if (text != null) writeRecord(CLIP, FMT_TEXT, flags | (png != null ? CLIP_MORE : 0), text);
                if (png != null) writeRecord(CLIP, FMT_PNG, flags, png);
                clipsOut++;
            }
            return true;
        }

        /** Reads records until the guest closes (EOFException) or the connection fails. */
        void run(Events events) throws IOException {
            Clip clip = null;
            for (;;) {
                int length = readHeader();
                int type = header.getInt(0), format = header.getInt(8), flags = header.getInt(12);
                byte[] payload = readPayload(length);
                if (type != CLIP) continue;   // a later version's record
                if (clip == null) clip = new Clip();
                if ((flags & CLIP_SENSITIVE) != 0) clip.sensitive = true;
                if (format == FMT_TEXT) clip.text = payload;
                else if (format == FMT_PNG) clip.png = payload;
                if ((flags & CLIP_MORE) != 0) continue;
                Clip whole = clip;
                clip = null;
                if (whole.isEmpty()) continue;
                clipsIn++;
                events.onClip(whole);
            }
        }
    }
}

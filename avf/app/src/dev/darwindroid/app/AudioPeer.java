// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.EOFException;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The app's half of the guest's sound (GuestAudio) without Android: the wire records of avf/audio/ddaudio-wire.h (Session), the
 * microphone's records the other way, and the buffer between the guest's bursts and the tablet's output (Jitter). Only java.nio, so
 * avf/audio/test runs it on a desktop JVM against a host build of the guest's plug-in.
 */
final class AudioPeer {
    static final int PORT = 5200, VERSION = 1, RATE = 48000, CHANNELS = 2, FORMAT_F32 = 1;
    static final int FRAME_BYTES = CHANNELS * 4, MAX_FRAMES = 16384;
    static final int HELLO = tag('U', 'X', 'A', 'H'), APP_HELLO = tag('U', 'X', 'A', 'h'), START = tag('U', 'X', 'A', 'S'),
            STOP = tag('U', 'X', 'A', 'X'), PCM = tag('U', 'X', 'A', 'P'), LATENCY = tag('U', 'X', 'A', 'L');
    static final int HELLO_RELAY = 1, HELLO_RUNNING = 2, HELLO_INPUT = 4;
    // The microphone (avf/docs/reports/audio-mic.md): the guest's MIC 1/0, our MIC_STATE and MIC_PCM (mono float), only between
    // sides that both said so in their HELLO flags; the version stays 1 so that either side may be an older build.
    static final int MIC = tag('U', 'X', 'A', 'i'), MIC_PCM = tag('U', 'X', 'A', 'I'), MIC_STATE = tag('U', 'X', 'A', 'M');
    static final int APP_INPUT = 1, MIC_CHANNELS = 1, MIC_FRAME_BYTES = MIC_CHANNELS * 4, MIC_MAX_FRAMES = 4096;
    static final int MIC_CLOSED = 0, MIC_RECORDING = 1, MIC_NO_PERMISSION = 2, MIC_FAILED = 3, MIC_OFF = 4;

    private AudioPeer() {}

    static int tag(char a, char b, char c, char d) {
        return a | b << 8 | c << 16 | d << 24;
    }

    static String tagName(int t) {
        return new String(new char[] {(char) (t & 0xff), (char) (t >> 8 & 0xff), (char) (t >> 16 & 0xff), (char) (t >>> 24)});
    }

    /** A connected stream socket (the vsock connection in the app, a SocketChannel in the test). */
    interface Channel {
        int read(ByteBuffer buffer) throws IOException;    // -1 at the end
        int write(ByteBuffer buffer) throws IOException;
    }

    interface Events {
        void onStart(long sampleTime);
        void onStop(long sampleTime);
        /** samples: frames * CHANNELS floats, valid until the call returns. */
        void onPcm(long sampleTime, float[] samples, int frames);
        /** macOS started (true) or stopped (false) input IO: open or close the tablet's microphone. */
        default void onMic(boolean open) {}
    }

    static final class Hello {
        int version, rate, channels, format, flags, periodFrames, inputChannels;
        long ticksPerSecond;

        /** The guest has the microphone device and takes our MIC_STATE and MIC_PCM. */
        boolean input() {
            return (flags & HELLO_INPUT) != 0 && inputChannels == MIC_CHANNELS;
        }

        @Override
        public String toString() {
            return "protocol " + version + ", " + rate + " Hz, " + channels + " ch, format " + format + ", period " + periodFrames
                    + ((flags & HELLO_RELAY) != 0 ? ", through ddaudio-relay" : ", direct vsock")
                    + ((flags & HELLO_RUNNING) != 0 ? ", macOS is playing" : "")
                    + (input() ? ", microphone" : ", no microphone (an older guest)");
        }
    }

    /** One connection: the guest's HELLO, ours, then records until the guest closes. */
    static final class Session {
        private final Channel channel;
        private final ByteBuffer header = ByteBuffer.allocateDirect(16).order(ByteOrder.LITTLE_ENDIAN);
        private final ByteBuffer payload = ByteBuffer.allocateDirect(MAX_FRAMES * FRAME_BYTES).order(ByteOrder.LITTLE_ENDIAN);
        private final ByteBuffer out = ByteBuffer.allocateDirect(64).order(ByteOrder.LITTLE_ENDIAN);
        private final float[] samples = new float[MAX_FRAMES * CHANNELS];
        private final ByteBuffer micOut = ByteBuffer.allocateDirect(16 + MIC_MAX_FRAMES * MIC_FRAME_BYTES).order(ByteOrder.LITTLE_ENDIAN);
        private final boolean offerInput;
        private volatile boolean input;     // both sides have the microphone
        long records, pcmFrames, micRecords, micFrames;

        Session(Channel channel) {
            this(channel, true);
        }

        /** offerInput false: as an app from before the microphone (the guest then never asks for it). */
        Session(Channel channel, boolean offerInput) {
            this.channel = channel;
            this.offerInput = offerInput;
        }

        /** True once the handshake found a guest with the microphone (and we offered ours). */
        boolean input() {
            return input;
        }

        private void fill(ByteBuffer b) throws IOException {
            while (b.hasRemaining()) {
                if (channel.read(b) < 0) throw new EOFException("the guest closed the connection");
            }
        }

        private int readHeader() throws IOException {
            header.clear();
            fill(header);
            header.flip();
            return header.getInt(0);
        }

        private void readPayload(int length) throws IOException {
            if (length < 0 || length > payload.capacity()) {
                throw new IOException("record of " + (length & 0xffffffffL) + " bytes (type " + tagName(header.getInt(0)) + ")");
            }
            payload.clear().limit(length);
            fill(payload);
            payload.flip();
        }

        /** Reads the guest's HELLO and answers it; throws when it is not a guest we can play. */
        Hello handshake() throws IOException {
            int type = readHeader();
            int length = header.getInt(4);
            if (type != HELLO) throw new IOException("expected HELLO, got " + tagName(type));
            readPayload(length);
            if (length < 24) throw new IOException("HELLO of " + length + " bytes");
            Hello h = new Hello();
            h.ticksPerSecond = header.getLong(8);
            h.version = payload.getInt(0);
            h.rate = payload.getInt(4);
            h.channels = payload.getShort(8) & 0xffff;
            h.format = payload.getShort(10) & 0xffff;
            h.flags = payload.getInt(12);
            h.periodFrames = payload.getInt(16);
            h.inputChannels = payload.getShort(20) & 0xffff;
            if (h.version != VERSION || h.rate != RATE || h.channels != CHANNELS || h.format != FORMAT_F32) {
                throw new IOException("unsupported guest: " + h);
            }
            synchronized (this) {
                out.clear();
                out.putInt(APP_HELLO).putInt(8).putLong(0).putInt(VERSION).putInt(offerInput ? APP_INPUT : 0).flip();
                while (out.hasRemaining()) channel.write(out);
            }
            input = offerInput && h.input();
            return h;
        }

        /** Dispatches the guest's records until it closes (EOFException) or sends something malformed (IOException). */
        void run(Events events) throws IOException {
            for (;;) {
                int type = readHeader();
                int length = header.getInt(4);
                long value = header.getLong(8);
                readPayload(length);
                records++;
                if (type == PCM) {
                    if (length % FRAME_BYTES != 0) throw new IOException("PCM record of " + length + " bytes");
                    int frames = length / FRAME_BYTES;
                    payload.asFloatBuffer().get(samples, 0, frames * CHANNELS);
                    pcmFrames += frames;
                    events.onPcm(value, samples, frames);
                } else if (type == START) {
                    events.onStart(value);
                } else if (type == STOP) {
                    events.onStop(value);
                } else if (type == MIC) {
                    if (input) events.onMic(value != 0);
                }   // anything else: a newer guest's record, skipped
            }
        }

        /** Frames between a frame's arrival here and its sound: the guest reports it as the device's latency. */
        synchronized void sendLatency(long frames) throws IOException {
            out.clear();
            out.putInt(LATENCY).putInt(0).putLong(frames).flip();
            while (out.hasRemaining()) channel.write(out);
        }

        /** The state of the tablet's microphone (MIC_*), for the guest's log and ddaudio-ctl. Nothing to a guest without it. */
        synchronized void sendMicState(int state) throws IOException {
            if (!input) return;
            out.clear();
            out.putInt(MIC_STATE).putInt(0).putLong(state).flip();
            while (out.hasRemaining()) channel.write(out);
        }

        /**
         * frames mono frames from samples[from..], captured after `position` earlier ones since the microphone opened. Returns false,
         * sending nothing, to a guest without the microphone: an older guest ends the session on a record this long.
         */
        synchronized boolean sendMic(long position, float[] samples, int from, int frames) throws IOException {
            if (!input) return false;
            while (frames > 0) {
                int n = Math.min(frames, MIC_MAX_FRAMES);
                micOut.clear();
                micOut.putInt(MIC_PCM).putInt(n * MIC_FRAME_BYTES).putLong(position);
                micOut.asFloatBuffer().put(samples, from, n);
                micOut.position(0).limit(16 + n * MIC_FRAME_BYTES);   // the float view did not move this buffer's position
                while (micOut.hasRemaining()) channel.write(micOut);
                micRecords++;
                micFrames += n;
                position += n;
                from += n;
                frames -= n;
            }
            return true;
        }
    }

    /**
     * The buffer between the guest's records (about every 10 ms, in bursts when the guest is busy) and the tablet's output, which pulls
     * at its own clock. It fills to a target before playing, then follows the guest's clock by playing slightly faster or slower:
     * the read ratio is 1 + (smoothed fill - target) / 480000, at most +-0.2% (3.5 cents), with cubic interpolation (a loop of about
     * 10 s: a clock 100 ppm off settles 1 ms above the target). A gap in the
     * sample times up to 100 ms becomes silence; a bigger one, a rewind or a START starts over. Above target + 100 ms it drops the
     * oldest frames down to the target; when it runs dry it plays silence and fills to the target again. After STOP it plays out what
     * it has. One thread puts, another pulls; both lock this object for a few microseconds.
     *
     * The target adapts: each time the buffer runs dry while playing, it grows by 20 ms, up to 200 ms; after 60 s of sound with no
     * such underrun it shrinks by 10 ms, down to the one asked for. A busy guest (Safari playing a video while WindowServer composes
     * it, gp45d) sent its records late often enough that 40 ms ran dry about twice a second. The app reports the target as part of
     * the device's latency, so the guest keeps pictures and sound together.
     */
    static final class Jitter {
        private static final int IDLE = 0, PRIMING = 1, PLAYING = 2, DRAINING = 3;
        private static final double RATIO_DIVISOR = 480000, RATIO_LIMIT = 0.002;
        static final int RAISE = RATE / 50, LOWER = RATE / 100, MAX_TARGET = RATE / 5, CALM = RATE * 60;
        private final float[] ring;
        private final int capacity;
        private final int base, excess, maxGap;
        private int target;
        private long calmFrames;            // frames played since the last underrun or change of the target
        private int state = IDLE;
        private long written, read;         // frames, absolute: the ring holds frames read .. written-1
        private double fraction;            // position between frame `read` and the next
        private float previousL, previousR; // the frame before `read`
        private long expected = -1;         // the sample time the next record should start at
        private double smoothedFill, ratio = 1;
        private long idleSince;
        long underruns, gapFrames, droppedFrames, resets, starts, stops, playedFrames, raises, lowers;

        /** target: frames to hold before playing (the jitter allowance), the least the adaptive target goes down to. */
        Jitter(int target) {
            this.base = Math.max(target, 64);
            this.target = base;
            this.excess = RATE / 10;
            this.maxGap = RATE / 10;
            int most = Math.max(base, MAX_TARGET);
            this.capacity = Integer.highestOneBit(Math.max(most + excess + MAX_FRAMES, RATE) - 1) << 1;   // a power of two
            this.ring = new float[capacity * CHANNELS];
            idleSince = System.nanoTime();
        }

        synchronized int target() {
            return target;
        }

        synchronized int fill() {
            return (int) (written - read);
        }

        synchronized double ratio() {
            return ratio;
        }

        /** True while there is something to play (or about to be). */
        synchronized boolean active() {
            return state != IDLE;
        }

        /** Nanoseconds since it went idle, 0 while active. */
        synchronized long idleNanos() {
            return state == IDLE ? System.nanoTime() - idleSince : 0;
        }

        synchronized void start() {
            starts++;
            restart();
        }

        private void restart() {
            read = written;
            fraction = 0;
            previousL = previousR = 0;
            expected = -1;
            smoothedFill = target;
            ratio = 1;
            state = PRIMING;
            notifyAll();
        }

        synchronized void stop() {
            stops++;
            if (state == PRIMING) state = written > read ? DRAINING : IDLE;
            else if (state == PLAYING) state = DRAINING;
            if (state == IDLE) idleSince = System.nanoTime();
            expected = -1;
        }

        synchronized void put(long sampleTime, float[] samples, int frames) {
            int skip = 0;
            if (state == IDLE || state == DRAINING) restart();   // sound without START (or after STOP): a new stream
            if (expected >= 0 && sampleTime != expected) {
                long d = sampleTime - expected;
                if (d > 0 && d <= maxGap) {
                    writeSilence((int) d);
                    gapFrames += d;
                } else if (d < 0 && -d < frames) {
                    skip = (int) -d;            // overlaps what we have
                } else {
                    resets++;
                    restart();
                }
            }
            expected = sampleTime + frames;
            write(samples, skip, frames - skip);
            if (written - read > target + excess) {   // far behind: catch up at once rather than over seconds
                long drop = written - read - target;
                advance(drop);
                droppedFrames += drop;
            }
            notifyAll();
        }

        private void writeSilence(int frames) {
            for (int i = 0; i < frames; i++) {
                int at = (int) (written++ & (capacity - 1)) * CHANNELS;
                ring[at] = 0;
                ring[at + 1] = 0;
            }
            trimToCapacity();
        }

        private void write(float[] samples, int from, int frames) {
            for (int i = from; i < from + frames; i++) {
                int at = (int) (written++ & (capacity - 1)) * CHANNELS;
                ring[at] = samples[i * CHANNELS];
                ring[at + 1] = samples[i * CHANNELS + 1];
            }
            trimToCapacity();
        }

        private void trimToCapacity() {
            if (written - read > capacity - 4) {
                long drop = written - read - (capacity - 4);
                advance(drop);
                droppedFrames += drop;
            }
        }

        private void advance(long frames) {
            if (frames <= 0) return;
            int at = (int) ((read + frames - 1) & (capacity - 1)) * CHANNELS;
            previousL = ring[at];
            previousR = ring[at + 1];
            read += frames;
        }

        private float sample(long frame, int channel) {
            return ring[(int) (frame & (capacity - 1)) * CHANNELS + channel];
        }

        /**
         * Fills out with frames * CHANNELS floats for the output: sound, or silence while priming, idle or dry. Returns the frames of
         * sound in it.
         */
        synchronized int pull(float[] out, int frames) {
            if (state == PRIMING && written - read >= target) state = PLAYING;
            if (state != PLAYING && state != DRAINING) {
                java.util.Arrays.fill(out, 0, frames * CHANNELS, 0f);
                return 0;
            }
            double alpha = Math.min(1.0, frames / (0.5 * RATE));
            smoothedFill += (written - read - smoothedFill) * alpha;
            double r = 1 + (smoothedFill - target) / RATIO_DIVISOR;
            ratio = state == DRAINING ? 1 : Math.max(1 - RATIO_LIMIT, Math.min(1 + RATIO_LIMIT, r));
            int made = 0;
            while (made < frames) {
                if (written - read < 3) {   // p1 and p2 must be there
                    if (state == PLAYING) {
                        underruns++;
                        calmFrames = 0;
                        if (target < MAX_TARGET) {
                            target = Math.min(MAX_TARGET, target + RAISE);
                            raises++;
                        }
                    }
                    state = state == DRAINING ? IDLE : PRIMING;
                    if (state == IDLE) idleSince = System.nanoTime();
                    break;
                }
                float f = (float) fraction;
                for (int c = 0; c < CHANNELS; c++) {
                    float pm1 = c == 0 ? previousL : previousR;
                    float p0 = sample(read, c), p1 = sample(read + 1, c), p2 = sample(read + 2, c);
                    // Catmull-Rom between p0 and p1.
                    out[made * CHANNELS + c] = p0 + 0.5f * f * (p1 - pm1 + f * (2 * pm1 - 5 * p0 + 4 * p1 - p2 + f * (3 * (p0 - p1) + p2 - pm1)));
                }
                made++;
                fraction += ratio;
                while (fraction >= 1) {
                    fraction -= 1;
                    previousL = sample(read, 0);
                    previousR = sample(read, 1);
                    read++;
                }
            }
            if (made < frames) java.util.Arrays.fill(out, made * CHANNELS, frames * CHANNELS, 0f);
            playedFrames += made;
            calmFrames += made;
            if (calmFrames >= CALM && target > base) {
                target = Math.max(base, target - LOWER);
                lowers++;
                calmFrames = 0;
            }
            return made;
        }

        synchronized String stats() {
            return String.format(java.util.Locale.ROOT, "fill %.1f ms (target %.1f: %d up, %d down), ratio %+.0f ppm, underruns %d, "
                            + "gaps %d frames, dropped %d frames, resets %d", (written - read) * 1000.0 / RATE, target * 1000.0 / RATE,
                    raises, lowers, (ratio - 1) * 1e6, underruns, gapFrames, droppedFrames, resets);
        }
    }
}

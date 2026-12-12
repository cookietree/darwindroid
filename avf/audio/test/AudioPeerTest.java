// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.EOFException;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.nio.ByteBuffer;
import java.nio.channels.SocketChannel;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;

/**
 * The app's AudioPeer (avf/app/src/dev/darwindroid/app/AudioPeer.java) on a desktop JVM (run-host-test.sh).
 *
 *   AudioPeerTest offline              the jitter buffer alone, in simulated time: three clock drifts with up to 15 ms of arrival jitter,
 *                                      then gaps, rewinds, overflow and STOP; then the microphone's records against a guest from
 *                                      before the microphone (nothing may be sent) and one with it (the bytes of MIC_STATE, MIC_PCM)
 *   AudioPeerTest live PORT MODE       the app's side against hal-harness.c's plug-in on 127.0.0.1:PORT (MODE direct or relay): two
 *                                      sessions; every frame of the 1 kHz tone checked for phase (sample time and channel order)
 *                                      and gain (1, 0.25, muted, ramped without jumps); the 512-frame gap; START/STOP; LATENCY sent.
 *                                      The microphone: on the guest's MIC 1 a thread sends a 1 kHz tone in 10 ms records from a
 *                                      clock 300 ppm fast until MIC 0 (the harness checks what it reads); MIC 1, 0, 1 in session 1
 *                                      and MIC 1 at once in session 2. MODE old: as an app from before the microphone (no MIC).
 *
 * Prints "AudioPeerTest: PASS" and exits 0 when everything holds.
 */
public final class AudioPeerTest {
    private static int failures;

    private static void check(boolean ok, String what) {
        if (!ok) {
            failures++;
            System.out.println("AudioPeerTest: FAILED " + what);
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 1 && args[0].equals("offline")) {
            offline();
        } else if (args.length == 3 && args[0].equals("live")) {
            live(Integer.parseInt(args[1]), args[2].equals("relay"), !args[2].equals("old"));
        } else {
            System.out.println("usage: AudioPeerTest offline | live PORT direct|relay|old");
            System.exit(2);
        }
        System.out.println("AudioPeerTest: " + (failures == 0 ? "PASS" : "FAIL (" + failures + ")"));
        System.exit(failures == 0 ? 0 : 1);
    }

    // ---- offline: the jitter buffer in simulated time ----

    private static float[] tone(long sampleTime, int frames) {
        float[] s = new float[frames * 2];
        for (int i = 0; i < frames; i++) {
            double phase = 2 * Math.PI * 1000.0 * ((sampleTime + i) % 48000) / 48000.0;
            s[2 * i] = (float) (0.5 * Math.sin(phase));
            s[2 * i + 1] = (float) (0.5 * Math.cos(phase));
        }
        return s;
    }

    private static void offline() {
        for (double drift : new double[] {-500e-6, 0, 500e-6}) {
            AudioPeer.Jitter j = new AudioPeer.Jitter(1920);
            Random random = new Random(42);
            final int record = 512, burst = 192;
            double seconds = 60, arrival = 0, nextPull = 0.002;
            long k = 0, sample = 0;
            int underrunsAfterStart = -1, clicks = 0, minFill = Integer.MAX_VALUE, maxFill = 0;
            float lastL = 0;
            boolean started = false, sounding = false;
            float[] out = new float[burst * 2];
            double ratioSum = 0;
            int ratioCount = 0;
            while (true) {
                double nominal = k * record / 48000.0;
                double due = Math.max(arrival, nominal + random.nextDouble() * 0.015);
                if (due > seconds && nextPull > seconds) break;
                if (due <= nextPull) {
                    if (!started) {
                        j.start();
                        started = true;
                    }
                    j.put(sample, tone(sample, record), record);
                    sample += record;
                    arrival = due;
                    k++;
                } else {
                    int made = j.pull(out, burst);
                    for (int i = 0; i < burst; i++) {
                        if (sounding && i < made && Math.abs(out[2 * i] - lastL) > 0.07f) clicks++;
                        lastL = out[2 * i];
                    }
                    if (made == burst && !sounding) {
                        sounding = true;
                        underrunsAfterStart = (int) j.underruns;
                    }
                    if (nextPull > 5) {
                        minFill = Math.min(minFill, j.fill());
                        maxFill = Math.max(maxFill, j.fill());
                    }
                    if (nextPull > seconds / 2) {   // the loop settles in about 10 s: the second half shows where it settled
                        ratioSum += j.ratio();
                        ratioCount++;
                    }
                    nextPull += burst / (48000.0 * (1 + drift));
                }
            }
            double ratio = ratioSum / ratioCount;
            System.out.printf(java.util.Locale.ROOT, "AudioPeerTest: drift %+.0f ppm: ratio %+.0f ppm (want %+.0f), fill %.1f..%.1f ms, "
                            + "underruns %d, clicks %d, dropped %d%n", drift * 1e6, (ratio - 1) * 1e6, (1 / (1 + drift) - 1) * 1e6,
                    minFill / 48.0, maxFill / 48.0, j.underruns, clicks, j.droppedFrames);
            check(underrunsAfterStart >= 0 && j.underruns == underrunsAfterStart, "no underruns once playing (drift " + drift + ")");
            check(clicks == 0, "no clicks (drift " + drift + "): " + clicks);
            check(Math.abs((ratio - 1) - (1 / (1 + drift) - 1)) < 150e-6, "the ratio follows the drift (" + drift + ")");
            check(minFill > 100 && maxFill < 1920 + 4800, "fill stays between empty and the drop limit (" + drift + ")");
            check(j.droppedFrames == 0, "nothing dropped (" + drift + ")");
        }

        AudioPeer.Jitter j = new AudioPeer.Jitter(1920);
        j.start();
        j.put(0, tone(0, 512), 512);
        j.put(512 + 480, tone(992, 512), 512);              // a gap of 480 frames: silence
        check(j.gapFrames == 480 && j.fill() == 512 + 480 + 512, "a gap becomes silence: " + j.gapFrames + ", fill " + j.fill());
        j.put(1504 - 100, tone(1404, 512), 512);            // overlaps by 100: the first 100 frames skipped
        check(j.fill() == 1504 + 412 && j.resets == 0, "an overlap is trimmed: fill " + j.fill());
        j.put(0, tone(0, 512), 512);                         // a rewind: start over
        check(j.resets == 1 && j.fill() == 512, "a rewind starts over: resets " + j.resets + ", fill " + j.fill());
        j.put(1000000, tone(0, 512), 512);                   // a jump beyond 100 ms: start over
        check(j.resets == 2 && j.fill() == 512, "a jump starts over");
        long t = 1000512;
        for (int i = 0; i < 20; i++, t += 512) j.put(t, tone(t, 512), 512);   // 213 ms at once: down to the target
        check(j.droppedFrames > 0 && j.fill() <= 1920 + 4800, "a burst over target + 100 ms is cut to the target: fill " + j.fill());

        AudioPeer.Jitter d = new AudioPeer.Jitter(1920);
        d.start();
        d.put(0, tone(0, 1000), 1000);                       // shorter than the target: STOP must still play it
        d.stop();
        float[] out = new float[192 * 2];
        int played = 0;
        for (int i = 0; i < 20; i++) played += d.pull(out, 192);
        check(played >= 990 && played <= 1000 && !d.active(), "a sound shorter than the target is played out after STOP: " + played);
        check(d.pull(out, 192) == 0, "silence after the drain");
        lateGuest();
        micRecords();
        System.out.println("AudioPeerTest: offline checks done");
    }

    /** A guest's HELLO as bytes to read, and what the session writes. */
    private static final class Fake implements AudioPeer.Channel {
        final ByteBuffer in = ByteBuffer.allocate(40).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        final ByteBuffer written = ByteBuffer.allocate(1 << 16).order(java.nio.ByteOrder.LITTLE_ENDIAN);

        Fake(int flags, int inputChannels) {
            in.putInt(AudioPeer.HELLO).putInt(24).putLong(24_000_000);
            in.putInt(AudioPeer.VERSION).putInt(AudioPeer.RATE).putShort((short) AudioPeer.CHANNELS).putShort((short) AudioPeer.FORMAT_F32);
            in.putInt(flags).putInt(16384).putShort((short) inputChannels).putShort((short) 0).flip();
        }

        @Override
        public int read(ByteBuffer b) {
            if (!in.hasRemaining()) return -1;
            int n = 0;
            while (b.hasRemaining() && in.hasRemaining()) {
                b.put(in.get());
                n++;
            }
            return n;
        }

        @Override
        public int write(ByteBuffer b) {
            int n = b.remaining();
            written.put(b);
            return n;
        }
    }

    /**
     * The microphone's records are an extension by flags: to a guest from before it (HELLO flags without HELLO_INPUT) the app must
     * send nothing but its HELLO, because that guest ends the session on any record longer than 240 bytes.
     */
    private static void micRecords() {
        try {
            float[] tone = new float[5000];
            for (int i = 0; i < tone.length; i++) tone[i] = i / 8192f;

            Fake oldGuest = new Fake(AudioPeer.HELLO_RUNNING, 0);
            AudioPeer.Session a = new AudioPeer.Session(oldGuest);
            AudioPeer.Hello h = a.handshake();
            check(!h.input() && !a.input(), "an older guest has no microphone");
            a.sendMicState(AudioPeer.MIC_RECORDING);
            check(!a.sendMic(0, tone, 0, 480), "sendMic refuses an older guest");
            check(oldGuest.written.position() == 24 && oldGuest.written.getInt(0) == AudioPeer.APP_HELLO
                    && oldGuest.written.getInt(20) == AudioPeer.APP_INPUT, "only APP_HELLO (offering input) goes to an older guest: "
                    + oldGuest.written.position() + " bytes");

            Fake guest = new Fake(AudioPeer.HELLO_INPUT, AudioPeer.MIC_CHANNELS);
            AudioPeer.Session b = new AudioPeer.Session(guest);
            check(b.handshake().input() && b.input(), "a guest with the microphone");
            b.sendMicState(AudioPeer.MIC_RECORDING);
            check(b.sendMic(960, tone, 10, 480), "sendMic");
            ByteBuffer w = guest.written;
            check(w.position() == 24 + 16 + 16 + 480 * 4, "MIC_STATE and MIC_PCM bytes: " + w.position());
            check(w.getInt(24) == AudioPeer.MIC_STATE && w.getInt(28) == 0 && w.getLong(32) == AudioPeer.MIC_RECORDING, "MIC_STATE");
            check(w.getInt(40) == AudioPeer.MIC_PCM && w.getInt(44) == 480 * 4 && w.getLong(48) == 960, "MIC_PCM header");
            check(w.getFloat(56) == tone[10] && w.getFloat(56 + 479 * 4) == tone[489], "MIC_PCM samples");
            int before = w.position();
            check(b.sendMic(0, tone, 0, 5000) && w.position() == before + 2 * 16 + 5000 * 4 && w.getInt(before + 4) == 4096 * 4
                    && w.getLong(before + 16 + 4096 * 4 + 8) == 4096 && b.micRecords == 3 && b.micFrames == 5480,
                    "a long capture is split at MIC_MAX_FRAMES");

            Fake guest2 = new Fake(AudioPeer.HELLO_INPUT, AudioPeer.MIC_CHANNELS);
            AudioPeer.Session old = new AudioPeer.Session(guest2, false);
            old.handshake();
            check(!old.input() && guest2.written.getInt(20) == 0 && !old.sendMic(0, tone, 0, 480) && guest2.written.position() == 24,
                    "a session that does not offer input sends flags 0 and no microphone");
        } catch (IOException e) {
            check(false, "micRecords: " + e);
        }
    }

    /**
     * A busy guest (gp45d: Safari playing a video): records come on time, except that now and then (about every half second) the
     * guest stalls for 30 to 90 ms and then sends what it held at once. The target must grow until the stalls no longer run the
     * buffer dry, stay within its limit, and not drop sound.
     */
    private static void lateGuest() {
        AudioPeer.Jitter j = new AudioPeer.Jitter(1920);
        Random random = new Random(7);
        final int record = 512, burst = 192;
        double seconds = 120, arrival = 0, nextPull = 0.002, stallEnd = -1;
        long k = 0, sample = 0, underrunsAtHalf = -1;
        float[] out = new float[burst * 2];
        boolean started = false;
        while (true) {
            double nominal = k * record / 48000.0;
            double due = Math.max(arrival, nominal + random.nextDouble() * 0.005);
            if (nominal >= stallEnd && random.nextDouble() < record / 48000.0 / 0.5) stallEnd = nominal + 0.03 + random.nextDouble() * 0.06;
            if (nominal < stallEnd) due = Math.max(due, stallEnd);
            if (due > seconds && nextPull > seconds) break;
            if (due <= nextPull) {
                if (!started) {
                    j.start();
                    started = true;
                }
                j.put(sample, tone(sample, record), record);
                sample += record;
                arrival = due;
                k++;
            } else {
                j.pull(out, burst);
                if (underrunsAtHalf < 0 && nextPull > seconds / 2) underrunsAtHalf = j.underruns;
                nextPull += burst / 48000.0;
            }
        }
        System.out.printf(java.util.Locale.ROOT, "AudioPeerTest: late guest: underruns %d (%d in the second minute), target %.1f ms (%d up, "
                + "%d down), dropped %d%n", j.underruns, j.underruns - underrunsAtHalf, j.target() / 48.0, j.raises, j.lowers, j.droppedFrames);
        check(j.raises > 0 && j.target() > 1920, "stalls raise the target: " + j.target());
        check(j.target() <= AudioPeer.Jitter.MAX_TARGET, "the target stays within its limit: " + j.target());
        check(j.underruns - underrunsAtHalf <= 2, "once raised, stalls rarely run it dry: " + (j.underruns - underrunsAtHalf) + " in the second minute");
        check(j.droppedFrames == 0, "nothing dropped with a late guest: " + j.droppedFrames);
    }

    // ---- live: against the plug-in ----

    private static AudioPeer.Channel channel(SocketChannel c) {
        return new AudioPeer.Channel() {
            @Override public int read(ByteBuffer b) throws IOException { return c.read(b); }
            @Override public int write(ByteBuffer b) throws IOException { return c.write(b); }
        };
    }

    private static SocketChannel connect(int port) throws Exception {
        long deadline = System.currentTimeMillis() + 30_000;
        for (;;) {
            try {
                SocketChannel c = SocketChannel.open(new InetSocketAddress("127.0.0.1", port));
                c.socket().setTcpNoDelay(true);
                return c;
            } catch (IOException e) {
                if (System.currentTimeMillis() > deadline) throw e;
                Thread.sleep(200);
            }
        }
    }

    private static final class Done extends RuntimeException {
        private static final long serialVersionUID = 1;
        Done() { super(null, null, false, false); }
    }

    /** Checks every frame of the harness's tone and feeds a jitter buffer pulled at a 300 ppm faster clock. */
    private static final class Checker implements AudioPeer.Events {
        final AudioPeer.Session session;
        final boolean first;
        int starts, stops, rewinds, phaseErrors, gainJumps, clicks;
        long frames, full, quarter, silent, framesSinceLastStart;
        final List<Long> gaps = new ArrayList<>();
        long lastEnd = -1;
        double lastGain = -1;
        boolean latencySent;
        final AudioPeer.Jitter jitter = new AudioPeer.Jitter(1920);
        final float[] out = new float[192 * 2];
        double owed;
        float lastOut;
        final StringBuilder mics = new StringBuilder();   // "1", "0" per MIC record, in order
        private volatile boolean feeding;
        private Thread feeder;
        long framesFed;

        /** The tablet's microphone: a 1 kHz tone in 10 ms records at a clock 300 ppm faster than this machine's, until MIC 0. */
        @Override
        public void onMic(boolean open) {
            mics.append(open ? '1' : '0');
            stopFeeding();
            if (!open) return;
            feeding = true;
            feeder = new Thread(() -> {
                try {
                    session.sendMicState(AudioPeer.MIC_RECORDING);
                    float[] record = new float[480];
                    long position = 0, t0 = System.nanoTime();
                    while (feeding) {
                        for (int i = 0; i < 480; i++) {
                            record[i] = (float) (0.5 * Math.sin(2 * Math.PI * 1000.0 * ((position + i) % 48000) / 48000.0));
                        }
                        session.sendMic(position, record, 0, 480);
                        position += 480;
                        framesFed += 480;
                        long due = t0 + (long) (position / (48000.0 * (1 + 300e-6)) * 1e9), now = System.nanoTime();
                        if (due > now) Thread.sleep((due - now) / 1_000_000, (int) ((due - now) % 1_000_000));
                    }
                    session.sendMicState(AudioPeer.MIC_CLOSED);
                } catch (IOException | InterruptedException ignored) {   // the session ended
                }
            }, "mic-feeder");
            feeder.setDaemon(true);
            feeder.start();
        }

        void stopFeeding() {
            feeding = false;
            Thread t = feeder;
            feeder = null;
            if (t == null) return;
            try {
                t.join(2000);
            } catch (InterruptedException ignored) {
            }
        }

        Checker(AudioPeer.Session session, boolean first) {
            this.session = session;
            this.first = first;
        }

        @Override
        public void onStart(long sampleTime) {
            starts++;
            framesSinceLastStart = 0;
            lastEnd = -1;
            lastGain = -1;
            jitter.start();
        }

        @Override
        public void onStop(long sampleTime) {
            stops++;
            jitter.stop();
        }

        @Override
        public void onPcm(long t, float[] s, int n) {
            boolean contiguous = lastEnd == t;
            if (lastEnd >= 0 && t != lastEnd) {
                if (t > lastEnd) gaps.add(t - lastEnd);
                else rewinds++;
            }
            for (int k = 0; k < n; k++) {
                double phase = 2 * Math.PI * 1000.0 * ((t + k) % 48000) / 48000.0;
                double l = s[2 * k], r = s[2 * k + 1];
                double gain = 2 * Math.hypot(l, r);
                if (gain > 0.02) {
                    double d = Math.atan2(l, r) - phase;
                    d = Math.atan2(Math.sin(d), Math.cos(d));
                    if (Math.abs(d) > 2e-3) phaseErrors++;
                }
                if (lastGain >= 0 && (k > 0 || contiguous) && Math.abs(gain - lastGain) > 0.0016) gainJumps++;
                lastGain = gain;
                if (Math.abs(gain - 1) < 1e-3) full++;
                else if (Math.abs(gain - 0.25) < 1e-3) quarter++;
                else if (gain < 1e-4) silent++;
            }
            lastEnd = t + n;
            frames += n;
            framesSinceLastStart += n;
            jitter.put(t, s, n);
            owed += n * (1 + 300e-6);
            while (owed >= 192) {
                owed -= 192;
                int made = jitter.pull(out, 192);
                for (int i = 0; i < made; i++) {
                    if (Math.abs(out[2 * i] - lastOut) > 0.08f) clicks++;
                    lastOut = out[2 * i];
                }
            }
            if (first && !latencySent && frames >= 48000) {
                latencySent = true;
                try {
                    session.sendLatency(4800);
                } catch (IOException e) {
                    throw new RuntimeException(e);
                }
            }
            if (first && starts >= 3 && framesSinceLastStart >= 24000) throw new Done();
        }
    }

    private static void live(int port, boolean relay, boolean mic) throws Exception {
        // Session 1: the timeline up to the third START, then we hang up.
        SocketChannel c1 = connect(port);
        AudioPeer.Session s1 = new AudioPeer.Session(channel(c1), mic);
        AudioPeer.Hello h1 = s1.handshake();
        check(h1.input() && s1.input() == mic, "the guest has the microphone; the session uses it only when we offer ours");
        System.out.println("AudioPeerTest: session 1: " + h1 + ", host ticks " + h1.ticksPerSecond + "/s");
        check(h1.periodFrames >= 10923 && h1.ticksPerSecond > 0, "HELLO period and clock");
        check(((h1.flags & AudioPeer.HELLO_RELAY) != 0) == relay, "HELLO says " + (relay ? "relay" : "direct"));
        check((h1.flags & AudioPeer.HELLO_RUNNING) == 0, "IO not running before we connect");
        Checker a = new Checker(s1, true);
        try {
            s1.run(a);
            check(false, "session 1 ended early");
        } catch (Done expected) {
        } catch (EOFException e) {
            check(false, "session 1: the plug-in closed the connection");
        }
        a.stopFeeding();
        c1.close();
        System.out.println("AudioPeerTest: session 1: microphone: MIC records \"" + a.mics + "\", " + s1.micRecords + " records, "
                + s1.micFrames + " frames sent");
        check(a.mics.toString().equals(mic ? "101" : ""), "MIC 1, 0, 1 as input IO starts, stops, starts: \"" + a.mics + "\"");
        check(mic ? s1.micFrames > 3 * 48000 : s1.micFrames == 0, "microphone frames sent in session 1: " + s1.micFrames);
        System.out.printf(java.util.Locale.ROOT, "AudioPeerTest: session 1: %d records, %.2f s; starts %d, stops %d, gaps %s, rewinds %d; "
                        + "gain 1: %d frames, 0.25: %d, silent: %d; phase errors %d, gain jumps %d; jitter: %s, clicks %d%n",
                s1.records, a.frames / 48000.0, a.starts, a.stops, a.gaps, a.rewinds, a.full, a.quarter, a.silent, a.phaseErrors,
                a.gainJumps, a.jitter.stats(), a.clicks);
        check(a.phaseErrors == 0, "every frame at its sample time's phase, left sin and right cos");
        check(a.gainJumps == 0, "volume and mute changes ramp without jumps");
        check(a.full > 48000 * 3 / 2 && a.quarter > 48000 * 3 / 4 && a.silent > 48000 / 4, "volume 1, volume 0.5 (gain 0.25), muted");
        check(a.gaps.size() == 1 && a.gaps.get(0) == 512, "one gap of 512 frames: " + a.gaps);
        check(a.starts == 3 && a.stops >= 1, "START after connecting, after the reconfiguration, after StopIO/StartIO");
        check(a.jitter.gapFrames == 512, "the jitter buffer filled the gap with 512 frames of silence");
        check(a.clicks < 20, "the jitter buffer's output has no more clicks than starts and gaps explain: " + a.clicks);

        // Session 2: connect again while macOS plays.
        SocketChannel c2 = connect(port);
        AudioPeer.Session s2 = new AudioPeer.Session(channel(c2), mic);
        AudioPeer.Hello h2 = s2.handshake();
        System.out.println("AudioPeerTest: session 2: " + h2);
        check((h2.flags & AudioPeer.HELLO_RUNNING) != 0, "session 2 starts while IO runs");
        Checker b = new Checker(s2, false);
        try {
            s2.run(b);
        } catch (EOFException expected) {
        }
        b.stopFeeding();
        c2.close();
        System.out.printf(java.util.Locale.ROOT, "AudioPeerTest: session 2: %d records, %.2f s; starts %d, stops %d, phase errors %d; "
                        + "MIC records \"%s\", %d microphone frames sent%n",
                s2.records, b.frames / 48000.0, b.starts, b.stops, b.phaseErrors, b.mics, s2.micFrames);
        check(b.mics.toString().startsWith(mic ? "1" : "x") || (!mic && b.mics.length() == 0),
                "session 2: MIC 1 at once while input IO runs: \"" + b.mics + "\"");
        check(mic ? s2.micFrames > 48000 / 2 : s2.micFrames == 0, "microphone frames sent in session 2: " + s2.micFrames);
        check(b.starts == 1 && b.stops == 1, "session 2: START at once, STOP at the end");
        check(b.frames > 48000 / 2 && b.phaseErrors == 0 && b.gainJumps == 0, "session 2's sound");
    }
}

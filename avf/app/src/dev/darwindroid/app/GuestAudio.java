// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioRouting;
import android.media.AudioTimestamp;
import android.media.AudioTrack;
import android.media.MediaRecorder;
import android.media.audiofx.AcousticEchoCanceler;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.EOFException;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.util.Locale;

/**
 * The guest's sound on the tablet (avf/docs/reports/audio-bluetooth.md). Once the VM runs it connects to the guest's AF_VSOCK port 5200,
 * where the DarwinDroidAudio plug-in in coreaudiod (or ddaudio-relay for it) listens, and plays the 48 kHz stereo float stream with an
 * AudioTrack in low-latency mode. The AudioTrack follows Android's media route, so the sound goes to the speaker or to the Bluetooth
 * headphones paired to the tablet, and moves when the route changes. AudioPeer.Jitter holds about 40 ms (intent extra audiolatency=MS),
 * more while the guest sends late (up to 200 ms), and follows the guest's clock; the output buffer grows by a burst when Android
 * reports an underrun. While macOS plays nothing the track is
 * paused. The app's latency goes back to the guest, which reports it as the device's latency.
 *
 * The tablet's microphone goes the other way (avf/docs/reports/audio-mic.md): while macOS runs input IO on "Tablet Microphone" the
 * guest sends MIC 1, and only then is an AudioRecord open (48 kHz mono, VOICE_COMMUNICATION so that Android cancels the echo of the
 * guest's own sound from the speaker), so Android's microphone indicator is on exactly while a Mac app records. Its 10 ms reads
 * go to the guest as they are; the guest follows the tablet's capture clock. RECORD_AUDIO is asked for the first time the guest
 * wants the microphone. Intent extra mic=0 keeps it closed, mic=mic records the plain MIC source with AcousticEchoCanceler instead
 * (mic=voice is the default).
 *
 * On by default for the macOS VM: intent extra audio=0 turns it off, audio=PORT moves it. Lines go to logcat (tag DarwinDroid, "audio:"),
 * files/audio.txt, and the main ones to the status line. A session ends when either side closes (coreaudiod restarting, the guest
 * shutting down); the app connects again every second.
 */
final class GuestAudio {
    private static final long RETRY_MS = 1000, IDLE_PAUSE_NS = 2_000_000_000L;
    private static final int MIC_READ_FRAMES = AudioPeer.RATE / 100, PERMISSION_REQUEST = 5200;
    private static GuestAudio instance;
    private static volatile String micSource = "voice";   // "0", "voice" or "mic"
    private static boolean permissionAsked;               // once per process: Android shows the dialog, the user answers

    private final Context context;
    private final VmRunner runner;
    private final int port;
    private final VmRunner.Listener listener;
    private final AudioPeer.Jitter jitter;
    private final PrintWriter file;
    private volatile boolean stopped;
    private volatile AudioPeer.Session session;
    private volatile ParcelFileDescriptor connection;
    private Thread net, out, mic;
    private final Activity activity;            // for the RECORD_AUDIO dialog; null when started without one
    private final Object micLock = new Object();
    private AudioPeer.Session micWanted;        // the session whose guest runs input IO, under micLock

    private GuestAudio(Context context, VmRunner runner, int port, int targetMs, VmRunner.Listener listener) throws IOException {
        this.context = context.getApplicationContext();
        this.activity = context instanceof Activity ? (Activity) context : null;
        this.runner = runner;
        this.port = port;
        this.listener = listener;
        this.jitter = new AudioPeer.Jitter(targetMs * AudioPeer.RATE / 1000);
        this.file = new PrintWriter(new FileOutputStream(new File(context.getFilesDir(), "audio.txt"), true), true);
    }

    /** Starts (or moves to another port) the guest's sound; port 0 stops it. */
    static synchronized void start(Context context, VmRunner runner, int port, int targetMs, VmRunner.Listener listener) {
        if (instance != null && instance.port == port && instance.runner == runner) return;
        stop();
        if (port == 0) return;
        if (port < 1024) {   // virtmgr refuses privileged ports
            listener.onState("audio: port " + port + " not allowed (1024 or more)");
            return;
        }
        // The tablet's volume keys (GuestInput leaves them to Android) set the media volume, which this stream plays at, even
        // while nothing plays.
        if (context instanceof android.app.Activity) ((android.app.Activity) context).setVolumeControlStream(AudioManager.STREAM_MUSIC);
        if (context instanceof Activity) setMicSource(((Activity) context).getIntent().getStringExtra("mic"));
        try {
            instance = new GuestAudio(context, runner, port, Math.max(10, Math.min(500, targetMs)), listener);
            instance.begin();
        } catch (IOException e) {
            listener.onState("audio: " + e);
        }
    }

    /** Intent extra mic: 0 keeps the tablet's microphone closed, voice (default) or mic picks the source; from the next opening on. */
    static void setMicSource(String value) {
        if (value == null) return;
        value = value.trim();
        micSource = value.equals("0") || value.equals("mic") ? value : "voice";
        Log.i(MainActivity.TAG, "audio: mic: source " + micSource);
    }

    static synchronized void stop() {
        GuestAudio a = instance;
        instance = null;
        if (a == null) return;
        a.stopped = true;
        ParcelFileDescriptor c = a.connection;
        try {
            if (c != null) c.close();   // ends the session's blocking read
        } catch (IOException ignored) {
        }
        synchronized (a.jitter) {
            a.jitter.notifyAll();
        }
        synchronized (a.micLock) {
            a.micWanted = null;
            a.micLock.notifyAll();
        }
        if (a.net != null) a.net.interrupt();
    }

    private void begin() {
        line("waiting for the guest on vsock port " + port + ", jitter buffer " + jitter.target() * 1000 / AudioPeer.RATE + " ms ("
                + new java.util.Date() + ")", true);
        net = new Thread(this::netLoop, "darwindroid-audio-net");
        net.setDaemon(true);
        net.start();
        out = new Thread(this::outLoop, "darwindroid-audio-out");
        out.setDaemon(true);
        out.start();
        mic = new Thread(this::micLoop, "darwindroid-audio-mic");
        mic.setDaemon(true);
        mic.start();
    }

    private void line(String text, boolean status) {
        Log.i(MainActivity.TAG, "audio: " + text);
        file.println(text);
        if (status) listener.onState("audio: " + text);
    }

    // ---- the guest's side ----

    private void netLoop() {
        long nextReport = 0;
        AudioPeer.Events events = new AudioPeer.Events() {
            @Override public void onStart(long sampleTime) { jitter.start(); }
            @Override public void onStop(long sampleTime) { jitter.stop(); }
            @Override public void onPcm(long sampleTime, float[] samples, int frames) { jitter.put(sampleTime, samples, frames); }
            @Override public void onMic(boolean open) { wantMic(open ? session : null); }
        };
        while (!stopped) {
            ParcelFileDescriptor pfd = null;
            try {
                if (runner.isRunning()) pfd = runner.connectVsock(port);
            } catch (Exception e) {
                // Refused: nothing listens yet (coreaudiod has not loaded the plug-in, or it is restarting), or the VM is not up.
                if (System.currentTimeMillis() >= nextReport) {
                    Log.i(MainActivity.TAG, "audio: port " + port + " not ready: " + e);
                    nextReport = System.currentTimeMillis() + 60_000;
                }
            }
            if (pfd == null) {
                try {
                    Thread.sleep(RETRY_MS);
                } catch (InterruptedException e) {
                    return;
                }
                continue;
            }
            connection = pfd;
            long t0 = System.nanoTime();
            AudioPeer.Session s = new AudioPeer.Session(channel(pfd.getFileDescriptor()));
            String end;
            try {
                AudioPeer.Hello hello = s.handshake();
                line("connected: " + hello, true);
                session = s;
                s.run(events);
                end = "closed";
            } catch (EOFException e) {
                end = "the guest closed the connection";
            } catch (IOException e) {
                end = stopped ? "stopped" : e.toString();
            }
            session = null;
            connection = null;
            wantMic(null);
            jitter.stop();
            try {
                pfd.close();
            } catch (IOException ignored) {
            }
            line(String.format(Locale.ROOT, "session ended after %.1f s (%s): %d records, %.1f s of sound, %.1f s of microphone; %s",
                    (System.nanoTime() - t0) / 1e9, end, s.records, s.pcmFrames / (double) AudioPeer.RATE,
                    s.micFrames / (double) AudioPeer.RATE, jitter.stats()), true);
            nextReport = 0;
        }
    }

    private static AudioPeer.Channel channel(FileDescriptor fd) {
        return new AudioPeer.Channel() {
            @Override
            public int read(ByteBuffer buffer) throws IOException {
                try {
                    int n = Os.read(fd, buffer);
                    return n == 0 ? -1 : n;
                } catch (ErrnoException e) {
                    throw e.rethrowAsIOException();
                }
            }

            @Override
            public int write(ByteBuffer buffer) throws IOException {
                try {
                    return Os.write(fd, buffer);
                } catch (ErrnoException e) {
                    throw e.rethrowAsIOException();
                }
            }
        };
    }

    // ---- the tablet's microphone ----

    private void wantMic(AudioPeer.Session s) {
        synchronized (micLock) {
            micWanted = s;
            micLock.notifyAll();
        }
    }

    private boolean micWantedBy(AudioPeer.Session s) {
        synchronized (micLock) {
            return !stopped && micWanted == s;
        }
    }

    private static void micState(AudioPeer.Session s, int state) {
        try {
            s.sendMicState(state);
        } catch (IOException ignored) {   // the session is ending; its reader sees it
        }
    }

    /** Waits until the guest runs input IO, then records for as long as it does; nothing is open in between. */
    private void micLoop() {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO);
        AudioPeer.Session told = null;   // the session we last told why its microphone stays closed
        try {
            while (!stopped) {
                AudioPeer.Session s;
                synchronized (micLock) {
                    while (!stopped && micWanted == null) micLock.wait();
                    s = micWanted;
                }
                if (s == null) continue;
                String why = null;
                int state = 0;
                if (micSource.equals("0")) {
                    why = "the guest wants the microphone, but it is off (mic=0)";
                    state = AudioPeer.MIC_OFF;
                } else if (context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
                    why = "the guest wants the microphone: waiting for the RECORD_AUDIO permission";
                    state = AudioPeer.MIC_NO_PERMISSION;
                    askPermission();
                }
                if (why == null) {
                    told = null;
                    record(s);
                    continue;
                }
                if (told != s) {
                    told = s;
                    line("mic: " + why, true);
                    micState(s, state);
                }
                synchronized (micLock) {   // look again soon: the user may be answering the dialog
                    if (!stopped && micWanted == s) micLock.wait(500);
                }
            }
        } catch (InterruptedException ignored) {
        }
    }

    private void askPermission() {
        synchronized (GuestAudio.class) {
            if (permissionAsked || activity == null) return;
            permissionAsked = true;
        }
        activity.runOnUiThread(() -> {
            try {
                activity.requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, PERMISSION_REQUEST);
            } catch (RuntimeException e) {
                line("mic: cannot ask for RECORD_AUDIO: " + e, true);
            }
        });
    }

    private AudioRecord openRecord() {
        boolean voice = !micSource.equals("mic");
        int min = AudioRecord.getMinBufferSize(AudioPeer.RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        AudioRecord r = new AudioRecord.Builder()
                .setAudioSource(voice ? MediaRecorder.AudioSource.VOICE_COMMUNICATION : MediaRecorder.AudioSource.MIC)
                .setAudioFormat(new AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(AudioPeer.RATE)
                        .setChannelMask(AudioFormat.CHANNEL_IN_MONO)
                        .build())
                .setBufferSizeInBytes(Math.max(min, MIC_READ_FRAMES * 4 * 2))
                .build();
        if (r.getState() != AudioRecord.STATE_INITIALIZED) {
            r.release();
            throw new IllegalStateException("AudioRecord not initialized");
        }
        return r;
    }

    /** One opening of the microphone: from the guest's MIC 1 to its MIC 0, the end of the session, or an error. */
    private void record(AudioPeer.Session s) throws InterruptedException {
        AudioRecord r = null;
        AcousticEchoCanceler echo = null;
        long frames = 0, t0 = System.nanoTime();
        int peak = 0;
        boolean failed = false;
        String end = "the guest stopped input";
        try {
            r = openRecord();
            // The speaker plays the guest's sound while we record. VOICE_COMMUNICATION brings Android's own canceller; asking for
            // the effect as well turns it on where the source alone does not (and is all the plain MIC source gets).
            String canceller = "none";
            if (AcousticEchoCanceler.isAvailable()) {
                echo = AcousticEchoCanceler.create(r.getAudioSessionId());
                if (echo != null) {
                    if (!echo.getEnabled()) echo.setEnabled(true);
                    canceller = echo.getEnabled() ? "on" : "refused";
                }
            }
            r.startRecording();
            if (r.getRecordingState() != AudioRecord.RECORDSTATE_RECORDING) throw new IllegalStateException("AudioRecord did not start");
            line(String.format(Locale.ROOT, "mic: recording %d Hz mono from %s, source %s, echo canceller %s, buffer %d frames",
                    r.getSampleRate(), describe(r.getRoutedDevice()), micSource.equals("mic") ? "MIC" : "VOICE_COMMUNICATION", canceller,
                    r.getBufferSizeInFrames()), true);
            micState(s, AudioPeer.MIC_RECORDING);
            short[] pcm = new short[MIC_READ_FRAMES];
            float[] samples = new float[MIC_READ_FRAMES];
            t0 = System.nanoTime();
            while (micWantedBy(s)) {
                int n = r.read(pcm, 0, pcm.length, AudioRecord.READ_BLOCKING);
                if (n < 0) throw new IllegalStateException("AudioRecord.read " + n);
                for (int i = 0; i < n; i++) {
                    samples[i] = pcm[i] / 32768f;
                    peak = Math.max(peak, Math.abs(pcm[i]));
                }
                if (!s.sendMic(frames, samples, 0, n)) break;
                frames += n;
            }
        } catch (IOException e) {
            end = "the session ended";
        } catch (RuntimeException e) {   // no microphone, another app holds it, the permission went away
            end = e.toString();
            failed = true;
        } finally {
            if (echo != null) echo.release();
            if (r != null) {
                try {
                    r.stop();
                } catch (IllegalStateException ignored) {
                }
                r.release();
            }
        }
        double seconds = (System.nanoTime() - t0) / 1e9;
        line(String.format(Locale.ROOT, "mic: closed after %.1f s (%s): %d frames (%.0f Hz by the tablet's clock), peak %.1f dBFS",
                seconds, end, frames, seconds > 1 ? frames / seconds : 0, peak > 0 ? 20 * Math.log10(peak / 32768.0) : -120.0), true);
        micState(s, failed ? AudioPeer.MIC_FAILED : AudioPeer.MIC_CLOSED);
        if (failed) Thread.sleep(RETRY_MS);   // micLoop opens it again while the guest still wants it
    }

    // ---- the tablet's side ----

    private int burstFrames() {
        try {
            String s = context.getSystemService(AudioManager.class).getProperty(AudioManager.PROPERTY_OUTPUT_FRAMES_PER_BUFFER);
            int n = s != null ? Integer.parseInt(s) : 0;
            if (n >= 32 && n <= 4096) return n;
        } catch (RuntimeException ignored) {
        }
        return 192;
    }

    private AudioTrack openTrack(int burst) {
        int min = AudioTrack.getMinBufferSize(AudioPeer.RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_FLOAT);
        AudioTrack t = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build())
                .setAudioFormat(new AudioFormat.Builder()
                        .setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                        .setSampleRate(AudioPeer.RATE)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                        .build())
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .setBufferSizeInBytes(Math.max(min, burst * 16 * AudioPeer.FRAME_BYTES))
                .build();
        int size = t.setBufferSizeInFrames(burst * 3);
        t.addOnRoutingChangedListener((AudioRouting.OnRoutingChangedListener) router ->
                line("route: " + describe(router.getRoutedDevice()), true), new Handler(Looper.getMainLooper()));
        line(String.format(Locale.ROOT, "output: AudioTrack %d Hz float stereo, %s, burst %d frames, buffer %d of %d frames",
                t.getSampleRate(), t.getPerformanceMode() == AudioTrack.PERFORMANCE_MODE_LOW_LATENCY ? "low latency" : "normal latency",
                burst, size, t.getBufferCapacityInFrames()), false);
        return t;
    }

    private static String describe(AudioDeviceInfo d) {
        if (d == null) return "none";
        String type;
        switch (d.getType()) {
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER: type = "speaker"; break;
            case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP: type = "Bluetooth A2DP"; break;
            case AudioDeviceInfo.TYPE_BLE_HEADSET: type = "Bluetooth LE headset"; break;
            case AudioDeviceInfo.TYPE_BLE_SPEAKER: type = "Bluetooth LE speaker"; break;
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO: type = "Bluetooth SCO"; break;
            case AudioDeviceInfo.TYPE_WIRED_HEADPHONES: type = "wired headphones"; break;
            case AudioDeviceInfo.TYPE_WIRED_HEADSET: type = "wired headset"; break;
            case AudioDeviceInfo.TYPE_USB_HEADSET: type = "USB headset"; break;
            case AudioDeviceInfo.TYPE_USB_DEVICE: type = "USB device"; break;
            case AudioDeviceInfo.TYPE_HDMI: type = "HDMI"; break;
            case AudioDeviceInfo.TYPE_BUILTIN_MIC: type = "built-in microphone"; break;
            default: type = "type " + d.getType(); break;
        }
        return type + " \"" + d.getProductName() + "\"";
    }

    private void outLoop() {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO);
        int burst = burstFrames();
        float[] buffer = new float[burst * AudioPeer.CHANNELS];
        AudioTrack track = null;
        AudioTimestamp ts = new AudioTimestamp();
        boolean playing = false;
        long written = 0, reported = -1, nextTune = 0, nextLatency = 0, nextStats = 0;
        int underruns = 0;
        try {
            while (!stopped) {
                if (!jitter.active() && jitter.idleNanos() > IDLE_PAUSE_NS) {
                    if (playing) {
                        track.pause();
                        track.flush();
                        playing = false;
                        written = 0;
                        Log.i(MainActivity.TAG, "audio: idle, output paused; " + jitter.stats());
                    }
                    synchronized (jitter) {
                        while (!stopped && !jitter.active()) jitter.wait(1000);
                    }
                    continue;
                }
                if (track == null) {
                    try {
                        track = openTrack(burst);
                        underruns = track.getUnderrunCount();
                    } catch (RuntimeException e) {
                        line("output: AudioTrack failed: " + e, true);
                        Thread.sleep(RETRY_MS);
                        continue;
                    }
                }
                if (!playing) {
                    track.play();
                    playing = true;
                    line("playing on " + describe(track.getRoutedDevice()), false);
                }
                jitter.pull(buffer, burst);
                int n = track.write(buffer, 0, buffer.length, AudioTrack.WRITE_BLOCKING);
                if (n < 0) {   // ERROR_DEAD_OBJECT and the like: open a new track
                    line("output: write failed (" + n + "), opening the output again", true);
                    track.release();
                    track = null;
                    playing = false;
                    written = 0;
                    continue;
                }
                written += n / AudioPeer.CHANNELS;
                long now = System.nanoTime();
                if (now >= nextTune) {   // Android's underruns: one more burst of buffer, up to the capacity
                    nextTune = now + 500_000_000L;
                    int u = track.getUnderrunCount();
                    if (u > underruns) {
                        int size = track.getBufferSizeInFrames();
                        if (size + burst <= track.getBufferCapacityInFrames()) {
                            size = track.setBufferSizeInFrames(size + burst);
                            line(String.format(Locale.ROOT, "output: %d underruns, buffer now %d frames", u - underruns, size), false);
                        }
                        underruns = u;
                    }
                }
                if (now >= nextLatency && track.getTimestamp(ts)) {
                    nextLatency = now + 2_000_000_000L;
                    long played = ts.framePosition + (now - ts.nanoTime) * AudioPeer.RATE / 1_000_000_000L;
                    long pipeline = written - played;
                    AudioPeer.Session s = session;
                    if (pipeline >= 0 && pipeline < AudioPeer.RATE && s != null) {
                        long latency = pipeline + jitter.target();
                        if (reported < 0 || Math.abs(latency - reported) > AudioPeer.RATE / 100) {
                            reported = latency;
                            line(String.format(Locale.ROOT, "latency %.1f ms (jitter buffer %.1f, output %.1f) on %s",
                                    latency * 1000.0 / AudioPeer.RATE, jitter.target() * 1000.0 / AudioPeer.RATE,
                                    pipeline * 1000.0 / AudioPeer.RATE, describe(track.getRoutedDevice())), true);
                            try {
                                s.sendLatency(latency);
                            } catch (IOException ignored) {   // the session is ending; the reader sees it
                            }
                        }
                    }
                }
                if (now >= nextStats) {
                    nextStats = now + 10_000_000_000L;
                    Log.i(MainActivity.TAG, "audio: " + jitter.stats() + ", output buffer " + track.getBufferSizeInFrames() + " frames");
                }
            }
        } catch (InterruptedException ignored) {
        } finally {
            if (track != null) track.release();
        }
    }
}

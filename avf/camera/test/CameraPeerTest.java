// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

/**
 * The app's CameraPeer against a host build of the guest's DarwinDroidCamera in its test mode (run-host-test.sh): the test writes "open",
 * "close" on DarwinDroidCamera's stdin where a Mac app would start and stop the stream, plays the app on the socket, and reads on
 * DarwinDroidCamera's stdout what would have gone to the Mac apps.
 *
 *   CameraPeerTest PORT DDCAMERA
 */
public final class CameraPeerTest {
    private static int failures;
    private static int port;
    private static final LinkedBlockingQueue<String> guest = new LinkedBlockingQueue<>();   // DarwinDroidCamera's stdout
    private static OutputStream commands;

    private static void check(boolean ok, String what) {
        System.out.println((ok ? "ok   " : "FAIL ") + what);
        if (!ok) failures++;
    }

    /** The next line of the guest that starts with prefix, within a time; lines before it are dropped. */
    private static String expect(String prefix, long ms) throws InterruptedException {
        long end = System.currentTimeMillis() + ms;
        for (;;) {
            String line = guest.poll(Math.max(1, end - System.currentTimeMillis()), TimeUnit.MILLISECONDS);
            if (line == null) return null;
            if (line.startsWith(prefix)) return line;
        }
    }

    private static void command(String text) throws IOException {
        commands.write((text + "\n").getBytes(StandardCharsets.US_ASCII));
        commands.flush();
    }

    /** The app's end of one connection: the events of Session.run in a queue. */
    private static final class App implements AutoCloseable {
        final Socket socket;
        final CameraPeer.Session session;
        final LinkedBlockingQueue<Object> events = new LinkedBlockingQueue<>();   // a Request, "close", or the IOException at the end

        App(int cameras) throws IOException {
            socket = new Socket(InetAddress.getLoopbackAddress(), port);
            session = new CameraPeer.Session(socket.getInputStream(), socket.getOutputStream());
            session.hello(cameras);
            Thread t = new Thread(() -> {
                try {
                    session.run(new CameraPeer.Events() {
                        @Override public void onOpen(CameraPeer.Request r) { events.add(r); }
                        @Override public void onClose() { events.add("close"); }
                    });
                } catch (IOException e) {
                    events.add(e);
                }
            });
            t.setDaemon(true);
            t.start();
        }

        Object next(long ms) throws InterruptedException {
            return events.poll(ms, TimeUnit.MILLISECONDS);
        }

        @Override
        public void close() throws IOException {
            socket.close();
        }
    }

    private static byte[] picture(int width, int height, int luma) {
        byte[] p = new byte[CameraPeer.frameBytes(width, height)];
        java.util.Arrays.fill(p, 0, width * height, (byte) luma);
        java.util.Arrays.fill(p, width * height, p.length, (byte) 128);
        return p;
    }

    // ---- pack ----

    private static void packs() {
        int w = 6, h = 4;
        for (int layout = 0; layout < 3; layout++) {       // planar; interleaved Cb first; interleaved Cr first
            for (int turned = 0; turned < 2; turned++) {
                int yStride = 8, cStride = layout == 0 ? 5 : 8, pixel = layout == 0 ? 1 : 2;
                ByteBuffer y = ByteBuffer.allocate(yStride * h);
                for (int r = 0; r < h; r++) for (int c = 0; c < yStride; c++) y.put(r * yStride + c, (byte) (c < w ? 10 * r + c : 99));
                ByteBuffer cb, cr;
                if (layout == 0) {
                    cb = ByteBuffer.allocate(cStride * h / 2);
                    cr = ByteBuffer.allocate(cStride * h / 2);
                    for (int r = 0; r < h / 2; r++) {
                        for (int c = 0; c < cStride; c++) {
                            cb.put(r * cStride + c, (byte) (c < w / 2 ? 100 + 10 * r + c : 99));
                            cr.put(r * cStride + c, (byte) (c < w / 2 ? 200 + 10 * r + c : 99));
                        }
                    }
                } else {
                    // One buffer, the two planes a byte apart, the last row ending with the last sample, as devices give them.
                    byte[] both = new byte[cStride * (h / 2 - 1) + w];
                    java.util.Arrays.fill(both, (byte) 99);
                    for (int r = 0; r < h / 2; r++) {
                        for (int c = 0; c < w / 2; c++) {
                            both[r * cStride + 2 * c + (layout == 1 ? 0 : 1)] = (byte) (100 + 10 * r + c);
                            both[r * cStride + 2 * c + (layout == 1 ? 1 : 0)] = (byte) (200 + 10 * r + c);
                        }
                    }
                    ByteBuffer first = ByteBuffer.wrap(both, 0, both.length - 1).slice();
                    ByteBuffer second = ByteBuffer.wrap(both, 1, both.length - 1).slice();
                    cb = layout == 1 ? first : second;
                    cr = layout == 1 ? second : first;
                }
                byte[] out = new byte[CameraPeer.frameBytes(w, h)];
                CameraPeer.pack(y, yStride, cb, cr, cStride, pixel, w, h, turned == 1, out);
                boolean ok = true;
                for (int r = 0; r < h; r++) {
                    for (int c = 0; c < w; c++) {
                        int sr = turned == 1 ? h - 1 - r : r, sc = turned == 1 ? w - 1 - c : c;
                        ok &= out[r * w + c] == (byte) (10 * sr + sc);
                    }
                }
                for (int r = 0; r < h / 2; r++) {
                    for (int c = 0; c < w / 2; c++) {
                        int sr = turned == 1 ? h / 2 - 1 - r : r, sc = turned == 1 ? w / 2 - 1 - c : c;
                        ok &= out[w * h + r * w + 2 * c] == (byte) (100 + 10 * sr + sc);
                        ok &= out[w * h + r * w + 2 * c + 1] == (byte) (200 + 10 * sr + sc);
                    }
                }
                check(ok, "pack: " + new String[] {"planar chroma", "interleaved, Cb first", "interleaved, Cr first"}[layout]
                        + (turned == 1 ? ", turned 180" : ""));
            }
        }
    }

    // ---- against DarwinDroidCamera ----

    private static void live() throws Exception {
        CameraPeer.Request hd = new CameraPeer.Request();

        try (App app = new App(CameraPeer.FRONT | CameraPeer.BACK)) {
            check("session cameras 3".equals(expect("session", 3000)), "hello both ways, the guest knows the tablet's cameras");
            check(app.session.guestVersion == 1 && (app.session.guestCodecs & CameraPeer.NV12) != 0, "the guest's hello: version 1, NV12");
            check(app.next(300) == null, "no OPEN while no Mac app streams");

            command("open 1280 720");
            Object o = app.next(3000);
            check(o instanceof CameraPeer.Request, "OPEN when a Mac app starts the stream");
            if (o instanceof CameraPeer.Request) hd = (CameraPeer.Request) o;
            check(hd.width == 1280 && hd.height == 720 && hd.fps == 30 && hd.codec == CameraPeer.NV12 && hd.facing == 0,
                    "it asks for 1280x720 at 30 fps, NV12, the app's choice of camera");
            check(expect("sample 1280x720 dark", 2000) != null, "dark frames before the camera opens");

            app.session.sendFormat(CameraPeer.NO_PERMISSION, hd, 0, 0);
            check("format 1 1280x720 30 1 0 0".equals(expect("format", 3000)), "FORMAT: waiting for the permission");
            app.session.sendFrame(1, 1, picture(1280, 720, 7), CameraPeer.frameBytes(1280, 720));
            check(expect("frame", 400) == null, "a frame without an OK format is refused");

            app.session.sendFormat(CameraPeer.OK, hd, CameraPeer.FRONT, 0);
            check("format 0 1280x720 30 1 1 0".equals(expect("format", 3000)), "FORMAT: open, front camera");
            boolean all = true;
            for (int i = 1; i <= 30; i++) {
                app.session.sendFrame(1000L * i, i, picture(1280, 720, 40 + i), CameraPeer.frameBytes(1280, 720));
                all &= ("frame " + i + " sample 1280x720 picture first-luma " + (40 + i)).equals(expect("frame", 3000));
            }
            check(all, "30 frames arrive in order as 1280x720 sample buffers with their pictures");

            byte[] small = picture(640, 480, 9);
            app.session.sendFrame(1, 31, small, small.length);
            check(expect("frame", 400) == null, "a frame of another size is refused");
            check(expect("sample 1280x720 dark", 2000) != null, "dark frames again when the frames stop");

            // A record of a type this guest does not know is skipped.
            ByteBuffer unknown = ByteBuffer.allocate(12).order(ByteOrder.LITTLE_ENDIAN).putInt(77).putInt(4).putInt(5);
            app.socket.getOutputStream().write(unknown.array());
            app.session.sendFrame(2, 32, picture(1280, 720, 50), CameraPeer.frameBytes(1280, 720));
            check("frame 32 sample 1280x720 picture first-luma 50".equals(expect("frame", 3000)), "an unknown record is skipped");

            command("close");
            check("close".equals(app.next(3000)), "CLOSE when the last Mac app stops");

            command("open 640 480");
            o = app.next(3000);
            check(o instanceof CameraPeer.Request && ((CameraPeer.Request) o).width == 640 && ((CameraPeer.Request) o).height == 480,
                    "OPEN in the other format, 640x480");
            CameraPeer.Request vga = (CameraPeer.Request) o;
            app.session.sendFormat(CameraPeer.OK, vga, CameraPeer.BACK, 0);
            app.session.sendFrame(3, 1, small, small.length);
            check("frame 1 sample 640x480 picture first-luma 9".equals(expect("frame", 3000)), "a 640x480 frame");

            // The app starts again (or another instance connects) while the Mac app still streams.
            try (App second = new App(CameraPeer.FRONT)) {
                Object end = app.next(3000);
                check(end instanceof IOException, "a new connection replaces the old one");
                o = second.next(3000);
                check(o instanceof CameraPeer.Request && ((CameraPeer.Request) o).width == 640, "the new session gets OPEN at once");
                second.session.sendFormat(CameraPeer.OK, vga, CameraPeer.FRONT, 0);
                second.session.sendFrame(4, 1, small, small.length);
                check("frame 1 sample 640x480 picture first-luma 9".equals(expect("frame", 3000)), "and its frames are taken");
            }
            check(expect("session ended", 3000) != null, "the guest notices the app's end");
            check(expect("sample 640x480 dark", 2000) != null, "dark frames while no app is connected");
            command("close");
        }

        // Not the app: the guest closes without an answer.
        try (Socket stranger = new Socket(InetAddress.getLoopbackAddress(), port)) {
            stranger.getOutputStream().write(ByteBuffer.allocate(24).order(ByteOrder.LITTLE_ENDIAN).putInt(CameraPeer.HELLO).putInt(16)
                    .putInt(0x12345678).putInt(1).putInt(0).putInt(1).array());
            stranger.setSoTimeout(3000);
            check(stranger.getInputStream().read() == -1, "a wrong hello: closed, nothing sent");
        }
        try (App app = new App(CameraPeer.FRONT)) {
            app.socket.getOutputStream().write(ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putInt(CameraPeer.FRAME)
                    .putInt(CameraPeer.MAX_RECORD + 1).array());
            check(app.next(3000) instanceof IOException, "a record over the limit ends the session");
        }

        // How fast the two ends are without the vsock: the bytes of 720p at 30 fps are 39.6 MiB/s.
        try (App app = new App(CameraPeer.FRONT)) {
            command("open 1280 720");
            Object o = app.next(3000);
            app.session.sendFormat(CameraPeer.OK, (CameraPeer.Request) o, CameraPeer.FRONT, 0);
            byte[] p = picture(1280, 720, 100);
            int frames = 300;
            long start = System.nanoTime();
            for (int i = 1; i <= frames; i++) app.session.sendFrame(i, i, p, p.length);
            boolean last = false;
            for (String line; (line = expect("frame", 5000)) != null;) {
                if (line.startsWith("frame " + frames + " ")) {
                    last = true;
                    break;
                }
            }
            double seconds = (System.nanoTime() - start) / 1e9;
            check(last, String.format("300 frames of 1280x720 through both ends on loopback: %.0f frames/s, %.0f MiB/s", frames / seconds,
                    frames * (double) p.length / (1 << 20) / seconds));
            command("close");
            check("close".equals(app.next(3000)), "CLOSE after the run");
        }
    }

    public static void main(String[] args) throws Exception {
        port = Integer.parseInt(args[0]);
        packs();
        Process process = new ProcessBuilder(args[1], "-n", "-p", args[0]).redirectError(ProcessBuilder.Redirect.INHERIT).start();
        commands = process.getOutputStream();
        Thread reader = new Thread(() -> {
            try (BufferedReader r = new BufferedReader(new InputStreamReader(process.getInputStream(), StandardCharsets.US_ASCII))) {
                for (String line; (line = r.readLine()) != null;) guest.add(line);
            } catch (IOException ignored) {
            }
        });
        reader.setDaemon(true);
        reader.start();
        try {
            Thread.sleep(500);   // until it listens
            live();
        } finally {
            command("quit");
            process.waitFor(5, TimeUnit.SECONDS);
            process.destroyForcibly();
        }
        System.out.println(failures == 0 ? "CameraPeerTest: PASS" : "CameraPeerTest: FAIL (" + failures + ")");
        System.exit(failures == 0 ? 0 : 1);
    }
}

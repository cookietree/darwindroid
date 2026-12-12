// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
package dev.darwindroid.app;

import java.awt.image.BufferedImage;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.SocketChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import javax.imageio.ImageIO;

/**
 * The app's ClipPeer against ddclipd on a desktop (run-host-test.sh): ddclipd runs on a named pasteboard over TCP, pbtool plays the
 * Mac's programs that copy and paste, and this plays the app.
 *
 *   ClipPeerTest PORT PBTOOL BOARD SCRATCH_DIR
 *
 * Every text carries MARK, which the script then looks for in ddclipd's log (it must not be there).
 */
public final class ClipPeerTest {
    private static final String MARK = "UXCMARK";
    private static int port, failures, checks;
    private static String pbtool, board;
    private static File scratch;

    private ClipPeerTest() {}

    /** One connection to ddclipd with its reader thread. */
    private static final class Conn implements AutoCloseable {
        final SocketChannel socket;
        final ClipPeer.Session session;
        final ClipPeer.Hello hello;
        final LinkedBlockingQueue<ClipPeer.Clip> clips = new LinkedBlockingQueue<>();
        final LinkedBlockingQueue<String> ended = new LinkedBlockingQueue<>();
        volatile boolean hold;   // the reader stops reading: what the guest sends backs up in the socket

        Conn() throws IOException {
            socket = SocketChannel.open(new InetSocketAddress("127.0.0.1", port));
            session = new ClipPeer.Session(new ClipPeer.Channel() {
                @Override public int read(ByteBuffer b) throws IOException {
                    while (hold) {
                        try {
                            Thread.sleep(20);
                        } catch (InterruptedException e) {
                            throw new IOException(e);
                        }
                    }
                    return socket.read(b);
                }
                @Override public int write(ByteBuffer b) throws IOException { return socket.write(b); }
            });
            hello = session.handshake();
            Thread t = new Thread(() -> {
                try {
                    session.run(clips::add);
                } catch (IOException e) {
                    ended.add(e.toString());
                }
            }, "reader");
            t.setDaemon(true);
            t.start();
        }

        ClipPeer.Clip next(long ms) throws InterruptedException {
            return clips.poll(ms, TimeUnit.MILLISECONDS);
        }

        @Override
        public void close() throws IOException {
            socket.close();
        }
    }

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) failures++;
        System.out.println((ok ? "ok    " : "FAIL  ") + what);
    }

    private static byte[] tool(byte[] stdin, String... arguments) throws IOException, InterruptedException {
        String[] command = new String[arguments.length + 2];
        command[0] = pbtool;
        command[1] = board;
        System.arraycopy(arguments, 0, command, 2, arguments.length);
        File in = new File(scratch, "pbtool-in"), out = new File(scratch, "pbtool-out");
        Files.write(in.toPath(), stdin != null ? stdin : new byte[0]);
        Process p = new ProcessBuilder(command).redirectInput(in).redirectOutput(out).redirectError(ProcessBuilder.Redirect.INHERIT).start();
        int status = p.waitFor();
        return status == 0 ? Files.readAllBytes(out.toPath()) : null;
    }

    private static String toolText(String... arguments) throws IOException, InterruptedException {
        byte[] b = tool(null, arguments);
        return b != null ? new String(b, StandardCharsets.UTF_8).trim() : null;
    }

    private static byte[] utf8(String s) {
        return s.getBytes(StandardCharsets.UTF_8);
    }

    private static ClipPeer.Clip text(String s) {
        ClipPeer.Clip c = new ClipPeer.Clip();
        c.text = utf8(s);
        return c;
    }

    private static byte[] png(int width, int height, int seed) throws IOException {
        BufferedImage image = new BufferedImage(width, height, BufferedImage.TYPE_INT_ARGB);
        for (int y = 0; y < height; y++) for (int x = 0; x < width; x++) image.setRGB(x, y, 0xff000000 | (x * 3 + seed) << 16 | (y * 5) << 8 | seed);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        ImageIO.write(image, "png", out);
        return out.toByteArray();
    }

    private static String size(byte[] image) throws IOException {
        BufferedImage i = image != null ? ImageIO.read(new ByteArrayInputStream(image)) : null;
        return i != null ? i.getWidth() + "x" + i.getHeight() : "none";
    }

    private static byte[] filled(int n, char c) {
        byte[] b = new byte[n];
        Arrays.fill(b, (byte) c);
        System.arraycopy(utf8(MARK), 0, b, 0, MARK.length());
        return b;
    }

    public static void main(String[] args) throws Exception {
        port = Integer.parseInt(args[0]);
        pbtool = args[1];
        board = args[2];
        scratch = new File(args[3]);

        // what the two sides agree on
        ClipPeer.Sync sync = new ClipPeer.Sync();
        check(sync.shouldSend(text("a")), "Sync: a new clip is sent");
        check(!sync.shouldSend(text("a")), "Sync: the same clip is not sent again");
        sync.applied(text("b"));
        check(!sync.shouldSend(text("b")), "Sync: a clip from the guest is not sent back");
        check(sync.shouldSend(text("a")), "Sync: an older clip copied again is sent");

        File pngFile = new File(scratch, "picture.png");
        byte[] picture = png(64, 48, 7);
        Files.write(pngFile.toPath(), picture);

        try (Conn c = new Conn()) {
            check(c.hello.version == 1 && c.hello.formats == ClipPeer.FORMATS && c.hello.maxPayload == ClipPeer.MAX_PAYLOAD
                    && !c.hello.pending(), "HELLO: " + c.hello);

            String toGuest = MARK + " from the tablet: 한글 ✓ 🙂\nsecond line";
            c.session.send(text(toGuest));
            Thread.sleep(300);
            check(toGuest.equals(new String(tool(null, "get-text"), StandardCharsets.UTF_8)), "app -> guest: text is on the pasteboard");
            check(c.next(1000) == null, "app -> guest: the text does not come back");

            String toApp = MARK + " from the Mac: 한글 ✓ 🙂";
            tool(utf8(toApp), "set-text");
            ClipPeer.Clip got = c.next(2000);
            check(got != null && toApp.equals(new String(got.text, StandardCharsets.UTF_8)) && got.png == null && !got.sensitive,
                    "guest -> app: text arrives (" + got + ")");

            ClipPeer.Clip image = new ClipPeer.Clip();
            image.png = picture;
            c.session.send(image);
            Thread.sleep(500);
            File back = new File(scratch, "back.png");
            check(tool(null, "get", "public.png", back.getPath()) != null && Arrays.equals(picture, Files.readAllBytes(back.toPath())),
                    "app -> guest: the PNG is on the pasteboard, byte for byte");
            String types = toolText("types");
            check(types.contains("public.tiff") && !types.contains("public.utf8-plain-text"), "app -> guest: a TIFF beside it, no text (" + types + ")");
            check(c.next(1000) == null, "app -> guest: the picture does not come back");

            tool(null, "set-tiff", pngFile.getPath());
            got = c.next(3000);
            check(got != null && got.text == null && "64x48".equals(size(got.png)), "guest -> app: a TIFF arrives as PNG (" + got + ", "
                    + size(got != null ? got.png : null) + ")");

            tool(utf8(MARK + " caption"), "set-png", pngFile.getPath(), "text");
            got = c.next(2000);
            check(got != null && got.text != null && Arrays.equals(got.png, picture), "guest -> app: text and PNG in one clip (" + got + ")");

            ClipPeer.Clip both = text(MARK + " both");
            both.png = png(20, 10, 3);
            c.session.send(both);
            Thread.sleep(500);
            types = toolText("types");
            check((MARK + " both").equals(toolText("get-text")) && types.contains("public.png"), "app -> guest: text and PNG in one clip (" + types + ")");

            tool(utf8(MARK + " password"), "set-text", "concealed");
            got = c.next(2000);
            check(got != null && got.sensitive, "guest -> app: a concealed clip is marked sensitive (" + got + ")");
            ClipPeer.Clip secret = text(MARK + " tablet password");
            secret.sensitive = true;
            c.session.send(secret);
            Thread.sleep(300);
            check(toolText("types").contains("org.nspasteboard.ConcealedType"), "app -> guest: a sensitive clip is marked concealed");
            check(c.next(700) == null, "app -> guest: the sensitive clip does not come back");

            tool(utf8(MARK + " passing"), "set-text", "transient");
            check(c.next(1000) == null, "guest -> app: a transient clip is not sent");

            tool(null, "set-file", pngFile.getPath());
            got = c.next(2000);
            check(got != null && got.png == null && "picture.png".equals(new String(got.text, StandardCharsets.UTF_8)),
                    "guest -> app: a copied file sends its name, not its icon (" + got + ")");

            String count = toolText("count");
            ClipPeer.Clip bad = new ClipPeer.Clip();
            bad.text = new byte[] {'a', (byte) 0xff, (byte) 0xfe, 'b'};
            c.session.send(bad);
            bad = new ClipPeer.Clip();
            bad.png = utf8("not a picture at all");
            c.session.send(bad);
            Thread.sleep(500);
            check(count.equals(toolText("count")), "app -> guest: bad UTF-8 and a bad PNG leave the pasteboard alone");

            // The largest record, both ways at once. The app does not read while the guest sends, so the guest's write stalls with
            // most of its 16 MiB unsent: it must go on reading the app's 16 MiB all the same (two blocking writers would deadlock).
            byte[] bigToApp = filled(ClipPeer.MAX_PAYLOAD, 'a'), bigToGuest = filled(ClipPeer.MAX_PAYLOAD, 'b');
            long t0 = System.nanoTime();
            c.hold = true;
            Thread.sleep(100);
            tool(bigToApp, "set-text");
            Thread.sleep(700);
            ClipPeer.Clip big = new ClipPeer.Clip();
            big.text = bigToGuest;
            c.session.send(big);
            byte[] onBoard = null;
            for (int i = 0; i < 40 && !Arrays.equals(onBoard, bigToGuest); i++) {
                Thread.sleep(250);
                onBoard = tool(null, "get-text");
            }
            check(Arrays.equals(onBoard, bigToGuest), "app -> guest: 16 MiB of text while the guest's own 16 MiB are stuck");
            c.hold = false;
            got = c.next(20000);
            check(got != null && Arrays.equals(got.text, bigToApp), String.format("guest -> app: its 16 MiB of text (%s; %.1f s for both)",
                    got, (System.nanoTime() - t0) / 1e9));
            check(c.next(1000) == null, "app -> guest: the 16 MiB do not come back");

            tool(filled(ClipPeer.MAX_PAYLOAD + 1, 'c'), "set-text");
            check(c.next(1500) == null, "guest -> app: text one byte over the limit is not sent");
            tool(utf8(MARK + " after the big one"), "set-text");
            got = c.next(2000);
            check(got != null && got.text.length < 100, "guest -> app: the session goes on after it (" + got + ")");

            // a record over the limit ends the session
            ByteBuffer h = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
            h.putInt(ClipPeer.CLIP).putInt(ClipPeer.MAX_PAYLOAD + 1).putInt(ClipPeer.FMT_TEXT).putInt(0).flip();
            c.socket.write(h);
            String end = c.ended.poll(2000, TimeUnit.MILLISECONDS);
            check(end != null && end.contains("EOF"), "app -> guest: a record over the limit ends the session (" + end + ")");
        }

        // copied while nobody was connected
        Thread.sleep(300);
        String away = MARK + " copied while away";
        tool(utf8(away), "set-text");
        try (Conn c = new Conn()) {
            check(c.hello.pending(), "reconnect: HELLO announces the clip copied meanwhile");
            ClipPeer.Clip got = c.next(2000);
            check(got != null && away.equals(new String(got.text, StandardCharsets.UTF_8)), "reconnect: it arrives (" + got + ")");
        }
        Thread.sleep(300);
        try (Conn c = new Conn()) {
            check(!c.hello.pending() && c.next(1000) == null, "reconnect: nothing is sent twice");
            // the app comes back (its process was restarted, say) while the old connection still stands
            try (Conn d = new Conn()) {
                String end = c.ended.poll(2000, TimeUnit.MILLISECONDS);
                check(end != null, "a second connection ends the first (" + end + ")");
                String later = MARK + " on the new connection";
                tool(utf8(later), "set-text");
                ClipPeer.Clip got = d.next(2000);
                check(got != null && later.equals(new String(got.text, StandardCharsets.UTF_8)), "and takes its place (" + got + ")");
            }
        }
        System.out.println("ClipPeerTest: " + (checks - failures) + " of " + checks + " checks passed");
        System.exit(failures == 0 ? 0 : 1);
    }
}

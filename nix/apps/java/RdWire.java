// RdWire: read framed packages over loopback TCP as JetBrains rd's
// SocketWire.kt does, through available(), and check every message.
//
// The writer sends messages, each an int32 length and that many bytes, cut
// into packages of 1 byte to 96 KiB, each an int32 length, an int64
// sequence number and the bytes, with pings of length -1 and two int32s
// between them. The reader wraps the socket's stream in a
// BufferedInputStream, as Kotlin's buffered() does, which asks available(),
// that is FIONREAD, after a short read. It reads the packages through an
// InputStream that overrides only read(), so that its read(byte[], int, int)
// is java.io.InputStream's, which swallows an IOException after the first
// byte, as rd's PkgInputStream reads its messages. A kernel that fails
// FIONREAD on a TCP socket thus fails the run, and in rd it fills a message
// with zeros and later reads a length of 0. Prints "RDWIRE OK" and exits 0,
// or prints "RDWIRE FAIL: WHAT" and exits 1.

import java.io.BufferedInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Random;

public class RdWire {
    static final int MESSAGES = 5000;

    static byte at(long msg, int i) {
        long x = msg * 0x9E3779B97F4A7C15L + i;
        x ^= x >>> 29;
        x *= 0xBF58476D1CE4E5B9L;
        x ^= x >>> 32;
        return (byte) x;
    }

    static int size(long msg) {
        Random r = new Random(msg);
        return r.nextInt(8) == 0 ? 1 + r.nextInt(200000) : 1 + r.nextInt(2000);
    }

    static boolean readByteArray(InputStream in, byte[] a) throws IOException {
        int pos = 0;
        while (pos < a.length) {
            int n = in.read(a, pos, a.length - pos);
            if (n == -1)
                return false;
            pos += n;
        }
        return true;
    }

    static int readInt32(InputStream in) throws IOException {
        int b1 = in.read(), b2 = in.read(), b3 = in.read(), b4 = in.read();
        if ((b1 | b2 | b3 | b4) < 0)
            throw new EOFException();
        return b1 | b2 << 8 | b3 << 16 | b4 << 24;
    }

    static long readInt64(InputStream in) throws IOException {
        long lo = readInt32(in) & 0xffffffffL, hi = readInt32(in) & 0xffffffffL;
        return lo | hi << 32;
    }

    static class PkgInputStream extends InputStream {
        final InputStream stream;
        byte[] pkg = new byte[0];
        int pos;

        PkgInputStream(InputStream stream) {
            this.stream = stream;
        }

        @Override
        public int read() throws IOException {
            if (pos < pkg.length)
                return pkg[pos++] & 0xff;
            while (true) {
                int len = readInt32(stream);
                if (len == -1) {
                    readInt32(stream);
                    readInt32(stream);
                    continue;
                }
                readInt64(stream);
                if (len <= 0)
                    throw new IllegalArgumentException("package len > 0: " + len);
                pkg = new byte[len];
                pos = 0;
                if (!readByteArray(stream, pkg)) {
                    pkg = new byte[0];
                    return -1;
                }
                return pkg[pos++] & 0xff;
            }
        }
    }

    static void write(Socket s) throws IOException {
        OutputStream out = s.getOutputStream();
        Random r = new Random(7);
        ByteBuffer stream = ByteBuffer.allocate(1 << 22).order(ByteOrder.LITTLE_ENDIAN);
        long seqn = 0;
        for (long msg = 0; msg <= MESSAGES; msg++) {
            if (msg < MESSAGES) {
                int n = size(msg);
                stream.putInt(n);
                for (int i = 0; i < n; i++)
                    stream.put(at(msg, i));
            }
            stream.flip();
            while (stream.remaining() > (msg < MESSAGES ? 98304 : 0)) {
                int len = 1 + r.nextInt(Math.min(stream.remaining(), 98304));
                ByteBuffer p = ByteBuffer.allocate(12 + len).order(ByteOrder.LITTLE_ENDIAN);
                p.putInt(len).putLong(++seqn);
                stream.get(p.array(), 12, len);
                out.write(p.array());
                if (r.nextInt(16) == 0) {
                    ByteBuffer ping = ByteBuffer.allocate(12).order(ByteOrder.LITTLE_ENDIAN);
                    ping.putInt(-1).putInt((int) seqn).putInt(0);
                    out.write(ping.array());
                }
            }
            stream.compact();
        }
        s.shutdownOutput();
    }

    public static void main(String[] args) throws Exception {
        InetAddress lo = InetAddress.getByName("127.0.0.1");
        ServerSocket server = new ServerSocket(0, 1, lo);
        Thread writer = new Thread(() -> {
            try (Socket s = server.accept()) {
                write(s);
                s.getInputStream().read();
            } catch (IOException e) {
                System.out.println("rdwire: writer: " + e);
            }
        });
        writer.setDaemon(true);
        writer.start();
        Socket s = new Socket(lo, server.getLocalPort());
        try {
            System.out.println("rdwire: available: " + s.getInputStream().available());
        } catch (IOException e) {
            System.out.println("RDWIRE FAIL: available: " + e);
            System.exit(1);
        }
        InputStream pkg = new PkgInputStream(new BufferedInputStream(s.getInputStream()));
        long bytes = 0;
        for (long msg = 0; msg < MESSAGES; msg++) {
            int len;
            try {
                len = readInt32(pkg);
            } catch (IOException | IllegalArgumentException e) {
                System.out.println("RDWIRE FAIL: message " + msg + ": " + e);
                System.exit(1);
                return;
            }
            if (len != size(msg)) {
                System.out.println("RDWIRE FAIL: message " + msg + ": len " + len
                        + ", sent " + size(msg));
                System.exit(1);
            }
            byte[] data = new byte[len];
            boolean read;
            try {
                read = readByteArray(pkg, data);
            } catch (IOException | IllegalArgumentException e) {
                System.out.println("RDWIRE FAIL: message " + msg + ": " + e);
                System.exit(1);
                return;
            }
            if (!read) {
                System.out.println("RDWIRE FAIL: message " + msg + ": end of input");
                System.exit(1);
            }
            for (int i = 0; i < len; i++) {
                if (data[i] != at(msg, i)) {
                    System.out.println("RDWIRE FAIL: message " + msg + ": byte " + i
                            + " of " + len + " differs");
                    System.exit(1);
                }
            }
            bytes += 4 + len;
        }
        int after;
        try {
            after = pkg.read();
        } catch (EOFException e) {
            after = -1;
        }
        if (after != -1) {
            System.out.println("RDWIRE FAIL: bytes after the last message");
            System.exit(1);
        }
        s.close();
        writer.join();
        System.out.println("RDWIRE OK " + MESSAGES + " messages, " + bytes + " bytes");
    }
}

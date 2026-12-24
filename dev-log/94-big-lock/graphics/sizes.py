"""sizes.py SOCKET LOG: once LOG says so, ask QEMU's display for another size every 40 ms."""
import socket
import struct
import sys
import time

path, log = sys.argv[1:3]
end = time.time() + 40
while time.time() < end and b"sizes begin" not in open(log, "rb").read():
    time.sleep(0.1)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
s.settimeout(5)


def need(n):
    """Read n bytes of the server's."""
    b = b""
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d:
            raise SystemExit("closed")
        b += d
    return b


# RFB 3.8 with no password, then the encodings for a display that changes its size.
need(12)
s.sendall(b"RFB 003.008\n")
need(need(1)[0])
s.sendall(b"\x01")
need(4)
s.sendall(b"\x01")
w, h = struct.unpack(">HH", need(4))
need(16)
need(struct.unpack(">I", need(4))[0])
s.sendall(struct.pack(">BBHiii", 2, 0, 3, -308, -223, 0))
s.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, w, h))
s.setblocking(False)
sizes = [(1024, 768), (1280, 800), (800, 600), (1600, 900)]
sent, t = 0, time.time() + 6
while time.time() < t:
    w, h = sizes[sent % 4]
    try:
        s.recv(1 << 20)
    except BlockingIOError:
        pass
    s.sendall(struct.pack(">BBHHBBIHHHHI", 251, 0, w, h, 1, 0, 0, 0, 0, w, h, 0))
    sent += 1
    time.sleep(0.04)
print("sizes sent", sent)

"""Ask SERVER for NAME's A record COUNT times; print the answers by rcode."""
import random
import socket
import struct
import sys

server, name, count = sys.argv[1], sys.argv[2], int(sys.argv[3])
counts = {}
for _ in range(count):
    tid = random.getrandbits(16)
    q = struct.pack(">HHHHHH", tid, 0x0100, 1, 0, 0, 0)
    q += b"".join(bytes([len(p)]) + p.encode() for p in name.split(".")) + b"\0"
    q += struct.pack(">HH", 1, 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(10)
    s.sendto(q, (server, 53))
    try:
        while True:
            data, _ = s.recvfrom(4096)
            if data[:2] == q[:2]:
                break
        key = "rcode %d answers %d" % (data[3] & 15, struct.unpack(">H", data[6:8])[0])
    except socket.timeout:
        key = "no answer"
    s.close()
    counts[key] = counts.get(key, 0) + 1
print("dnsq: %s %s %s" % (server, name, counts))

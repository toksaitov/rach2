# tunping.py ADDRESS PORT SECONDS: ping through tunfwd.py, as ping reaches
# the LENOVO through tailscaled. Every 0.2 s it sends an ICMP echo request
# from 10.78.0.2 to 10.78.0.1 inside a UDP datagram to ADDRESS:PORT, for
# SECONDS, and prints one line for each reply, as `ping -D` does:
#
#   [EPOCH] seq=N time=MS ms
#
# and a last line with the requests sent and the replies had. Run it on the
# host side of the guest's network, in dryrun.sh's namespace.
import select
import socket
import struct
import sys
import time


def checksum(b):
    if len(b) % 2:
        b += b'\0'
    s = sum(struct.unpack('!%dH' % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def request(seq):
    icmp = struct.pack('!BBHHH', 8, 0, 0, 0x7461, seq & 0xffff) + struct.pack('!d', time.time())
    icmp = icmp[:2] + struct.pack('!H', checksum(icmp)) + icmp[4:]
    ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(icmp), seq & 0xffff, 0, 64, 1, 0,
                     socket.inet_aton('10.78.0.2'), socket.inet_aton('10.78.0.1'))
    ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
    return ip + icmp


def main():
    dest = (sys.argv[1], int(sys.argv[2]))
    end = time.monotonic() + float(sys.argv[3])
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sent = got = 0
    sent_at = {}
    due = time.monotonic()
    while time.monotonic() < end:
        now = time.monotonic()
        if now >= due:
            sent += 1
            sent_at[sent & 0xffff] = time.time()
            s.sendto(request(sent), dest)
            due += 0.2
        r, _, _ = select.select([s], [], [], max(0.0, due - time.monotonic()))
        if not r:
            continue
        data = s.recv(2048)
        if len(data) < 28 or data[20] != 0:
            continue
        seq = struct.unpack('!H', data[26:28])[0]
        t = time.time()
        if seq in sent_at:
            got += 1
            print('[%.6f] seq=%d time=%.2f ms' % (t, seq, (t - sent_at.pop(seq)) * 1000), flush=True)
    print('tunping: %d sent, %d replies' % (sent, got), flush=True)


main()

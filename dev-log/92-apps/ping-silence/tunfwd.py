# tunfwd.py PORT: tailscaled's path for a ping, without its crypto, in the
# guest: each UDP datagram that reaches PORT holds an IPv4 packet, which goes
# into the tun device fwd0, and each packet the kernel sends out of fwd0,
# such as its echo reply, goes back in a datagram to the last sender. Run it
# as root with an oom_score_adj of -1000, as tailscaled runs on the LENOVO:
#
#   setsid sh -c 'echo -1000 > /proc/self/oom_score_adj; exec python3 -I tunfwd.py 7777' \
#       > /run/tunfwd.log 2>&1 < /dev/null &
#
# then give fwd0 10.78.0.1 and a route to 10.78.0.2, the prober's
# (tunping.py) inner address, and open PORT in the guest's firewall:
#
#   ip addr add 10.78.0.1/32 dev fwd0 && ip link set fwd0 up &&
#       ip route add 10.78.0.2/32 dev fwd0 &&
#       nft add rule inet nixos-fw input-allow udp dport 7777 accept
#
# The thread names itself tunfwd, so that threads.py can follow it. It logs
# only its start and its errors.
import ctypes
import fcntl
import os
import select
import socket
import struct
import sys

TUNSETIFF = 0x400454ca
IFF_TUN = 0x0001
IFF_NO_PI = 0x1000
PR_SET_NAME = 15

ctypes.CDLL(None).prctl(PR_SET_NAME, b'tunfwd', 0, 0, 0)
tun = os.open('/dev/net/tun', os.O_RDWR)
fcntl.ioctl(tun, TUNSETIFF, struct.pack('16sH', b'fwd0', IFF_TUN | IFF_NO_PI))
udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
udp.bind(('0.0.0.0', int(sys.argv[1])))
peer = None
print('tunfwd: fwd0 and udp port %s open' % sys.argv[1], flush=True)
while True:
    ready, _, _ = select.select([tun, udp], [], [])
    if udp in ready:
        data, peer = udp.recvfrom(2048)
        try:
            os.write(tun, data)
        except OSError as e:
            print('tunfwd: write to fwd0: %s' % e, flush=True)
    if tun in ready:
        data = os.read(tun, 2048)
        if peer:
            try:
                udp.sendto(data, peer)
            except OSError as e:
                print('tunfwd: send: %s' % e, flush=True)

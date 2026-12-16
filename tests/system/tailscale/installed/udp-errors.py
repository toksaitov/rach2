"""Check the UDP receive-error options that glibc's resolver enables."""

import errno
import select
import socket
import struct

MSG_ERRQUEUE = 0x2000

for family, loopback, level, option, origin, kind, code in (
    (socket.AF_INET, "127.0.0.1", socket.IPPROTO_IP, 11, 2, 3, 3),
    (socket.AF_INET6, "::1", socket.IPPROTO_IPV6, 25, 3, 1, 4),
):
    with socket.socket(family, socket.SOCK_DGRAM) as reserve:
        reserve.bind((loopback, 0))
        port = reserve.getsockname()[1]
    with socket.socket(family, socket.SOCK_DGRAM) as udp:
        assert udp.getsockopt(level, option) == 0
        udp.setsockopt(level, option, 1)
        assert udp.getsockopt(level, option) == 1
        udp.sendto(b"dns", (loopback, port))
        poll = select.poll()
        poll.register(udp, select.POLLERR)
        assert poll.poll() == [(udp.fileno(), select.POLLERR)]
        assert udp.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) == errno.ECONNREFUSED
        data, control, flags, destination = udp.recvmsg(64, 128, MSG_ERRQUEUE)
        assert data == b"dns" and flags == MSG_ERRQUEUE
        assert destination[:2] == (loopback, port)
        assert len(control) == 1 and control[0][:2] == (level, option)
        error = struct.unpack_from("=IBBBBII", control[0][2])
        assert error == (errno.ECONNREFUSED, origin, kind, code, 0, 0, 0)
        offender = control[0][2][16:]
        assert struct.unpack_from("=H", offender)[0] == family
        address = offender[4:8] if family == socket.AF_INET else offender[8:24]
        assert socket.inet_ntop(family, address) == loopback
        assert not poll.poll(0)
        try:
            udp.recvmsg(64, 128, MSG_ERRQUEUE)
        except BlockingIOError:
            pass
        else:
            raise AssertionError("an empty error queue returned a message")

print("udp-errors: pass")

"""pcapsink.py FIFO OUT: read what QEMU's filter-dump writes into FIFO and
keep it in memory, so that a stalled disk never blocks QEMU's main loop;
write it to OUT at the end of the stream or on SIGTERM."""
import fcntl, os, signal, sys

fifo, out = sys.argv[1], sys.argv[2]
chunks = []


def dump(*_):
    with open(out, "wb") as f:
        f.write(b"".join(chunks))
    os._exit(0)


signal.signal(signal.SIGTERM, dump)
fd = os.open(fifo, os.O_RDONLY)
try:
    fcntl.fcntl(fd, 1031, 1 << 20)  # F_SETPIPE_SZ
except OSError:
    pass
while True:
    b = os.read(fd, 1 << 20)
    if not b:
        break
    chunks.append(b)
dump()

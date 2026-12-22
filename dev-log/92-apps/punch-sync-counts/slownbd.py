#!/usr/bin/env python3
# slownbd.py: serve a disk image over NBD on a Unix socket, holding each flush
# for a fixed time while reads and writes go on, and with PER_MIB for that many
# milliseconds more for each MiB written since the flush before, as a drive
# whose write cache is full. Usage: slownbd.py IMAGE SOCKET MS [PER_MIB]
import asyncio, os, struct, sys

image, path, ms = sys.argv[1], sys.argv[2], float(sys.argv[3])
per_mib = float(sys.argv[4]) if len(sys.argv) > 4 else 0.0
fd = os.open(image, os.O_RDWR)
size = os.fstat(fd).st_size
REPLY_MAGIC = 0x3e889045565a9
flushes = 0
written = 0

async def serve(r, w):
    global flushes, written
    w.write(b"NBDMAGIC" + b"IHAVEOPT" + struct.pack(">H", 3))
    await w.drain()
    await r.readexactly(4)
    while True:
        magic, opt, n = struct.unpack(">QII", await r.readexactly(16))
        data = await r.readexactly(n)
        if opt == 7 or opt == 6:  # GO, INFO
            info = struct.pack(">HQH", 0, size, 1 | 4)
            w.write(struct.pack(">QIII", REPLY_MAGIC, opt, 3, len(info)) + info)
            w.write(struct.pack(">QIII", REPLY_MAGIC, opt, 1, 0))
            await w.drain()
            if opt == 7:
                break
        elif opt == 1:  # EXPORT_NAME
            w.write(struct.pack(">QH", size, 1 | 4))
            await w.drain()
            break
        elif opt == 2:  # ABORT
            w.close()
            return
        else:
            w.write(struct.pack(">QIII", REPLY_MAGIC, opt, 0x80000001, 0))
            await w.drain()

    async def flush(handle):
        global flushes, written
        held, written = ms + per_mib * written / 1048576.0, 0
        await asyncio.sleep(held / 1000.0)
        os.fdatasync(fd)
        flushes += 1
        w.write(struct.pack(">IIQ", 0x67446698, 0, handle))

    while True:
        magic, flags, typ, handle, off, n = struct.unpack(">IHHQQI", await r.readexactly(28))
        if typ == 0:
            data = os.pread(fd, n, off)
            w.write(struct.pack(">IIQ", 0x67446698, 0, handle) + data)
        elif typ == 1:
            os.pwrite(fd, await r.readexactly(n), off)
            written += n
            w.write(struct.pack(">IIQ", 0x67446698, 0, handle))
        elif typ == 3:
            asyncio.ensure_future(flush(handle))
        elif typ == 2:
            w.close()
            return
        else:
            w.write(struct.pack(">IIQ", 0x67446698, 22, handle))

async def main():
    if os.path.exists(path):
        os.unlink(path)
    srv = await asyncio.start_unix_server(serve, path)
    async with srv:
        await srv.serve_forever()

asyncio.run(main())

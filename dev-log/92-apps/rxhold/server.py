#!/usr/bin/env python3
"""server.py PORT [CHUNK]: answer each connection's "BYTES\\n" with BYTES
bytes, written CHUNK (65536) at a time, then close."""
import asyncio
import sys

PORT = int(sys.argv[1])
CHUNK = int(sys.argv[2]) if len(sys.argv) > 2 else 65536
BLOCK = b"x" * max(CHUNK, 65536)


async def serve(reader, writer):
    try:
        line = await reader.readline()
        left = int(line.strip() or b"0")
        while left > 0:
            n = min(CHUNK, left)
            writer.write(BLOCK[:n])
            await writer.drain()
            left -= n
    except (ConnectionError, ValueError):
        pass
    finally:
        try:
            writer.close()
            await writer.wait_closed()
        except ConnectionError:
            pass


async def main():
    server = await asyncio.start_server(serve, "127.0.0.1", PORT, backlog=1024)
    print("server: serving on %d" % PORT, flush=True)
    async with server:
        await server.serve_forever()


asyncio.run(main())

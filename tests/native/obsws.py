#!/usr/bin/env python3
"""obsws.py: drive a running OBS Studio through obs-websocket 5 on loopback,
for the Lenovo's OBS case (tests/native/obs.sh).

  obsws.py PASSFILE wait SECONDS          until the server answers
  obsws.py PASSFILE source W H SECONDS    until the scene Scene's item 1 is
                                          W by H
  obsws.py PASSFILE input NAME            the input's kind and device_id
  obsws.py PASSFILE start                 StartRecord
  obsws.py PASSFILE stats                 GetStats, one key=value a line
  obsws.py PASSFILE stop SECONDS          StopRecord, then until the output
                                          has stopped; prints path=FILE

The server is OBS's own, on port 4455 of every address, with the password
that is the first line of the file PASSFILE, which obs.sh makes for each run
and configures OBS with; the client reaches it on 127.0.0.1. The client is
the protocol's least part, written here since the root has no WebSocket
module for Python: one connection, text frames, the Identify handshake with
the password's answer to the server's challenge, and requests. It refuses a
server that does not ask for the password. A wait gives up after SECONDS
with `obsws: DETAIL` on stderr and status 1, as does a failed request.
"""
import base64
import hashlib
import json
import os
import socket
import struct
import sys
import time

HOST, PORT = "127.0.0.1", 4455
# The server's password, which main reads from PASSFILE.
PASSWORD = ""


def answer(auth):
    """Give the answer to the Hello's `authentication`, as obs-websocket 5
    computes it: the base64 of the SHA-256 of the password's secret and the
    challenge, the secret being the base64 of the SHA-256 of the password
    and the salt."""
    secret = base64.b64encode(hashlib.sha256((PASSWORD + auth["salt"]).encode()).digest())
    return base64.b64encode(hashlib.sha256(secret + auth["challenge"].encode()).digest()).decode()


class Socket:
    """One WebSocket connection, identified to obs-websocket."""

    def __init__(self):
        self.s = socket.create_connection((HOST, PORT), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\n"
                        "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
                        "Sec-WebSocket-Protocol: obswebsocket.json\r\n"
                        "Sec-WebSocket-Version: 13\r\n\r\n" % (HOST, PORT, key)).encode())
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.s.recv(1)
            if not chunk:
                raise OSError("the server closed the upgrade")
            head += chunk
        if b" 101 " not in head.split(b"\r\n", 1)[0]:
            raise OSError("upgrade refused: %r" % head.split(b"\r\n", 1)[0])
        hello = self.recv()
        if hello.get("op") != 0:
            raise OSError("no Hello: %r" % hello)
        auth = hello.get("d", {}).get("authentication")
        if not auth:
            raise OSError("the server asks for no password")
        self.send({"op": 1, "d": {"rpcVersion": 1, "authentication": answer(auth),
                                  "eventSubscriptions": 0}})
        if self.recv().get("op") != 2:
            raise OSError("not identified")

    def exact(self, n):
        """Read exactly n bytes."""
        data = b""
        while len(data) < n:
            chunk = self.s.recv(n - len(data))
            if not chunk:
                raise OSError("the server closed the connection")
            data += chunk
        return data

    def send(self, msg, opcode=1):
        """Send one masked frame, as a client must."""
        data = json.dumps(msg).encode() if opcode == 1 else msg
        head = bytes([0x80 | opcode])
        if len(data) < 126:
            head += bytes([0x80 | len(data)])
        elif len(data) < 65536:
            head += bytes([0x80 | 126]) + struct.pack(">H", len(data))
        else:
            head += bytes([0x80 | 127]) + struct.pack(">Q", len(data))
        mask = os.urandom(4)
        self.s.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def recv(self):
        """Return the next text message, answering pings on the way."""
        message = b""
        while True:
            b0, b1 = self.exact(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self.exact(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self.exact(8))[0]
            mask = self.exact(4) if b1 & 0x80 else b"\0\0\0\0"
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(self.exact(n)))
            opcode = b0 & 0x0F
            if opcode == 8:
                code = struct.unpack(">H", data[:2])[0] if len(data) >= 2 else 0
                raise OSError("the server closed the connection: %d %s" %
                              (code, data[2:].decode(errors="replace")))
            if opcode == 9:
                self.send(data, opcode=10)
                continue
            if opcode in (0, 1):
                message += data
                if b0 & 0x80:
                    return json.loads(message)

    def request(self, kind, data=None):
        """Send one request; return its responseData, or raise its failure."""
        msg = {"requestType": kind, "requestId": kind}
        if data is not None:
            msg["requestData"] = data
        self.send({"op": 6, "d": msg})
        while True:
            r = self.recv()
            if r.get("op") == 7 and r["d"].get("requestId") == kind:
                break
        status = r["d"]["requestStatus"]
        if not status.get("result"):
            raise OSError("%s: %s %s" % (kind, status.get("code"), status.get("comment", "")))
        return r["d"].get("responseData") or {}


def until(seconds, test, what):
    """Call test until it returns a true value, which is returned."""
    end = time.monotonic() + seconds
    last = None
    while True:
        try:
            value = test()
            if value:
                return value
        except OSError as e:
            last = e
        if time.monotonic() > end:
            sys.exit("obsws: %s%s" % (what, ": %s" % last if last else ""))
        time.sleep(0.5)


def main():
    global PASSWORD
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    try:
        with open(sys.argv[1]) as f:
            PASSWORD = f.readline().rstrip("\n")
    except OSError as e:
        sys.exit("obsws: %s: %s" % (sys.argv[1], e.strerror))
    if not PASSWORD:
        sys.exit("obsws: %s: no password" % sys.argv[1])
    a = sys.argv[2:]
    if a[:1] == ["wait"] and len(a) == 2:
        until(float(a[1]), lambda: Socket().s.close() or True, "no answer from %s:%d" % (HOST, PORT))
        return
    if a[:1] == ["source"] and len(a) == 4:
        want = (float(a[1]), float(a[2]))

        def sized():
            ws = Socket()
            try:
                t = ws.request("GetSceneItemTransform", {"sceneName": "Scene", "sceneItemId": 1})
            finally:
                ws.s.close()
            t = t["sceneItemTransform"]
            return (t["sourceWidth"], t["sourceHeight"]) == want and t
        t = until(float(a[3]), sized, "the screen source is not %sx%s" % (a[1], a[2]))
        print("source %dx%d" % (t["sourceWidth"], t["sourceHeight"]))
        return
    ws = Socket()
    try:
        if a[:1] == ["input"] and len(a) == 2:
            r = ws.request("GetInputSettings", {"inputName": a[1]})
            print("kind=%s device_id=%s" % (r.get("inputKind"), r["inputSettings"].get("device_id")))
        elif a == ["start"]:
            ws.request("StartRecord")
        elif a == ["stats"]:
            for k, v in sorted(ws.request("GetStats").items()):
                print("%s=%s" % (k, v))
        elif a[:1] == ["stop"] and len(a) == 2:
            path = ws.request("StopRecord").get("outputPath", "")
            until(float(a[1]), lambda: not ws.request("GetRecordStatus")["outputActive"],
                  "the recording did not stop")
            print("path=%s" % path)
        else:
            sys.exit(__doc__)
    except OSError as e:
        sys.exit("obsws: %s" % e)


if __name__ == "__main__":
    main()

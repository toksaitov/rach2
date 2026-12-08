#!/usr/bin/env python3
"""obsctl.py: drive a running OBS through obs-websocket 5 on 127.0.0.1:4455.

  obsctl.py wait SECONDS     until the server answers, or fail after SECONDS
  obsctl.py start            StartRecord
  obsctl.py stats            GetStats and GetRecordStatus, one key=value a line
  obsctl.py stop             StopRecord; prints path=FILE

The server runs without authentication, as obs.sh configures it. The status is
0 when every request succeeded.
"""
import json
import sys
import time

import websocket

URL = "ws://127.0.0.1:4455"


def connect():
    """Open the socket and identify, with no event subscriptions."""
    ws = websocket.create_connection(URL, timeout=10)
    hello = json.loads(ws.recv())
    if hello.get("op") != 0:
        raise RuntimeError("no Hello: %r" % hello)
    if "authentication" in hello["d"]:
        raise RuntimeError("the server asks for a password")
    ws.send(json.dumps({"op": 1, "d": {"rpcVersion": 1, "eventSubscriptions": 0}}))
    ident = json.loads(ws.recv())
    if ident.get("op") != 2:
        raise RuntimeError("not identified: %r" % ident)
    return ws


def request(ws, kind, data=None):
    """Send one request and return its responseData; raise on failure."""
    msg = {"requestType": kind, "requestId": kind}
    if data:
        msg["requestData"] = data
    ws.send(json.dumps({"op": 6, "d": msg}))
    while True:
        r = json.loads(ws.recv())
        if r.get("op") == 7 and r["d"].get("requestId") == kind:
            break
    st = r["d"]["requestStatus"]
    if not st.get("result"):
        raise RuntimeError("%s: %s %s" % (kind, st.get("code"), st.get("comment", "")))
    return r["d"].get("responseData") or {}


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    cmd = sys.argv[1]
    if cmd == "wait":
        end = time.monotonic() + float(sys.argv[2])
        while True:
            try:
                connect().close()
                return
            except (OSError, websocket.WebSocketException):
                if time.monotonic() > end:
                    sys.exit("obsctl: no answer from %s" % URL)
                time.sleep(0.5)
    ws = connect()
    if cmd == "start":
        request(ws, "StartRecord")
    elif cmd == "stop":
        print("path=%s" % request(ws, "StopRecord").get("outputPath", ""))
    elif cmd == "stats":
        for k, v in sorted(request(ws, "GetStats").items()):
            print("%s=%s" % (k, v))
        for k, v in sorted(request(ws, "GetRecordStatus").items()):
            print("record.%s=%s" % (k, v))
    else:
        sys.exit(__doc__)
    ws.close()


if __name__ == "__main__":
    main()

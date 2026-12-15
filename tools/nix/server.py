"""The server of the binary cache: HTTP on the local network alone, the files
of a cache and nothing else, the private part only for the listed clients."""

import base64
import hashlib
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import ipaddress
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request

PORT = int(os.environ.get("RACH2_NIX_PORT", "8093"))
NAME = re.compile(r"/(private/)?(nix-cache-info|[0-9a-z]{32}\.(narinfo|ls)"
                  r"|nar/[0-9a-z]{52}\.nar(\.(xz|zst|bz2))?)\Z")
TYPES = {"narinfo": "text/x-nix-narinfo", "ls": "application/json"}
LOCAL = [ipaddress.ip_network(net) for net in
         ("127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16")]


class Handler(BaseHTTPRequestHandler):
    """Answers one client's requests."""

    protocol_version = "HTTP/1.1"
    server_version = "rach2-nix-cache"
    sys_version = ""
    timeout = 120
    cache = None
    clients = None

    def log_message(self, format, *args):
        """Keep quiet about each request; refuse() says what matters."""

    def refuse(self, status, reason):
        """Answer with status and no file, and log all but a missing file."""
        if status != 404:
            print(f"{time.strftime('%Y-%m-%d %H:%M:%S')} {self.client_address[0]} "
                  f"{status} {reason}", flush=True)
        self.send_response(status)
        if status == 401:
            self.send_header("WWW-Authenticate", 'Basic realm="private"')
        self.send_header("Content-Length", "0")
        self.end_headers()

    def known(self):
        """Say whether the request carries a listed client's token. The list
        is read each time, so that a removal holds at once."""
        kind, _, value = self.headers.get("Authorization", "").partition(" ")
        if kind.lower() != "basic":
            return False
        try:
            name, _, token = base64.b64decode(value).decode().partition(":")
            rows = dict(line.split() for line in self.clients.read_text().splitlines())
        except (ValueError, FileNotFoundError):
            return False
        digest = hashlib.sha256(token.encode()).hexdigest()
        return hmac.compare_digest(rows.get(name, ""), digest)

    def part_of(self, size):
        """Return the first byte and the count that a Range header asks for,
        all of size without one, or None for a range that is not there."""
        match = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        if not match:
            return 0, size
        first, last = int(match[1]), min(int(match[2] or size - 1), size - 1)
        return (first, last - first + 1) if first <= last else None

    def answer(self, body):
        """Answer a GET or, without the body, a HEAD."""
        if not any(ipaddress.ip_address(self.client_address[0]) in net for net in LOCAL):
            return self.refuse(403, "not on the local network")
        match = NAME.match(self.path)
        if not match:
            return self.refuse(404, self.path)
        if match[1] and not self.known():
            return self.refuse(401, "a client that is not listed asks for the private part")
        try:
            data = open(self.cache / self.path[1:], "rb")
        except (FileNotFoundError, NotADirectoryError):
            return self.refuse(404, self.path)
        with data:
            size = os.fstat(data.fileno()).st_size
            part = self.part_of(size)
            if part is None:
                return self.refuse(416, self.path)
            first, count = part
            self.send_response(206 if count < size else 200)
            self.send_header("Content-Type",
                             TYPES.get(self.path.rsplit(".", 1)[-1], "application/octet-stream"))
            self.send_header("Content-Length", str(count))
            self.send_header("Accept-Ranges", "bytes")
            if count < size:
                self.send_header("Content-Range", f"bytes {first}-{first + count - 1}/{size}")
            self.end_headers()
            if body and count:
                self.wfile.flush()
                self.connection.sendfile(data, first, count)
        return None

    def do_GET(self):
        """Answer a GET."""
        self.answer(True)

    def do_HEAD(self):
        """Answer a HEAD."""
        self.answer(False)


class Server(ThreadingHTTPServer):
    """Listens for clients, a thread for each connection."""

    request_queue_size = 128

    def handle_error(self, request, client_address):
        """Pass over a client that went away; report the rest."""
        if not isinstance(sys.exception(), (ConnectionError, TimeoutError)):
            super().handle_error(request, client_address)


def run(cache, clients):
    """Serve cache until a signal."""
    Handler.cache, Handler.clients = cache, clients
    with Server(("0.0.0.0", PORT), Handler) as listener:
        print(f"serve: ready: port {PORT}", flush=True)
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
        listener.serve_forever()


def pid(cache):
    """Return the running server's process, or None. The process must still
    be this program."""
    try:
        number = int((cache / ".server.pid").read_text())
    except (FileNotFoundError, ValueError):
        return None
    done = subprocess.run(["ps", "-p", str(number), "-o", "args="],
                          capture_output=True, text=True, check=False)
    return number if "cache.py serve run" in done.stdout else None


def answers():
    """Say whether a cache answers on the port here."""
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{PORT}/nix-cache-info", timeout=5) as info:
            return b"StoreDir" in info.read()
    except (OSError, urllib.error.URLError):
        return False


def command(word, cache, clients):
    """Run `serve WORD`. Return the exit status."""
    if word == "run":
        run(cache, clients)
    elif word == "start":
        if pid(cache) is None:
            if not (cache / "nix-cache-info").is_file():
                print(f"serve: {cache} holds no cache; is its disk mounted?", file=sys.stderr)
                return 1
            program = Path(__file__).with_name("cache.py")
            with open(cache / ".server.log", "ab") as log:
                child = subprocess.Popen([sys.executable, "-B", str(program), "serve", "run"],
                                         stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                                         cwd="/", start_new_session=True)
            (cache / ".server.pid").write_text(f"{child.pid}\n")
            for _ in range(50):
                if answers() or child.poll() is not None:
                    break
                time.sleep(0.1)
        return command("status", cache, clients)
    elif word == "stop":
        number = pid(cache)
        if number:
            os.kill(number, signal.SIGTERM)
            while pid(cache):
                time.sleep(0.1)
        (cache / ".server.pid").unlink(missing_ok=True)
        print("serve: stopped")
    elif word == "status":
        up = pid(cache) and answers()
        print(f"serve: {'running' if up else 'not running'}: port {PORT}, {cache}")
        return 0 if up else 1
    else:
        print("serve: start, stop, status or run", file=sys.stderr)
        return 2
    return 0

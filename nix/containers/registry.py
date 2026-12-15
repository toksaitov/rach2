"""Serve a pinned BusyBox image or report an HTTP client's source address."""

import gzip
import hashlib
import io
import json
import sys
import tarfile
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


def digest(data):
    """Name the exact bytes Docker will fetch."""
    return "sha256:" + hashlib.sha256(data).hexdigest()


def encoded(value):
    """Serialize metadata with stable whitespace and key order."""
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")


def image(busybox):
    """Make a reproducible single-layer amd64 image from the pinned binary."""
    root = io.BytesIO()
    with tarfile.open(fileobj=root, mode="w") as archive:
        binary = tarfile.TarInfo("bin/busybox")
        binary.mode = 0o755
        binary.size = len(busybox)
        archive.addfile(binary, io.BytesIO(busybox))
        shell = tarfile.TarInfo("bin/sh")
        shell.type = tarfile.SYMTYPE
        shell.linkname = "busybox"
        archive.addfile(shell)
    layer = gzip.compress(root.getvalue(), mtime=0)
    config = encoded({
        "architecture": "amd64",
        "os": "linux",
        "config": {"Cmd": ["/bin/sh"]},
        "rootfs": {"type": "layers", "diff_ids": [digest(root.getvalue())]},
    })
    manifest_type = "application/vnd.docker.distribution.manifest.v2+json"
    config_type = "application/vnd.docker.container.image.v1+json"
    layer_type = "application/vnd.docker.image.rootfs.diff.tar.gzip"
    manifest = encoded({
        "schemaVersion": 2,
        "mediaType": manifest_type,
        "config": {"mediaType": config_type, "digest": digest(config), "size": len(config)},
        "layers": [{"mediaType": layer_type, "digest": digest(layer), "size": len(layer)}],
    })
    prefix = "/v2/fixture/"
    return digest(manifest), {
        "/v2/": ("application/json", b"{}"),
        prefix + "manifests/" + digest(manifest): (manifest_type, manifest),
        prefix + "blobs/" + digest(config): (config_type, config),
        prefix + "blobs/" + digest(layer): (layer_type, layer),
    }


class Handler(BaseHTTPRequestHandler):
    """Answer registry reads or return the address observed on this socket."""

    def do_HEAD(self):
        """Return the headers for the named fixture object."""
        self.reply(False)

    def do_GET(self):
        """Return a fixture object or the caller's address."""
        self.reply(True)

    def reply(self, send_body):
        """Write a registry response with the digest of the served body."""
        if not self.server.objects and self.path == "/source":
            content_type, data = "text/plain", self.client_address[0].encode("ascii")
        elif self.path in self.server.objects:
            content_type, data = self.server.objects[self.path]
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Docker-Content-Digest", digest(data))
        self.send_header("Docker-Distribution-API-Version", "registry/2.0")
        self.end_headers()
        if send_body:
            self.wfile.write(data)


if __name__ == "__main__":
    address, ready, *binary = sys.argv[1:]
    pin, objects = image(Path(binary[0]).read_bytes()) if binary else ("", {})
    with HTTPServer((address, 0), Handler) as server:
        server.objects = objects
        path = Path(ready)
        pending = path.with_suffix(".new")
        pending.write_text(f"{server.server_port} {pin}\n", encoding="ascii")
        pending.replace(path)
        server.serve_forever()

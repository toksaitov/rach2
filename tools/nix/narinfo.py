"""The formats of a Nix binary cache: base 32, narinfo files, their Ed25519
signatures and the NAR archive, for a machine that has no Nix. The openssl
command makes and checks the signatures."""

import base64
import bz2
import fnmatch
import hashlib
import json
import lzma
import os
from pathlib import Path
import re
import subprocess
import tempfile

from compression import zstd

STORE = "/nix/store/"
NIX32 = "0123456789abcdfghijklmnpqrsvwxyz"
HASH_PART = re.compile(r"[0-9a-z]{32}\Z")
STORE_NAME = re.compile(r"[0-9a-z]{32}-[0-9A-Za-z+._?=-]{1,211}\Z")
NAR_URL = re.compile(r"nar/[0-9a-z]{52}\.nar(\.(xz|zst|bz2))?\Z")
CHUNK = 1 << 20

# What precedes the 32 bytes of an Ed25519 key in its DER encodings.
DER_PRIVATE = bytes.fromhex("302e020100300506032b657004220420")
DER_PUBLIC = bytes.fromhex("302a300506032b6570032100")


class CacheError(Exception):
    """A refusal or a fault that the user is told in one line."""


def nix32(digest):
    """Encode a digest in Nix's base 32, whose last digit comes first."""
    number = int.from_bytes(digest, "little")
    size = (len(digest) * 8 - 1) // 5 + 1
    return "".join(NIX32[number >> 5 * i & 31] for i in reversed(range(size)))


def nix_hash(text):
    """Return any of Nix's spellings of a SHA-256 as `sha256:BASE32`."""
    kind, _, value = text.replace("-", ":", 1).partition(":")
    if kind != "sha256":
        raise CacheError(f"{text}: not a SHA-256")
    if len(value) == 52:
        return f"sha256:{value}"
    digest = bytes.fromhex(value) if len(value) == 64 else base64.b64decode(value)
    if len(digest) != 32:
        raise CacheError(f"{text}: not a SHA-256")
    return "sha256:" + nix32(digest)


class NarInfo:
    """One path's record: its text's fields in order, as (key, value)."""

    def __init__(self, rows):
        self.rows = rows
        try:
            self.path = self.get("StorePath")
            self.name = self.path.removeprefix(STORE)
            self.url = self.get("URL")
            self.compression = self.get("Compression", "bzip2")
            self.nar_hash = nix_hash(self.get("NarHash"))
            self.nar_size = int(self.get("NarSize"))
            self.file_size = int(self.get("FileSize", "0"))
            self.refs = self.get("References", "").split()
        except (TypeError, ValueError, AttributeError) as error:
            raise CacheError(f"a narinfo lacks a field or has a bad one: {error}") from error
        if not self.path.startswith(STORE) or not STORE_NAME.match(self.name):
            raise CacheError(f"{self.path}: not a store path")
        if not NAR_URL.match(self.url):
            raise CacheError(f"{self.path}: its archive's URL is {self.url}")
        if not all(STORE_NAME.match(ref) for ref in self.refs):
            raise CacheError(f"{self.path}: a reference is not a store path")

    @classmethod
    def parse(cls, data):
        """Read the bytes of a narinfo file."""
        lines = data.decode("utf-8", "replace").splitlines()
        return cls([tuple(line.split(": ", 1)) for line in lines if ": " in line])

    def get(self, key, default=None):
        """Return the first value of key, or default."""
        return next((value for name, value in self.rows if name == key), default)

    @property
    def hash(self):
        """The 32 digits that name the path's files in a cache."""
        return self.name[:32]

    @property
    def sigs(self):
        """The signatures, each `KEY:BASE64`."""
        return [value for name, value in self.rows if name == "Sig"]

    def with_sigs(self, sigs):
        """Return the record with sigs in place of its signatures."""
        rows = [row for row in self.rows if row[0] != "Sig"]
        return NarInfo(rows + [("Sig", sig) for sig in sigs])

    def fingerprint(self):
        """Return what a signature covers: the path, its archive's hash and
        size, and its references."""
        refs = ",".join(STORE + ref for ref in sorted(self.refs))
        return f"1;{self.path};{self.nar_hash};{self.nar_size};{refs}".encode()

    def data(self):
        """Return the file's bytes."""
        return "".join(f"{key}: {value}\n" for key, value in self.rows).encode()

    def signed_by(self, keys):
        """Return the name of the first of keys, a dictionary of names and
        base-64 public keys, with a true signature here, or None."""
        for sig in self.sigs:
            name, _, value = sig.partition(":")
            if name in keys and verify(keys[name], self.fingerprint(), value):
                return name
        return None


def openssl(*words, files):
    """Run openssl pkeyutl with each of files, option and bytes, in a file of
    a private directory. Return its status and output."""
    with tempfile.TemporaryDirectory(prefix="rach2-nixkey.") as work:
        args = ["openssl", "pkeyutl", *words]
        for number, (option, data) in enumerate(files):
            path = Path(work, str(number))
            path.touch(0o600)
            path.write_bytes(data)
            args += [option, str(path)]
        done = subprocess.run(args, capture_output=True, check=False)
    return done.returncode, done.stdout, done.stderr


def verify(public, message, signature):
    """Say whether signature, in base 64, is public's over message."""
    try:
        key, sig = base64.b64decode(public), base64.b64decode(signature)
    except ValueError:
        return False
    if len(key) != 32 or len(sig) != 64:
        return False
    status, _, _ = openssl("-verify", "-pubin", "-keyform", "DER", "-rawin", files=[
        ("-inkey", DER_PUBLIC + key), ("-in", message), ("-sigfile", sig)])
    return status == 0


def sign(secret, message):
    """Sign message with secret, a key in Nix's form `NAME:BASE64` whose
    bytes are the seed and the public key. Return `NAME:BASE64`."""
    name, _, value = secret.strip().partition(":")
    seed = base64.b64decode(value)[:32]
    status, out, err = openssl("-sign", "-keyform", "DER", "-rawin", files=[
        ("-inkey", DER_PRIVATE + seed), ("-in", message)])
    if status != 0 or len(out) != 64:
        raise CacheError(f"openssl did not sign with {name}: {err.decode().strip()}")
    return f"{name}:{base64.b64encode(out).decode()}"


def new_key(name):
    """Make a key pair. Return both halves in Nix's form, the secret first."""
    seed = os.urandom(32)
    done = subprocess.run(["openssl", "pkey", "-inform", "DER", "-pubout", "-outform", "DER"],
                          input=DER_PRIVATE + seed, capture_output=True, check=False)
    if done.returncode != 0 or not done.stdout.startswith(DER_PUBLIC):
        raise CacheError(f"openssl made no key: {done.stderr.decode().strip()}")
    public = done.stdout[len(DER_PUBLIC):]
    return (f"{name}:{base64.b64encode(seed + public).decode()}",
            f"{name}:{base64.b64encode(public).decode()}")


def listed(name, patterns):
    """Say whether a store path's name, after its hash, fits a pattern."""
    return any(fnmatch.fnmatchcase(name[33:], pattern) for pattern in patterns)


def decompressed(path, compression):
    """Open the archive at path for reading what it holds."""
    openers = {"xz": lzma.open, "zstd": zstd.open, "bzip2": bz2.open, "none": open}
    if compression not in openers:
        raise CacheError(f"{path}: compression {compression} is not known here")
    return openers[compression](path, "rb")


class NarReader:
    """Read one NAR from a stream, hash it and list its files. When out is
    given, every byte read is written to it too."""

    def __init__(self, stream, out=None):
        self.stream = stream
        self.out = out
        self.sha = hashlib.sha256()
        self.size = 0

    def take(self, count):
        """Read exactly count bytes."""
        parts = []
        while count:
            part = self.stream.read(min(count, CHUNK))
            if not part:
                raise CacheError("an archive ends early")
            self.sha.update(part)
            self.size += len(part)
            if self.out:
                self.out.write(part)
            parts.append(part)
            count -= len(part)
        return b"".join(parts)

    def skip(self, count):
        """Read count bytes and drop them, a chunk at a time."""
        while count:
            count -= len(self.take(min(count, CHUNK)))

    def number(self):
        """Read a length."""
        return int.from_bytes(self.take(8), "little")

    def string(self):
        """Read a length, that many bytes and the padding to eight."""
        size = self.number()
        if size > 1 << 16:
            raise CacheError("an archive has a name too long to be one")
        data = self.take(size)
        self.skip(-size % 8)
        return data

    def expect(self, *words):
        """Read words, or fail."""
        for word in words:
            if self.string() != word:
                raise CacheError("an archive breaks its format")

    def node(self):
        """Read a file, a link or a directory. Return its entry in the form
        of Nix's `.ls` files."""
        self.expect(b"(", b"type")
        kind = self.string()
        if kind == b"symlink":
            self.expect(b"target")
            entry = {"type": "symlink", "target": os.fsdecode(self.string())}
            self.expect(b")")
            return entry
        if kind == b"regular":
            return self.regular()
        if kind != b"directory":
            raise CacheError("an archive breaks its format")
        entries = {}
        while (word := self.string()) == b"entry":
            self.expect(b"(", b"name")
            name = os.fsdecode(self.string())
            self.expect(b"node")
            entries[name] = self.node()
            self.expect(b")")
        if word != b")":
            raise CacheError("an archive breaks its format")
        return {"type": "directory", "entries": entries}

    def regular(self):
        """Read the rest of a regular file's node."""
        entry = {"type": "regular", "size": 0}
        word = self.string()
        if word == b"executable":
            self.expect(b"")
            entry["executable"] = True
            word = self.string()
        if word == b"contents":
            size = entry["size"] = self.number()
            entry["narOffset"] = self.size
            self.skip(size + -size % 8)
            word = self.string()
        if word != b")":
            raise CacheError("an archive breaks its format")
        return entry

    def read(self):
        """Read the archive. Return its listing, the bytes of a `.ls` file."""
        self.expect(b"nix-archive-1")
        root = self.node()
        return json.dumps({"root": root, "version": 1}, separators=(",", ":")).encode()

    @property
    def hash(self):
        """The hash of what has been read, as a narinfo gives it."""
        return "sha256:" + nix32(self.sha.digest())


def read_nar(path, info):
    """Check the archive at path against info, a NarInfo: its hash and its
    size. Return its listing."""
    try:
        with decompressed(path, info.compression) as stream:
            reader = NarReader(stream)
            listing = reader.read()
            if stream.read(1):
                raise CacheError("an archive goes on after its end")
    except (CacheError, EOFError, OSError, lzma.LZMAError, zstd.ZstdError) as error:
        raise CacheError(f"{info.path}: the archive is corrupt: {error}") from error
    if reader.hash != info.nar_hash or reader.size != info.nar_size:
        raise CacheError(f"{info.path}: the archive is not the one its record names")
    return listing

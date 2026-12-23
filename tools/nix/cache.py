#!/usr/bin/env python3
"""cache.py: keep the binary cache of Nix packages on this machine's disk.

fill [PATH...]          fetch the closures of PATHs, or of nix/cache/roots,
                        from NixOS's cache, going on where a run stopped
pull [-p] PATH...       bring the closures of PATHs from the store of the
                        testing host, signing what NixOS does not have; with
                        -p that goes to the private part
remove PATH...          take PATHs out of both parts
check                   check every record, signature and archive
report                  print what the closures in nix/cache/roots take
key new                 make the next signing key, and sign with it too
key withdraw NAME       remove a key and every signature by it
key list                print the keys in use
client add|remove NAME  let a client read the private part, or no longer
client list             print the clients
conf [-p] URL           print the nix.conf lines of a client of URL
serve start|stop|status|run
                        the server; `run` stays in the foreground

-r GIB before the command sets the space a download leaves free; without it
the reserve is the greater of 40 GiB and a tenth of the volume."""

from concurrent.futures import ThreadPoolExecutor, as_completed
import contextlib
import fcntl
import getopt
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import subprocess
import sys
import threading
import time
from urllib.parse import urlsplit

from compression import zstd

import narinfo
from narinfo import CacheError, NarInfo, NarReader, STORE

REPO = Path(__file__).resolve().parents[2]
CACHE = Path(os.environ.get("RACH2_NIX_CACHE", "/Volumes/rach2-nix-and-backups/nix-cache"))
SECRETS = Path(os.environ.get("RACH2_NIX_KEYS", Path.home() / ".config/rach2/nix-cache"))
POLICY = Path(os.environ.get("RACH2_NIX_POLICY", REPO / "nix/cache"))
UPSTREAM = os.environ.get("RACH2_NIX_UPSTREAM", "https://cache.nixos.org")
NIXOS = {"cache.nixos.org-1": "6NCHdD59X431o0gWypbMrAURkbJ16ZPMQFGspcDShjY="}
GIB = 1 << 30
WORKERS = 16
ATTEMPTS = 8
TIMEOUT = 20


def say(text):
    """Print a line of progress or of fault."""
    print(f"cache: {text}", file=sys.stderr, flush=True)


def gib(size):
    """Write a size in GiB."""
    return f"{size / GIB:.2f} GiB"


def lines(path):
    """Return the lines of a list, without its comments."""
    try:
        text = path.read_text()
    except FileNotFoundError:
        return []
    return [line for line in map(str.strip, text.splitlines()) if line and line[0] != "#"]


def write(path, data, mode=0o644):
    """Put data at path whole, or leave what is there."""
    part = path.with_name(f".{path.name}.new")
    part.unlink(missing_ok=True)
    with open(os.open(part, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode), "wb") as out:
        out.write(data)
        out.flush()
        os.fsync(out.fileno())
    part.replace(path)


class Part:
    """One part of the cache, a directory that a client can name."""

    def __init__(self, root):
        self.root = root

    def record(self, digits):
        """Return the NarInfo of the path that digits name, or None."""
        try:
            return NarInfo.parse((self.root / f"{digits}.narinfo").read_bytes())
        except FileNotFoundError:
            return None

    def whole(self, digits):
        """Return the record of a path whose archive and listing are here
        too, or None."""
        info = self.record(digits)
        if info and (self.root / f"{digits}.ls").exists():
            with contextlib.suppress(FileNotFoundError):
                if (self.root / info.url).stat().st_size == info.file_size:
                    return info
        return None

    def records(self):
        """Return every record here, by its file's name."""
        return {path.stem: self.record(path.stem) for path in sorted(self.root.glob("*.narinfo"))}

    def put(self, info, archive, listing):
        """Add a path: its archive, moved from the file archive, then its
        listing, and last its record, which is what makes it exist. Paths
        with the same contents share one archive, named by its hash, which
        the first of them moved."""
        (self.root / "nar").mkdir(exist_ok=True)
        if archive.exists() or not (self.root / info.url).exists():
            with open(archive, "rb") as data:
                os.fsync(data.fileno())
            archive.replace(self.root / info.url)
        write(self.root / f"{info.hash}.ls", listing)
        write(self.root / f"{info.hash}.narinfo", info.data())


PUBLIC = Part(CACHE)
PRIVATE = Part(CACHE / "private")
PARTIAL = CACHE / ".partial"


@contextlib.contextmanager
def writing():
    """Hold the cache for the one program that may change it."""
    if not (CACHE / "nix-cache-info").is_file():
        raise CacheError(f"{CACHE} holds no cache; is its disk mounted?")
    with open(CACHE / ".lock", "w", encoding="ascii") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise CacheError("another run is changing the cache") from error
        PARTIAL.mkdir(exist_ok=True)
        PRIVATE.root.mkdir(exist_ok=True)
        if not (PRIVATE.root / "nix-cache-info").exists():
            write(PRIVATE.root / "nix-cache-info", (CACHE / "nix-cache-info").read_bytes())
        yield


def admit(need, files, reserve):
    """Refuse a download of need bytes in files files that would not leave
    the volume its reserve, in bytes, or the default for None."""
    volume = os.statvfs(CACHE)
    free = volume.f_bavail * volume.f_frsize
    if reserve is None:
        reserve = max(40 * GIB, volume.f_blocks * volume.f_frsize // 10)
    need += files * volume.f_frsize
    if free - need < reserve:
        raise CacheError(f"refused: the volume of {CACHE} needs {gib(need)} and a reserve of "
                         f"{gib(reserve)}, and {gib(free)} is free")
    if volume.f_files and volume.f_favail < files:
        raise CacheError(f"refused: the volume of {CACHE} needs {files} more files, "
                         f"and {volume.f_favail} are free")


# Public keys and secrets.

def trusted():
    """Return the project's public keys in use, by name."""
    rows = [line.split(":", 1) for line in lines(POLICY / "keys") if not line.startswith("-")]
    return {name: value for name, value in rows}


def secret_keys():
    """Return the secret keys in use, in Nix's form."""
    keys = []
    for name in trusted():
        path = SECRETS / f"{name}.secret"
        if not path.exists():
            raise CacheError(f"{path} is missing: nothing can be signed with {name}")
        if path.stat().st_mode & 0o077:
            raise CacheError(f"{path} can be read by others; it must have mode 0600")
        keys.append(path.read_text())
    if not keys:
        raise CacheError("there is no signing key; make one with `key new`")
    return keys


def signed(info, keys):
    """Return info with the signatures of keys alone."""
    return info.with_sigs([narinfo.sign(key, info.fingerprint()) for key in keys])


def resign():
    """Give each of the project's own records the signatures of the keys in
    use and no other."""
    keys = secret_keys()
    count = 0
    for part in (PUBLIC, PRIVATE):
        for digits, info in part.records().items():
            if not info.signed_by(NIXOS):
                write(part.root / f"{digits}.narinfo", signed(info, keys).data())
                count += 1
    say(f"signed {count} records with {' and '.join(trusted())}")


def key(words):
    """Run the `key` commands."""
    names = [line.lstrip("-").split(":")[0] for line in lines(POLICY / "keys")]
    if words == ["list"]:
        print("\n".join(f"{name}:{value}" for name, value in trusted().items()))
    elif words == ["new"]:
        number = max([int(name.rsplit("-", 1)[1]) for name in names], default=0) + 1
        secret, public = narinfo.new_key(f"rach2-cache-{number}")
        SECRETS.mkdir(mode=0o700, parents=True, exist_ok=True)
        with writing():
            write(SECRETS / f"rach2-cache-{number}.secret", (secret + "\n").encode(), 0o600)
            with open(POLICY / "keys", "a", encoding="ascii") as out:
                out.write(public + "\n")
            resign()
    elif len(words) == 2 and words[0] == "withdraw":
        name = words[1]
        if name not in trusted():
            raise CacheError(f"{name} is not a key in use")
        if len(trusted()) == 1:
            raise CacheError(f"{name} is the only key; make the next one first")
        with writing():
            text = (POLICY / "keys").read_text()
            write(POLICY / "keys", text.replace(f"{name}:", f"-{name}:").encode())
            (SECRETS / f"{name}.secret").unlink(missing_ok=True)
            resign()
    else:
        raise getopt.GetoptError("key new, key withdraw NAME or key list")


def client(words):
    """Run the `client` commands."""
    path = SECRETS / "clients"
    rows = dict(line.split() for line in lines(path))
    if words == ["list"]:
        print("\n".join(rows))
        return
    if len(words) != 2 or words[0] not in ("add", "remove") or \
            not re.fullmatch(r"[a-z0-9-]+", words[1]):
        raise getopt.GetoptError("client add NAME, client remove NAME or client list")
    name = words[1]
    if words[0] == "add":
        token = secrets.token_hex(24)
        rows[name] = hashlib.sha256(token.encode()).hexdigest()
        print(f"machine MAC login {name} password {token}")
    elif rows.pop(name, None) is None:
        raise CacheError(f"{name} is not a client")
    SECRETS.mkdir(mode=0o700, parents=True, exist_ok=True)
    write(path, "".join(f"{row} {value}\n" for row, value in rows.items()).encode(), 0o600)


# NixOS's cache.

class Upstream:
    """Reads from NixOS's cache, each thread on a connection of its own."""

    def __init__(self, url=UPSTREAM):
        self.url = urlsplit(url)
        self.local = threading.local()

    def open(self, name, start=0):
        """Ask for a file from its byte start on. Return the response."""
        link = getattr(self.local, "link", None)
        if link is None:
            kind = http.client.HTTPSConnection if self.url.scheme == "https" \
                else http.client.HTTPConnection
            link = self.local.link = kind(self.url.netloc, timeout=TIMEOUT)
        headers = {"User-Agent": "nix-cache-fill"}
        if start:
            headers["Range"] = f"bytes={start}-"
        link.request("GET", f"{self.url.path.rstrip('/')}/{name}", headers=headers)
        answer = link.getresponse()
        if answer.status in (200, 206, 404, 416):
            return answer
        raise http.client.HTTPException(f"status {answer.status}")

    def retry(self, name, step):
        """Run step until it succeeds. It returns what to return, and raises
        when the connection or the server failed. ATTEMPTS failures in a row
        that brought no byte end it."""
        failures = 0
        while True:
            before = self.local.__dict__.get("bytes", 0)
            try:
                return step()
            except (OSError, http.client.HTTPException) as error:
                link = self.local.__dict__.pop("link", None)
                if link:
                    link.close()
                failures = failures + 1 if self.local.__dict__.get("bytes", 0) == before else 1
                if failures == ATTEMPTS:
                    raise CacheError(f"{name}: no answer after {ATTEMPTS} tries: {error}") \
                        from error
                say(f"{name}: {error or type(error).__name__}; try {failures + 1}")
                time.sleep(min(2 ** failures, 30) * (0.5 + secrets.randbelow(100) / 100))

    def small(self, name):
        """Return the bytes of a small file, or None when there is none."""
        def step():
            answer = self.open(name)
            data = answer.read()
            return data if answer.status == 200 else None
        return self.retry(name, step)

    def large(self, name, path, size, count):
        """Bring path, a file that may have the first bytes, to size bytes,
        telling count of each piece."""
        def step():
            start = path.stat().st_size if path.exists() else 0
            if start >= size:
                return
            answer = self.open(name, start)
            if answer.status not in (200, 206):
                answer.read()
                raise CacheError(f"{name}: NixOS's cache has the record and not the archive")
            if answer.status == 200 and start:
                count(-start)
            with open(path, "ab" if answer.status == 206 else "wb") as out:
                while data := answer.read(1 << 18):
                    out.write(data)
                    self.local.bytes = self.local.__dict__.get("bytes", 0) + len(data)
                    count(len(data))
            if path.stat().st_size < size:
                raise http.client.IncompleteRead(b"")
        self.retry(name, step)


class Progress:
    """Counts bytes and says how far a download is, every ten seconds."""

    def __init__(self, total):
        self.total = total
        self.done = 0
        self.next = time.monotonic() + 10
        self.lock = threading.Lock()

    def __call__(self, size):
        with self.lock:
            self.done += size
            if time.monotonic() >= self.next:
                self.next += 10
                say(f"fetched {gib(self.done)} of {gib(self.total)}")


def base(path):
    """Return the name of a store path that a person gave, checked."""
    name = path.removeprefix(STORE)
    if not narinfo.STORE_NAME.match(name):
        raise CacheError(f"{path}: not a store path")
    return name


def upstream_record(source, name):
    """Return NixOS's record of a store path, its signature checked, or None
    when its cache does not have the path. Records of paths not fetched yet
    wait in PARTIAL."""
    digits = name[:32]
    kept = PARTIAL / f"{digits}.narinfo"
    if kept.exists():
        info = NarInfo.parse(kept.read_bytes())
    else:
        data = source.small(f"{digits}.narinfo")
        if data is None:
            return None
        info = NarInfo.parse(data)
    if info.name != name:
        raise CacheError(f"{name}: NixOS's cache answers with {info.name}")
    if not info.signed_by(NIXOS):
        raise CacheError(f"{name}: NixOS's signature is missing or false")
    if not kept.exists():
        write(kept, info.data())
    return info


def walk(source, names, pool):
    """Follow references from names. Return the NarInfos by store path's
    name, and the paths NixOS does not have with one that needs each."""
    found, absent, wanted = {}, {}, {name: None for name in names}

    def look(name):
        info = PUBLIC.record(name[:32])
        return info if info and info.signed_by(NIXOS) else upstream_record(source, name)

    while wanted:
        answers = list(zip(wanted, pool.map(look, wanted)))
        absent.update({name: wanted[name] for name, info in answers if info is None})
        found.update({name: info for name, info in answers if info})
        wanted = {ref: name for name, info in answers if info for ref in info.refs
                  if ref not in found and ref not in absent}
    return found, absent


def fetch(source, info, count):
    """Bring one path of NixOS's into the public part."""
    archive = PUBLIC.root / info.url
    if archive.exists():
        # An earlier run, or a trial without listings, left the archive.
        with contextlib.suppress(CacheError):
            PUBLIC.put(info, archive, narinfo.read_nar(archive, info))
            count(info.file_size)
            return
    part = PARTIAL / f"{info.hash}.nar"
    if part.exists():
        count(part.stat().st_size)
    for last in (False, True):
        source.large(info.url, part, info.file_size, count)
        try:
            listing = narinfo.read_nar(part, info)
            break
        except CacheError as error:
            count(-part.stat().st_size)
            part.unlink()
            if last:
                raise
            say(f"{error}; fetching it again")
    PUBLIC.put(info, part, listing)
    (PARTIAL / f"{info.hash}.narinfo").unlink(missing_ok=True)


def fetch_all(source, infos, pool):
    """Bring paths of NixOS's into the public part, saying how far it is."""
    progress = Progress(sum(info.file_size for info in infos))
    failed = []
    jobs = [pool.submit(fetch, source, info, progress) for info in infos]
    for job in as_completed(jobs):
        try:
            job.result()
        except CacheError as error:
            failed.append(error)
            say(error)
    if failed:
        raise CacheError(f"{len(failed)} of {len(infos)} paths did not come; "
                         "run the same command again for the rest")


def left(infos):
    """Return those of infos that the public part lacks, and the bytes that
    their archives still take."""
    rest = [info for info in infos if not PUBLIC.whole(info.hash)]
    have = sum(path.stat().st_size for info in rest
               for path in (PARTIAL / f"{info.hash}.nar", PUBLIC.root / info.url) if path.exists())
    return rest, max(0, sum(info.file_size for info in rest) - have)


def roots():
    """Return the closures' roots, the store paths' names by root's name."""
    groups = {}
    for line in lines(POLICY / "roots"):
        name, path = line.split()
        groups.setdefault(name, []).append(base(path))
    return groups


def fill(paths, reserve):
    """Run the `fill` command."""
    names = [base(path) for path in paths] or \
        list(dict.fromkeys(name for group in roots().values() for name in group))
    source = Upstream()
    with writing(), ThreadPoolExecutor(WORKERS) as pool:
        found, absent = walk(source, names, pool)
        rest, need = left(found.values())
        say(f"{len(found)} paths, {len(rest)} to fetch, {gib(need)}")
        admit(need, 3 * len(rest), reserve)
        fetch_all(source, rest, pool)
        shutil.rmtree(PARTIAL)
    for name, user in absent.items():
        say(f"NixOS does not have {name}" + (f", which {user} needs" if user else ""))
    say(f"complete: {len(found)} paths, {len(absent)} that NixOS does not have")


# The project's own packages.

@contextlib.contextmanager
def on_host(script):
    """Start a bash script where the testing host's store is."""
    words = ["sh", str(REPO / "tools/nix/host.sh")]
    with subprocess.Popen(words, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as host:
        host.stdin.write(b"set -e -o pipefail\n" + script.encode())
        host.stdin.close()
        yield host.stdout
        host.stdout.read()
    if host.returncode:
        raise CacheError(f"the testing host failed with status {host.returncode}")


def describe(names):
    """Return what the testing host's store knows of the closures of names,
    by store path's name."""
    words = " ".join(f"'{STORE}{name}'" for name in names)
    with on_host("nix --extra-experimental-features nix-command path-info -r --json "
                 f"--json-format 1 {words}\n") as out:
        text = out.read()
    try:
        rows = json.loads(text)
    except ValueError as error:
        raise CacheError("the testing host did not describe the closure") from error
    return {base(path): row for path, row in rows.items() if row}


def refuse_private(own, rows):
    """Refuse to publish own, names that NixOS does not have, when one is
    not on the public list or is in the private part."""
    patterns = lines(POLICY / "public")
    bad = [name for name in own
           if not narinfo.listed(name, patterns) or PRIVATE.record(name[:32])]
    for name in bad:
        users = [user for user, row in rows.items()
                 if user != name and STORE + name in row["references"]]
        where = "is in the private part" if PRIVATE.record(name[:32]) else \
            "is not on the list nix/cache/public"
        say(f"{name} {where}" + (f"; {users[0]} needs it" if users else ""))
    if bad:
        raise CacheError(f"refused: {len(bad)} paths may not be public; nothing was published")


def follows(stream):
    """Say whether another path follows in what `nix-store --export` wrote.
    xargs runs it more than once for a long list, and each run ends what it
    writes with a 0."""
    while first := stream.read(1):
        mark = int.from_bytes(first + NarReader(stream).take(7), "little")
        if mark == 1:
            return True
        if mark:
            raise CacheError("the testing host's export breaks its format")
    return False


def receive(names, rows, part):
    """Bring the archives of names from the testing host. Yield each path's
    record without a signature, its archive's file and its listing."""
    words = "\n".join(STORE + name for name in names)
    with on_host(f"xargs nix-store --export << 'END' | zstd -q -T4\n{words}\nEND\n") as out, \
            zstd.open(out, "rb") as stream:
        while follows(stream):
            archive = PARTIAL / "incoming.nar"
            options = {zstd.CompressionParameter.compression_level: 9,
                       zstd.CompressionParameter.nb_workers: 8}
            with zstd.open(archive, "wb", options=options) as packed:
                nar = NarReader(stream, packed)
                listing = nar.read()
            tail = NarReader(stream)
            tail.number()
            name = base(os.fsdecode(tail.string()))
            for _ in range(tail.number()):
                tail.string()
            tail.string()
            tail.number()
            row = rows.get(name)
            if not row or nar.hash != narinfo.nix_hash(row["narHash"]):
                raise CacheError(f"{name}: the archive is not the one the host described")
            with open(archive, "rb") as data:
                file_hash = narinfo.nix32(hashlib.file_digest(data, "sha256").digest())
            kept = archive.with_name(f"own-{part}-{file_hash}.nar")
            archive.replace(kept)
            fields = [("StorePath", STORE + name), ("URL", f"nar/{file_hash}.nar.zst"),
                      ("Compression", "zstd"), ("FileHash", f"sha256:{file_hash}"),
                      ("FileSize", str(kept.stat().st_size)), ("NarHash", nar.hash),
                      ("NarSize", str(nar.size)),
                      ("References", " ".join(sorted(base(ref) for ref in row["references"])))]
            if row.get("deriver"):
                fields.append(("Deriver", base(row["deriver"])))
            if row.get("ca"):
                fields.append(("CA", row["ca"]))
            yield NarInfo(fields), kept, listing


def pull(paths, private, reserve):
    """Run the `pull` command."""
    names = [base(path) for path in paths]
    if not names:
        raise getopt.GetoptError("pull [-p] PATH...")
    target, label = (PRIVATE, "private") if private else (PUBLIC, "public")
    source = Upstream()
    with writing(), ThreadPoolExecutor(WORKERS) as pool:
        keys = secret_keys()
        rows = describe(names)
        answers = pool.map(lambda name: PUBLIC.record(name[:32]) or
                           upstream_record(source, name), rows)
        theirs = {name: info for name, info in zip(rows, answers)
                  if info and info.signed_by(NIXOS)}
        own = [name for name in rows if name not in theirs]
        if not private:
            refuse_private(own, rows)
        new = [name for name in own
               if not PUBLIC.whole(name[:32]) and not target.whole(name[:32])]
        # NixOS's records may name paths the host's own copy did not need.
        found, _ = walk(source, theirs, pool)
        rest, need = left(found.values())
        size = sum(rows[name]["narSize"] for name in new)
        say(f"{len(rows)} paths: {len(theirs)} of NixOS's, {len(rest)} to fetch, {gib(need)}; "
            f"{len(own)} {label}, {len(new)} to bring, {gib(size)} at most")
        admit(need + size, 3 * (len(rest) + len(new)), reserve)
        fetch_all(source, rest, pool)
        if new:
            came = list(receive(new, rows, label))
            if {info.name for info, _, _ in came} != set(new):
                raise CacheError("the testing host did not send every path")
            for info, archive, listing in came:
                target.put(signed(info, keys), archive, listing)
        shutil.rmtree(PARTIAL)
    say(f"complete: {len(new)} paths added to the {label} part")


def remove(paths):
    """Run the `remove` command."""
    with writing():
        for name in map(base, paths):
            for part in (PUBLIC, PRIVATE):
                info = part.record(name[:32])
                if info:
                    (part.root / f"{info.hash}.narinfo").unlink()
                    (part.root / f"{info.hash}.ls").unlink(missing_ok=True)
                    if info.url not in {other.url for other in part.records().values()}:
                        (part.root / info.url).unlink(missing_ok=True)
                    say(f"removed {name}")


def judge(part, digits, info, patterns):
    """Return what is wrong with one path of a part, a line each."""
    faults = []
    if info.hash != digits:
        return [f"the file {digits}.narinfo describes {info.name}"]
    theirs = info.signed_by(NIXOS)
    if not theirs and not info.signed_by(trusted()):
        faults.append(f"{info.name}: no key in use signed it")
    if part is PUBLIC and not theirs and not narinfo.listed(info.name, patterns):
        faults.append(f"{info.name}: in the public part and not on the list nix/cache/public")
    for ref in info.refs:
        if not PUBLIC.record(ref[:32]):
            if part is PUBLIC:
                faults.append(f"{info.name}: needs {ref}, which the public part lacks")
            elif not PRIVATE.record(ref[:32]):
                faults.append(f"{info.name}: needs {ref}, which neither part has")
    try:
        if narinfo.read_nar(part.root / info.url, info) != \
                (part.root / f"{digits}.ls").read_bytes():
            faults.append(f"{info.name}: its listing is not its archive's")
    except (CacheError, FileNotFoundError) as error:
        faults.append(str(error))
    return faults


def check():
    """Run the `check` command."""
    patterns = lines(POLICY / "public")
    count, faults = 0, []
    with writing(), ThreadPoolExecutor(WORKERS) as pool:
        for part in (PUBLIC, PRIVATE):
            records = part.records()
            count += len(records)
            for found in pool.map(lambda row, part=part: judge(part, *row, patterns),
                                  records.items()):
                faults += found
            known = {info.url for info in records.values()}
            faults += [f"{path}: no record names it" for path in sorted(part.root.glob("nar/*"))
                       if f"nar/{path.name}" not in known]
    for fault in faults:
        say(fault)
    if faults:
        raise CacheError(f"{len(faults)} faults in {count} paths")
    say(f"checked {count} paths, no fault")


def report():
    """Run the `report` command: the closures' sizes, then each part's."""
    public, private = PUBLIC.records(), PRIVATE.records()
    print(f"{'closure':<18}{'paths':>7}{'lacking':>9}{'packed MiB':>12}{'unpacked MiB':>14}")

    def row(title, infos, lacking):
        packed = sum(info.file_size for info in infos) / (1 << 20)
        unpacked = sum(info.nar_size for info in infos) / (1 << 20)
        print(f"{title:<18}{len(infos):>7}{lacking:>9}{packed:>12.0f}{unpacked:>14.0f}")

    every, gone = {}, set()
    for title, names in roots().items():
        seen, todo = {}, list(names)
        lacking = set()
        while todo:
            name = todo.pop()
            if name in seen or name in lacking:
                continue
            info = public.get(name[:32])
            if info:
                seen[name] = info
                todo += info.refs
            else:
                lacking.add(name)
        every.update(seen)
        gone |= lacking
        row(title, seen.values(), len(lacking))
    row("all of them", every.values(), len(gone))
    own = [info for info in public.values() if not info.signed_by(NIXOS)]
    row("NixOS's, kept", [info for info in public.values() if info not in own], 0)
    row("Rach2's, public", own, 0)
    row("private", private.values(), 0)
    for name in sorted(gone):
        print(f"lacking: {name}")


def conf(url, private):
    """Run the `conf` command."""
    url = url.rstrip("/")
    urls = [url] + ([f"{url}/private"] if private else []) + [UPSTREAM]
    keys = {**NIXOS, **trusted()}
    print(f"substituters = {' '.join(urls)}")
    print(f"trusted-public-keys = {' '.join(f'{name}:{value}' for name, value in keys.items())}")
    if private:
        print("netrc-file = /etc/nix/netrc")
    print("connect-timeout = 5\nstalled-download-timeout = 30")


def main(args):
    """Run one command. Return the exit status."""
    reserve = None
    options, args = getopt.getopt(args, "r:")
    for _, value in options:
        reserve = int(float(value) * GIB)
    if not args:
        raise getopt.GetoptError("a command is missing")
    command, words = args[0], args[1:]
    private = False
    if command in ("pull", "conf"):
        options, words = getopt.getopt(words, "p")
        private = bool(options)
    if command == "fill":
        fill(words, reserve)
    elif command == "pull":
        pull(words, private, reserve)
    elif command == "remove" and words:
        remove(words)
    elif command == "key":
        key(words)
    elif command == "client":
        client(words)
    elif command == "conf" and len(words) == 1:
        conf(words[0], private)
    elif command == "serve" and len(words) == 1:
        import server
        return server.command(words[0], CACHE, SECRETS / "clients")
    elif (command, words) in (("check", []), ("report", [])):
        {"check": check, "report": report}[command]()
    else:
        raise getopt.GetoptError(f"{command}: no such command, or its arguments are wrong")
    return 0


def stopped(*_):
    """End at once on Ctrl-C, without waiting for the other threads: what is
    written so far is whole or goes on later."""
    say("stopped; the same command goes on from here")
    os._exit(130)


if __name__ == "__main__":
    signal.signal(signal.SIGINT, stopped)
    try:
        sys.exit(main(sys.argv[1:]))
    except getopt.GetoptError as usage:
        print(f"cache: {usage}\n\n{__doc__}", file=sys.stderr)
        sys.exit(2)
    except CacheError as failure:
        say(failure)
        sys.exit(1)

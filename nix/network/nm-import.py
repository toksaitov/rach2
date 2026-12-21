"""nm-import: write the networks of wpa_supplicant's files as NetworkManager's
keyfiles, each network once.

Usage: python3 -I nm-import.py STATE CERTS CONNECTIONS [ROOT FILE]...

Each FILE is a file of wpa_supplicant's networks, its path in the tree at
ROOT, as wlan0.conf is in the GNU root's; a certificate it names is read in
that tree too. The files are read in their order, and a network of a later
file with the SSID and the kind of protection of an earlier one is the same
network, which the earlier file gives.

A network becomes a keyfile in CONNECTIONS, owned by root and mode 0600, and
its UUID, which its SSID and its kind of protection make, is added to the
record STATE/networkmanager. A network whose UUID is in the record, or in a
keyfile of CONNECTIONS, is left alone, so that a second run changes nothing
and a network removed in NetworkManager is not brought back. A CA file that a
network names is copied to CERTS, mode 0644, since ROOT may be mounted only
for this run and NixOS's wpa_supplicant, which reads it as a user of its
own, sees /etc alone.

An enterprise network that `wifi connect` pinned has the ca_cert
`hash://server/sha256/HASH`. NetworkManager has no such form, but gives
wpa_supplicant the path of a CA file as it is, so the keyfile names the pin
as that path and wpa_supplicant checks the server against it as before.

A network that NetworkManager cannot hold as it was, such as one of WEP or
one with a client's key, is not imported, so that it never joins with less
protection than it had. No secret and no SSID reaches the output: a network
is named by its place in its file. The exit status is 0 unless a file could
not be read or written, and then 1.
"""

import os
import re
import stat
import sys
import uuid

# The namespace of the UUIDs of imported networks.
NAMESPACE = uuid.uuid5(uuid.NAMESPACE_URL, "https://github.com/toksaitov/rach2/nix/network/nm-import")

# NetworkManager's range of connection.autoconnect-priority.
PRIORITY_MIN = -999
PRIORITY_MAX = 999

# The largest certificate copied, in bytes.
CERT_MAX = 1 << 20

# wpa_supplicant's EAP methods that need no more than an identity and a
# password, by NetworkManager's names.
EAP_METHODS = {"PEAP": "peap", "TTLS": "ttls", "PWD": "pwd"}

# The inner methods of phase2's auth= and autheap=, which NetworkManager
# takes in lower case.
PHASE2_AUTH = {"PAP", "CHAP", "MSCHAP", "MSCHAPV2", "GTC", "OTP", "MD5"}
PHASE2_AUTHEAP = {"MD5", "MSCHAPV2", "OTP", "GTC"}

# The fields that NetworkManager cannot be given here, and what they are.
UNSUPPORTED = {
    "client_cert": "a client certificate",
    "private_key": "a private key",
    "client_cert2": "a client certificate",
    "private_key2": "a private key",
    "wep_key0": "WEP",
    "wep_key1": "WEP",
    "wep_key2": "WEP",
    "wep_key3": "WEP",
    "pac_file": "a PAC file",
    "engine": "a key in an engine",
    "pcsc": "a smart card",
}


class Skip(Exception):
    """A network that is not imported, with the reason."""


def say(line):
    print("nm-import: " + line, file=sys.stderr)


def config_lines(data):
    """Yield the lines of a wpa_supplicant file as its reader takes them
    (wpa_config_get_line of config_file.c): with no space before or after,
    and with no comment, which begins at a `#` after the last double quote of
    the line, or anywhere on a line with fewer than two."""
    for raw in data.split(b"\n"):
        line = raw.lstrip(b" \t\r")
        if not line or line.startswith(b"#"):
            continue
        first = line.find(b'"')
        start = 0
        if first >= 0:
            last = line.rfind(b'"')
            start = last if last > first else 0
        hash_at = line.find(b"#", start)
        if hash_at >= 0:
            line = line[:hash_at]
        line = line.rstrip(b" \t\r\n")
        if line:
            yield line


def networks(data):
    """Return the network blocks of a wpa_supplicant file, each a dict of the
    raw values of its fields; the blocks of blobs and credentials are passed
    over."""
    found = []
    block = None
    other = False
    for line in config_lines(data):
        if other:
            other = line != b"}"
            continue
        if block is None:
            if line == b"network={":
                block = {}
            elif line.endswith(b"={"):
                other = True
            continue
        if line == b"}":
            found.append(block)
            block = None
            continue
        name, sep, value = line.partition(b"=")
        if sep:
            block[name.decode("ascii", "replace").strip()] = value
    return found


def printf_decode(data):
    """Decode the escapes of a P"..." value, as printf_decode of
    utils/common.c does."""
    simple = {0x5C: 0x5C, 0x22: 0x22, 0x6E: 0x0A, 0x72: 0x0D, 0x74: 0x09, 0x65: 0x1B}
    out = bytearray()
    i = 0
    while i < len(data):
        c = data[i]
        i += 1
        if c != 0x5C or i >= len(data):
            out.append(c)
            continue
        c = data[i]
        i += 1
        if c in simple:
            out.append(simple[c])
        elif c == 0x78:
            m = re.match(rb"[0-9a-fA-F]{1,2}", data[i:])
            if m:
                out.append(int(m.group(0), 16))
                i += len(m.group(0))
        elif 0x30 <= c <= 0x37:
            m = re.match(rb"[0-7]{0,2}", data[i:])
            out.append(int(bytes([c]) + m.group(0), 8) & 0xFF)
            i += len(m.group(0))
        else:
            out.append(c)
    return bytes(out)


def string(value):
    """Return the bytes of a string field, "text", P"escaped" or hex, as
    wpa_config_parse_string reads it; or None when it is none of them."""
    if value.startswith(b'"'):
        if len(value) < 2 or not value.endswith(b'"'):
            return None
        return value[1:-1]
    if value.startswith(b'P"'):
        if len(value) < 3 or not value.endswith(b'"'):
            return None
        return printf_decode(value[2:-1])
    if len(value) % 2 == 0 and re.fullmatch(rb"[0-9a-fA-F]*", value):
        return bytes.fromhex(value.decode("ascii"))
    return None


def text(net, name):
    """Return string field `name` of `net` as UTF-8 text, or None when it is
    missing; raise Skip when it does not read."""
    if name not in net:
        return None
    value = string(net[name])
    if value is None:
        raise Skip("its " + name + " does not read")
    try:
        return value.decode("utf-8")
    except UnicodeDecodeError:
        raise Skip("its " + name + " is not UTF-8") from None


def number(net, name, default):
    """Return integer field `name` of `net`, or `default` when it is
    missing."""
    if name not in net:
        return default
    try:
        return int(net[name].decode("ascii"), 10)
    except ValueError:
        raise Skip("its " + name + " is not a number") from None


def words(net, name):
    """Return the words of field `name` of `net` in upper case, quoted or
    not."""
    value = net.get(name, b"")
    if len(value) >= 2 and value.startswith(b'"') and value.endswith(b'"'):
        value = value[1:-1]
    return value.decode("ascii", "replace").upper().split()


def kind_of(net):
    """Return NetworkManager's key-mgmt for `net`, or "open"."""
    if "key_mgmt" not in net:
        # wpa_supplicant's default, WPA-PSK WPA-EAP, with what it was given
        if "psk" in net:
            return "wpa-psk"
        if "eap" in net or "identity" in net:
            return "wpa-eap"
        raise Skip("it has neither a psk nor an identity")
    mgmt = set(words(net, "key_mgmt"))
    if mgmt & {"WPA-EAP", "WPA-EAP-SHA256", "FT-EAP", "FT-EAP-SHA384"}:
        return "wpa-eap"
    # NetworkManager's wpa-psk offers SAE too, where the radio can
    if mgmt & {"WPA-PSK", "WPA-PSK-SHA256", "FT-PSK"}:
        return "wpa-psk"
    if mgmt & {"SAE", "FT-SAE"}:
        return "sae"
    if mgmt == {"OWE"}:
        return "owe"
    if mgmt == {"NONE"}:
        return "open"
    raise Skip("its key_mgmt " + " ".join(sorted(mgmt)) + " has no counterpart")


def escape(value):
    """Return `value` as g_key_file_set_string writes a string."""
    out = []
    for i, c in enumerate(value):
        if c == " " and i == 0:
            out.append("\\s")
        elif c == "\n":
            out.append("\\n")
        elif c == "\t":
            out.append("\\t")
        elif c == "\r":
            out.append("\\r")
        elif c == "\\":
            out.append("\\\\")
        else:
            out.append(c)
    return "".join(out)


def ssid_value(ssid):
    """Return the keyfile's value of the SSID `ssid`: its text when it is
    printable ASCII that reads as no list of numbers, otherwise the list of
    its bytes, which NetworkManager's get_bytes tries first."""
    if all(0x20 <= b < 0x7F for b in ssid) and b";" not in ssid and not re.fullmatch(rb"[\s0-9]*", ssid):
        return escape(ssid.decode("ascii"))
    return "".join("%d;" % b for b in ssid)


def file_name(ssid, connections, uuid_text):
    """Return a name in `connections` for the keyfile of the SSID `ssid`:
    the SSID with what a name should not hold replaced, and the UUID's first
    part added when a file has that name already."""
    base = "".join(chr(b) if 0x20 < b < 0x7F and b not in b"/\\*" else "_" for b in ssid)
    base = (base.lstrip(".") or "wifi")[:200]
    name = base + ".nmconnection"
    if os.path.lexists(os.path.join(connections, name)):
        name = base + "-" + uuid_text[:8] + ".nmconnection"
    return name


def inside(root, path):
    """Return the path in the host of `path` in the tree at `root`, following
    symbolic links as if `root` were /; or None when `path` is relative or a
    chain of links is too long."""
    if not path.startswith("/"):
        return None
    parts = [p for p in path.split("/") if p]
    done = []
    hops = 0
    while parts:
        part = parts.pop(0)
        if part == ".":
            continue
        if part == "..":
            if done:
                done.pop()
            continue
        here = os.path.join(root, *done, part)
        if os.path.islink(here):
            hops += 1
            if hops > 40:
                return None
            target = os.readlink(here)
            if target.startswith("/"):
                done = []
            parts = [p for p in target.split("/") if p] + parts
            continue
        done.append(part)
    return os.path.join(root, *done)


def sync_dir(folder):
    fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def write_file(path, data, mode):
    """Write `data` to `path` with `mode`, through a hidden file beside it
    that is renamed into place once it is on the disk."""
    folder, name = os.path.split(path)
    temp = os.path.join(folder, "." + name + ".new")
    try:
        os.unlink(temp)
    except FileNotFoundError:
        pass
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        os.fchmod(fd, mode)
        view = memoryview(data)
        while view:
            view = view[os.write(fd, view) :]
        os.fsync(fd)
    finally:
        os.close(fd)
    os.rename(temp, path)
    sync_dir(folder)


def certificate(net, name, root, certs, copy_name, copies):
    """Return the keyfile's value of the certificate field `name` of `net`,
    or None when it has none: the pin of `wifi connect` as a path, or the path
    of a copy in `certs`, which is added to `copies` as its path and its
    bytes, of the file in the tree at `root`."""
    value = text(net, name)
    if not value:
        return None
    if value.startswith("hash://"):
        if not re.fullmatch(r"hash://server/sha256/[0-9a-fA-F]{64}", value):
            raise Skip("its " + name + " is a pin of no SHA-256")
        return "file://" + value
    if value.startswith("probe://"):
        raise Skip("its server's certificate was never trusted")
    real = inside(root, value)
    if real is None:
        raise Skip("its " + name + " names no file by its full path")
    try:
        fd = os.open(real, os.O_RDONLY | os.O_NOFOLLOW)
    except OSError as e:
        raise Skip("its " + name + " does not open: " + e.strerror) from None
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size > CERT_MAX:
            raise Skip("its " + name + " is not a file of a certificate")
        data = os.read(fd, CERT_MAX + 1)
    finally:
        os.close(fd)
    copy = os.path.join(certs, copy_name)
    copies.append((copy, data))
    return "file://" + copy


def phase2(net):
    """Return the keyfile's entry of the inner method of `net`, auth= or
    autheap= of phase2, of which NetworkManager takes exactly one."""
    found = []
    for word in (text(net, "phase2") or "").split():
        key, _, method = word.partition("=")
        method = method.upper()
        if key == "auth" and method in PHASE2_AUTH:
            found.append(("phase2-auth", method.lower()))
        elif key == "autheap" and method in PHASE2_AUTHEAP:
            found.append(("phase2-autheap", method.lower()))
        else:
            raise Skip("its phase2 " + key + " has no counterpart")
    if len(found) != 1:
        raise Skip("its phase2 does not name one inner method")
    return found[0]


def phase1(net):
    """Return the keyfile's entries of PEAP's version and label in phase1."""
    found = []
    for word in (text(net, "phase1") or "").split():
        key, _, value = word.partition("=")
        if key in ("peapver", "peaplabel") and value in ("0", "1"):
            found.append(("phase1-" + key, value))
    return found


def keyfile(net, kind, ssid, uuid_text, root, certs, copies):
    """Return the text of the keyfile of `net`, and add to `copies` the
    certificates it names that are to be copied."""
    connection = [
        ("id", escape(ssid.decode("utf-8", "replace"))),
        ("uuid", uuid_text),
        ("type", "wifi"),
    ]
    if number(net, "disabled", 0) == 1:
        connection.append(("autoconnect", "false"))
    priority = number(net, "priority", 0)
    if priority:
        priority = max(PRIORITY_MIN, min(PRIORITY_MAX, priority))
        connection.append(("autoconnect-priority", str(priority)))

    wifi = [("mode", "infrastructure"), ("ssid", ssid_value(ssid))]
    if number(net, "scan_ssid", 0):
        wifi.append(("hidden", "true"))
    if "bssid" in net:
        bssid = net["bssid"].decode("ascii", "replace")
        if not re.fullmatch(r"[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}", bssid):
            raise Skip("its bssid does not read")
        wifi.append(("bssid", bssid.upper()))

    security = []
    eap = []
    if kind != "open":
        security.append(("key-mgmt", kind))
        pmf = number(net, "ieee80211w", None)
        if pmf is not None:
            # wpa_supplicant's 0, 1 and 2 are NetworkManager's 1, 2 and 3:
            # disable, optional and required
            if pmf not in (0, 1, 2):
                raise Skip("its ieee80211w is not 0, 1 or 2")
            security.append(("pmf", str(pmf + 1)))
    if kind in ("wpa-psk", "sae"):
        psk = net.get("psk", b"")
        if kind == "sae" and "sae_password" in net:
            secret = text(net, "sae_password")
        elif psk.startswith(b'"'):
            secret = text(net, "psk")
            if not 8 <= len(secret.encode("utf-8")) <= 63:
                raise Skip("its passphrase is not of 8 to 63 bytes")
        elif kind == "wpa-psk" and re.fullmatch(rb"[0-9a-fA-F]{64}", psk):
            secret = psk.decode("ascii").lower()
        else:
            raise Skip("it has neither a passphrase nor a key of 64 hex digits")
        security.append(("psk", escape(secret)))
    elif kind == "wpa-eap":
        names = []
        for method in words(net, "eap") or ["PEAP", "TTLS"]:
            if method not in EAP_METHODS:
                raise Skip("its EAP method " + method + " has no counterpart")
            names.append(EAP_METHODS[method])
        eap.append(("eap", "".join(n + ";" for n in names)))
        identity = text(net, "identity")
        if not identity:
            raise Skip("it has no identity")
        eap.append(("identity", escape(identity)))
        anonymous = text(net, "anonymous_identity")
        if anonymous:
            eap.append(("anonymous-identity", escape(anonymous)))
        if "password" in net:
            if net["password"].startswith((b"hash:", b"ext:")):
                raise Skip("its password is a hash or kept elsewhere")
            password = text(net, "password")
            if password:
                eap.append(("password", escape(password)))
        for field, key, suffix in (("ca_cert", "ca-cert", "-ca.pem"), ("ca_cert2", "phase2-ca-cert", "-ca2.pem")):
            value = certificate(net, field, root, certs, uuid_text + suffix, copies)
            if value:
                eap.append((key, escape(value)))
        for field, key in (
            ("domain_suffix_match", "domain-suffix-match"),
            ("domain_match", "domain-match"),
            ("subject_match", "subject-match"),
        ):
            value = text(net, field)
            if value:
                eap.append((key, escape(value)))
        value = text(net, "altsubject_match")
        if value:
            eap.append(("altsubject-matches", escape(value.replace(";", "\\;")) + ";"))
        eap.extend(phase1(net))
        if "peap" in names or "ttls" in names:
            eap.append(phase2(net))

    out = []
    for group, entries in (
        ("connection", connection),
        ("wifi", wifi),
        ("wifi-security", security),
        ("802-1x", eap),
        ("ipv4", [("method", "auto")]),
        ("ipv6", [("method", "auto")]),
    ):
        if entries:
            out.append("[" + group + "]")
            out.extend(k + "=" + v for k, v in entries)
            out.append("")
    return "\n".join(out).encode("utf-8")


def uuids_in(connections):
    """Return the UUIDs of the keyfiles in `connections`."""
    found = set()
    for name in os.listdir(connections):
        path = os.path.join(connections, name)
        if name.startswith(".") or os.path.islink(path) or not os.path.isfile(path):
            continue
        try:
            with open(path, "rb") as f:
                for line in f:
                    m = re.match(rb"\s*uuid\s*=\s*([0-9a-fA-F-]{36})\s*$", line)
                    if m:
                        found.add(m.group(1).decode("ascii").lower())
        except OSError:
            continue
    return found


def main(argv):
    if len(argv) < 4 or len(argv) % 2 != 0:
        print("usage: nm-import.py STATE CERTS CONNECTIONS [ROOT FILE]...", file=sys.stderr)
        return 2
    state, certs, connections = argv[1], argv[2], argv[3]
    os.umask(0o077)
    record = os.path.join(state, "networkmanager")
    imported = before = skipped = 0
    try:
        os.makedirs(state, mode=0o700, exist_ok=True)
        os.makedirs(connections, mode=0o700, exist_ok=True)
        if not os.path.isdir(certs):
            os.makedirs(certs)
            os.chmod(certs, 0o755)
        try:
            with open(record) as f:
                known = {line.strip().lower() for line in f if line.strip()}
        except FileNotFoundError:
            known = set()
        present = uuids_in(connections)
        with open(record, "a") as rec:
            for i in range(4, len(argv), 2):
                root, path = argv[i], argv[i + 1]
                where = path if root == "/" else path + " in " + root
                real = inside(root, path)
                if real is None or not os.path.exists(real):
                    say(where + ": none")
                    continue
                with open(real, "rb") as f:
                    data = f.read()
                for n, net in enumerate(networks(data), 1):
                    try:
                        if number(net, "mode", 0) != 0:
                            raise Skip("it is not a station's")
                        if number(net, "disabled", 0) == 2:
                            raise Skip("it is a P2P group")
                        ssid = string(net.get("ssid", b""))
                        if not ssid or len(ssid) > 32:
                            raise Skip("its ssid does not read")
                        for field, what in UNSUPPORTED.items():
                            if field in net:
                                raise Skip("it needs " + what)
                        kind = kind_of(net)
                        uuid_text = str(uuid.uuid5(NAMESPACE, ssid.hex() + "/" + kind))
                        if uuid_text not in known and uuid_text not in present:
                            copies = []
                            out = keyfile(net, kind, ssid, uuid_text, root, certs, copies)
                            for copy, cert in copies:
                                write_file(copy, cert, 0o644)
                            name = file_name(ssid, connections, uuid_text)
                            write_file(os.path.join(connections, name), out, 0o600)
                            imported += 1
                        else:
                            before += 1
                        if uuid_text not in known:
                            rec.write(uuid_text + "\n")
                            rec.flush()
                            os.fsync(rec.fileno())
                            known.add(uuid_text)
                        present.add(uuid_text)
                    except Skip as e:
                        say("not imported: network %d of %s: %s" % (n, where, e))
                        skipped += 1
    except OSError as e:
        say("not ok: %s: %s" % (e.filename or "", e.strerror))
        say("result: %d imported, %d imported before, %d not imported" % (imported, before, skipped))
        return 1
    say("result: %d imported, %d imported before, %d not imported" % (imported, before, skipped))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

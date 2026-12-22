# rach2-wifi-helper: the network window's helper of root's on the installed
# system's bus, which runs wifi(1) and sets eth0 and wlan0 for the account at
# the machine's screen.
"""rach2-wifi-helper: Wi-Fi and the cards' settings for the session in front
on seat0.

With --apply it makes the settings the window kept, once, as the boot does
after each start of dhcpcd, and ends."""

import ipaddress
import json
import math
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

try:
    gi.require_version("GLibUnix", "2.0")
    from gi.repository import GLibUnix  # noqa: E402
    signal_add = GLibUnix.signal_add
except (ImportError, ValueError):
    signal_add = GLib.unix_signal_add

NAME = "org.rach2.Desktop"
PATH = "/org/rach2/Desktop"
BS = '<arg type="b" direction="out"/><arg type="s" direction="out"/>'
S_IN = '<arg type="s" direction="in"/>'
XML = """<node><interface name="org.rach2.Desktop.Wifi">
<method name="Scan">{bs}</method>
<method name="List">{bs}</method>
<method name="Status">{bs}</method>
<method name="Connect">{s}{s}{bs}</method>
<method name="Forget">{s}{bs}</method>
</interface><interface name="org.rach2.Desktop.Network">
<method name="Settings">{s}<arg type="a{{sv}}" direction="out"/></method>
<method name="Renew">{s}{bs}</method>
<method name="Apply">{s}{s}{s}<arg type="as" direction="in"/>{bs}</method>
<method name="Confirm">{s}{bs}</method>
<method name="Revert">{s}{bs}</method>
<method name="SetRadio"><arg type="b" direction="in"/>{bs}</method>
<method name="Disconnect">{bs}</method>
</interface></node>""".format(bs=BS, s=S_IN)
LOGIN = "org.freedesktop.login1"
# wifi(1), which the module's build puts here.
WIFI = os.environ.get("RACH2_WIFI", "wifi")
# Seconds a wifi command may take: a join waits a minute for its answer.
WIFI_WAIT = {"connect": 100, "scan": 40}

# The cards the window sets. Every other interface, tailscale0, docker0,
# br-* and veth* among them, is refused and never touched.
CARDS = ("eth0", "wlan0")
# dhcpcd, the system's, and its control socket. A dhcpcd client that finds no
# daemon starts one of its own, so the socket is looked for first.
DHCPCD = os.environ.get("RACH2_DHCPCD", "dhcpcd")
DHCPCD_SOCKET = "/run/dhcpcd/sock"
IP = os.environ.get("RACH2_IP", "ip")
# wpa_supplicant's control socket of wlan0, ./default.nix's.
WPA = "/run/wpa_supplicant/wlan0"
# The settings the window kept, which every boot makes again, and the radio.
KEPT = os.environ.get("RACH2_NETWORK_KEPT", "/var/lib/rach2-wifi/network.json")
# A file for each card whose change waits, so that a helper that ended
# without reverting it reverts it when it starts again.
WAITING = "/run/rach2-wifi-helper"
# Seconds a change with anything set by hand waits for Confirm.
CONFIRM_WAIT = 30
# Tailscale's addresses, which no card's network may overlap.
TAILSCALE = ipaddress.ip_network("100.64.0.0/10")
AUTOMATIC = {"address": "", "gateway": "", "dns": []}
NAMES = {"eth0": "the cable", "wlan0": "Wi-Fi"}

# LOCK is held while a card changes, and over `kept` and `waits`. `kept` maps
# each card to its kept setting and "radio" to True, False or None, none set;
# `waits` maps a card to the change that waits: its setting, the bus name of
# the caller that asked for it, its deadline on the monotonic clock, and its
# serial, by which a late timer or departure finds the change already gone.
LOCK = threading.Lock()
kept = {}
waits = {}
serials = [0]


def ask(bus, name, path, iface, method, args, reply):
    """Call `method` of `iface` at `path` of `name` and return its answer."""
    return bus.call_sync(name, path, iface, method, args, GLib.VariantType(reply), Gio.DBusCallFlags.NONE, 5000,
                         None).unpack()


def prop(bus, path, iface, name):
    """Return the property `name` of logind's object `path`."""
    return ask(bus, LOGIN, path, "org.freedesktop.DBus.Properties", "Get", GLib.Variant("(ss)", (iface, name)),
               "(v)")[0]


def session_of(bus, uid, pid):
    """Return the logind session of process `pid` of `uid`: the session it
    runs in, or for a process in none, such as a service of the user's, the
    user's graphical session, as polkit takes it. None when there is none."""
    try:
        return ask(bus, LOGIN, "/org/freedesktop/login1", LOGIN + ".Manager", "GetSessionByPID",
                   GLib.Variant("(u)", (pid,)), "(o)")[0]
    except GLib.Error:
        pass
    try:
        user = ask(bus, LOGIN, "/org/freedesktop/login1", LOGIN + ".Manager", "GetUser", GLib.Variant("(u)", (uid,)),
                   "(o)")[0]
        path = prop(bus, user, LOGIN + ".User", "Display")[1]
    except GLib.Error:
        return None
    return None if path == "/" else path


def at_screen(bus, uid, pid):
    """Return whether process `pid` of `uid` is at the machine's screen: in
    the active session on seat0, a user's and local, of the same account."""
    path = session_of(bus, uid, pid)
    if path is None:
        return False
    iface = LOGIN + ".Session"
    try:
        return (prop(bus, path, iface, "Seat")[0] == "seat0" and prop(bus, path, iface, "Active")
                and not prop(bus, path, iface, "Remote") and prop(bus, path, iface, "Class") == "user"
                and prop(bus, path, iface, "User")[0] == uid)
    except GLib.Error:
        return False


def allowed(bus, invocation):
    """Return whether the caller is root or at the screen, and refuse it if
    not."""
    try:
        uid = ask(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                  "GetConnectionUnixUser", GLib.Variant("(s)", (invocation.get_sender(),)), "(u)")[0]
        pid = ask(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                  "GetConnectionUnixProcessID", GLib.Variant("(s)", (invocation.get_sender(),)), "(u)")[0]
    except GLib.Error:
        uid = pid = None
    if uid == 0 or (uid is not None and at_screen(bus, uid, pid)):
        return True
    print("rach2-wifi-helper: refused: uid %s, pid %s, not at the screen" % (uid, pid), file=sys.stderr, flush=True)
    invocation.return_dbus_error("org.freedesktop.DBus.Error.AccessDenied", "the caller is not at the screen")
    return False


def say(text):
    """Write `text` to the journal; it names no address and no network."""
    print("rach2-wifi-helper: " + text, file=sys.stderr, flush=True)


def run(argv, answers="", wait=20):
    """Run `argv` with `answers` on its standard input and return whether it
    succeeded and what it printed."""
    name = os.path.basename(argv[0])
    try:
        done = subprocess.run(argv, input=answers, capture_output=True, text=True, errors="replace", timeout=wait)
    except subprocess.TimeoutExpired:
        return False, "%s: no answer in time" % name
    except OSError as e:
        return False, "%s: %s" % (name, e.strerror)
    return done.returncode == 0, (done.stdout + done.stderr).strip()


def wifi(words, answers=""):
    """Run wifi(1) with `words`, its questions answered by `answers`, and
    return whether it succeeded and what it printed."""
    return run([WIFI] + words, answers, WIFI_WAIT.get(words[0], 20))


def wifi_call(args, method):
    """Answer a method of org.rach2.Desktop.Wifi with `args`: whether wifi(1)
    succeeded and what it printed."""
    if any("\n" in a or "\0" in a for a in args) or (args and args[0].startswith("-")):
        return False, "wifi: a name or passphrase is not valid"
    if method == "Connect":
        return wifi(["connect", args[0]], args[1] + "\n" if args[1] else "")
    if method == "Forget":
        return wifi(["forget", args[0]])
    return wifi([method.lower()])


def other_networks():
    """Return the IPv4 networks of every interface but lo and the cards, as
    (interface, network) pairs; none when `ip` cannot say."""
    ok, text = run([IP, "-j", "-4", "addr", "show"])
    try:
        links = json.loads(text) if ok else []
    except ValueError:
        links = []
    found = []
    for link in links:
        if link.get("ifname") in CARDS + ("lo", ):
            continue
        for a in link.get("addr_info", []):
            try:
                found.append((link["ifname"], ipaddress.ip_interface("%s/%s" % (a["local"], a["prefixlen"])).network))
            except (KeyError, ValueError):
                pass
    return found


def checked(card, address, gateway, dns, others=()):
    """Check a setting of `card` that the window asks for.

    `address` is "A.B.C.D/N", or empty for DHCP's address, with `gateway`
    empty then; `gateway` is another address of that network or empty for
    none; `dns` is up to three IPv4 or IPv6 name servers, or empty for those
    DHCP gives. `others` are the (interface, network) pairs no network set
    here may overlap. Returns the setting in its canonical form and None, or
    None and a line that says why it is refused."""
    if card not in CARDS:
        return None, "%s: only eth0 and wlan0 are set here" % card
    setting = {"address": "", "gateway": "", "dns": []}
    if not address:
        if gateway:
            return None, "%s: a gateway needs an address set by hand" % card
    else:
        try:
            if "/" not in address:
                raise ValueError
            iface = ipaddress.IPv4Interface(address)
        except ValueError:
            return None, "%s: %s is not an IPv4 address with its prefix, such as 192.168.1.20/24" % (card, address)
        net, ip = iface.network, iface.ip
        if not 8 <= net.prefixlen <= 30:
            return None, "%s: the prefix is %d, not 8 to 30" % (card, net.prefixlen)
        if (ip.is_loopback or ip.is_multicast or ip.is_link_local or ip.is_reserved or ip.is_unspecified
                or ip in ipaddress.ip_network("0.0.0.0/8") or ip in (net.network_address, net.broadcast_address)):
            return None, "%s: %s cannot be a card's address" % (card, ip)
        if net.overlaps(TAILSCALE):
            return None, "%s: %s overlaps Tailscale's 100.64.0.0/10" % (card, net)
        for name, other in others:
            if net.overlaps(other):
                return None, "%s: %s overlaps %s's network" % (card, net, name)
        setting["address"] = str(iface)
        if gateway:
            try:
                gw = ipaddress.IPv4Address(gateway)
            except ValueError:
                return None, "%s: the gateway %s is not an IPv4 address" % (card, gateway)
            if gw not in net or gw in (ip, net.network_address, net.broadcast_address):
                return None, "%s: the gateway %s is not another address of %s" % (card, gw, net)
            setting["gateway"] = str(gw)
    if len(dns) > 3:
        return None, "%s: at most three DNS servers" % card
    for text in dns:
        try:
            if "%" in text:
                raise ValueError
            server = ipaddress.ip_address(text)
        except ValueError:
            return None, "%s: the DNS server %s is not an IPv4 or IPv6 address" % (card, text)
        if server.is_unspecified or server.is_multicast:
            return None, "%s: %s cannot be a DNS server" % (card, server)
        if str(server) in setting["dns"]:
            return None, "%s: the DNS server %s is given twice" % (card, server)
        setting["dns"].append(str(server))
    return setting, None


def by_hand(setting):
    """Return whether anything of `setting` is set by hand."""
    return bool(setting["address"] or setting["dns"])


def dhcpcd_words(setting):
    """Return dhcpcd's options for a card with `setting`: static values for
    what is set by hand, and the name servers of DHCP, DHCPv6 and router
    advertisements left out when the setting names its own."""
    words = []
    if setting["address"]:
        words += ["--static", "ip_address=" + setting["address"]]
        if setting["gateway"]:
            words += ["--static", "routers=" + setting["gateway"]]
    if setting["dns"]:
        words += ["--nooption", "domain_name_servers", "--nooption", "dhcp6_name_servers", "--nooption", "nd_rdnss"]
        words += ["--static", "domain_name_servers=" + " ".join(setting["dns"])]
    return words


def configure(card, setting):
    """Have the running dhcpcd take `card` with `setting`, and return whether
    it did and what went wrong.

    dhcpcd first lets the card go, which removes its addresses, routes and
    name servers, and then takes it again with the setting's options. A card
    taken back keeps the options it was taken with, through the loss and
    return of its link, until it is let go again; a reconfiguration of a card
    still held would read them only once."""
    if not os.path.exists("/sys/class/net/" + card):
        return False, "%s: there is no such card" % card
    if not os.path.exists(DHCPCD_SOCKET):
        return False, "%s: dhcpcd is not running" % card
    ok, text = run([DHCPCD, "--exit", card])
    if ok:
        ok, text = run([DHCPCD, "--rebind"] + dhcpcd_words(setting) + [card])
    if not ok:
        return False, "%s: dhcpcd refused: %s" % (card, text.splitlines()[-1] if text else "no reason given")
    return True, ""


def save():
    """Write `kept` to KEPT, in whole or not at all. LOCK is held."""
    os.makedirs(os.path.dirname(KEPT), 0o700, exist_ok=True)
    new = KEPT + ".new"
    fd = os.open(new, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump(kept, f)
        f.flush()
        os.fsync(f.fileno())
    os.replace(new, KEPT)


def load():
    """Read KEPT into `kept`; a card whose setting is missing or not valid is
    taken as DHCP's."""
    try:
        with open(KEPT) as f:
            data = json.load(f)
    except (OSError, ValueError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    kept["radio"] = data.get("radio") if data.get("radio") in (True, False) else None
    for card in CARDS:
        s = data.get(card)
        setting = None
        if isinstance(s, dict) and isinstance(s.get("dns"), list):
            try:
                setting, why = checked(card, s.get("address", ""), s.get("gateway", ""), s["dns"])
            except (TypeError, AttributeError):
                setting, why = None, "not readable"
            if setting is None:
                say("%s: the kept setting is not valid, so DHCP's is used: %s" % (card, why))
        kept[card] = setting or dict(AUTOMATIC)


def mark(card, waiting):
    """Record in WAITING whether a change of `card` waits."""
    path = os.path.join(WAITING, card)
    if waiting:
        os.makedirs(WAITING, 0o700, exist_ok=True)
        open(path, "w").close()
    else:
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass


def in_force(card):
    """Return the setting of `card` in force: the one that waits, or the kept
    one."""
    w = waits.get(card)
    return w["setting"] if w else kept[card]


def settings(card):
    """Return Settings' answer for `card`. It takes no lock, so that the main
    loop never waits for a card's change."""
    w = waits.get(card)
    s = w["setting"] if w else kept[card]
    left = math.ceil(w["deadline"] - time.monotonic()) if w else 0
    return {
        "ipv4": GLib.Variant("s", "manual" if s["address"] else "automatic"),
        "address": GLib.Variant("s", s["address"]),
        "gateway": GLib.Variant("s", s["gateway"]),
        "dns": GLib.Variant("as", s["dns"]),
        "pending": GLib.Variant("u", max(left, 0)),
    }


def revert(card, serial, why):
    """Put `card` back to its kept setting if the change numbered `serial`
    still waits, and return whether that was done and what went wrong."""
    with LOCK:
        w = waits.get(card)
        if w is None or w["serial"] != serial:
            return False, "%s: no change waits" % card
        del waits[card]
        ok, text = configure(card, kept[card])
        mark(card, False)
    say("%s: reverted: %s%s" % (card, why, "" if ok else "; " + text))
    return ok, "%s: put back as it was" % card if ok else text


def reverter(card, serial, why):
    """Revert as `revert` does, off the main loop; for GLib's callbacks."""
    threading.Thread(target=revert, args=(card, serial, why), daemon=True).start()
    return False


def apply(bus, owner, card, address, gateway, dns):
    """Answer Apply for the caller `owner`: make the setting and, when any of
    it is by hand, have it wait for Confirm."""
    setting, why = checked(card, address, gateway, dns, other_networks() if address else ())
    if setting is None:
        return False, why
    with LOCK:
        before = in_force(card)
        if setting == before and card not in waits:
            return True, "%s: already set so" % card
        if setting != before:
            ok, text = configure(card, setting)
            if not ok:
                # Leave the card as it was, rather than let go.
                configure(card, before)
                return False, text
        if not by_hand(setting):
            waits.pop(card, None)
            mark(card, False)
            kept[card] = setting
            save()
            say("%s: kept: dhcp's address and name servers" % card)
            return True, "%s: set to DHCP" % card
        serials[0] += 1
        serial = serials[0]
        waits[card] = {"setting": setting, "owner": owner, "deadline": time.monotonic() + CONFIRM_WAIT,
                       "serial": serial}
        mark(card, True)
        GLib.timeout_add_seconds(CONFIRM_WAIT, reverter, card, serial, "not confirmed in %d s" % CONFIRM_WAIT)
    say("%s: set by hand; waits %d s for its confirmation" % (card, CONFIRM_WAIT))
    try:
        present = ask(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                      GLib.Variant("(s)", (owner, )), "(b)")[0]
    except GLib.Error:
        present = False
    if not present:
        revert(card, serial, "its caller left the bus")
        return False, "%s: put back as it was, since the caller left" % card
    return True, "%s: set; it goes back in %d seconds unless confirmed" % (card, CONFIRM_WAIT)


def confirm(card):
    """Answer Confirm: keep the change of `card` that waits."""
    with LOCK:
        w = waits.pop(card, None)
        if w is None:
            return False, "%s: no change waits" % card
        kept[card] = w["setting"]
        save()
        mark(card, False)
    say("%s: kept: the setting by hand" % card)
    return True, "%s: kept" % card


def renew(card):
    """Answer Renew: have dhcpcd renew the lease of `card`."""
    with LOCK:
        if in_force(card)["address"]:
            return False, "%s: the address is set by hand, so there is no lease to renew" % card
    if not os.path.exists("/sys/class/net/" + card):
        return False, "%s: there is no such card" % card
    if not os.path.exists(DHCPCD_SOCKET):
        return False, "%s: dhcpcd is not running" % card
    ok, text = run([DHCPCD, "--renew", card])
    return (True, "%s: a new lease is asked for" % card) if ok else (False, "%s: dhcpcd refused: %s" % (card, text))


def switches():
    """Return the directories under /sys/class/rfkill of the Wi-Fi radios'
    switches."""
    found = []
    try:
        names = sorted(os.listdir("/sys/class/rfkill"))
    except OSError:
        return found
    for name in names:
        path = os.path.join("/sys/class/rfkill", name)
        try:
            with open(os.path.join(path, "type")) as f:
                if f.read().strip() == "wlan":
                    found.append(path)
        except OSError:
            pass
    return found


def set_radio(on):
    """Block every Wi-Fi radio's switch, or release it, as `rfkill block wlan`
    and `unblock` do, and return whether that was done and what is wrong."""
    found = switches()
    if not found:
        return False, "wlan: there is no Wi-Fi radio"
    for path in found:
        try:
            with open(os.path.join(path, "soft"), "w") as f:
                f.write("0" if on else "1")
        except OSError as e:
            return False, "wlan: the radio's switch refused: %s" % e.strerror
    held = False
    for path in found:
        try:
            with open(os.path.join(path, "hard")) as f:
                held = held or f.read().strip() == "1"
        except OSError:
            pass
    if on and held:
        return True, "wlan: on, but the machine's own switch holds the radio off"
    return True, "wlan: on" if on else "wlan: off"


def radio(on):
    """Answer SetRadio: set the radio and keep its state across boots."""
    ok, text = set_radio(on)
    if ok:
        with LOCK:
            kept["radio"] = on
            save()
    return ok, text


def wpa(request):
    """Send `request` to wlan0's wpa_supplicant and return its answer, or
    None. The answer comes to a socket bound in a directory of root's."""
    where = tempfile.mkdtemp(prefix="rach2-wifi-helper.", dir="/run")
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        s.bind(os.path.join(where, "ctrl"))
        s.settimeout(10)
        s.connect(WPA)
        s.send(request.encode())
        return s.recv(4096).decode(errors="replace")
    except OSError:
        return None
    finally:
        s.close()
        shutil.rmtree(where, ignore_errors=True)


def disconnect():
    """Answer Disconnect: leave the Wi-Fi network until a Connect."""
    answer = wpa("DISCONNECT")
    if answer is None:
        return False, "wlan0: wpa_supplicant does not answer"
    if answer.strip() != "OK":
        return False, "wlan0: wpa_supplicant refused: %s" % answer.strip()
    return True, "wlan0: disconnected"


def network_call(bus, owner, args, method):
    """Answer a method of org.rach2.Desktop.Network but Settings with `args`:
    whether it succeeded and a line that says what was done or why not."""
    if method == "SetRadio":
        return radio(args[0])
    if method == "Disconnect":
        return disconnect()
    card = args[0]
    if card not in CARDS:
        return False, "%s: only eth0 and wlan0 are set here" % card
    if method == "Apply":
        return apply(bus, owner, card, args[1], args[2], args[3])
    if method == "Confirm":
        return confirm(card)
    if method == "Revert":
        with LOCK:
            w = waits.get(card)
        return revert(card, w["serial"], "asked for") if w else (False, "%s: no change waits" % card)
    return renew(card)


def call(bus, sender, _path, iface, method, args, invocation):
    """Answer the window off the main loop, since a join takes long. Nothing
    the caller sent is printed: a passphrase goes to wifi(1)'s standard
    input alone, and an address to dhcpcd alone."""
    if not allowed(bus, invocation):
        return
    args = args.unpack()
    if method == "Settings":
        if args[0] not in CARDS:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.InvalidArgs",
                                         "%s: only eth0 and wlan0 are set here" % args[0])
        else:
            invocation.return_value(GLib.Variant("(a{sv})", (settings(args[0]), )))
        return

    def work():
        if iface == "org.rach2.Desktop.Wifi":
            answer = wifi_call(args, method)
        else:
            answer = network_call(bus, sender, args, method)
        invocation.return_value(GLib.Variant("(bs)", answer))

    threading.Thread(target=work, daemon=True).start()


def left(_bus, _sender, _path, _iface, _signal, params):
    """Revert at once a change whose caller has left the bus, as when the
    window is killed."""
    name, _old, new = params.unpack()
    if new or not name.startswith(":"):
        return
    for card, w in list(waits.items()):
        if w["owner"] == name:
            reverter(card, w["serial"], "its caller left the bus")


def acquired(bus, _name):
    """Serve the window's object once the name is ours."""
    bus.signal_subscribe("org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
                         None, Gio.DBusSignalFlags.NONE, left)
    for info in Gio.DBusNodeInfo.new_for_xml(XML).interfaces:
        bus.register_object(PATH, info, call, None, None)


def lost(_bus, name):
    """End when the name cannot be had: the bus is gone or another owns it."""
    say("%s: the name cannot be owned" % name)
    STATUS[0] = 1
    LOOP.quit()


def stop():
    """Revert every change that waits, and end."""
    with LOCK:
        pending = [(card, w["serial"]) for card, w in waits.items()]
    for card, serial in pending:
        revert(card, serial, "the helper is stopped")
    LOOP.quit()
    return False


def boot():
    """Make the kept settings: each card's that differs from DHCP's, and the
    radio's when the window set it. Returns 0, having logged what failed."""
    load()
    for card in CARDS:
        if kept[card] != AUTOMATIC and os.path.exists("/sys/class/net/" + card):
            ok, text = configure(card, kept[card])
            say("%s: %s" % (card, "the kept setting is made" if ok else text))
    if kept["radio"] is not None:
        ok, text = set_radio(kept["radio"])
        say(text)
    return 0


LOOP = GLib.MainLoop()
# The exit status: 1 when the name was lost, 0 when the helper was stopped.
STATUS = [0]


def main():
    """Own the name on the system bus and serve until the bus ends or the
    helper is stopped, having reverted what a helper that ended left
    waiting."""
    if sys.argv[1:] == ["--apply"]:
        return boot()
    load()
    for card in CARDS:
        if os.path.exists(os.path.join(WAITING, card)):
            ok, text = configure(card, kept[card])
            mark(card, False)
            say("%s: reverted: the helper ended while it waited%s" % (card, "" if ok else "; " + text))
    signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, stop)
    signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, stop)
    Gio.bus_own_name(Gio.BusType.SYSTEM, NAME, Gio.BusNameOwnerFlags.NONE, acquired, None, lost)
    LOOP.run()
    return STATUS[0]


if __name__ == "__main__":
    sys.exit(main())

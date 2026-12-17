#!/usr/bin/python3
"""Drive and check the desktop sessions for desktops_scenario, as root in the guest.

Each subcommand prints `desktops: result: ...` lines that the scenario
judges, and `desktops: ready: ...` where the scenario must act on the
machine, by QMP, before the subcommand goes on. The session's state that
later subcommands need is kept in STATE. Some subcommands run again as the
desktop user, uid 1001, through su: `colour`, `pair` and `hold`.
"""
import array
import json
import mmap
import os
from pathlib import Path
import pwd
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time

WORK = Path("/tmp/desktops")
STATE = WORK / "state.json"
RUNTIME = Path("/run/user/1001")
HOME = Path("/home/desktop")
RUN = Path("/run/rach2-desktop")
CURRENT = RUN / "current"
GENERATIONS = RUN / "generations"
SUPERVISOR = Path("/run/rach2-desktop.pid")
SERVICES = Path("/var/log/services")
INSTALLED = Path("/usr/share/rach2/desktops")
SELF = os.path.abspath(__file__)
UID = 1001
# The account of UID, whose sessions the suite starts.
USER = "desktop"
# The colour the test client fills its surface with, as R, G, B.
COLOUR = (0x1f, 0xa3, 0x5c)
# The frames of one size the colour client draws before the scenario's
# screen dump.
STEADY = 10
# What the switch case's terminal line, and the kiosk's way out, write
# desktopctl's reply to.
SWITCH_OUT = Path("/tmp/sw.out")
# The account's .bashrc in the switch case: the prompt of Debian's default
# .bashrc, whose escape gives the terminal the title USER@HOST: DIR.
BASHRC = HOME / ".bashrc"
TITLED_PROMPT = "PS1='\\[\\e]0;\\u@\\h: \\w\\a\\]\\u@\\h:\\w\\$ '\n"
# The image's default desktop, which the kiosk's help names as its way out.
DEFAULT = Path("/usr/share/rach2/desktop-default")
# The Whisker menu's panel module, which xfce4-panel loads into its own
# process, or into a wrapper's when the plugin runs external.
WHISKER = "libwhiskermenu.so"


def say(text):
    """Print `text` as a line of the probe's output at once."""
    print(text, flush=True)


def fail(text):
    """End the subcommand with `text` as its failure."""
    sys.exit("desktops: %s" % text)


# The processes.

def procs():
    """Give each process as a dict of pid, ppid, pgid, uid, comm and argv0."""
    found = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            stat = (entry / "stat").read_text()
            status = (entry / "status").read_text()
            cmdline = (entry / "cmdline").read_bytes()
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
        comm = stat[stat.index("(") + 1:stat.rindex(")")]
        fields = stat[stat.rindex(")") + 2:].split()
        uid = next((line.split()[1] for line in status.splitlines() if line.startswith("Uid:")), "-1")
        argv0 = os.path.basename(cmdline.split(b"\0", 1)[0].decode(errors="replace"))
        found.append({"pid": int(entry.name), "ppid": int(fields[1]), "pgid": int(fields[2]),
                      "uid": int(uid), "comm": comm, "argv0": argv0, "state": fields[0]})
    return found


def desktop_procs():
    """Give the processes of uid 1001 that have not exited."""
    return [p for p in procs() if p["uid"] == UID and p["state"] != "Z"]


def uids(pid):
    """Give the real, effective, saved and file uids of `pid`."""
    status = Path("/proc/%d/status" % pid).read_text()
    return next(line.split()[1:] for line in status.splitlines() if line.startswith("Uid:"))


def environ(pid):
    """Give the environment of `pid` as a dict, or {} once it has gone."""
    try:
        data = Path("/proc/%d/environ" % pid).read_bytes()
    except (FileNotFoundError, ProcessLookupError):
        return {}
    return dict(item.decode(errors="replace").partition("=")[::2] for item in data.split(b"\0") if item)


def ancestry(pid):
    """Give the names of `pid` and its ancestors, nearest first."""
    table = {p["pid"]: p for p in procs()}
    names = []
    while pid in table and pid > 1 and len(names) < 32:
        names.append(table[pid]["argv0"] or table[pid]["comm"])
        pid = table[pid]["ppid"]
    return names


def newest(name):
    """Give the newest process of uid 1001 whose program is `name`, or None."""
    found = [p for p in desktop_procs() if name in (p["argv0"], p["comm"])]
    return max(found, key=lambda p: p["pid"]) if found else None


def mapping(name):
    """Give a process of uid 1001 that maps a file named `name`, or None."""
    for p in desktop_procs():
        try:
            maps = Path("/proc/%d/maps" % p["pid"]).read_text()
        except (FileNotFoundError, ProcessLookupError):
            continue
        if any(line.endswith("/" + name) for line in maps.splitlines()):
            return p
    return None


def wait_none(what):
    """Wait until no process of uid 1001 is left, naming those left when
    they change, and give how many were seen on the way."""
    shown = None
    while True:
        left = sorted("%d %s" % (p["pid"], p["argv0"] or p["comm"]) for p in desktop_procs())
        if not left:
            return
        if left != shown:
            say("desktops: waiting: %s: uid 1001: %s" % (what, ", ".join(left)))
            shown = left
        time.sleep(0.2)


# The supervisor.

def supervisor():
    """Wait for the supervisor's pid file, whole, and give its pid."""
    while True:
        try:
            text = SUPERVISOR.read_text()
        except FileNotFoundError:
            text = ""
        if text.endswith("\n"):
            return int(text)
        time.sleep(0.2)


def fields(path):
    """Give the `key value` lines of `path` as a dict, {} when it is absent."""
    try:
        text = path.read_text()
    except FileNotFoundError:
        return {}
    return dict(line.partition(" ")[::2] for line in text.splitlines() if line)


def current():
    """Give the supervisor's state, as desktopctl current reads it."""
    while True:
        state = fields(CURRENT)
        if state:
            return state
        time.sleep(0.2)


def generation(gen):
    """Give generation `gen`'s state file as a dict."""
    return fields(GENERATIONS / str(gen))


def ctl(*args, user=False, check=True):
    """Run desktopctl with `args`, as root or as the desktop user, and give
    its exit status and output."""
    line = ["desktopctl"] + list(args)
    if user:
        line = desktop(" ".join(shlex.quote(a) for a in line))
    run = subprocess.run(line, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if check and run.returncode != 0:
        fail("desktopctl %s: status %d: %s" % (" ".join(args), run.returncode, run.stdout.strip()))
    return run.returncode, run.stdout


def accepted(text):
    """Give the generation of desktopctl's `accepted N` reply in `text`."""
    found = re.search(r"^accepted (\d+)$", text, re.M)
    if not found:
        fail("no accepted reply: %s" % text.strip())
    return int(found.group(1))


def serve(gen, name, user=False):
    """Wait with desktopctl wait for generation `gen` to serve session
    `name`, and give the compositor's pid."""
    _, out = ctl("wait", str(gen), user=user)
    found = re.search(r"^serving (\S+) (\d+)$", out, re.M)
    if not found or found.group(1) != name:
        fail("generation %d: %s, not serving %s" % (gen, out.strip(), name))
    return int(found.group(2))


def ended(gen):
    """Wait until generation `gen` has ended."""
    while generation(gen).get("state") != "ended":
        time.sleep(0.2)


def socket_of(pid):
    """Give the name of the Wayland socket in the runtime directory whose
    server is `pid`."""
    while True:
        for entry in sorted(RUNTIME.glob("wayland-*")):
            if entry.name.endswith(".lock"):
                continue
            with socket.socket(socket.AF_UNIX) as s:
                try:
                    s.connect(str(entry))
                    peer = struct.unpack("3i", s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED,
                                                            struct.calcsize("3i")))[0]
                except OSError:
                    continue
            if peer == pid:
                return entry.name
        time.sleep(0.2)


def bus_of(pid):
    """Give the session bus address in the environment of `pid`, or of
    the nearest process of its session that has one."""
    address = environ(pid).get("DBUS_SESSION_BUS_ADDRESS")
    if address:
        return address
    pgid = os.getpgid(pid)
    for p in sorted(desktop_procs(), key=lambda p: p["pid"]):
        if p["pgid"] == pgid:
            address = environ(p["pid"]).get("DBUS_SESSION_BUS_ADDRESS")
            if address:
                return address
    fail("no process of the session of %d has a session bus address" % pid)
    return None


def load():
    """Give the session's state that `session` or `start` kept."""
    return json.loads(STATE.read_text())


def keep(state):
    """Keep the session's state for the later subcommands."""
    STATE.write_text(json.dumps(state))


def desktop(line, state=None):
    """Form a command run as the desktop user with its groups, in the
    session's environment when `state` gives it."""
    env = "export XDG_RUNTIME_DIR=%s HOME=%s" % (RUNTIME, HOME)
    if state:
        env += " WAYLAND_DISPLAY=%s DBUS_SESSION_BUS_ADDRESS=%s" % (
            shlex.quote(state["wayland"]), shlex.quote(state["bus"]))
    return ["su", "-s", "/bin/bash", "desktop", "-c", env + "; " + line]


def adopt(name, gen, pid):
    """Record the session `name` of generation `gen`, whose compositor is
    `pid`, after checking that it runs as uid 1001 under the supervisor."""
    sup = supervisor()
    if uids(pid) != [str(UID)] * 4:
        fail("the compositor %d runs as %s, not uid 1001" % (pid, " ".join(uids(pid))))
    leader = os.getpgid(pid)
    table = {p["pid"]: p for p in procs()}
    if leader not in table or table[leader]["ppid"] != sup:
        fail("the session's group %d is not a child of the supervisor %d" % (leader, sup))
    state = {"name": name, "generation": gen, "pid": pid, "wayland": socket_of(pid),
             "bus": bus_of(pid)}
    keep(state)
    return state


def portal_config():
    """Turn portal-wlr's chooser off for the test user, as the suites'
    sessions do, so that no chooser waits for a person."""
    config = HOME / ".config/xdg-desktop-portal-wlr"
    for path in (HOME / ".config", config):
        path.mkdir(mode=0o755, exist_ok=True)
        os.chown(path, UID, UID)
    (config / "config").write_text("[screencast]\nchooser_type=none\n")
    os.chown(config / "config", UID, UID)


def cmd_session(name):
    """Start session `name` through the supervisor with desktopctl switch,
    and check that it runs as uid 1001 from the supervisor. With nobody
    logged in a start runs the login window unless root has named an
    automatic login, which is saved, so that the later starts and the next
    boot's have it too."""
    WORK.mkdir(exist_ok=True)
    portal_config()
    supervisor()
    ctl("autologin", USER)
    _, out = ctl("switch", name)
    gen = accepted(out)
    pid = serve(gen, name)
    state = adopt(name, gen, pid)
    say("desktops: result: session: %s generation %d, compositor %d as uid 1001 on %s" %
        (name, gen, pid, state["wayland"]))


# The Wayland clients: a few requests and events of the core protocol,
# xdg-shell and wlr-foreign-toplevel-management, by their numbers.

def wl_string(text):
    """Encode `text` as a Wayland string: length, bytes, NUL, padding."""
    data = text.encode() + b"\0"
    return struct.pack("=I", len(data)) + data + b"\0" * (-len(data) % 4)


def wl_take_string(body, at=0):
    """Decode the Wayland string at `at` of `body`; give it and the offset
    past it."""
    length = struct.unpack_from("=I", body, at)[0]
    text = body[at + 4:at + 4 + max(length - 1, 0)].decode(errors="replace")
    return text, at + 4 + length + (-length % 4)


class Wayland:
    """A connection to a compositor, its objects' handlers and globals."""

    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(path)
        self.last = 1
        self.buf = b""
        self.handlers = {}
        self.globals = {}
        self.registry = self.new()
        self.handlers[self.registry] = self.on_registry
        self.send(1, 1, struct.pack("=I", self.registry))  # wl_display.get_registry
        self.roundtrip()

    def new(self):
        """Give the next client object id."""
        self.last += 1
        return self.last

    def send(self, obj, opcode, body=b"", fds=()):
        """Send request `opcode` of object `obj` with `body` and `fds`."""
        msg = struct.pack("=II", obj, (8 + len(body)) << 16 | opcode) + body
        if fds:
            self.sock.sendmsg([msg], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", fds))])
        else:
            self.sock.sendall(msg)

    def on_registry(self, opcode, body):
        """Note each global the registry announces."""
        if opcode == 0:
            name = struct.unpack_from("=I", body)[0]
            interface, at = wl_take_string(body, 4)
            self.globals[interface] = (name, struct.unpack_from("=I", body, at)[0])

    def bind(self, interface, version):
        """Bind global `interface` at `version` or its own lower one."""
        if interface not in self.globals:
            fail("the compositor offers no %s" % interface)
        name, offered = self.globals[interface]
        obj = self.new()
        self.send(self.registry, 0, struct.pack("=I", name) + wl_string(interface) +
                  struct.pack("=II", min(version, offered), obj))
        return obj

    def dispatch(self):
        """Read once from the compositor and run the handlers of its events."""
        data = self.sock.recv(1 << 16)
        if not data:
            fail("the compositor closed the connection")
        self.buf += data
        while len(self.buf) >= 8:
            obj, word = struct.unpack_from("=II", self.buf)
            size, opcode = word >> 16, word & 0xffff
            if len(self.buf) < size:
                break
            body, self.buf = self.buf[8:size], self.buf[size:]
            if obj == 1 and opcode == 0:
                code = struct.unpack_from("=II", body)
                fail("Wayland error %d on object %d: %s" % (code[1], code[0], wl_take_string(body, 8)[0]))
            if obj in self.handlers:
                self.handlers[obj](opcode, body)

    def roundtrip(self):
        """Wait until the compositor has answered every request sent."""
        done = []
        callback = self.new()
        self.handlers[callback] = lambda opcode, body: done.append(1)
        self.send(1, 0, struct.pack("=I", callback))  # wl_display.sync
        while not done:
            self.dispatch()
        del self.handlers[callback]


def cmd_colour(socket_name):
    """As the desktop user: map a full-screen toplevel filled with COLOUR,
    print `desktops: colour: drawn WxH` at the first frame the compositor
    has shown of each size and `desktops: colour: steady WxH` at the
    STEADY-th, and run until killed.

    The client draws its buffer again at each frame, so that every frame
    the compositor makes composes it anew. A compositor on llvmpipe may
    commit a frame whose rasterization its threads have not finished, and
    the frames after it then put the client's pixels on the screen."""
    wl = Wayland(str(RUNTIME / socket_name))
    compositor = wl.bind("wl_compositor", 4)
    shm = wl.bind("wl_shm", 1)
    wm = wl.bind("xdg_wm_base", 1)
    surface, xdg, toplevel = wl.new(), wl.new(), wl.new()
    wl.send(compositor, 0, struct.pack("=I", surface))  # create_surface
    wl.send(wm, 2, struct.pack("=II", xdg, surface))  # get_xdg_surface
    wl.send(xdg, 1, struct.pack("=I", toplevel))  # get_toplevel
    wl.send(toplevel, 2, wl_string("rach2-colour"))  # set_title
    wl.send(toplevel, 3, wl_string("rach2-colour"))  # set_app_id
    wl.send(toplevel, 11, struct.pack("=I", 0))  # set_fullscreen on any output
    wl.send(surface, 6)  # commit
    state = {"size": (0, 0), "drawn": None, "pool": None, "buffer": None, "frames": 0}

    def on_wm(opcode, body):
        if opcode == 0:  # ping
            wl.send(wm, 3, body[:4])

    def on_toplevel(opcode, body):
        if opcode == 0:  # configure
            state["size"] = struct.unpack_from("=ii", body)
        elif opcode == 1:  # close
            sys.exit(0)

    def show(size):
        """Attach the buffer whole, ask for the next frame and commit."""
        frame = wl.new()
        wl.send(surface, 1, struct.pack("=Iii", state["buffer"], 0, 0))  # attach
        wl.send(surface, 2, struct.pack("=iiii", 0, 0, size[0], size[1]))  # damage
        wl.send(surface, 3, struct.pack("=I", frame))  # frame
        wl.handlers[frame] = on_frame(size)
        wl.send(surface, 6)  # commit

    def on_frame(size):
        def done(opcode, body):
            if size != state["drawn"]:
                return
            state["frames"] += 1
            if state["frames"] == 1:
                say("desktops: colour: drawn %dx%d" % size)
            elif state["frames"] == STEADY:
                say("desktops: colour: steady %dx%d" % size)
            show(size)
        return done

    def on_xdg(opcode, body):
        if opcode != 0:
            return
        wl.send(xdg, 4, body[:4])  # ack_configure
        width, height = state["size"]
        size = (width or 640, height or 480)
        if size == state["drawn"]:
            wl.send(surface, 6)
            return
        stride = size[0] * 4
        fd = os.memfd_create("rach2-colour")
        os.ftruncate(fd, stride * size[1])
        with mmap.mmap(fd, stride * size[1]) as pixels:
            pixels.write(bytes((COLOUR[2], COLOUR[1], COLOUR[0], 0xff)) * (size[0] * size[1]))
        if state["buffer"] is not None:
            wl.send(state["buffer"], 0)  # wl_buffer.destroy
            wl.send(state["pool"], 1)  # wl_shm_pool.destroy
        pool, buffer = wl.new(), wl.new()
        wl.send(shm, 0, struct.pack("=Ii", pool, stride * size[1]), [fd])  # create_pool
        os.close(fd)
        wl.send(pool, 0, struct.pack("=IiiiiI", buffer, 0, size[0], size[1], stride, 1))  # XRGB8888
        state.update(pool=pool, buffer=buffer, drawn=size, frames=0)
        show(size)

    wl.handlers.update({wm: on_wm, toplevel: on_toplevel, xdg: on_xdg})
    while True:
        wl.dispatch()


def toplevels(socket_name, app_id, activated, titled=""):
    """Wait for a toplevel whose app_id is `app_id`, the activated one when
    `activated` is set, whose title holds `titled`, through
    wlr-foreign-toplevel-management, and give its title. Each change of the
    toplevels is printed, their titles with them."""
    wl = Wayland(str(RUNTIME / socket_name))
    manager = wl.bind("zwlr_foreign_toplevel_manager_v1", 3)
    seen = {}
    found = []

    def handle(obj):
        pending = {}

        def event(opcode, body):
            if opcode == 0:
                pending["title"] = wl_take_string(body)[0]
            elif opcode == 1:
                pending["app_id"] = wl_take_string(body)[0]
            elif opcode == 4:
                length = struct.unpack_from("=I", body)[0]
                pending["states"] = list(struct.unpack_from("=%dI" % (length // 4), body, 4))
            elif opcode == 5:  # done
                seen[obj] = dict(seen.get(obj, {}), **pending)
                top = seen[obj]
                if (top.get("app_id") == app_id and (not activated or 2 in top.get("states", [])) and
                        titled in top.get("title", "")):
                    found.append(top.get("title", ""))
            elif opcode == 6:  # closed
                seen.pop(obj, None)
        return event

    def on_manager(opcode, body):
        if opcode == 0:  # toplevel
            obj = struct.unpack_from("=I", body)[0]
            wl.handlers[obj] = handle(obj)

    wl.handlers[manager] = on_manager
    shown = None
    while not found:
        wl.roundtrip()
        names = sorted("%s \"%s\" %s" % (t.get("app_id", "-"), t.get("title", ""), t.get("states", []))
                       for t in seen.values())
        if names != shown:
            say("desktops: toplevels: %s" % ("; ".join(names) or "none"))
            shown = names
        if not found:
            wl.dispatch()
    return found[0]


def cmd_draw():
    """Start the colour client in the session, wait until the compositor has
    shown STEADY frames of its full-screen surface at the last size it was
    given, and keep it there until the scenario, which takes its screen dump
    meanwhile, cancels this command."""
    state = load()
    log = WORK / "colour.log"
    with log.open("w") as out:
        client = subprocess.Popen(desktop("exec python3 -I %s colour %s" % (SELF, state["wayland"]),
                                          state),
                                  stdout=out, stderr=subprocess.STDOUT, start_new_session=True)

    def stop(signum, frame):
        os.killpg(client.pid, signal.SIGTERM)
        client.wait()
        sys.exit(0)

    signal.signal(signal.SIGTERM, stop)
    # A compositor may configure the toplevel again once it is mapped, as
    # one that maps it before making it full screen does; the client then
    # draws the new size, and the scenario compares the last with the
    # screen dump's.
    while True:
        text = log.read_text()
        if client.poll() is not None:
            fail("the colour client ended with status %d: %s" % (client.returncode, text[-2000:]))
        drawn = re.findall(r"^desktops: colour: drawn (\d+x\d+)$", text, re.M)
        steady = re.findall(r"^desktops: colour: steady (\d+x\d+)$", text, re.M)
        if drawn and steady and steady[-1] == drawn[-1]:
            break
        time.sleep(0.2)
    width, height = (int(n) for n in steady[-1].split("x"))
    state["output"] = [width, height]
    keep(state)
    say("desktops: result: draw: %dx%d colour %02x%02x%02x" % ((width, height) + COLOUR))
    say("desktops: ready: draw")
    client.wait()
    fail("the colour client ended with status %d before the screen dump" % client.returncode)


def answered(state, name, path, interface):
    """Wait until `name` answers org.freedesktop.DBus.Properties.GetAll for
    `interface` on `path`, which GDBus serves from the main loop of the
    process that exported the object."""
    say("desktops: waiting: %s to answer on %s" % (name, path))
    replied = None
    while True:
        run = subprocess.run(desktop("dbus-send --session --print-reply=literal --dest=%s %s "
                                     "org.freedesktop.DBus.Properties.GetAll string:%s" %
                                     (name, path, interface), state),
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if run.returncode == 0:
            say("desktops: waiting: %s: answered" % name)
            return
        if run.stdout.strip() != replied:
            replied = run.stdout.strip()
            say("desktops: waiting: %s: the bus says %s" % (name, replied))
        time.sleep(0.5)


def cmd_menukey():
    """Wait until the session's menu can take its key at once. Xfce's key
    runs xfce4-popup-whiskermenu, whose call to the panel fails before the
    panel owns org.xfce.Panel and is then held until the panel has loaded
    every plugin, which it does in one pass of its main loop, over 6 s in
    one boot under TCG; a menu shown then takes none of the keys typed
    meanwhile. The panel answers Properties.GetAll on its object, the call
    the popup's own proxy makes first, only from that loop, and the Whisker
    menu's module mapped shows that it is one of the plugins loaded. The panel
    can answer seconds before it draws, 4 s in one boot under TCG, so the
    scenario then waits for the panel, the dock and the icons on the screen.
    Sway binds its menu itself, from its start."""
    state = load()
    if state["name"] != "xfce":
        say("desktops: result: menukey: %s binds its menu itself" % state["name"])
        return
    owned(state, "org.xfce.SessionManager")
    idle(state)
    owned(state, "org.xfce.Panel")
    answered(state, "org.xfce.Panel", "/org/xfce/Panel", "org.xfce.Panel")
    say("desktops: waiting: %s in a process of uid 1001" % WHISKER)
    found = mapping(WHISKER)
    while found is None:
        time.sleep(0.5)
        found = mapping(WHISKER)
    say("desktops: result: menukey: xfce: the session manager idle, the panel answering on the "
        "session bus, %s in %s %d" % (WHISKER, found["argv0"] or found["comm"], found["pid"]))


def cmd_menu(app_id):
    """Wait for `app_id`'s toplevel, which the scenario starts from the
    session's menu, and name the processes that started it."""
    state = load()
    title = toplevels(state["wayland"], app_id, False)
    found = newest(app_id)
    if found is None:
        fail("%s's toplevel has no process of uid 1001" % app_id)
    chain = ancestry(found["pid"])
    state["menu"] = found["pid"]
    keep(state)
    say("desktops: result: menu: %s toplevel \"%s\", pid %d, started by %s" %
        (app_id, title, found["pid"], " < ".join(chain[1:6])))


def cmd_nomenu():
    """Check that a desktop of no menu offers none: the kiosk's configuration
    names no launcher, and no foot runs after the scenario's menu key and
    the name typed; cmd_bus looks for foot again later."""
    if load()["name"] == "kiosk":
        ini = Path("/etc/rach2/weston-kiosk.ini").read_text()
        if re.search(r"^\[(launcher|shell)\]", ini, re.M):
            fail("the kiosk's configuration has a launcher or a shell section")
    found = newest("foot")
    if found is not None:
        fail("foot runs in the kiosk as pid %d" % found["pid"])
    say("desktops: result: menu: none")


# The kiosk's help.

def wait_help(state):
    """Wait for the kiosk's help, weston-terminal as uid 1001 started by the
    compositor, to run the desktop user's shell, which the help runs once it
    has written its text; give the terminal's and the shell's processes."""
    shell = os.path.basename(pwd.getpwuid(UID).pw_shell or "/bin/bash")
    shown = None
    while True:
        table = desktop_procs()
        terms = [p for p in table if p["argv0"] == "weston-terminal" and p["ppid"] == state["pid"]]
        for term in terms:
            for p in table:
                if p["ppid"] == term["pid"] and p["comm"] == shell:
                    return term, p
        now = ", ".join(sorted("%d %s" % (p["pid"], p["comm"]) for p in table if p["ppid"] == state["pid"]))
        if now != shown:
            say("desktops: waiting: the help: the compositor's children: %s" % (now or "none"))
            shown = now
        time.sleep(0.2)


def cmd_help():
    """Check that the kiosk, switched to with no program set, runs its help
    terminal; the scenario then waits for the screen to show the text."""
    state = load()
    term, shell = wait_help(state)
    say("desktops: result: help: weston-terminal %d of the compositor %d, %s %d after the text" %
        (term["pid"], state["pid"], shell["comm"], shell["pid"]))


def cmd_leave():
    """Start the kiosk again with desktopctl start and wait for its help;
    once the scenario has seen it on the screen, wait for the way out the
    help names, `desktopctl switch` to the image's default, which the
    scenario types in the help's terminal, to bring that desktop up and end
    the kiosk's generation."""
    want = DEFAULT.read_text().split()[0]
    if want != "xfce":
        fail("the image's default, which the help names, is %s, not xfce" % want)
    if SWITCH_OUT.exists():
        SWITCH_OUT.unlink()
    state = cmd_start()
    term, _ = wait_help(state)
    say("desktops: leave: help in weston-terminal %d" % term["pid"])
    say("desktops: ready: help")
    say("desktops: ready: type")
    while not SWITCH_OUT.exists() or "\n" not in SWITCH_OUT.read_text():
        time.sleep(0.2)
    gen = accepted(SWITCH_OUT.read_text())
    pid = serve(gen, want, user=True)
    ended(state["generation"])
    adopt(want, gen, pid)
    say("desktops: result: leave: accepted %d from the kiosk's help terminal, the kiosk's generation %d "
        "ended, %s serving as %d" % (gen, state["generation"], want, pid))


def cmd_screencast():
    """Build the ScreenCast consumer and pattern client in the root, and run
    them in the session for 60 frames, the client full screen."""
    state = load()
    src, out = WORK / "screencast", WORK / "screencast-out"
    bin_dir = src / "bin"
    # The root's cc is TinyCC, which links static programs alone. The
    # pkgconf port searches /usr/lib/pkgconfig and /usr/share/pkgconfig, the
    # ports' directories; Debian's packages put theirs in the multiarch
    # directory.
    env = dict(os.environ, CC="gcc", PKG_CONFIG_PATH="/usr/lib/x86_64-linux-gnu/pkgconfig")
    build = subprocess.run(["sh", str(src / "cc.sh"), str(src), str(bin_dir)], env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    sys.stdout.write(build.stdout)
    if build.returncode != 0:
        fail("the consumer did not build: status %d" % build.returncode)
    out.mkdir(exist_ok=True)
    os.chown(out, UID, UID)
    run = subprocess.run(desktop("sh %s -f %s %s" % (src / "run.sh", bin_dir, out), state),
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    sys.stdout.write(run.stdout)
    verdict = re.search(r"^screencast: result: (pass|fail): consumer (\S+), portal-wlr (\S+)$",
                        run.stdout, re.M)
    size = re.search(r"^consumer: portal: stream node \d+ size (\d+)x(\d+)$", run.stdout, re.M)
    result = re.search(r"^consumer: result: pass: frames (\d+), advancing (\d+)", run.stdout, re.M)
    if run.returncode != 0 or not verdict or verdict.group(1) != "pass" or not result:
        fail("the ScreenCast check failed: status %d" % run.returncode)
    stream = [int(size.group(1)), int(size.group(2))] if size else None
    if stream != state.get("output"):
        fail("the stream is %s, the output %s" % (stream, state.get("output")))
    say("desktops: result: screencast: frames %s, advancing %s, size %dx%d, types %s" %
        (result.group(1), result.group(2), stream[0], stream[1], verdict.group(2)))


def portal_interfaces(state):
    """Give the interfaces the desktop portal's object offers on the
    session bus, which starts the portal."""
    run = subprocess.run(desktop("dbus-send --session --print-reply=literal "
                                 "--dest=org.freedesktop.portal.Desktop /org/freedesktop/portal/desktop "
                                 "org.freedesktop.DBus.Introspectable.Introspect", state),
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if run.returncode != 0:
        fail("the portal did not answer: %s" % run.stdout.strip())
    return sorted(set(re.findall(r'<interface name="([^"]+)"', run.stdout)))


def cmd_noscreencast():
    """Check that the session's desktop portal answers and offers no
    ScreenCast."""
    state = load()
    interfaces = portal_interfaces(state)
    say("desktops: portal: %s" % " ".join(interfaces))
    if "org.freedesktop.portal.ScreenCast" in interfaces:
        fail("the portal offers ScreenCast")
    if not any(i.startswith("org.freedesktop.portal.") for i in interfaces):
        fail("the portal offers no interface of its own")
    say("desktops: result: screencast: none offered, %d interfaces" % len(interfaces))


def bus_call(state, address, method, *args):
    """Call org.freedesktop.DBus's `method` with `args` on the bus at
    `address`, as the desktop user, and give the literal reply."""
    line = "dbus-send --bus=%s --print-reply=literal --dest=org.freedesktop.DBus " \
           "/org/freedesktop/DBus org.freedesktop.DBus.%s %s" % (
               shlex.quote(address), method, " ".join(shlex.quote(a) for a in args))
    run = subprocess.run(desktop(line, state), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if run.returncode != 0:
        fail("%s on %s: %s" % (method, address, run.stdout.strip()))
    return run.stdout.split()[-1]


def bus_peers(state, address):
    """Give the process of each connection on the bus at `address`, as the
    bus driver names it to the desktop user, as a list of pids."""
    send = "dbus-send --bus=%s --print-reply=literal --dest=org.freedesktop.DBus " \
           "/org/freedesktop/DBus org.freedesktop.DBus." % shlex.quote(address)
    line = 'for n in $(%sListNames); do case $n in :*) ' \
           'echo "$n $(%sGetConnectionUnixProcessID string:$n 2> /dev/null)";; esac; done' % (send, send)
    run = subprocess.run(desktop(line, state), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if run.returncode != 0:
        fail("the connections of %s: %s" % (address, run.stdout.strip()))
    return [int(f[-1]) for f in (row.split() for row in run.stdout.splitlines())
            if len(f) > 1 and f[-1].isdigit()]


def cmd_bus():
    """Check that the session's programs share one session bus: the id a
    probe gets from the bus that a program started from the menu (or the
    compositor, in a desktop without one) has equals the id on the buses
    PipeWire, WirePlumber and the portal have, each of them holds a
    connection to that bus by the peer pids the bus gives, the portal's
    name on it is held by the portal's process, and one session bus runs."""
    state = load()
    # The bus starts the portal on its first call, as the ScreenCast step's
    # would, so that this step does not depend on that one.
    portal_interfaces(state)
    started = state.get("menu") or state["pid"]
    address = environ(started).get("DBUS_SESSION_BUS_ADDRESS") or state["bus"]
    want = bus_call(state, address, "GetId")
    say("desktops: bus: %s from pid %d (%s)" % (want, started, " < ".join(ancestry(started)[:3])))
    peers = bus_peers(state, address)
    for name in ("pipewire", "wireplumber", "xdg-desktop-portal"):
        found = newest(name)
        if found is None:
            fail("no %s runs as uid 1001" % name)
        env = environ(found["pid"])
        theirs = env.get("DBUS_SESSION_BUS_ADDRESS") or env.get("DBUS_STARTER_ADDRESS")
        if not theirs:
            fail("%s (%d) has no session bus address" % (name, found["pid"]))
        got = bus_call(state, theirs, "GetId")
        mine = {p["pid"] for p in desktop_procs() if name in (p["argv0"], p["comm"])}
        held = sum(1 for pid in peers if pid in mine)
        say("desktops: bus: %s from %s (%d), %d connections" % (got, name, found["pid"], held))
        if got != want:
            fail("%s is on bus %s, not %s" % (name, got, want))
        if held == 0:
            fail("%s holds no connection to bus %s" % (name, want))
    owner = int(bus_call(state, address, "GetConnectionUnixProcessID", "string:org.freedesktop.portal.Desktop"))
    portal = newest("xdg-desktop-portal")
    if owner != portal["pid"]:
        fail("org.freedesktop.portal.Desktop is held by %d, not the portal %d" % (owner, portal["pid"]))
    daemons = [p for p in desktop_procs() if p["argv0"] == "dbus-daemon"]
    if len(daemons) != 1:
        fail("%d session buses run as uid 1001" % len(daemons))
    if not state.get("menu") and newest("foot") is not None:
        fail("foot runs in a desktop of no menu")
    say("desktops: result: bus: %s shared by the session, the portal's name held by %d" % (want, owner))


def takebacks():
    """Count the console's take-backs of the card that the kernel logged."""
    log = subprocess.check_output(["dmesg"], text=True, errors="replace")
    return len(re.findall(r"console: card\d+: \d+x\d+, the font at \d+x", log))


def returns():
    """Count the console's returns from a master that the kernel logged."""
    log = subprocess.check_output(["dmesg"], text=True, errors="replace")
    return len(re.findall(r"console: card\d+: taken back from a master", log))


def cmd_end():
    """End the session with SIGUSR2 to the supervisor and check that no
    process of uid 1001 is left and that the console took the card back."""
    state = load()
    before = takebacks()
    os.kill(supervisor(), signal.SIGUSR2)
    ended(state["generation"])
    while current().get("session") != "none":
        time.sleep(0.2)
    wait_none("SIGUSR2")
    while takebacks() <= before:
        time.sleep(0.2)
    say("desktops: result: end: generation %d ended, no process of uid 1001, the console took the card back" %
        state["generation"])


def cmd_start():
    """Start the chosen session again with desktopctl start."""
    name = load()["name"]
    _, out = ctl("start")
    gen = accepted(out)
    pid = serve(gen, name)
    state = adopt(name, gen, pid)
    say("desktops: result: start: %s generation %d, compositor %d" % (name, gen, pid))
    return state


def owned(state, name):
    """Wait until bus name `name` has an owner on the session's bus."""
    say("desktops: waiting: %s on the session bus" % name)
    replied = None
    while True:
        run = subprocess.run(desktop("dbus-send --session --print-reply=literal --dest=org.freedesktop.DBus "
                                     "/org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner string:" + name,
                                     state), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if run.returncode == 0 and run.stdout.split()[-1:] == ["true"]:
            say("desktops: waiting: %s: owned" % name)
            return
        if run.stdout.strip() != replied:
            replied = run.stdout.strip()
            say("desktops: waiting: %s: the bus says %s" % (name, replied))
        time.sleep(0.5)


def idle(state):
    """Wait until Xfce's session manager is idle, its state 1, past the
    start of its clients: it takes a logout in no other state."""
    seen = None
    while True:
        run = subprocess.run(desktop("dbus-send --session --print-reply=literal --dest=org.xfce.SessionManager "
                                     "/org/xfce/SessionManager org.xfce.Session.Manager.GetState", state),
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        reply = run.stdout.strip()
        if reply != seen:
            say("desktops: waiting: the session manager: %s" % reply)
            seen = reply
        if run.returncode == 0 and reply.split()[-1:] == ["1"]:
            return
        time.sleep(0.5)


def cmd_logout():
    """Start the session again and end it by the desktop's own logout:
    xfce4-session-logout in Xfce, swaymsg exit in Sway, and the compositor's
    TERM in the kiosk, whose kiosk-shell binds no key to quit, and another;
    then check that no process of uid 1001 is left."""
    state = cmd_start()
    name, pid = state["name"], state["pid"]
    if name == "xfce":
        owned(state, "org.xfce.SessionManager")
        idle(state)
        how = "xfce4-session-logout --logout --fast"
        say("desktops: logout: %s" % how)
        run = subprocess.run(desktop(how, state), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if run.returncode != 0:
            fail("%s: status %d: %s" % (how, run.returncode, run.stdout.strip()))
    elif name == "sway":
        ipc = RUNTIME / ("sway-ipc.%d.%d.sock" % (UID, pid))
        while not ipc.is_socket():
            time.sleep(0.2)
        how = "swaymsg exit"
        subprocess.run(desktop("SWAYSOCK=%s %s" % (ipc, how), state), stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True)
    else:
        how = "SIGTERM to the compositor"
        os.kill(pid, signal.SIGTERM)
    say("desktops: waiting: generation %d to end" % state["generation"])
    ended(state["generation"])
    wait_none("logout")
    say("desktops: result: logout: %s by %s, generation %d ended, no process of uid 1001" %
        (name, how, state["generation"]))


def cmd_inventory(path):
    """Compare the desktop directories and the family's cases that `path`
    lists with the installed desktops and desktopctl list."""
    source, cases = [], []
    for line in Path(path).read_text().splitlines():
        kind, _, value = line.partition(" ")
        (source if kind == "dir" else cases).append(value)
    source = sorted(source)
    installed = sorted(os.listdir(INSTALLED))
    _, out = ctl("list")
    listed = sorted(line.split("\t")[0] for line in out.splitlines() if line)
    for what, names in (("installed", installed), ("listed", listed)):
        if names == source:
            say("desktops: result: %s: same: %s" % (what, " ".join(names)))
        else:
            say("desktops: result: %s: differ: source %s, %s %s" % (what, " ".join(source), what,
                                                                    " ".join(names)))
    missing = [n for n in source if "machine.desktops." + n not in cases]
    if missing:
        say("desktops: result: cases: missing: %s" % " ".join(missing))
    else:
        say("desktops: result: cases: all: %s" % " ".join(source))


# The switch case.

def cmd_terminal():
    """Wait until Xfce's session manager is idle, its clients started, which
    can be seconds before they draw; then wait for xfce4-terminal's toplevel,
    active, which the scenario opens with Super+Return once the screen shows
    them all, with the title the shell's first prompt sets, and remove the
    reply file the line it types there writes. The toplevel reads active as
    well when the panel or the dock, mapped after it, has taken the keyboard
    from it.

    The terminal shows its window before its shell has started, and VTE
    drops every key that comes before: it takes the pty, and so its input,
    only when the start has ended (spawn_async_cb in vtegtk.cc). VTE reads
    the title from the pty and xfce4-terminal adds it to its own, Terminal,
    so the title shows the shell's prompt only once the keys reach the
    shell. The root's bash has no .bashrc, so the account is given one with
    the prompt of Debian's, whose escape sets the title. The console must
    not take the card back between Xfce and Sway, since it would draw its
    text there."""
    state = load()
    before = returns()
    if SWITCH_OUT.exists():
        SWITCH_OUT.unlink()
    BASHRC.write_text(TITLED_PROMPT)
    os.chown(BASHRC, UID, UID)
    owned(state, "org.xfce.SessionManager")
    idle(state)
    say("desktops: ready: terminal")
    title = toplevels(state["wayland"], "xfce4-terminal", True, USER + "@")
    say("desktops: terminal: \"%s\"" % title)
    term = newest("xfce4-terminal")
    path = environ(term["pid"]).get("PATH", "") if term else ""
    make = shutil.which("make", path=path)
    version = ""
    if make:
        version = subprocess.run([make, "--version"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 stderr=subprocess.DEVNULL, text=True, check=False).stdout.partition("\n")[0]
    if not version.startswith("GNU Make"):
        fail("the terminal's path %s runs %s as make, not GNU make" % (path, make or "nothing"))
    say("desktops: result: path: %s; make is %s, %s" % (path, make, version))
    say("desktops: ready: type")
    while not SWITCH_OUT.exists() or "\n" not in SWITCH_OUT.read_text():
        time.sleep(0.2)
    reply = SWITCH_OUT.read_text()
    gen = accepted(reply)
    if gen <= state["generation"]:
        fail("the switch's generation %d is not after Xfce's %d" % (gen, state["generation"]))
    pid = serve(gen, "sway", user=True)
    ended(state["generation"])
    if returns() != before:
        fail("the console took the card back between Xfce and Sway")
    adopt("sway", gen, pid)
    say("desktops: result: switch: accepted %d from Xfce's terminal, Xfce's generation %d ended, "
        "sway serving as %d, no console between them" % (gen, state["generation"], pid))


def request(line):
    """Connect to the control socket, send `line` and give the socket and
    the generation of its `accepted` reply."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(str(RUN / "control"))
    sock.sendall(line.encode() + b"\n")
    reply = b""
    while b"\n" not in reply:
        data = sock.recv(4096)
        if not data:
            break
        reply += data
    return sock, accepted(reply.decode(errors="replace"))


def cmd_pair(first, second):
    """As the desktop user: send `switch FIRST` and `switch SECOND` on two
    connections and acknowledge them in the reverse order."""
    a, gen_a = request("switch " + first)
    b, gen_b = request("switch " + second)
    b.sendall(b"ack\n")
    b.close()
    a.sendall(b"ack\n")
    a.close()
    say("desktops: pair: %d %d" % (gen_a, gen_b))


def cmd_hold(*words):
    """As the desktop user: send a request, print its reply, and wait on
    standard input before the `ack` that never comes."""
    sock, gen = request(" ".join(words))
    say("accepted %d" % gen)
    sys.stdin.read()
    sock.close()


def cmd_requests():
    """Two requests in quick succession from uid 1001, switch to sway and
    then to xfce, acknowledged in the reverse order: the later wins, the
    earlier reads superseded, and desktopctl wait for it fails."""
    run = subprocess.run(desktop("python3 -I %s pair sway xfce" % SELF), stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True)
    found = re.search(r"^desktops: pair: (\d+) (\d+)$", run.stdout, re.M)
    if run.returncode != 0 or not found:
        fail("the pair of requests failed: %s" % run.stdout.strip())
    early, late = int(found.group(1)), int(found.group(2))
    pid = serve(late, "xfce", user=True)
    while generation(early).get("state") != "superseded":
        time.sleep(0.2)
    status, out = ctl("wait", str(early), user=True, check=False)
    if status == 0:
        fail("desktopctl wait %d succeeded: %s" % (early, out.strip()))
    adopt("xfce", late, pid)
    say("desktops: result: requests: generation %d superseded, wait failed with \"%s\", "
        "xfce serving as generation %d" % (early, out.strip(), late))


def cmd_stopped():
    """A client of uid 1001 stopped with SIGSTOP between its reply and its
    `ack` changes nothing: its generation reads superseded once the
    supervisor's wait for the `ack` ends, and desktopctl wait for it fails."""
    state = load()
    before = current()
    client = subprocess.Popen(desktop("exec python3 -I %s hold switch sway" % SELF), stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True)
    try:
        line = client.stdout.readline()
        gen = accepted(line)
        holder = [p for p in procs() if p["ppid"] == client.pid or p["pid"] == client.pid]
        for p in holder:
            os.kill(p["pid"], signal.SIGSTOP)
        while generation(gen).get("state") != "superseded":
            time.sleep(0.5)
        after = current()
        for key in ("session", "generation", "pid", "state"):
            if after.get(key) != before.get(key):
                fail("the session's %s changed from %s to %s" % (key, before.get(key), after.get(key)))
        status, out = ctl("wait", str(gen), user=True, check=False)
        if status == 0:
            fail("desktopctl wait %d succeeded: %s" % (gen, out.strip()))
    finally:
        for p in procs():
            if p["ppid"] == client.pid or p["pid"] == client.pid:
                os.kill(p["pid"], signal.SIGKILL)
        client.wait()
    say("desktops: result: stopped: generation %d superseded, %s generation %s still serving" %
        (gen, state["name"], before.get("generation")))


def settled(**want):
    """Wait until the supervisor's state has the values of `want`: a
    request takes effect on its `ack`, after desktopctl has exited, and the
    turn that acts on it writes the state at its end."""
    shown = None
    while True:
        state = current()
        if all(state.get(key) == value for key, value in want.items()):
            return state
        now = " ".join("%s %s" % (key, state.get(key)) for key in sorted(want))
        if now != shown:
            say("desktops: waiting: the supervisor's state: %s" % now)
            shown = now
        time.sleep(0.2)


def cmd_enable():
    """As uid 1001, switch to sway and enable the start at boot."""
    _, out = ctl("switch", "sway", user=True)
    gen = accepted(out)
    serve(gen, "sway", user=True)
    ctl("enable", user=True)
    # The image starts the chosen session at boot unless told otherwise, so
    # the supervisor's state reads autostart 1 before the request takes
    # effect; the saved setting is the request's own.
    saved = Path("/var/lib/rach2-desktop/autostart")
    while not saved.exists():
        time.sleep(0.2)
    choice = Path("/var/lib/rach2-desktop/session").read_text().strip()
    autostart = saved.read_text().strip()
    if choice != "sway" or autostart != "1":
        fail("the saved choice is %s, autostart %s" % (choice, autostart))
    subprocess.run(["sync"], check=True)
    say("desktops: result: enable: sway generation %d, saved choice sway, autostart 1" % gen)


def cmd_booted(name):
    """After a boot with no signal sent: the supervisor started session
    `name` itself, as the first generation of the boot."""
    supervisor()
    while True:
        state = current()
        if state.get("state") == "serving":
            break
        time.sleep(0.2)
    log = SERVICES.read_text(errors="replace")
    boot = log[log.rfind("rach2-desktop: services: up"):]
    if state.get("session") != name or state.get("generation") != "1":
        fail("the boot runs %s generation %s, not %s generation 1" % (state.get("session"),
                                                                      state.get("generation"), name))
    if not boot.startswith("rach2-desktop: services: up; starting the chosen session"):
        fail("the supervisor did not start the session itself: %s" % boot[:200])
    if "rach2-desktop: request:" in boot:
        fail("the boot's session followed a request")
    say("desktops: result: booted: %s generation 1, started by the supervisor at boot" % name)


def cmd_default():
    """As uid 1001, switch back to xfce and disable the start at boot."""
    _, out = ctl("switch", "xfce", user=True)
    gen = accepted(out)
    serve(gen, "xfce", user=True)
    ctl("disable", user=True)
    settled(choice="xfce", autostart="0")
    say("desktops: result: default: xfce generation %d, choice xfce, autostart 0" % gen)


COMMANDS = {
    "session": cmd_session, "colour": cmd_colour, "draw": cmd_draw,
    "menukey": cmd_menukey,
    "menu": cmd_menu, "nomenu": cmd_nomenu, "help": cmd_help, "leave": cmd_leave,
    "screencast": cmd_screencast,
    "noscreencast": cmd_noscreencast, "bus": cmd_bus, "end": cmd_end, "logout": cmd_logout,
    "inventory": cmd_inventory, "terminal": cmd_terminal, "pair": cmd_pair, "hold": cmd_hold,
    "requests": cmd_requests, "stopped": cmd_stopped, "enable": cmd_enable, "booted": cmd_booted,
    "default": cmd_default,
}


def main():
    """Run the subcommand the arguments name."""
    if len(sys.argv) < 2 or sys.argv[1] not in COMMANDS:
        sys.exit("usage: desktops.py %s ..." % "|".join(sorted(COMMANDS)))
    COMMANDS[sys.argv[1]](*sys.argv[2:])


if __name__ == "__main__":
    main()

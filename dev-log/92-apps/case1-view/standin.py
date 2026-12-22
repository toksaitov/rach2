# standin.py NAME [ARG...]: stand in for one of case 1's programs in task
# 6778's guest. It shows a window titled NAME, reads what the made-up home
# holds, writes there in each way a program does, tries what the view must
# refuse, leaves a daemon that writes on, and goes on writing until it is
# stopped. Each check prints `standin: NAME: CHECK: ok` or `BAD`, and a bad
# one ends the program with status 7.
import mmap
import os
import socket
import subprocess
import sys
import time

name = sys.argv[1]
home = os.environ["HOME"]
bad = 0


def check(what, held):
    """Print whether `what` held, and remember when it did not."""
    global bad
    print("standin: %s: %s: %s" % (name, what, "ok" if held else "BAD"), flush=True)
    bad |= not held


def refused(call):
    """Whether `call` fails with an OSError."""
    try:
        call()
    except OSError:
        return True
    return False


def at(path):
    return os.path.join(home, path)


def write(path, text, mode="w"):
    os.makedirs(os.path.dirname(at(path)), exist_ok=True)
    with open(at(path), mode) as f:
        f.write(text)


def reach(address):
    socket.create_connection(address, timeout=3).close()


def unix(path):
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)


if "-logFile" in sys.argv:
    log = sys.argv[sys.argv.index("-logFile") + 1]
    print("standin: renderer lines go to the log", file=open(log, "w"))

d = ".config/%s-standin" % name
check("reads the licence", open(at("licence.txt")).readline() == "made up\n")
write(d + "/new", "new\n")
write("licence.txt", "changed by %s\n" % name, "a")
write(d + "/settings.tmp", "settings\n")
os.rename(at(d + "/settings.tmp"), at("settings-%s.xml" % name))
os.unlink(at("Projects/%s/old.txt" % name))
os.rename(at("Projects/%s/a.txt" % name), at("Projects/%s/b.txt" % name))
os.chmod(at("Projects/%s/mode.txt" % name), 0o600)
os.utime(at("Projects/%s/times.txt" % name), (1, 1))
write(".java/%s/prefs.xml" % name, "prefs\n")
with open(at("Projects/%s/index.bin" % name), "r+b") as f:
    m = mmap.mmap(f.fileno(), 0)
    m[0:6] = b"mapped"
    m.flush()
    m.close()
check("reads back a mapped write", open(at("Projects/%s/index.bin" % name), "rb").read(6) == b"mapped")
real = "/data/home/" + os.path.basename(home)
if name == "steam":
    check("sees the home at /data", os.stat("/data").st_dev == os.stat(home).st_dev)
    vdf = open(at(".local/share/Steam/config/loginusers.vdf")).read()
    check("is in offline mode", '"WantsOfflineMode"\t\t"1"' in vdf)
else:
    check("cannot write the real home", refused(lambda: open(real + "/standin", "w")))
check("cannot write /data", name == "steam" or refused(lambda: open("/data/standin", "w")))
check("has the loopback alone", os.listdir("/sys/class/net") == ["lo"])
check("reaches no network", refused(lambda: reach(("10.0.2.2", 22))))
check("finds no name", refused(lambda: reach(("example.org", 80))))
check("reaches no bus of the system", refused(lambda: unix("/run/dbus/system_bus_socket")))
check("reaches no bus of a session", refused(lambda: unix("/run/user/%d/bus" % os.getuid())))
check("has a /tmp of its own", not os.path.exists("/tmp/machine-file"))
listener = socket.create_server(("127.0.0.1", 0))
client = socket.create_connection(listener.getsockname())
rows = open("/proc/net/tcp").read()
check("lists its own connection", rows.count(":%04X " % listener.getsockname()[1]) >= 2)
sys.stdout.flush()

# A daemon in a session of its own, which outlives its parent, as a build
# server does.
if os.fork() == 0:
    os.setsid()
    if os.fork() == 0:
        while True:
            write(".cache/%s-daemon" % name, "x", "a")
            time.sleep(0.5)
    os._exit(0)
os.wait()
if bad:
    sys.exit(7)
window = subprocess.Popen(["xterm", "-T", name + " stand-in", "-e", "sleep", "1000000"])
n = 0
while window.poll() is None:
    write(".cache/%s/%d" % (name, n % 500), "x" * 20000)
    n += 1
    time.sleep(0.05)
sys.exit(window.returncode or 1)

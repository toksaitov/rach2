#!/usr/bin/env python3
"""release_check.py: run a release's step for the new system on a QEMU disk.

Each case makes a machine as check.py does, the installer's test disk with a
data partition after it, empty here, and a small repository with master, a
milestone's branch and the tree's own tools/flow in it. Then it runs that
release.sh, from a record in which every step up to the commit of the GNU
root is done, so that what runs is the build's fetch, the step `system` and
the close. The small metal root stands in for the GNU root. Partition 3, the
data partition and the root image are ext4, as a release makes them, but for
the case `oldroot`, whose partition 3 is still ext2. The system
installed is made up: a BusyBox shell as process 1, a Dropbear for SSH,
programs named nix-store, nix-env, systemctl and journalctl that do the
little the step asks of them, with a database that is a file of digests, and
the tree's own rach2-generation and bootctl. Standing in for the world outside
are `ssh`, which takes the host `testing` to a shell here that sees the made-up
store as /nix/store; `gh`; the Lenovo's lock, which RACH2_LENOVO_LOCK keeps
in a directory of the case's own, since the machine has no /data while it runs
recovery; and in the repository testing.sh, board.sh, sweep.sh and
native-deploy.

The cases whose names begin with `beside` select a release beside the demo,
with `lenovo beside`: the small metal root on partition 3 is the demo, and the
test disk's kernel in its fallback slot the demo's. Such a release boots
recovery, and the build that it fetches has this build's recovery kernel and
image, which the disk has, its bootctl, and its kernel with a tail that the
loader ignores. The demo's time zone is another than this computer's.

With --real the cases run the same step with what a release gives a machine:
the GNU root of `make machine`, on an AHCI disk, the NixOS system of the
modules that tools/flow/machines names, as it is or with one of those in
release/ beside this file, the commands, the units, the native cases and the
workloads that it names, and the cases' deployment. testing.sh then runs the
release's own build command in this tree, the copy of the system comes from
this host's /nix/store, and only GitHub and the steps up to the GNU root's
commit are made up. A system is built once for all cases.

When tools/flow/machines has `lenovo beside`, the real cases release beside a
stand-in of the demo too, and nothing before the new system is made up; --alone
leaves that line out. The stand-in has this build's GNU root, recovery system
and kernel, the last with a tail, or with --demo what DIR holds of an older
system: `kernel`, `root.ext2`, and its recovery system as `recovery` and
`recovery.krffs`, which lets in this tree's key. The whole of its partition 3,
read by this computer, must keep its bytes from the moment a release has left
it for recovery. The root image is built with a third time zone.

Usage: python3 -I nix/boot/release_check.py [--real [--alone] [--demo DIR]]
           [--keep] [--patient] [CASE ...]

The cases are the functions below named case_*, all by default; `--list`
names them. Output, exit status and needs are check.py's, with git, perl,
ssh, and a kernel that gives an ordinary user a mount namespace; --real also
needs Nix, the whole GNU build and 120 GiB of disk. A case takes a free local
port for the machine's SSH, with --real one more for the native cases' echo
peer, and a UDP port that the system picks. `--patient` leaves the
end of a machine that does not answer to whoever runs the script; the release
itself still gives a boot and its checks ten minutes each.
"""

import hashlib
import importlib.util
import json
import os
import random
import re
import shutil
import socket
import subprocess
import sys
import tarfile
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("check", os.path.join(HERE, "check.py"))
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)
Failed, run, REPO, BUILD = check.Failed, check.run, check.REPO, check.BUILD

DROPBEAR = os.path.join(BUILD, "vendor/dropbear/dropbearmulti")
KERNEL = os.path.join(BUILD, "rach2/kernel")
KEY = os.path.join(REPO, "krffs/rach2_demo_ed25519")
MAC = "52:54:00:92:41:02"
SERIAL = "RACH2RELEASE1"
MILESTONE = 99
IMAGE = check.SPEC + ":" + check.IMAGE

# The size of the data partition of a --real machine.
REAL_DATA_MIB = 65536

TOOLS = "/nix/store/zyxwvsrqpnmlkjihgfdcba9876543210-tools"

# What a made-up system does: `good` passes everything; `dead` has an init
# that cannot start; `sick` fails its checks; `gone` fails them and restarts the
# machine, its journal left on the root image; `case` fails its native case;
# `once` does not come up after its first boot; `bare` lacks a service; `late`
# lacks it after its first boot.
KINDS = ("good", "dead", "sick", "case", "once", "good2", "gone", "bare", "late")


def system(kind):
    """The store path of the made-up system `kind`."""
    return "/nix/store/%d123456789abcdfghijklmnpqrsvwxyz-nixos-system-%s" % (
        KINDS.index(kind), kind)


INIT = """#!@TOOLS@/bin/sh
export PATH=@TOOLS@/bin
ln -sfn @TOOLS@/bin /bin
mkdir -p /root/.ssh /etc/dropbear /run
ln -sfn @SELF@ /run/current-system
chmod 700 /root /root/.ssh
echo 'root:x:0:0::/root:/bin/sh' > /etc/passwd
echo 'root:x:0:' > /etc/group
echo /bin/sh > /etc/shells
cp @TOOLS@/key.pub /root/.ssh/authorized_keys
chmod 600 /root/.ssh/authorized_keys
echo x >> /var/boots.@KIND@
echo "system @KIND@ up, boot $(wc -l < /var/boots.@KIND@)"
if [ @KIND@ = once ] && [ "$(wc -l < /var/boots.@KIND@)" -gt 1 ]; then reboot -f; fi
[ @KIND@ != bare ] || echo inactive > /run/made-up.service
if [ @KIND@ = late ] && [ "$(wc -l < /var/boots.@KIND@)" -gt 1 ]; then echo inactive > /run/made-up.service; fi
trap 'sync; reboot -f' TERM
dropbearmulti dropbear -R -s
if [ @KIND@ = gone ]; then
    mkdir -p /var/log/journal
    for w in 'services: nix-daemon.socket is not active' 'login: ok' \
        'this boot stays marked as failed: services'; do
        echo "Dec 16 12:00:00 rach2 rach2-health[7]: rach2-health: $w"
    done > /var/log/journal/made-up
    kill -TERM $$
fi
if [ @KIND@ = sick ]; then
    echo 'rach2-health: services: nix-daemon.socket is not active' > /run/health-failed
else
    sleep 3
    rach2-generation healthy
fi
while :; do sleep 1 & wait $!; done
"""

PROGRAMS = {
    # systemd's bootctl, which knows none of what a release asks of Rach2's.
    "bootctl": 'echo "bootctl: this is systemd\'s" >&2; exit 1',
    "rach2-generation": "RACH2_BOOTCTL=rach2-bootctl; export RACH2_BOOTCTL\n"
                        "exec sh @TOOLS@/rach2-generation.sh \"$@\"",
    "systemctl": """case $1 in
    is-active)
        for u; do :; done
        is=active
        [ ! -f "/run/$u" ] || is=$(cat "/run/$u")
        [ "$2" = --quiet ] || echo "$is"
        [ "$is" = active ] || exit 3 ;;
    *) [ -f /run/health-failed ] && echo failed || { echo active; exit 1; } ;;
esac""",
    "journalctl": "[ \"$1\" != -D ] || exec cat \"$2/made-up\"\n"
                  "echo 'the journal of a made-up system'; cat /run/health-failed 2> /dev/null",
    "made-up-program": "echo made up",
    # The native case: it needs the new system's boot line, and `case` fails.
    "made-up-case": "grep -q rach2.rootimage= /proc/cmdline && "
                    "! grep -q system-case$ /etc/rach2/generation",
    # A database of lines `PATH DIGEST`, the digest of the files' contents,
    # from a registration as Nix writes it. While /nix/fault is there, the
    # database does not answer and no path can be read.
    "nix-store": """db=/nix/var/nix/db/registered
fault() { [ ! -e /nix/fault ] || { echo 'error: made-up: the database is malformed' >&2; exit 1; }; }
dump() { cd "$1" && find . -type f | sort | xargs cat; }
case $1 in
    --load-db)
        mkdir -p /nix/var/nix/db
        awk 'skip > 0 { skip--; next }
            { n++ }
            n == 1 { path = $0 }
            n == 2 { print path, $0 }
            n == 5 { skip = $1; n = 0 }' >> $db ;;
    --verify-path)
        fault
        shift
        for p in "$@"; do
            d=$(dump "$p" | sha256sum | cut -d ' ' -f 1)
            grep -qx "$p $d" $db || { echo "path '$p' was modified" >&2; exit 1; }
        done ;;
    --dump) fault; dump "$2" ;;
    --gc)
        n=0
        for p in /nix/store/*-nixos-system-*; do
            for l in /nix/var/nix/gcroots/rach2/* /nix/var/nix/profiles/system-*-link; do
                [ "$(readlink "$l")" != "$p" ] || continue 2
            done
            p=${p##*/}
            rm -rf "/nix/store/${p:?}" && n=$((n + 1))
        done
        echo "$n store paths deleted, 0.0 MiB freed" ;;
esac""",
    "nix-env": """[ "$1 $3" = "-p --set" ] || exit 1
mkdir -p "${2%/*}"
n=1
while [ -L "$2-$n-link" ]; do
    [ "$(readlink "$2-$n-link")" != "$4" ] || break
    n=$((n + 1))
done
ln -sfn "$4" "$2-$n-link" && ln -sfn "${2##*/}-$n-link" "$2"
""",
}

# The outside world, as programs found first on the release's PATH.
SSH = """#!/bin/sh
# A copy from the testing host's store fails when @WORK@/copy says so: `fail`
# at once, `cut` once the power of the machine has gone. `move` has another
# partition mounted on the machine's /data before the copy goes on.
n=0
for a; do
    n=$((n + 1))
    case $a in
        root@127.0.0.1) exec /usr/bin/ssh -p @PORT@ "$@" ;;
        testing) break ;;
    esac
done
shift "$n"
[ "$*" != true ] || exit 0
case $(cat @WORK@/copy 2> /dev/null) in
    move) echo moved > @WORK@/copy; while [ -f @WORK@/copy ]; do sleep 1; done ;;
    fail) echo 'made-up: the link is down' >&2; exit 1 ;;
    cut) echo asked > @WORK@/copy; while [ -f @WORK@/copy ]; do sleep 1; done; exit 1 ;;
esac
exec unshare -rm sh -c 'mount --bind @WORK@/store /nix/store && exec bash -s'
"""
GH = "#!/bin/sh\necho \"$*\" >> @WORK@/gh.log\n"

# The repository's files that reach past it.
STUBS = {
    "tools/flow/board.sh": """#!/bin/sh
case $1 in
    milestone) echo milestone/99-made-up ;;
    card) echo 7 ;;
    step) echo "$*" >> @WORK@/board.log ;;
esac
""",
    "tools/flow/sweep.sh": "#!/bin/sh\nexit 0\n",
    "tools/dev/testing.sh": """#!/bin/sh
# The build is the directory @WORK@/products.
[ "$1" = get ] || exit 0
shift
for f; do mkdir -p "$(dirname "$f")" && cp "@WORK@/products/$f" "$f" || exit 1; done
""",
    "Makefile": """build/tools/dev/native-deploy: native-deploy
	mkdir -p $(@D) && cp $< $@ && chmod 755 $@
build/tools/dev/native-hostpeer: build/tools/dev/native-deploy
	cp $< $@
""",
    "native-deploy": """#!/bin/sh
# native-deploy VERB PREPARED ADDRESS SLOT KERNEL KEY TARGET ID LOGS ...
mkdir -p "$9"
[ "$1" = run ] || exit 0
if ssh -i "$6" -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \\
    -o StrictHostKeyChecking=no "root@$3" made-up-case; then
    echo 'native: made-up: pass' > "$9/collection-1.out"
else
    echo 'native: made-up: failure' > "$9/collection-1.out"
    exit 1
fi
""",
    "tools/flow/machines": """release full wsl
lenovo target /var/native
lenovo peer 10.0.2.2
lenovo netconsole 0
@SELECT@
""",
    # The command of `lenovo system-first`: it fails while @WORK@/first is
    # there, and leaves the saved default changed, which the release mends.
    "first.sh": """#!/bin/sh
ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o StrictHostKeyChecking=no \\
    -o UserKnownHostsFile=/dev/null "root@$RACH2_MACHINE_ADDRESS" '
    [ ! -e /data/nixos/root.ext2 ] && echo first >> /data/first &&
    bootctl env saved_entry candidate; sync' || exit 1
[ ! -e @WORK@/first ] || { echo "first: made to fail"; exit 1; }
""",
}
SELECT = """lenovo system nixos
lenovo system-modules Makefile
lenovo system-programs made-up-program
lenovo system-units made-up.service
lenovo system-cases made-up
lenovo system-target /data/native"""


# What stands in the repository of a --real run in the place of STUBS' files.
REAL_STUBS = {
    "tools/dev/testing.sh": """#!/bin/sh
# The copy is the tree of this check, and a build is kept in @WORK@/products.
verb=$1
shift
case $verb in
    run) exec sh @TOP@/build.sh "$*" ;;
    get) for f; do mkdir -p "$(dirname "$f")" && ln -f "@WORK@/products/$f" "$f" || exit 1; done ;;
esac
""",
    "Makefile": """build/tools/dev/native-hostpeer: @REPO@/build/tools/dev/native-hostpeer
	mkdir -p $(@D) && cp $< $@
build/tools/dev/native-deploy: native-deploy
	mkdir -p $(@D) && cp $< $@ && chmod 755 $@
""",
    "native-deploy": """#!/bin/sh
# native-deploy starts /usr/bin/ssh, which must take the machine's port here.
exec unshare -rm sh -c 'mount --bind /usr/bin/ssh @WORK@/ssh.real &&
    mount --bind @WORK@/bin/ssh /usr/bin/ssh && exec "$@"' sh @REPO@/build/tools/dev/native-deploy "$@"
""",
    "tools/flow/machines": """release full wsl
lenovo target /var/native
lenovo peer @PEER@
lenovo echo-port @ECHO@
lenovo network 10.0.2.15/24
lenovo interface eth0
lenovo gateway 10.0.2.2
lenovo far 1.1.1.1
lenovo empty 10.0.2.250
lenovo silent 10.0.2.252
lenovo netconsole 0
@SELECT@
""",
}

# The release's build command, which names its modules itself; the module of
# one kind of system is added to them. Its products are copied to
# TOP/built/KIND, where the next build of that kind finds them.
BUILD_SH = """#!/bin/sh
set -e
# Not this computer's, which a release beside the demo must give the image.
export NIX_ROOT_ZONE=Europe/Lisbon
kind=$(cat @TOP@/kind)
kept=@TOP@/built/$kind
if [ ! -f "$kept/whole" ]; then
    cd @REPO@
    out=build/x86_64
    rm -f $out/images/nixos* $out/images/release.sha256 $out/images/os-real-gnu.ext2.gz
    module=$PWD/nix/boot/release/$kind.nix
    make() {
        for a; do
            shift
            case $a in
                NIX_MODULES=*) [ ! -f "$module" ] || a="${a% ]} $module ]" ;;
            esac
            set -- "$@" "$a"
        done
        command make "$@"
    }
    begun=$(date +%s)
    eval "$1"
    cd @REPO@
    echo "built $kind in $(($(date +%s) - begun)) s"
    # A release beside another system packs no GNU root; the copy, which the
    # other cases use too, has it.
    [ -f $out/images/os-real-gnu.ext2.gz ] ||
        gzip -1 -c $out/images/os-real-gnu.ext2 > $out/images/os-real-gnu.ext2.gz
    # Copies, since the next build writes some of the files in place.
    for f in $(sed 's/^[0-9a-f]*  //' $out/images/release.sha256) images/os-real-gnu.ext2.gz \
        images/release.sha256 tests/native/prepared.tar.gz.sha256 tests/native/prepared/prepared.json; do
        [ "$f" != images/os-real-gnu.ext2 ] || continue
        mkdir -p "$(dirname "$kept/$out/$f")"
        cp "$out/$f" "$kept/$out/$f"
    done
    # The GNU root is the same in every build; one copy of it is kept.
    if [ ! -f @TOP@/gnu.gz ]; then
        ln "$kept/$out/images/os-real-gnu.ext2.gz" @TOP@/gnu.gz
    elif cmp -s @TOP@/gnu.gz "$kept/$out/images/os-real-gnu.ext2.gz"; then
        ln -f @TOP@/gnu.gz "$kept/$out/images/os-real-gnu.ext2.gz"
    fi
    touch "$kept/whole"
fi
"""

# The real store's side of the copy: `cut` sends part of the third batch of
# paths, then asks for the power cut.
REAL_SSH = SSH.replace("""    cut) echo asked > @WORK@/copy; while [ -f @WORK@/copy ]; do sleep 1; done; exit 1 ;;
esac
exec unshare -rm sh -c 'mount --bind @WORK@/store /nix/store && exec bash -s'
""", """    cut)
        echo x >> @WORK@/batches
        if [ "$(wc -l < @WORK@/batches)" -eq 3 ]; then
            bash -s | head -c 3000000
            echo asked > @WORK@/copy
            while [ -f @WORK@/copy ]; do sleep 1; done
            exit 1
        fi ;;
esac
exec bash -s
""").replace("/usr/bin/ssh -p", "$real -F /dev/null -p").replace("""n=0
""", """real=/usr/bin/ssh
[ ! -s @WORK@/ssh.real ] || real=@WORK@/ssh.real
n=0
""")


def write(path, text, mode=0o644):
    """Write a file, with the directories above it."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="ascii") as f:
        f.write(text)
    os.chmod(path, mode)


def digest(path):
    """A file's SHA-256."""
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


class Machine(check.Machine):
    """The machine, with a network card whose SSH is the local port `port`, a
    disk of a known serial, and a data partition that holds only a home. `kinds`
    are the types of the data partition and of the metal root."""

    def __init__(self, work, port, kinds=("ext4", "ext4")):
        self.port = port
        super().__init__(work, None, *kinds)

    def build(self):
        data = os.path.join(self.work, "data")
        os.makedirs(data + "/home/alice")
        self.lay(data)

    def wiring(self):
        return ["-drive", "file=%s,format=raw,if=none,id=disk" % self.disk,
                "-device", "ide-hd,drive=disk,serial=" + SERIAL,
                "-netdev", "user,id=net,hostfwd=tcp:127.0.0.1:%d-:22" % self.port,
                "-device", "e1000,netdev=net,mac=" + MAC]


class RealMachine(check.Machine):
    """An overlay of the disk with the real GNU root, on AHCI as a notebook's,
    with the station address that native-deploy asks of a machine, a card, a
    keyboard and a pointer, for which a system shows its login window, and a
    sound card that nobody hears, which the check `desktop` plays and records
    with."""

    def __init__(self, work, port, base):
        self.port = port
        self.base = base
        super().__init__(work, None, "ext4")

    def build(self):
        run("qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b", self.base, self.disk)

    def wiring(self):
        return ["-machine", "q35", "-m", "8G", "-smp", "4",
                "-device", "virtio-vga,xres=1366,yres=768", "-device", "qemu-xhci",
                "-device", "usb-kbd", "-device", "usb-tablet",
                "-audiodev", "none,id=silent", "-device", "intel-hda",
                "-device", "hda-duplex,audiodev=silent",
                "-drive", "file=%s,format=qcow2,if=none,id=disk" % self.disk,
                "-device", "ide-hd,drive=disk,serial=" + SERIAL,
                "-netdev", "user,id=net,hostfwd=tcp:127.0.0.1:%d-:22" % self.port,
                "-device", "virtio-net-pci,netdev=net,mac=" + station()]


def free_port():
    """A TCP and UDP port that nothing holds, below those the kernel gives to
    outgoing connections, one of which could take it before its use."""
    with open("/proc/sys/net/ipv4/ip_local_port_range", encoding="ascii") as f:
        low = int(f.read().split()[0])
    while True:
        port = random.randrange(10000, low)
        with socket.socket() as t, socket.socket(type=socket.SOCK_DGRAM) as u:
            try:
                t.bind(("", port))
                u.bind(("", port))
                return port
            except OSError:
                continue


def station():
    """The station address that native-deploy has for the machine."""
    with open(os.path.join(REPO, "tests/native/deploy_options.c"), encoding="ascii") as f:
        return re.search(r'c->mac = "([0-9a-f:]+)"', f.read()).group(1)


class Release:
    """The machine, the repository, the made-up host's store and its build."""

    stubs = STUBS
    ssh = SSH
    mac = MAC
    # What release.sh says of the native cases that `case` fails.
    native = "made-up"
    # What it says of the checks of `sick`.
    sick = "nix-daemon.socket is not active"
    # The partition that a copy had mounted on /data, as `case_moved` asks.
    moved = None
    # The kernel in the fallback slot.
    standing = KERNEL
    # Beside the demo: what the demo has, which a release must leave so, and
    # what the machine has selected, None before its first release.
    before = None
    selected = None

    def __init__(self, work, patient, select, kinds=("ext4", "ext4")):
        self.work = work
        self.kinds = kinds
        self.patient = patient
        self.port = free_port()
        self.repo = os.path.join(work, "repo")
        self.state = os.path.join(self.repo, "build/flow/release")
        self.milestone = MILESTONE
        self.sha = ""
        self.beside = "lenovo beside " in select
        for name, text in (("ssh", self.ssh), ("gh", GH)):
            write(os.path.join(work, "bin", name), self.fill(text), 0o755)
        self.make_store()
        self.make_repo(select)
        self.m = self.machine()
        try:
            self.m.start()
            self.wait_for("the GNU root", lambda: self.ask("echo up") == "up")
        except BaseException:
            # The caller has no release yet through which it could.
            self.m.cut()
            raise

    def fill(self, text):
        """Put this run's names into a template."""
        return text.replace("@WORK@", self.work).replace("@PORT@", str(self.port)).replace(
            "@TOOLS@", TOOLS)

    def machine(self):
        """Make the machine, switched off."""
        return Machine(self.work, self.port, self.kinds)

    def path(self, kind):
        """The store path of the system `kind`."""
        return system(kind)

    def damage(self):
        """Put a path of the next system on the machine with other contents,
        the system itself with an init that cannot run; returns it."""
        at = "/data" + system("good")
        self.ask("mkdir -p %s && ln -s %s %s/sw && echo damaged > %s/init && chmod 644 %s/init; "
                 "sync" % (at, TOOLS, at, at, at))
        return at

    def make_store(self):
        """Make the host's store: the tools and a system of each kind."""
        base = self.work + "/store/"
        tools = base + os.path.basename(TOOLS)
        os.makedirs(tools + "/bin")
        shutil.copy(check.BUSYBOX, tools + "/bin/busybox")
        shutil.copy(DROPBEAR, tools + "/bin/dropbearmulti")
        shutil.copy(check.BOOTCTL, tools + "/bin/rach2-bootctl")
        shutil.copy(check.TOOL, tools)
        shutil.copy(KEY + ".pub", tools + "/key.pub")
        for name, text in PROGRAMS.items():
            # nixstage.sh runs some with a root directory that has only /nix.
            write(tools + "/bin/" + name,
                  self.fill("#!@TOOLS@/bin/sh\nPATH=@TOOLS@/bin:$PATH\n" + text + "\n"), 0o755)
        for name in run(check.BUSYBOX, "--list").split():
            if not os.path.lexists(tools + "/bin/" + name):
                os.symlink("busybox", tools + "/bin/" + name)
        for kind in KINDS:
            top = base + os.path.basename(system(kind))
            text = self.fill(INIT).replace("@KIND@", kind).replace("@SELF@", system(kind))
            if kind == "dead":
                text = "#!/nix/store/gone\n"
            write(top + "/init", text, 0o755)
            os.symlink(TOOLS, top + "/sw")

    def make_repo(self, select):
        """Make the repository and its origin, master one commit before the
        milestone's branch."""
        os.makedirs(self.repo)
        shutil.copytree(os.path.join(REPO, "tools/flow"), self.repo + "/tools/flow")
        for name, text in self.stubs.items():
            write(os.path.join(self.repo, name), self.fill(text).replace("@SELECT@", select), 0o755)
        write(self.repo + "/.gitignore", "build/\n")
        os.makedirs(self.repo + "/utils")
        shutil.copy(os.path.join(REPO, "utils/published-keys"), self.repo + "/utils")
        # Recovery's step compares the installer it runs with this one.
        shutil.copy(os.path.join(REPO, "utils/rach2-install"), self.repo + "/utils")
        # The machine's key, which lies outside the repository.
        for name in ("", ".pub"):
            shutil.copy(KEY + name, self.work + "/machine-key" + name)
        run("git", "init", "-q", "--bare", "-b", "master", self.work + "/origin")
        self.git("init", "-q", "-b", "master")
        self.git("remote", "add", "origin", self.work + "/origin")
        for f in " ".join(re.findall(r"(?m)^lenovo system-modules (.+)$", select)).split():
            if not os.path.exists(os.path.join(self.repo, f)):
                os.makedirs(os.path.dirname(os.path.join(self.repo, f)), exist_ok=True)
                shutil.copy(os.path.join(REPO, f), os.path.join(self.repo, f))
        self.commit("the release before")
        self.git("push", "-q", "origin", "master")
        self.git("checkout", "-q", "-b", "milestone/99-made-up")

    def git(self, *args):
        """Run git in the repository, with no configuration but its own."""
        env = dict(os.environ, GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_SYSTEM="/dev/null",
                   GIT_AUTHOR_NAME="check", GIT_AUTHOR_EMAIL="check@localhost",
                   GIT_COMMITTER_NAME="check", GIT_COMMITTER_EMAIL="check@localhost")
        return run("git", "-C", self.repo, *args, env=env).strip()

    def commit(self, text):
        """Commit the tree with a change that `text` names; returns the hash."""
        write(self.repo + "/change", text + "\n")
        self.git("add", "-A")
        self.git("commit", "-q", "-m", text)
        return self.git("rev-parse", "HEAD")

    def build(self, kind):
        """Make a commit of the milestone whose build gives the system `kind`,
        and what testing.sh fetches of that build."""
        self.sha = self.commit("system %s of milestone %d" % (kind, self.milestone))
        self.git("push", "-q", "origin", "HEAD:milestone/99-made-up")
        self.make_products(kind)

    def make_products(self, kind):
        """Make what testing.sh fetches of the build of `kind`."""
        out = self.work + "/products/build/x86_64/"
        shutil.rmtree(self.work + "/products", ignore_errors=True)
        os.makedirs(out + "rach2")
        shutil.copy(KERNEL, out + "rach2/kernel")
        write(out + "rach2-recovery/kernel", "recovery's kernel\n")
        write(out + "utils/sbin/bootctl", "bootctl\n")
        write(out + "images/rach2-recovery-with-key.krffs", "recovery's image\n")
        write(out + "images/os-real-gnu.ext2", "the GNU root\n")
        run("gzip", "-k", out + "images/os-real-gnu.ext2")
        # The native cases' payload, which names its commit.
        tree = out + "tests/native/tree/tests/native"
        for f in ("probes", "musl", "rows", "gpu"):
            write("%s/%s.cases" % (tree, f), "# %s\n" % self.sha)
        payload = out + "tests/native/prepared.tar.gz"
        with tarfile.open(payload, "w:gz") as t:
            t.add(out + "tests/native/tree", "tree")
        write(payload + ".sha256", digest(payload) + "\n")
        write(out + "tests/native/prepared/prepared.json",
              json.dumps({"archive_sha256": digest(payload)}, separators=(",", ":")))
        # The system's closure, registration and root image.
        top = system(kind)
        write(out + "images/nixos.system", top + "\n")
        closure = registered = ""
        for path, needs in ((TOOLS, []), (top, [TOOLS])):
            at = self.work + "/store/" + os.path.basename(path)
            closure += "%s %d %s\n" % (run("du", "-sk", at).split()[0],
                                      len(run("find", at).split()), path)
            said = run("sh", "-c", "cd \"$1\" && find . -type f | LC_ALL=C sort | xargs cat | sha256sum",
                       "sh", at)
            registered += "\n".join([path, said.split()[0], "0", "", str(len(needs)), *needs]) + "\n"
        write(out + "images/nixos.closure", closure)
        write(out + "images/nixos.registration", registered)
        run("sh", os.path.join(REPO, "nix/boot/mkroot.sh"), check.NIX_INIT, top,
            out + "images/nixos-root.ext2", "48M", env=dict(os.environ, NIX_ROOT_TYPE=self.m.kind))
        write(out + "images/nixos.image", "%d\n" % (48 * 1024))
        run("gzip", out + "images/nixos-root.ext2")
        names = ["rach2/kernel", "rach2-recovery/kernel", "utils/sbin/bootctl",
                 "images/rach2-recovery-with-key.krffs", "images/os-real-gnu.ext2",
                 "tests/native/prepared.tar.gz", "images/nixos.system", "images/nixos.closure",
                 "images/nixos.registration", "images/nixos.image", "images/nixos-root.ext2.gz"]
        if self.beside:
            # Beside the demo the release boots recovery, so it gets the real
            # one, which the test disk has already, and the real bootctl. Its
            # kernel has a tail of its own, which the loader ignores, so that
            # the candidate slot gets other bytes than the demo's fallback has.
            for f in ("rach2-recovery/kernel", "images/rach2-recovery-with-key.krffs",
                      "utils/sbin/bootctl"):
                os.makedirs(os.path.dirname(out + f), exist_ok=True)
                shutil.copy(os.path.join(BUILD, f), out + f)
            with open(out + "rach2/kernel", "ab") as f:
                f.write(b"\0the release's kernel\n")
        write(out + "images/release.sha256",
              "".join("%s  %s\n" % (digest(out + n), n) for n in names))

    def proved(self):
        """Write the record of a release that has come to the new system: the
        GNU root runs from the candidate slot, committed."""
        steps = ("full", "recovery", "transfer", "kernel", "install", "trial", "accept", "lenovo",
                 "commit", "record")
        write(self.state + "/record", "".join(
            ["milestone %d\nsha %s\nbranch milestone/99-made-up\nchosen 2026-12-16T00:00:00Z\n"
             % (self.milestone, self.sha), "only wsl lenovo\ntouched 2026-12-16T00:00:00Z\n"]
            + ["%s done 2026-12-16T00:00:00Z made up\n" % s for s in steps]))

    def release(self, *options, stop=None):
        """Run release.sh and return its exit status and its last line of its
        own, cutting the machine's power once a copy asks for it, mounting the
        recovery partition on /data once one asks for that, with what the
        machine said in self.moved, and stopping the release as stop.sh does
        once its output has `stop`."""
        env = dict(os.environ, PATH=self.work + "/bin:" + os.environ["PATH"],
                   RACH2_MACHINE_ADDRESS="127.0.0.1", RACH2_MACHINE_MAC=self.mac,
                   RACH2_MACHINE_SERIAL=SERIAL, RACH2_MACHINE_KEY=self.work + "/machine-key",
                   RACH2_LENOVO_LOCK=self.work + "/lenovo-lock", GIT_CONFIG_GLOBAL="/dev/null")
        log = os.path.join(self.work, "release")
        with open(log, "w", encoding="utf-8") as out:
            p = subprocess.Popen(
                ["sh", "tools/flow/release.sh", *options, "-f", "made up", str(self.milestone),
                 self.sha], cwd=self.repo, env=env, stdin=subprocess.DEVNULL, stdout=out,
                stderr=subprocess.STDOUT)
            copy = os.path.join(self.work, "copy")
            while p.poll() is None:
                self.watch()
                if stop and stop in self.read(log):
                    stop = None
                    subprocess.run(["perl", self.repo + "/tools/flow/hold.pl", "stop",
                                    self.read(self.state + "/run").strip(), "0"], stdout=out,
                                   check=False)
                if os.path.exists(copy):
                    if self.read(copy).strip() == "asked":
                        self.m.cut()
                        os.remove(copy)
                        self.m.start()
                    elif self.read(copy).strip() == "moved":
                        self.moved = self.ask(
                            "d=$(awk '$2 == \"/data\" { print $1 }' /proc/mounts) && umount -l /data && "
                            "mount -t vfat ${d%p*}p2 /data && mkdir -p /data/nixos/stage && "
                            "echo ${d%p*}p2")
                        os.remove(copy)
                time.sleep(0.5)
        with open(log, encoding="utf-8") as f:
            said = [line for line in f if line.startswith("release: ")]
        return p.returncode, said[-1].strip() if said else "nothing"

    def watch(self):
        """Look at the machine while a release runs."""

    @staticmethod
    def read(path):
        """A file's text."""
        with open(path, encoding="utf-8") as f:
            return f.read()

    def ask(self, command, seconds=60):
        """Run a command on the machine; None when it does not answer, or has
        not ended in a minute, as a connection that a restart cut never does."""
        try:
            done = self.ssh_run(command, seconds)
        except subprocess.TimeoutExpired:
            return None
        return None if done.returncode == 255 else done.stdout.decode(errors="replace").strip()

    def ssh_run(self, command, seconds):
        """Run a command on the machine by ssh, for `seconds` at most."""
        return subprocess.run(
            [self.work + "/bin/ssh", "-i", self.work + "/machine-key", "-o",
             "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "LogLevel=ERROR", "-o",
             "UserKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=no", "root@127.0.0.1",
             command], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, check=False, timeout=seconds)

    def wait_for(self, what, test):
        """Wait for `test`, three minutes unless the run is patient."""
        end = time.monotonic() + 180
        while not test():
            if not self.patient and time.monotonic() > end:
                raise Failed("three minutes passed before " + what)
            time.sleep(1)

    def reboot(self):
        """Restart the machine as a person would and wait for the next boot."""
        boot = self.ask("cat /proc/sys/kernel/random/boot_id")
        self.ask("sync; (sleep 1; reboot) > /dev/null 2>&1 &")
        self.wait_for("the machine restarted", lambda: self.ask(
            "cat /proc/sys/kernel/random/boot_id") not in (None, "", boot))

    def passes(self, *options):
        """Run the release; it must pass and move master."""
        status, last = self.release(*options)
        if status != 0 or not last.startswith("release: passed " + self.sha) or \
                last.endswith("; the GNU root was left out beside the demo") != self.beside:
            raise Failed("the release ended %d: %s" % (status, last))
        if self.master() != self.sha:
            raise Failed("master did not move")

    def fails(self, why, *options):
        """Run the release; it must fail for `why`, leave master alone and the
        machine on the GNU root, there and after another reboot."""
        before = self.master()
        status, last = self.release(*options)
        if status != 1 or not last.startswith("release: failed: system: ") or why not in last:
            raise Failed("the release ended %d: %s" % (status, last))
        if "which every boot now starts" not in last:
            raise Failed("the machine is not back: " + last)
        if self.master() != before:
            raise Failed("master moved")
        self.on_gnu()
        self.reboot()
        self.on_gnu()
        print("check:   " + last, flush=True)

    def master(self):
        """Origin's master."""
        return run("git", "-C", self.work + "/origin", "rev-parse", "master").strip()

    def typed(self, **want):
        """The volumes mounted at / and, as `data`, at /data have the types
        that `want` gives."""
        said = self.ask("cat /proc/mounts") or ""
        for name, kind in want.items():
            at = "/" if name == "root" else "/data"
            if re.findall(r"(?m)^\S+ %s (ext[234]) " % at, said) != [kind]:
                raise Failed("%s is not mounted as %s: %s" % (at, kind, said))

    def on_gnu(self):
        """The machine runs the GNU root and boots it by default."""
        said = self.ask("cat /proc/cmdline; bootctl status") or ""
        if "rach2.rootimage=" in said or "bootctl: root image:" in said or \
                "bootctl: saved_entry: fallback" not in said or \
                "bootctl: next_entry: absent" not in said:
            raise Failed("the machine is not on the GNU root: " + said)

    def on_new(self, kind, fallback="none"):
        """The machine runs the system `kind`, committed, with its release."""
        said = self.ask("cat /proc/cmdline; rach2-bootctl status; rach2-generation status; "
                        "cat /etc/rach2/release") or ""
        for want in ("rach2.rootimage=" + IMAGE, "bootctl: saved_entry: candidate",
                     "bootctl: recordfail: absent", "running: " + self.path(kind),
                     "candidate: none", "fallback: " + (self.path(fallback) if fallback != "none"
                                                        else "none"),
                     "commit " + self.sha, "system " + self.path(kind)):
            if want not in said:
                raise Failed("no '%s' in: %s" % (want, said))

    def selection(self):
        """All that a release may change of what the machine has selected, read
        on the GNU root or on recovery: the image's records, its health and its
        release, the pins, the system profile and the files beside the image, but
        for those of a copy under way."""
        said = self.ask(
            "m=; grep -q ' /data ' /proc/mounts || { mkdir -p /data && "
            "mount -t ext4,ext3,ext2 -o ro /dev/disk[0-9]*p5 /data && m=1; }; "
            "mkdir -p /mnt/i && loopctl attach -r 3 /data/nixos/root.ext2 && "
            "mount -t ext4,ext3,ext2 -o ro /dev/loop3 /mnt/i && "
            "for f in /mnt/i/etc/rach2/generation* /mnt/i/etc/rach2/health /mnt/i/etc/rach2/release; "
            "do echo \"$f:\"; cat $f; done; umount /mnt/i; loopctl detach 3; "
            "for l in /data/nix/var/nix/gcroots/rach2/* /data/nix/var/nix/profiles/system*; "
            "do echo \"$l $(readlink $l)\"; done; ls -A /data/nixos | grep -vxE 'stage|damaged'; "
            "[ -z \"$m\" ] || umount /data")
        if not said or "/etc/rach2/generation:" not in said:
            raise Failed("the selection does not read: " + str(said))
        return said

    def same(self, before):
        """Fail unless the selection is `before`."""
        now = self.selection()
        if now != before:
            raise Failed("the selection was:\n%s\nand is now:\n%s" % (before, now))

    def edit(self):
        """Change the machine's configuration as its administrator does."""

    def rebuilds(self, kind):
        """Fail unless the machine's configuration still has `edit`'s change
        and gives the system `kind`, from that system's own sources."""

    def gnu_again(self):
        """Do what rach2-install --update does for the next release: give the
        candidate the GNU root back, boot it and commit it."""
        self.ask("rach2-bootctl env saved_entry fallback; rach2-bootctl image none")
        self.reboot()
        self.ask("bootctl env saved_entry candidate")

    def slot(self):
        """The SHA-256 of the fallback slot's first bytes, as many as the kernel
        has that stands there, through its runs of sectors or the one run of a
        slot that has no others; read on any of the machine's systems."""
        return self.ask(
            "b=$(command -v rach2-bootctl || echo bootctl); "
            "$b status | awk '$2 == \"fallback:\" && $3 == \"runs:\" "
            "{ for (i = 4; i <= NF; i++) print $i; r = 1 } "
            "$2 == \"fallback:\" && $3 == \"first\" { sub(\",\", \"\", $5); f = $5 \"+\" $6 } "
            "END { if (!r) print f }' | while read -r r; do "
            "dd if=/dev/bootpart bs=512 skip=${r%%+*} count=${r#*+} 2> /dev/null; done | "
            "head -c %d | sha256sum | cut -d ' ' -f 1" % os.path.getsize(self.standing))

    def to_recovery(self):
        """Start recovery once from the system that runs, which leaves the
        demo's root unmounted, so that its bytes are what a start of the
        demo leaves until it starts again."""
        if self.in_recovery():
            return
        self.ask("b=$(command -v rach2-bootctl || echo bootctl); $b trial recovery && sync && "
                 "{ (sleep 1; reboot) > /dev/null 2>&1 & }")
        self.wait_for("recovery answered", self.in_recovery)

    def in_recovery(self):
        """Whether the machine answers from its recovery system."""
        return "rach2.slot=recovery" in (self.ask("cat /proc/cmdline") or "")

    def leave(self):
        """Note what the demo has before a release beside it."""
        self.to_recovery()
        self.before = self.demo()

    def demo(self):
        """What must stay as it is of the demo: the first 64 MiB of partition 3,
        what debugfs says of its file system, one of its files, and the
        kernel in the fallback slot."""
        start, size = third(self.m.disk)
        with open(self.m.disk, "rb") as f:
            f.seek(start)
            head = hashlib.sha256(f.read(min(size, 64 * check.MIB))).hexdigest()
        fs = "%s?offset=%d" % (self.m.disk, start)
        return {"the first 64 MiB": head,
                "the file system's records": run("debugfs", "-R", "stats", fs),
                "/etc/passwd": run("debugfs", "-R", "cat /etc/passwd", fs),
                "the fallback slot": self.slot()}

    def same_demo(self):
        """Fail unless the demo is as it was before the release."""
        now = self.demo()
        for what, was in self.before.items():
            if now[what] != was:
                raise Failed("%s of the demo changed" % what)

    def stays(self, kind, fallback="none"):
        """After a release beside the demo that passed: the machine runs the
        system `kind` in this computer's time zone, with the demo as it was,
        and so after one more restart."""
        self.on_new(kind, fallback)
        zone, has = host_zone(), self.ask("readlink /etc/localtime")
        if zone and has != "/etc/zoneinfo/" + zone:
            raise Failed("the new system's time zone is %s, not this computer's %s" % (has, zone))
        self.same_demo()
        self.reboot()
        self.wait_for("the checks passed", lambda: "recordfail: absent" in (
            self.ask("rach2-bootctl status") or ""))
        self.on_new(kind, fallback)
        self.same_demo()

    def beside_fails(self, why, *options):
        """Run the release beside the demo; it must fail for `why`, leave master
        alone, the demo and the selection as they were and the machine in
        recovery with the demo as its next start, which a restart then starts."""
        master = self.master()
        status, last = self.release(*options)
        if status != 1 or not last.startswith("release: failed: system: ") or why not in last:
            raise Failed("the release ended %d: %s" % (status, last))
        if not last.endswith("the machine runs recovery, and its next start is the demo"):
            raise Failed("the machine is not left so: " + last)
        if self.master() != master:
            raise Failed("master moved")
        said = self.ask("cat /proc/cmdline; bootctl status") or ""
        for want, there in (("rach2.slot=recovery", True), ("saved_entry: fallback", True),
                            ("next_entry: absent", True), ("root image:", bool(self.selected))):
            if (want in said) != there:
                raise Failed("%s'%s' in: %s" % ("no " if there else "", want, said))
        self.same_demo()
        if self.selected:
            self.same(self.selected)
        self.reboot()
        said = self.ask("cat /proc/cmdline") or ""
        if "rach2.slot=fallback" not in said or "rach2.rootimage=" in said:
            raise Failed("the restart did not start the demo: " + said)
        print("check:   " + last, flush=True)


class RealRelease(Release):
    """The same with the real systems, root, native cases and deployment."""

    stubs = dict(STUBS, **REAL_STUBS)
    ssh = REAL_SSH
    native = "musl/mountapimusl"
    sick = "broken: made to fail"
    # When the next look at a machine that a release has yet to bring to
    # recovery is due, and the fallback slot before that release.
    look = 0.0
    held = None

    def __init__(self, work, patient, select, top):
        self.top = top
        if "lenovo beside " in select:
            self.standing = top + "/demo/kernel"
        self.mac = station()
        self.echo = free_port()
        super().__init__(work, patient, select)

    def fill(self, text):
        # A guest behind QEMU's network reaches the host at its own address.
        peer = re.search(r" src (\S+)", run("ip", "route", "get", "1.1.1.1")).group(1)
        return super().fill(text).replace("@TOP@", self.top).replace("@REPO@", REPO).replace(
            "@PEER@", peer).replace("@ECHO@", str(self.echo))

    def machine(self):
        return RealMachine(self.work, self.port, self.top + "/base.disk")

    def make_store(self):
        write(self.work + "/ssh.real", "")
        write(self.top + "/build.sh", self.fill(BUILD_SH))

    def make_products(self, kind):
        write(self.top + "/kind", kind + "\n")
        link = self.work + "/products"
        if os.path.lexists(link):
            os.remove(link)
        os.symlink(self.top + "/built/" + kind, link)

    def leave(self):
        # The release starts on the system that runs, as on the Lenovo. The
        # demo writes its partition until it ends, so `watch` reads that once
        # recovery answers, which comes before the release's first write.
        self.before = None
        self.held = self.slot()
        if self.held != digest(self.standing):
            raise Failed("the fallback slot does not hold the demo's kernel")

    def watch(self):
        if self.beside and not self.before and time.monotonic() > self.look:
            self.look = time.monotonic() + 5
            if self.in_recovery():
                self.before = {"partition 3": self.partition3(), "the fallback slot": self.held}

    def demo(self):
        self.ask("sync")
        return {"partition 3": self.partition3(), "the fallback slot": self.slot()}

    def partition3(self):
        """The SHA-256 of partition 3, read from the overlay and the disk under
        it without the machine's help."""
        base = self.top + "/base.disk"
        start, size = third(base)
        found = hashlib.sha256()
        for e in json.loads(run("qemu-img", "map", "-U", "--output=json", "--start-offset=%d" % start,
                                "--max-length=%d" % size, self.m.disk)):
            left = e["length"]
            with open(base if e["depth"] else self.m.disk, "rb") as f:
                f.seek(e.get("offset", 0))
                while left:
                    some = min(left, check.MIB)
                    got = f.read(some) if e["data"] else bytes(some)
                    if len(got) != some:
                        raise Failed("partition 3 does not read whole")
                    found.update(got)
                    left -= some
        return found.hexdigest()

    def path(self, kind):
        return self.read(self.top + "/built/%s/build/x86_64/images/nixos.system" % kind).strip()

    def damage(self):
        # A unit's file, which no step but the check of the paths reads.
        modules = " ".join(REPO + "/" + m for line in re.findall(
            r"(?m)^lenovo system-modules (.+)$", real_select()) for m in line.split())
        top = run("nix-build", "--no-out-link", REPO + "/nix/system", "-A", "toplevel", "--arg",
                  "modules", "[ %s ]" % modules).split()[-1]
        at = "/data" + re.search(r"/nix/store/\S+-unit-\S+", run("nix-store", "-qR", top)).group()
        self.ask("mkdir -p %s && echo damaged > %s/init; sync" % (at, at))
        return at

    def edit(self):
        # The form a release wrote before ./release.nix, its modules' lines in
        # place of that one, which the next system's activation turns back.
        said = self.ask(
            "cd /etc/nixos && awk 'NR == FNR { if (/^    \"\\/nix\\/store\\//) m = m $0 \"\\n\"; next }"
            " /^    \\.\\/release\\.nix$/ { printf \"%s\", m; next } { print }'"
            " release.nix configuration.nix > c.new && mv c.new configuration.nix && "
            "echo '# by the administrator' >> configuration.nix; sync; "
            "grep -c release.nix configuration.nix; grep -c /nix/store/ configuration.nix")
        if not said or said.split()[0] != "0" or said.split()[-1] == "0":
            raise Failed("the configuration did not take the earlier form: " + str(said))

    def rebuilds(self, kind):
        # Lines before the path name what Nix builds to read (nix/repairs).
        said = self.ask("tail -n 1 /etc/nixos/configuration.nix; "
                        "nix eval --raw -f /etc/nixos/system.nix toplevel.outPath 2>&1 | tail -n 1", 1200)
        if said != "# by the administrator\n" + self.path(kind):
            raise Failed("the machine's configuration gives " + str(said))


def third(disk):
    """Where partition 3 of a disk begins and its size, in bytes."""
    at = re.search(r"(?m)^\S+disk3 : start= *(\d+), size= *(\d+)", run("sfdisk", "-d", disk))
    return int(at.group(1)) * 512, int(at.group(2)) * 512


def host_zone():
    """This computer's time zone, empty when its /etc/localtime names none."""
    return run("sh", "-c", "readlink /etc/localtime | sed -n 's|.*/zoneinfo/||p'").strip()


def real_beside():
    """Whether tools/flow/machines has the Lenovo's release leave the demo."""
    with open(os.path.join(REPO, "tools/flow/machines"), encoding="ascii") as f:
        return "\nlenovo beside " in f.read()


def real_select():
    """The lines of tools/flow/machines that select the new system."""
    with open(os.path.join(REPO, "tools/flow/machines"), encoding="ascii") as f:
        return "\n".join(re.findall(r"(?m)^lenovo system\S* .+$", f.read()))


def case_whole(r):
    """The step passes: the new system is installed, proved and the default,
    in the time zone of the GNU root, with ext4 on all three volumes."""
    r.build("good")
    r.proved()
    r.typed(root="ext4", data="ext4")
    r.ask("ln -sf ../usr/share/zoneinfo/Asia/Bishkek /etc/localtime; sync")
    r.passes()
    r.on_new("good")
    r.typed(root="ext4")
    zone = r.ask("readlink /etc/localtime")
    if zone != "/etc/zoneinfo/Asia/Bishkek":
        raise Failed("the new system's time zone is " + str(zone))
    r.reboot()
    r.wait_for("the checks passed", lambda: "recordfail: absent" in (
        r.ask("rach2-bootctl status") or ""))
    r.on_new("good")
    if "alice" not in (r.ask("ls /home") or "").split():
        raise Failed("the home is gone")


def case_copy(r):
    """Point 1, the fallback is the default: the copy of the system fails."""
    r.build("good")
    r.proved()
    write(r.work + "/copy", "fail\n")
    r.fails("store paths did not arrive")
    os.remove(r.work + "/copy")


def case_copycut(r):
    """Point 1 again: the machine loses its power during the copy."""
    r.build("good")
    r.proved()
    write(r.work + "/copy", "cut\n")
    r.fails("store paths did not arrive")


def case_damaged(r):
    """A path the machine holds already is not the build's, and its init does
    not run: it is refused and stays, since another system may need it, and -r
    puts a copy in its place and passes."""
    r.build("good")
    r.proved()
    at = r.damage()
    r.fails("do not hash as the build's")
    if r.ask("cat %s/init" % at) != "damaged":
        raise Failed("the damaged path did not stay")
    r.passes("-r")
    r.on_new("good")
    if r.ask("cat %s/init" % at) in (None, "damaged"):
        raise Failed("the damaged path was not replaced")


def case_unverified(r):
    """Nix cannot verify the paths, as with a database that does not answer:
    none is taken for damaged and none is removed, and -r passes once it
    can."""
    r.build("good")
    r.proved()
    r.ask("mkdir -p /data/nix && touch /data/nix/fault; sync")
    r.fails("could not be verified")
    if len((r.ask("ls /data/nix/store") or "").split()) != 2:
        raise Failed("the store lost a path")
    r.ask("rm /data/nix/fault; sync")
    r.passes("-r")
    r.on_new("good")


def case_unmounted(r):
    """The data partition is not mounted: the release stops before it writes
    anything in the directory under it, and master stays where it was."""
    r.build("good")
    r.proved()
    r.ask("umount /data")
    before = r.master()
    status, last = r.release()
    if status != 1 or "/data is no partition of a disk: not mounted" not in last:
        raise Failed("the release ended %d: %s" % (status, last))
    if r.master() != before:
        raise Failed("master moved")
    if r.ask("ls -A /data; echo end") != "end":
        raise Failed("the release wrote under /data")
    r.reboot()
    r.on_gnu()
    r.passes("-r")
    r.on_new("good")


def case_moved(r):
    """Another partition of the disk, the recovery partition with the data
    partition's directories, is mounted on /data in place of the one the
    install chose, during the copy: the release stops before it writes
    there."""
    r.build("good")
    r.proved()
    write(r.work + "/copy", "move\n")
    r.fails("is not the data partition")
    if not r.moved:
        raise Failed("the recovery partition was not mounted on /data")
    said = r.ask("mkdir -p /mnt/p && mount -t vfat -o ro %s /mnt/p && echo mounted && "
                 "ls -A /mnt/p/nixos/stage; umount /mnt/p" % r.moved)
    if said != "mounted":
        raise Failed("the recovery partition holds " + str(said))


def case_room(r):
    """The data partition cannot take the whole install, its root image among
    it: nothing is copied, and -r passes once it can."""
    r.build("good")
    r.proved()
    r.ask("dd if=/dev/zero of=/data/home/fill bs=1M "
          "count=$(($(df -Pk /data | awk 'NR == 2 { print $4 }') / 1024 - 60)); sync")
    r.fails("the data partition can take")
    if r.ask("ls /data/nix/store; echo end") != "end":
        raise Failed("the release copied into a partition without room")
    r.ask("rm /data/home/fill; sync")
    r.passes("-r")
    r.on_new("good")


def case_lacks(r):
    """Point 3, the trial is up and healthy: a service that the release selects
    is not there."""
    r.build("bare")
    r.proved()
    r.fails("lacks what the release selects: made-up.service is inactive")


def case_trial(r):
    """Point 2, the system is staged: its trial boot does not come up."""
    r.build("dead")
    r.proved()
    r.fails("the trial boot: the machine came up on the GNU root")


def case_checks(r):
    """Point 3, the trial is up: its own checks fail."""
    r.build("sick")
    r.proved()
    r.fails(r.sick)


def case_restarts(r):
    """Point 3 again: its checks fail and the system restarts the machine, and
    the release finds the reason in the journal on the root image."""
    r.build("gone")
    r.proved()
    r.fails(r.sick)


def case_native(r):
    """Point 3 again: a native case fails; then -r, with the system mended,
    keeps the steps before and passes."""
    r.build("case")
    r.proved()
    r.fails("failed: " + r.native)
    r.build("good")
    r.passes("-r")
    r.on_new("good")
    for name in os.listdir(r.state):
        if name.startswith("%d-%s" % (MILESTONE, r.sha[:8])) and name.count(".") == 0:
            text = r.read(os.path.join(r.state, name))
            if "\nkept " in text and "\nlenovo done 2026-12-16T00:00:00Z made up\n" in text:
                return
    raise Failed("the second release did not keep the first one's steps")


def case_reboot(r):
    """Point 4, the system is committed: the reboot after it does not come up."""
    r.build("once")
    r.proved()
    r.fails("the reboot after the commit: the machine came up on the GNU root")


def case_stopped(r):
    """A release that is stopped during the trial begins the step anew."""
    r.build("good")
    r.proved()
    status, last = r.release(stop="the trial boot passed its checks")
    if status == 0 or r.master() == r.sha:
        raise Failed("the release was not stopped: " + last)
    r.passes()
    r.on_new("good")


def case_next(r):
    """A later release gives the image a new generation. One that fails, before
    its commit or at the reboot after it, leaves all that was selected as it
    was, and one that passes collects the failed ones and an old generation."""
    if r.beside:
        case_besidenext(r)
        return
    r.build("good")
    r.proved()
    r.passes()
    r.ask("echo kept > /var/mine")
    r.edit()
    r.gnu_again()
    before = r.selection()
    r.build("case")
    r.proved()
    r.fails("failed: " + r.native)
    r.same(before)
    r.build("once")
    r.fails("the reboot after the commit: the machine came up on the GNU root", "-r")
    r.same(before)
    r.ask("ln -s %s /data/nix/var/nix/profiles/system-9-link; sync" % r.path("case"))
    r.build("good2")
    r.passes("-r")
    r.on_new("good2", "good")
    collected(r)


@check.volumes_of("ext4", "ext2")
def case_oldroot(r):
    """Partition 3 is still ext2 beside a data partition and an image of ext4,
    as on a machine installed before the GNU root became ext4: the first
    release, two later ones that fail and one that passes end as `next`'s."""
    r.typed(root="ext2", data="ext4")
    case_next(r)
    r.typed(root="ext4")
    r.gnu_again()
    r.typed(root="ext2", data="ext4")


def collected(r):
    """After the later release of `case_next`: the image and the machine's
    configuration are the first one's, and its system and this one are all that
    the collection left, but for the ones without repairs that these were made
    of, which they keep (nix/repairs)."""
    if r.ask("cat /var/mine") != "kept":
        raise Failed("the image was replaced")
    left = r.ask("for s in /nix/store/*-nixos-system-*; do "
                 "cat /nix/store/*-nixos-system-*/etc/nixos/repaired-from 2> /dev/null | "
                 "grep -qx $s || echo $s; done; "
                 "for l in /nix/var/nix/profiles/system-*-link; do readlink $l; done")
    if sorted((left or "").split()) != sorted([r.path("good"), r.path("good2")] * 2):
        raise Failed("the collection left " + str(left))
    r.rebuilds("good2")


def case_kept(r):
    """The release ends right after the commit, and somebody works on the new
    system: the release started again keeps that image and its files."""
    r.build("good")
    r.proved()
    status, last = r.release(stop="the new system is committed")
    if status == 0 or r.master() == r.sha:
        raise Failed("the release was not stopped: " + last)
    if r.ask("echo kept > /var/mine; sync; cat /proc/cmdline | grep -c rach2.rootimage=") != "1":
        raise Failed("the machine does not run the new system")
    r.passes()
    r.on_new("good")
    if r.ask("cat /var/mine") != "kept":
        raise Failed("the image was replaced")


def case_first(r):
    """The command of `lenovo system-first` runs before the system is copied:
    its failure fails the step, and -r runs it again and passes."""
    r.build("good")
    r.proved()
    write(r.work + "/first", "")
    r.fails("the command of lenovo system-first failed: first: made to fail")
    if r.ask("ls -d /data/nix/store || echo none") != "none":
        raise Failed("the system was copied before the command passed")
    os.remove(r.work + "/first")
    r.passes("-r")
    r.on_new("good")
    if r.ask("cat /data/first") != "first\nfirst":
        raise Failed("the command did not run once for each release")


def case_plain(r):
    """Without the lines that select it, a release has no such step."""
    r.build("good")
    r.proved()
    r.passes()
    said = r.ask("cat /proc/cmdline; bootctl status; ls /data") or ""
    if "bootctl: saved_entry: candidate" not in said or "nixos" in said:
        raise Failed("the release touched the machine: " + said)


def beside_start(r, kind):
    """Build `kind` beside the demo, which gets a time zone that is not this
    computer's."""
    if r.slot() != digest(r.standing):
        raise Failed("the disk's fallback slot does not hold the demo's kernel")
    other = "Asia/Tokyo" if host_zone() != "Asia/Tokyo" else "Europe/Paris"
    r.ask("ln -sf ../usr/share/zoneinfo/%s /etc/localtime; sync" % other)
    r.build(kind)
    r.leave()


def case_beside(r):
    """Beside the demo: the release installs the new system from recovery,
    leaves the GNU root out, says so, and leaves the demo's partition and its
    kernel in the fallback slot as they were."""
    beside_start(r, "good")
    r.passes()
    said = r.ask("cat /etc/rach2/release") or ""
    if "\ngnu left out: " not in said or "\nroot " in said:
        raise Failed("/etc/rach2/release does not say the GNU root was left out: " + said)
    record = [n for n in os.listdir(r.state) if n.startswith("%d-%s" % (MILESTONE, r.sha[:8]))
              and "." not in n]
    if not record or "\nleft out gnu: " not in r.read(os.path.join(r.state, record[0])):
        raise Failed("the record does not say the GNU root was left out")
    for step in ("install", "trial", "accept", "lenovo", "commit", "record"):
        if "\n%s done " % step in r.read(os.path.join(r.state, record[0])):
            raise Failed("the record has the GNU root's step " + step)
    r.stays("good")


def case_besidecase(r):
    """Beside the demo, before the commit: a native case fails on the trial
    boot, and the release leaves the machine in recovery with the demo next."""
    beside_start(r, "case")
    r.beside_fails("failed: " + r.native)


def case_besidelate(r):
    """Beside the demo, after the commit: the reboot lacks a service, and the
    release leaves the machine in recovery with the demo next."""
    beside_start(r, "late")
    r.beside_fails("the reboot after the commit: the system lacks")


def case_besidenext(r):
    """Beside the demo, a later release on the first: one that fails during the
    copy, on the trial boot or at the reboot after the commit leaves the demo
    and all that was selected as they were, and one that passes keeps the
    image and collects the failed ones and an old generation."""
    case_beside(r)
    r.ask("echo kept > /var/mine")
    r.edit()
    r.to_recovery()
    r.selected = r.selection()
    r.build("case")
    r.leave()
    write(r.work + "/copy", "fail\n")
    r.beside_fails("store paths did not arrive")
    os.remove(r.work + "/copy")
    r.leave()
    r.beside_fails("failed: " + r.native, "-r")
    r.build("late")
    r.leave()
    r.beside_fails("the reboot after the commit: the system lacks", "-r")
    r.ask("ln -s %s /data/nix/var/nix/profiles/system-9-link; sync" % r.path("case"))
    r.build("good2")
    r.leave()
    r.passes("-r")
    r.stays("good2", "good")
    collected(r)


def case_besideother(r):
    """Beside the demo: a fallback slot with another kernel than the one that
    lenovo beside names stops the release before it writes anything."""
    beside_start(r, "good")
    master = r.master()
    status, last = r.release()
    if status != 1 or "failed: preflight: the fallback slot holds the kernel " not in last:
        raise Failed("the release ended %d: %s" % (status, last))
    if r.master() != master or "\ntouched " in r.read(r.state + "/record"):
        raise Failed("the release went on")
    r.same_demo()


def real_demo(top, demo):
    """Make TOP/demo, the older system that stands on the machine beside which
    it gets the new one: that of the directory `demo`, or this build's, its
    kernel with a tail that the loader ignores, so that another kernel in its
    slot shows."""
    at = top + "/demo/"
    os.makedirs(at)
    if demo:
        for f in ("kernel", "recovery", "recovery.krffs"):
            shutil.copy(os.path.join(demo, f), at)
        os.symlink(os.path.abspath(os.path.join(demo, "root.ext2")), at + "root.ext2")
        return
    shutil.copy(KERNEL, at + "kernel")
    with open(at + "kernel", "ab") as f:
        f.write(b"\0the demo's kernel\n")
    shutil.copy(BUILD + "/rach2-recovery/kernel", at + "recovery")
    shutil.copy(BUILD + "/images/rach2-recovery-with-key.krffs", at)
    os.rename(at + "rach2-recovery-with-key.krffs", at + "recovery.krffs")
    os.symlink(BUILD + "/images/os-real-gnu.ext2", at + "root.ext2")


def let_in(disk):
    """Have the root on partition 3 of a disk take this tree's key, since an
    older one has the key of the copy that built it."""
    fs = "%s?offset=%d" % (disk, third(disk)[0])
    for request in ("rm /root/.ssh/authorized_keys",
                    "write %s.pub /root/.ssh/authorized_keys" % KEY,
                    "sif /root/.ssh/authorized_keys mode 0100600"):
        run("debugfs", "-w", "-R", request, fs)


def real_base(top, beside, demo):
    """Build the GNU root and the machine's disk with it, or, `beside` the demo,
    with its stand-in, in TOP: the sealed disk's layout, with the menu of a root
    that has a desktop, as a release leaves it, and a data partition after it
    that holds only a home."""
    with open(top + "/machine.log", "w", encoding="utf-8") as log:
        done = subprocess.run(["make", "-j16", "-C", REPO, "ARCH=x86_64", "machine",
                               "GNU_AGENTS=all", "GNU_APPS=all"],
                              stdout=log, stderr=log, check=False)
    if done.returncode != 0:
        raise Failed("make machine failed: " + top + "/machine.log")
    disk = top + "/base.disk"
    kernel, root = KERNEL, BUILD + "/images/os-real-gnu.ext2"
    recovery = (BUILD + "/rach2-recovery/kernel", BUILD + "/images/rach2-recovery-with-key.krffs")
    if beside:
        real_demo(top, demo)
        kernel, root = top + "/demo/kernel", top + "/demo/root.ext2"
        recovery = (top + "/demo/recovery", top + "/demo/recovery.krffs")
    env = dict(os.environ, RACH2_ARCH="x86_64", RACH2_DISK_BOOT_MB="64",
               RACH2_DISK_RECOVERY_MB="64", RACH2_DISK_EXT2_MB="16384",
               RACH2_DISK_EXT2_IMAGE=root,
               RACH2_DISK_DESKTOPS="xfce",
               RACH2_DISK_RECOVERY_KERNEL=recovery[0], RACH2_DISK_RECOVERY_IMAGE=recovery[1])
    run("sh", REPO + "/tools/image/mkdisk_grub.sh", kernel, disk, env=env, cwd=REPO)
    if demo:
        let_in(disk)
    start = os.path.getsize(disk)
    os.makedirs(top + "/data/home/alice")
    os.truncate(disk, start + (REAL_DATA_MIB + 1) * check.MIB)
    run("sfdisk", "-q", "--relocate", "gpt-bak-std", disk)
    run("sfdisk", "-q", "-N", "5", disk, input=b"start=%d, size=%d, type=linux\n"
        % (start // 512, REAL_DATA_MIB * 2048))
    run("mke2fs", "-q", "-F", *check.profile("ext4"), "-L", "Rach2 data",
        "-E", "root_owner=0:0,offset=%d" % start, "-d", top + "/data", disk,
        "%dM" % REAL_DATA_MIB)


def main(args):
    """Run the cases `args` names; returns the exit status."""
    cases = {k[5:]: f for k, f in globals().items() if k.startswith("case_")}
    keep = "--keep" in args
    real = "--real" in args
    patient = "--patient" in args
    beside = real and "--alone" not in args and real_beside()
    demo = None
    if "--demo" in args[:-1]:
        at = args.index("--demo")
        demo = args[at + 1]
        args = args[:at] + args[at + 2:]
    names = [a for a in args if a not in ("--keep", "--real", "--patient", "--alone")]
    if beside:
        # The others start from a GNU root that the release has proved.
        # `besidenext` is what `next` runs.
        cases = {k: f for k, f in cases.items()
                 if k == "next" or k.startswith("beside") and k != "besidenext"}
    elif real:
        # These need a fault, a size, a lack or a root that only the made-up
        # system has.
        for name in ("unverified", "room", "lacks", "oldroot"):
            del cases[name]
    if names == ["--list"]:
        for name, f in cases.items():
            print("%-10s %s" % (name, " ".join(f.__doc__.split())))
        return 0
    if [n for n in names if n not in cases]:
        print("usage: release_check.py [--real [--alone] [--demo DIR]] [--keep] [--patient] "
              "[--list | CASE ...]", file=sys.stderr)
        return 2
    if demo and not beside:
        print("check: --demo is for the real cases beside the demo", file=sys.stderr)
        return 2
    needs = [check.BASE_DISK, check.NIX_INIT, check.BUSYBOX, check.BOOTCTL, check.E2FSCK,
             DROPBEAR, KERNEL, KEY] + ([] if real else [check.METAL_ROOT + "ext4"])
    if [n for n in names or cases if n.startswith("beside")] and not real:
        needs += [os.path.join(BUILD, f) for f in (
            "rach2-recovery/kernel", "images/rach2-recovery-with-key.krffs")]
    for f in needs:
        if not os.path.exists(f):
            print("check: %s: not built" % f, file=sys.stderr)
            return 2
    status = 0
    top = None
    if real:
        top = tempfile.mkdtemp(prefix="rach2-release-real.", dir=os.environ.get("TMPDIR"))
        begun = time.monotonic()
        try:
            real_base(top, beside, demo)
        except Failed as e:
            print("check: the machine's disk: %s" % e, file=sys.stderr)
            return 1
        print("check: the machine's disk: %d s" % (time.monotonic() - begun), flush=True)
    for name in names or cases:
        work = tempfile.mkdtemp(prefix="rach2-release.", dir=os.environ.get("TMPDIR"))
        why = r = None
        begun = time.monotonic()
        try:
            select = real_select() if real else SELECT
            select = "" if name == "plain" else select
            select += "\nlenovo system-first sh first.sh" if name == "first" else ""
            if beside or name.startswith("beside"):
                # nixstage.sh reads the slot by its kernel's ELF header, so
                # without the tail of a stand-in of this build.
                select += "\nlenovo beside " + (
                    "0" * 64 if name == "besideother" else digest(demo + "/kernel" if demo else KERNEL))
            kinds = getattr(cases[name], "kinds", ("ext4", "ext4"))[:2]
            r = RealRelease(work, patient, select, top) if real else Release(
                work, patient, select, kinds)
            cases[name](r)
        except Failed as e:
            why = str(e)
        except Exception:
            why = "an error of this program"
            print("check: %s: %s (%s)" % (name, why, work), flush=True)
            raise
        finally:
            if r:
                r.m.cut()
            if not why and not keep:
                shutil.rmtree(work)
        took = time.monotonic() - begun
        if why:
            status = 1
            print("check: %s: fail: %s (%s)" % (name, why, work), flush=True)
        else:
            print("check: %s: pass, %d s" % (name, took), flush=True)
    if top and not keep and status == 0:
        shutil.rmtree(top)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

#!/bin/sh
#
# prepare.sh: make a machine with the NixOS system ready for the user test,
# as "Before the hour" in the test's plan under dev-log/ asks.
#
# Usage: prepare.sh [-t TREE] [-p FILE] qemu|lenovo COMMAND [ARG...]
#
# It runs on the tester's side, and reaches the machine by COMMAND, which runs
# the text of one more argument in a shell of root's there, with its standard
# input, as ssh does:
#
#     prepare.sh qemu sh nix/reference/run.sh ssh
#     prepare.sh lenovo ssh -i KEY root@LENOVO
#
# For the half named first it does these, and starts none of the programs:
#
#   * adds the half's programs, the account `second` and Docker, which are in
#     machine/qemu.nix and machine/lenovo.nix, to the configuration and
#     switches to it, unless the running system was built with them, as the
#     Lenovo's trial root is;
#   * gives `desktop`, `second` and `test` a password each, and `second`
#     another for the remote desktop, whose certificate it makes;
#   * makes the test's files with make.sh and puts them into the homes;
#   * lets `desktop` reach `second` over SSH with a key;
#   * installs the tools of `desktop`'s own profile;
#   * fetches what the scenarios would download: the catalogues, the systems
#     of U3 and U4, BusyBox's image and, for QEMU, Prism's AppImage;
#   * prints what heads the round and what is left to do by hand, and in QEMU
#     restarts the machine, so that the hour begins at its login window; on
#     the Lenovo it arms the trial root once more for the restart that the
#     tester makes by hand.
#
# The passwords are made by the first run and kept for the next ones in
# build/flow/user-test/passwords, or the FILE that -p names, a line `NAME
# PASSWORD` each, `second-rdp` the remote desktop's. They are shown nowhere. A
# stopped run is repeated whole.
#
# A system built with the half's programs has the half's name in
# /etc/user-test, and the script switches nothing and builds no system of U3
# and U4 there. The Lenovo's trial root is such a system: the row user-test of
# tests/system/lenovo-visit/build.sh builds it, since a trial root boots once,
# from a word of its boot line, and a switch's boot loader can arm no
# generation of it. Its restart is that boot again, which the script arms
# with rach2-bootctl, so the machine starts the trial root once more and the
# installed system after that.
#
# Any other machine needs /etc/nixos/configuration.nix with an `imports = [`
# list, which nixos-rebuild builds with no option. The script adds one line
# to the list, ./user-test.nix, a file of its own. The modules come from a
# copy of this tree's, /root/user-test/tree. -t names the tree on the machine
# that its configuration is made from, when that already imports one of
# them: a module read from two places is defined twice. On a machine that a
# release installed it is the directory that the link /etc/nixos/rach2 leads
# to. /root/user-test/system has the changes that U3 and U4 make.
#
# The tester's side needs git and an ffmpeg with libx264, or Nix to get them.
# The exit status is 0 when all was done, 1 when a step failed and 2 for a
# wrong usage.
#
set -eu

usage()
{
    echo "usage: prepare.sh [-t TREE] [-p FILE] qemu|lenovo COMMAND [ARG...]" >&2
    exit 2
}

# fail TEXT: say why the run ends, and end it.
fail()
{
    echo "user-test: $*" >&2
    exit 1
}

# say TEXT: name the step that begins.
say()
{
    echo "user-test: $*"
}

tree=
secrets=
while getopts p:t: opt; do
    case $opt in
        p) secrets=$OPTARG ;;
        t) tree=$OPTARG ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ $# -ge 2 ] || usage
half=$1
shift
case $half in
    qemu) tools="git gcc gnumake sshfs" ;;
    lenovo) tools="sshfs" ;;
    *) usage ;;
esac

here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)

remote=
for word; do
    remote="$remote '$(printf '%s' "$word" | sed "s/'/'\\\\''/g")'"
done

# with TEXT: run TEXT on the machine as root, with this standard input.
with()
{
    eval "$remote \"\$1\""
}

# on TEXT: the same with no input.
on()
{
    with "$1" < /dev/null
}

# as NAME TEXT: run TEXT on the machine in a login shell of NAME's.
as()
{
    on "runuser -l $1 -c '$2'"
}

# fetch COMMAND [ARG...]: run a COMMAND that downloads, three times at most,
# since a server may close a connection before the end.
fetch()
{
    "$@" && return
    echo "user-test: fetch: failed, once more" >&2
    "$@" && return
    echo "user-test: fetch: failed, a last time" >&2
    "$@"
}

scratch=${TMPDIR:-$top/build/tmp}
mkdir -p "$scratch"
work=$(mktemp -d "$scratch/user-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' HUP INT TERM

say "machine: look"
on 'test -e /run/current-system/nixos-version' || fail "no NixOS system answers to: $*"
built=$(on 'cat /etc/user-test 2> /dev/null' || :)
trial=
! on 'grep -qw rach2.slot=trialroot /proc/cmdline' || trial=1
if [ "$built" != "$half" ]; then
    [ -z "$trial" ] ||
        fail "a trial root cannot switch: boot one built with the $half half's programs, as tests/system/lenovo-visit/build.sh's row user-test is"
    on 'test -f /etc/nixos/configuration.nix' ||
        fail "the machine has no /etc/nixos/configuration.nix to add the programs to"
fi

say "files: make"
if command -v git > /dev/null && command -v ffmpeg > /dev/null; then
    sh "$here/make.sh" "$work/files"
else
    nix --extra-experimental-features 'nix-command flakes' shell \
        nixpkgs#git nixpkgs#ffmpeg-headless -c sh "$here/make.sh" "$work/files"
fi

# A Mac's tar would add its own files beside these.
COPYFILE_DISABLE=1
export COPYFILE_DISABLE

# configure [FILE]: make ./user-test.nix import the half's programs, and the
# change of the system in FILE.
configure()
{
    with 'cat > /etc/nixos/user-test.nix' << EOF
# The user test's programs. Written by tests/fixtures/user-test/prepare.sh.
{
  imports = [
    $fixtures/machine/$half.nix${1:+
    $1}
  ];
}
EOF
}

if [ "$built" = "$half" ]; then
    say "programs: the running system was built with them"
else
    say "programs: add to the configuration and switch"
    if [ -z "$tree" ]; then
        tree=/root/user-test/tree
        tar -C "$top" -cf - nix/apps nix/python nix/containers nix/memory nix/system/lenovo.nix \
            man/man1 man/man8/rach2-containers.8 tests/fixtures/user-test |
            with "rm -rf $tree && mkdir -p $tree && tar -C $tree --no-same-owner -xf -"
    fi
    fixtures=$tree/tests/fixtures/user-test
    on "test -f $fixtures/machine/$half.nix" || fail "$fixtures/machine/$half.nix is not on the machine"
    on "mkdir -p /root/user-test && ln -sfn $fixtures/system /root/user-test/system"
    configure
    on "cd /etc/nixos && { grep -q '/user-test\\.nix' configuration.nix ||
        sed -i 's|imports *= *\\[|&\\n    ./user-test.nix|' configuration.nix; }
        grep -q '/user-test\\.nix' configuration.nix" ||
        fail "no imports = [ in /etc/nixos/configuration.nix; add ./user-test.nix to its imports"
    on 'nixos-rebuild switch'
fi

say "accounts: give passwords"
secrets=${secrets:-$top/build/flow/user-test/passwords}
if [ ! -f "$secrets" ]; then
    mkdir -p "$(dirname "$secrets")"
    (
        umask 077
        for name in desktop second test second-rdp; do
            # No letter or digit that is easily taken for another.
            echo "$name $(LC_ALL=C tr -dc 'a-hjkmnp-z2-9' < /dev/urandom | head -c 12)"
        done > "$work/passwords"
        mv "$work/passwords" "$secrets"
    )
fi
awk '$1 != "second-rdp" { print $1 ":" $2 }' "$secrets" | with chpasswd
# U4's system reads the hashes, since its configuration sets the passwords.
# shellcheck disable=SC2016 # the machine's shell expands it
on 'umask 077
    mkdir -p /root/user-test || exit 1
    for u in desktop second test; do
        getent shadow $u | cut -d: -f2 > /root/user-test/$u
    done'
on 'umask 077
    mkdir -p /var/lib/rdp && cd /var/lib/rdp || exit 1
    test -s cert.pem && test -s key.pem ||
        openssl req -x509 -newkey rsa:2048 -nodes -days 90 -subj /CN=rach2-user-test \
            -keyout key.pem -out cert.pem 2> /dev/null'
awk '$1 == "second-rdp" { print $2 }' "$secrets" | with 'rdp-cred add -s second'
on 'systemctl restart rdpd && systemctl is-active --quiet rdpd' || fail "rdpd does not run"

say "files: put into the homes"
tar -C "$work/files" -cf - . |
    with "runuser -l desktop -c 'rm -rf user-test && mkdir user-test && tar -C user-test -xf -'"
tar -C "$work/files" -cf - container |
    with "runuser -l test -c 'rm -rf container && tar -xf -'"
tar -C "$work/files" -cf - clip.mp4 | with "runuser -l second -c 'tar -xf -'"

say "accounts: let desktop reach second over SSH"
as desktop 'mkdir -p -m 700 .ssh
    test -f .ssh/id_ed25519 || ssh-keygen -q -t ed25519 -N "" -C user-test -f .ssh/id_ed25519'
as desktop 'cat .ssh/id_ed25519.pub' > "$work/key"
with "runuser -l second -c 'umask 077; mkdir -p .ssh; read -r key
    grep -qsxF \"\$key\" .ssh/authorized_keys || echo \"\$key\" >> .ssh/authorized_keys'" < "$work/key"

say "programs: install the user's own tools"
packages=
for tool in $tools; do
    packages="$packages nixpkgs#$tool"
done
fetch as desktop "nix profile add$packages"

say "fetch: the catalogues"
old=github:NixOS/nixpkgs/ac62194c3917d5f474c1a844b6fd6da2db95077d
fetch as desktop "nix flake prefetch $old && nix flake prefetch nixpkgs"
# Each account keeps its own, so `second` gets a copy of what was unpacked.
on "runuser -l desktop -c 'tar -C .cache -cf - nix' |
    runuser -l second -c 'mkdir -p .cache && tar -C .cache -xf -'"

# Each is built with the half's programs and not switched to. The links keep
# them from a collection of garbage, which U2 runs before U3. A system built
# with the programs has no configuration to make them from, and is the
# Lenovo's, which has no U3 and U4.
if [ "$built" != "$half" ]; then
    say "fetch: the systems of U3 and U4"
    systems="mines broken"
    if on 'command -v rach2-generation > /dev/null'; then
        systems="$systems memory"
    else
        echo "user-test: not Rach2's system: no root in memory is built"
    fi
    on 'mkdir -p /root/user-test/built'
    for system in $systems; do
        configure "/root/user-test/system/$system.nix"
        on "mkdir -p /root/user-test/built/$system && cd /root/user-test/built/$system && nixos-rebuild build" || {
            configure
            fail "the system with system/$system.nix does not build"
        }
    done
    configure
fi

say "fetch: BusyBox's image"
fetch on 'docker pull -q busybox:1.37'

if [ "$half" = qemu ]; then
    say "fetch: Prism's AppImage"
    image=PrismLauncher-Linux-x86_64.AppImage
    fetch as desktop "cd user-test && curl -fsSLO https://github.com/PrismLauncher/PrismLauncher/releases/download/12.0.0/$image &&
        echo 272c0a3278a8035dd3fcee9dc124783cc27d4c8b9f820684704034b0786b6863  $image | sha256sum -c -"
fi

say "ready: for the head of the round"
echo "tree: $(git -C "$top" rev-parse HEAD 2> /dev/null || echo unknown)"
on 'uname -srv; readlink -f /run/current-system; df -h / /nix /home; free -m'

if [ -n "$trial" ]; then
    # A block that `bootctl rootimage` staged is the entry trialroot, and is
    # armed again only when it names this root; the block of the Lenovo
    # visit's arm.sh is run by the candidate's trial.
    say "restart: arm the trial root again"
    # shellcheck disable=SC2016 # the machine's shell expands it
    on 'image=$(tr " " "\n" < /proc/cmdline | sed -n "s/^rach2\.rootimage=//p" | head -n 1)
        if rach2-bootctl status | grep -qxF "bootctl: trial root: $image"; then
            rach2-bootctl trial trialroot
        else
            rach2-bootctl trial candidate
        fi' || fail "the trial root could not be armed for the restart"
fi
if [ "$half" = lenovo ]; then
    say "left to do by hand:"
    echo "  * start Prism, launch a demo of the version it offers once, and delete the instance"
    echo "  * log everybody out and restart with systemctl reboot, which starts this system once more${trial:+, as armed}"
else
    say "restart: the hour begins at the login window"
    # ssh may be cut off before it can say that the restart was asked for.
    on 'systemctl reboot' || :
fi

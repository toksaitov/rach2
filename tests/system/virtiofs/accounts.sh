#!/bin/sh
#
# accounts.sh: two guests of two accounts of the host on one store and one
# tree, on x86-64, run by hand, since it needs root.
#
# Usage: accounts.sh UID_A UID_B
#
# Guest a, its two virtiofsd and its roots of Nix's collector run under the
# host's user and group UID_A, and guest b's under UID_B, which need no login
# and no name: root starts each by setpriv(1) with no other group and no
# capability. Process 1 of each guest is store.c. Both guests run at once. Each
# runs a program of Nix from the host's store through a read-only share of its
# account's own, as in the store case, and is refused every write to it. Then
# each mounts a writable share of one tree, in which each account has a
# directory of mode 0700 and a file of mode 0600; it reads and changes its own
# account's and is refused the other's, as `apart` of store.c lists. Last, the
# script finds each account's files as that account left them and the files the
# guests made that account's, and that neither account can reach the socket of
# the other's virtiofsd.
#
# The accounts need not reach the tree of this repository, which may lie in a
# home closed to them: the script shows it to them on /mnt in a mount namespace
# of its own, which ends with it. UIDs of a range /etc/subuid gives the caller
# are free of other use. It needs `make ARCH=x86_64 rach2
# build/x86_64/images/virtiofs-store-test.krffs`, Nix, unshare(1), setpriv(1),
# runuser(1), python3 and qemu-system-x86_64. The last line is `virtiofs:
# accounts: pass`, or `virtiofs: accounts: fail: DETAIL` after the whole
# console of each guest.

set -eu

# fail DETAIL: the verdict of a failed run, after the whole console of each
# guest it started, since a guest's last lines seldom say what failed.
fail()
{
    for out in "${work:-/nonexistent}"/*.out; do
        [ -f "$out" ] || continue
        echo "virtiofs: accounts: the console of guest $(basename "$out" .out):"
        tr -d '\r' < "$out" | sed 's/^/    /'
    done
    echo "virtiofs: accounts: fail: $*"
    exit 1
}

if [ $# -ne 2 ] || [ "$1" = "$2" ]; then
    echo "usage: accounts.sh UID_A UID_B" >&2
    exit 2
fi
for uid in "$@"; do
    case $uid in
        '' | 0* | *[!0-9]*) echo "accounts: no user id of an account: $uid" >&2; exit 2 ;;
    esac
done
[ "$(id -u)" -eq 0 ] || fail "only root can start a guest of another account"
if [ -z "${ACCOUNTS_REPO:-}" ]; then
    ACCOUNTS_REPO=$(cd "$(dirname "$0")/../../.." && pwd)
    export ACCOUNTS_REPO
    exec unshare --mount --propagation private sh "$ACCOUNTS_REPO/tests/system/virtiofs/accounts.sh" "$@"
fi
mount --bind "$ACCOUNTS_REPO" /mnt
repo=/mnt
cd "$repo"
uid_a=$1
uid_b=$2
share=$repo/tools/etude/virtiofs/share.sh
kernel=$repo/build/x86_64/rach2/kernel
image=$repo/build/x86_64/images/virtiofs-store-test.krffs
for f in "$kernel" "$image"; do
    [ -f "$f" ] || fail "$f is not built"
done

work=
# as NAME COMMAND...: become the account of guest NAME and run COMMAND in its
# home. It replaces the shell that calls it.
as()
{
    eval "uid=\$uid_$1"
    home=$work/$1
    shift
    cd "$home"
    HOME=$home TMPDIR=$home exec setpriv --reuid "$uid" --regid "$uid" --clear-groups \
        --inh-caps=-all --no-new-privs "$@"
}

# finish: stop the guests and shares this run started, and remove its scratch.
finish()
{
    [ -n "$work" ] || return 0
    stopped=0
    for name in a b; do
        [ ! -f "$work/$name.qemu" ] || kill "$(cat "$work/$name.qemu")" 2> /dev/null || :
        for state in store tree; do
            [ ! -d "$work/$name/$state" ] || (as "$name" sh "$share" stop "$state") || stopped=1
        done
    done
    [ "$stopped" -eq 0 ] || fail "keeping share state in $work"
    rm -rf "$work"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "$repo/build/tmp/rach2-accounts.XXXXXX")
chmod 0755 "$work"

# The programs come from the store by the account that owns the repository.
owner=$(stat -c %U "$repo")
mkdir "$work/programs"
chown "$owner" "$work/programs"
for name in hello virtiofsd; do
    runuser -u "$owner" -- nix-build "$repo/tools/etude/virtiofs" -A "$name" \
        -o "$work/programs/$name" > /dev/null || fail "$name did not build"
done
hello=$(readlink -f "$work/programs/hello")
RACH2_VIRTIOFSD=$(readlink -f "$work/programs/virtiofsd")/bin/virtiofsd
export RACH2_VIRTIOFSD
count=$(nix-store -qR "$hello" | wc -l)

# The tree, whose top is root's: a directory and a file of each account's alone.
mkdir "$work/shared"
for name in a b; do
    eval "uid=\$uid_$name"
    mkdir "$work/$name" "$work/shared/$name"
    printf '%s\n' "$name" > "$work/shared/$name/secret"
    printf '%s\n' "$name" > "$work/shared/$name.private"
    chmod 0700 "$work/$name" "$work/shared/$name"
    chmod 0600 "$work/shared/$name.private"
    chown -R "$uid:$uid" "$work/$name" "$work/shared/$name" "$work/shared/$name.private"
done

# guest NAME OTHER FD: start the shares and the guest of account NAME, whose
# console's input is the descriptor FD.
guest()
{
    (as "$1" sh "$share" start store -s "$hello") || fail "the store's share of $1 did not start"
    (as "$1" sh "$share" start tree -w "$work/shared") || fail "the tree's share of $1 did not start"
    mkfifo "$work/$1.in"
    : > "$work/$1.out"
    # shellcheck disable=SC2046
    (as "$1" qemu-system-x86_64 -cpu max -m 256 -smp 2 -display none -serial stdio -monitor none \
        -no-reboot -nic none -kernel "$kernel" -initrd "$image" \
        -append "console=ttyS0 panic=-1 store.role=$1 store.other=$2 store.from=share store.program=$hello/bin/hello store.paths=$count" \
        -object memory-backend-memfd,id=mem,size=256M,share=on -machine memory-backend=mem \
        $(sh "$share" qemu store store) $(sh "$share" qemu tree tree)) \
        < "$work/$1.in" > "$work/$1.out" 2>&1 &
    echo $! > "$work/$1.qemu"
    eval "exec $3> \"\$work/\$1.in\""
}

# expect NAME TEXT: wait until guest NAME says TEXT; fail when it says
# STORE FAIL or its QEMU ends first. The console is read once more after QEMU
# has ended, since the guest may have said either, and powered off, between
# the loop's reads and its look at QEMU.
expect()
{
    gone=
    while ! grep -q "^$2" "$work/$1.out"; do
        ! grep -q '^STORE FAIL' "$work/$1.out" ||
            fail "$(grep '^STORE FAIL' "$work/$1.out" | head -n 1)"
        [ -z "$gone" ] || fail "guest $1 ended before $2"
        kill -0 "$(cat "$work/$1.qemu")" 2> /dev/null || gone=1
        [ -n "$gone" ] || sleep 0.1
    done
}

guest a b 4
guest b a 5
expect a "STORE READY a"
expect b "STORE READY b"
for name in a b; do
    eval "uid=\$uid_$name"
    for pid in "$work/$name.qemu" "$work/$name/store/pid" "$work/$name/tree/pid"; do
        read -r process _ < "$pid"
        [ "$(stat -c %u "/proc/$process")" = "$uid" ] || fail "${pid#"$work/"} is not $uid's"
    done
done
echo "virtiofs: accounts: guests of users $uid_a and $uid_b run $hello/bin/hello from one store"

# reach NAME OTHER: connect to the socket of OTHER's virtiofsd as NAME, whose
# own the same program finds.
reach()
{
    (as "$1" python3 -I -c '
import os, socket, sys
os.stat("store/socket")
try:
    socket.socket(socket.AF_UNIX).connect(sys.argv[1])
except PermissionError:
    sys.exit(0)
sys.exit(1)
' "../$2/store/socket") || fail "$1 reaches the socket of $2"
}
reach a b
reach b a

printf 'a\n' >&4
printf 'a\n' >&5
expect a "STORE APART a"
expect b "STORE APART b"
for name in a b; do
    eval "uid=\$uid_$name"
    tree=$work/shared/$name
    for f in "$tree/secret" "$tree/made" "$tree.private"; do
        [ "$(cat "$f")" = "$name" ] && [ "$(stat -c %u "$f")" = "$uid" ] ||
            fail "${f#"$work/"} is not as its account left it"
    done
    [ "$(find "$tree" -mindepth 1 | wc -l)" -eq 2 ] || fail "$name's directory has other names"
    [ "$(stat -c '%a %u' "$tree")" = "700 $uid" ] || fail "$name's directory changed"
    [ "$(stat -c %a "$tree.private")" = 600 ] || fail "$name's private file changed"
done
echo "virtiofs: accounts: each changes its own files in one tree and is refused the other's"

printf 'q\n' >&4
printf 'q\n' >&5
expect a "STORE OK a"
expect b "STORE OK b"
echo "virtiofs: accounts: pass"

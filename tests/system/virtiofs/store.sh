#!/bin/sh
#
# store.sh: the store case of the virtiofs suite, on x86-64. Two guests run
# a dynamic program of Nix from one store that the host shares with each
# through a virtiofsd of its own, as tools/etude/virtiofs/share.sh serves
# it; process 1 of each is store.c. The case checks that each runs and maps
# the program, is refused every write to the store and keeps its own changes;
# that the host's collector deletes other paths while both run and none that
# a guest holds; that the other guest goes on when one's daemon dies and that
# guest starts again on a new one; and that the store's paths are free once
# the last guest has gone. A third guest runs the same program from a copy of
# the closure on its own disk, which nix/guest-store/mkstore.sh writes, and
# the case says what the share saves against it in blocks and boot time.
#
# Usage: store.sh. It needs, first, `make ARCH=x86_64 rach2
# build/x86_64/images/virtiofs-store-test.krffs`, and Nix, unshare(1), mke2fs
# and qemu-system-x86_64. The last line is `virtiofs: store: pass`, or
# `virtiofs: store: fail: DETAIL` after the whole console of each guest.

set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
share=$repo/tools/etude/virtiofs/share.sh
kernel=$repo/build/x86_64/rach2/kernel
image=$repo/build/x86_64/images/virtiofs-store-test.krffs

work=
mark=
# finish: stop every guest and share this run started, and let go of what it
# added to the store.
finish()
{
    [ -n "$work" ] || return 0
    for pid in "$work"/*.qemu; do
        [ -f "$pid" ] || continue
        kill "$(cat "$pid")" 2> /dev/null || :
        wait "$(cat "$pid")" 2> /dev/null || :
    done
    stopped=0
    for state in "$work"/share-*; do
        [ ! -d "$state" ] || sh "$share" stop "$state" || stopped=1
    done
    [ "$stopped" -eq 0 ] || fail "keeping share state in $work"
    [ -z "$mark" ] || nix-store --delete "$mark" > /dev/null 2>&1 || :
    chmod -R u+w "$work" 2> /dev/null || :
    rm -rf "$work"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# fail DETAIL: the verdict of a failed case, after the whole console of each
# guest this run started, since a guest's last lines seldom say what failed.
fail()
{
    for out in "${work:-/nonexistent}"/*.out; do
        [ -f "$out" ] || continue
        echo "virtiofs: store: the console of guest $(basename "$out" .out):"
        tr -d '\r' < "$out" | sed 's/^/    /'
    done
    echo "virtiofs: store: fail: $*"
    exit 1
}

for f in "$kernel" "$image"; do
    [ -f "$f" ] || fail "$f is not built"
done
mkdir -p "$repo/build/tmp"
work=$(mktemp -d "${TMPDIR:-$repo/build/tmp}/rach2-store.XXXXXX")
hello=$(nix-build "$repo/tools/etude/virtiofs" -A hello -o "$work/hello") || fail "hello did not build"
# A path of this run's alone, which no root holds but the guests' shares.
mkdir "$work/mark"
printf '%s\n' "$work" > "$work/mark/run"
mark=$(nix-store --add "$work/mark") || fail "the mark was not added"

# now: the time in milliseconds.
now()
{
    echo $(($(date +%s%N) / 1000000))
}

# boot NAME FD FROM PATHS ARGS...: start guest NAME, whose console's input is
# the descriptor FD, with its store of PATHS paths from FROM (share or disk)
# and the further QEMU arguments ARGS. QEMU starts in the work directory,
# from which ARGS name a share, so that its socket's path stays short.
boot()
{
    name=$1 fd=$2 from=$3 paths=$4
    shift 4
    rm -f "$work/$name.in" "$work/$name.out"
    mkfifo "$work/$name.in"
    : > "$work/$name.out"
    now > "$work/$name.start"
    (cd "$work" && exec qemu-system-x86_64 -cpu max -m 256 -smp 2 -display none -serial stdio \
        -monitor none -no-reboot -nic none -kernel "$kernel" -initrd "$image" \
        -append "console=ttyS0 panic=-1 store.role=$name store.from=$from store.program=$hello/bin/hello store.paths=$paths" \
        "$@") < "$work/$name.in" > "$work/$name.out" 2>&1 &
    echo $! > "$work/$name.qemu"
    eval "exec $fd> \"\$work/\$name.in\""
}

# expect NAME TEXT: wait until guest NAME says TEXT; fail when it says
# STORE FAIL or its QEMU ends first. The console is read once more after QEMU
# has ended, since the guest may have said either, and powered off, between
# the loop's reads and its look at QEMU.
expect()
{
    gone=
    while ! grep -q "^$2" "$work/$1.out"; do
        if grep -q '^STORE FAIL' "$work/$1.out"; then
            fail "$(grep '^STORE FAIL' "$work/$1.out" | head -n 1)"
        fi
        [ -z "$gone" ] || fail "guest $1 ended before $2"
        kill -0 "$(cat "$work/$1.qemu")" 2> /dev/null || gone=1
        [ -n "$gone" ] || sleep 0.1
    done
}

# ended NAME FD: wait for guest NAME's QEMU to end, and close its console.
ended()
{
    pid=$(cat "$work/$1.qemu")
    while kill -0 "$pid" 2> /dev/null; do
        sleep 0.1
    done
    rm -f "$work/$1.qemu"
    eval "exec $2>&-"
}

# held: whether the collector refuses to delete the mark.
held()
{
    ! nix-store --delete "$mark" > "$work/delete.log" 2>&1 && [ -d "$mark" ]
}

# guest NAME FD: boot guest NAME on a share of its own, and wait until it has
# run the program.
guest()
{
    sh "$share" start "$work/share-$1" -s "$hello" "$mark" || fail "share $1 did not start"
    # shellcheck disable=SC2046
    boot "$1" "$2" share $(($(nix-store -qR "$hello" | wc -l) + 1)) -object memory-backend-memfd,id=mem,size=256M,share=on \
        -machine memory-backend=mem $(sh "$share" qemu "share-$1" store)
    expect "$1" "STORE READY $1"
    echo $(($(now) - $(cat "$work/$1.start"))) > "$work/$1.ms"
}

guest a 4
guest b 5
echo "virtiofs: store: two guests run $hello/bin/hello from one store"
held || fail "the collector deleted a path that two guests hold"
mkdir "$work/spare"
printf 'spare %s\n' "$work" > "$work/spare/run"
spare=$(nix-store --add "$work/spare") || fail "the spare was not added"
nix-store --delete "$spare" > "$work/delete.log" 2>&1 && [ ! -e "$spare" ] ||
    fail "the collector did not delete a free path while the guests ran"
echo "virtiofs: store: the collector deletes a free path and keeps the guests'"

# Guest a's daemon dies; guest b goes on, and a starts again on a new one.
python3 -I "$repo/tools/etude/virtiofs/daemon.py" terminate "$work/share-a" SIGTERM
printf 'r\n' >&5
expect b "STORE RAN b"
printf 'g\n' >&4
expect a "STORE GONE a"
ended a 4
sh "$share" stop "$work/share-a"
rm -rf "$work/share-a"
held || fail "the collector deleted a path that guest b holds"
guest a 4
echo "virtiofs: store: guest b went on when a's daemon died, and a started again"
share_kib=$(du -sk "$work/share-b" | cut -f1)
printf 'q\n' >&4
expect a "STORE OK a"
ended a 4
printf 'q\n' >&5
expect b "STORE OK b"
ended b 5
for g in a b; do
    sh "$share" stop "$work/share-$g"
    rm -rf "$work/share-$g"
done
nix-store --delete "$mark" > "$work/delete.log" 2>&1 && [ ! -e "$mark" ] ||
    fail "the mark is held after the last guest: $(tail -n 1 "$work/delete.log")"
mark=
# shellcheck disable=SC2046
nix-store --verify-path $(nix-store -qR "$hello") || fail "the shared paths changed"
echo "virtiofs: store: the store is free after the last guest, and unchanged"

# The same program from a copy of the closure on the guest's own disk.
sh "$repo/nix/guest-store/mkstore.sh" "$work/copy.ext2" "$hello" > "$work/copy.log" 2>&1 ||
    fail "the copy was not written: $(tail -n 1 "$work/copy.log")"
boot copy 6 disk "$(nix-store -qR "$hello" | wc -l)" -drive "file=$work/copy.ext2,format=raw,if=virtio,readonly=on"
expect copy "STORE READY copy"
echo $(($(now) - $(cat "$work/copy.start"))) > "$work/copy.ms"
printf 'q\n' >&6
expect copy "STORE OK copy"
ended copy 6

copy_kib=$(du -k "$work/copy.ext2" | cut -f1)
# shellcheck disable=SC2046
closure_kib=$(du -skL $(nix-store -qR "$hello") | awk '{ n += $1 } END { print n }')
echo "virtiofs: store: measured: the closure is $closure_kib KiB; a guest's copy of it takes $copy_kib KiB of the host's disk, a guest's share $share_kib KiB"
echo "virtiofs: store: measured: from QEMU's start to the program's run, $(cat "$work/a.ms") ms (a, started again) and $(cat "$work/b.ms") ms (b) on the share, $(cat "$work/copy.ms") ms on the copy"
echo "virtiofs: store: pass"

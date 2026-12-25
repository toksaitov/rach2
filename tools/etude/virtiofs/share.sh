#!/bin/sh
#
# share.sh: give one QEMU guest a virtiofs share through virtiofsd, of a
# directory or of the closure of store paths.
#
# Usage: share.sh start STATE DIR
#        share.sh start STATE -w DIR
#        share.sh start STATE -s PATH...
#        share.sh qemu STATE TAG
#        share.sh stop STATE
#
# `start` serves DIR read-only, with -w DIR writable, or with -s exactly the
# closure of the store paths PATH, which the guest mounts as its /nix/store,
# on the socket STATE/socket, and returns once virtiofsd listens; STATE is a
# new directory of the caller's, which keeps the share's state until `stop`.
# For store paths it first holds a root of Nix's collector for each PATH in
# STATE/roots, so that the host collects none of the closure while the guest
# may read it, and ends when the collector does not see one, as Nix's daemon
# does not when STATE is on a file system mounted after the daemon started;
# it then builds the export in a mount namespace of its own: a
# tmpfs with a read-only bind of each path of the closure and nothing else,
# so that the guest reaches no other path, no profile, no key, no database
# and no daemon socket. Files the host's root owns show as the guest's
# root's. `qemu` prints the arguments that give the guest the device with the
# tag TAG and the QEMU ID fs-TAG, by which QMP's device_del takes it out; the
# guest's memory must be shared, as `-object memory-backend-memfd,share=on`
# and `-machine memory-backend=` give it. They name the socket as
# STATE/socket, with STATE as the caller wrote it: a socket's path has less
# than 108 bytes, so a caller whose STATE lies deep starts QEMU in a
# directory near it and names STATE from there. `stop` ends virtiofsd and
# lets the roots go; the paths are collectable again once no other share or
# root holds them.
#
# The guest cannot write but to a share of -w: virtiofsd refuses every change
# (--readonly), and for store paths the binds are read-only and the files are
# not virtiofsd's. A share of -w is for a disposable tree of a test's own,
# which the guest changes as far as virtiofsd's account may; a store is never
# served writable. It needs Nix, whose virtiofsd it builds from the pin, and
# for store paths unshare(1) with user namespaces. RACH2_VIRTIOFSD names
# another virtiofsd. RACH2_VIRTIOFSD_LOG is the level of virtiofsd's log,
# STATE/virtiofsd.log, warn by default; debug names each request a guest
# sends to a share of a directory. The exit status is 0 when the command did
# its work, 1 when it failed and 2 for a wrong usage.

set -eu

here=$(cd "$(dirname "$0")" && pwd)

# fail TEXT: say why the command ends, and end it.
fail()
{
    echo "share: $*" >&2
    exit 1
}

usage()
{
    echo "usage: share.sh start STATE [-w] DIR | start STATE -s PATH... | qemu STATE TAG | stop STATE" >&2
    exit 2
}

# virtiofsd STATE: the path of virtiofsd, built from the pin and held by a
# root in STATE.
virtiofsd()
{
    if [ -n "${RACH2_VIRTIOFSD:-}" ]; then
        echo "$RACH2_VIRTIOFSD"
        return
    fi
    nix-build "$here" -A virtiofsd -o "$1/virtiofsd" > /dev/null || fail "virtiofsd did not build"
    echo "$1/virtiofsd/bin/virtiofsd"
}

# listening STATE PID: wait until virtiofsd, PID, has made its socket, or
# fail once it has ended.
listening()
{
    n=0
    while [ ! -S "$1/socket" ]; do
        kill -0 "$2" 2> /dev/null || fail "virtiofsd ended: $(tail -n 3 "$1/virtiofsd.log")"
        n=$((n + 1))
        [ "$n" -lt 600 ] || fail "virtiofsd made no socket in a minute"
        sleep 0.1
    done
}

# start_dir STATE DIR [ACCESS]: serve the directory DIR as it is, read-only,
# or writable for an ACCESS of -w. virtiofsd makes its socket in STATE, its
# working directory, by a short relative path.
start_dir()
{
    [ -d "$2" ] || fail "no directory $2"
    dir=$(cd "$2" && pwd)
    access=--readonly
    [ "${3:-}" != -w ] || access=
    daemon=$(virtiofsd "$1")
    # shellcheck disable=SC2086
    (cd "$1" && exec python3 -I "$here/daemon.py" run "$1" \
        "$daemon" --shared-dir "$dir" --socket-path socket $access \
        --sandbox none --cache auto --log-level "${RACH2_VIRTIOFSD_LOG:-warn}") > "$1/virtiofsd.log" 2>&1 &
    listening "$1" $!
}

# start_store STATE PATH...: serve the closure of the store paths PATH.
start_store()
{
    state=$1
    shift
    [ $# -gt 0 ] || usage
    command -v unshare > /dev/null || fail "unshare(1) is missing"
    mkdir "$state/roots"
    n=0
    for path in "$@"; do
        case $path in
            /nix/store/*.drv) fail "$path is a derivation, not a package" ;;
            /nix/store/?*) ;;
            *) fail "$path is not in /nix/store" ;;
        esac
        n=$((n + 1))
        nix-store --add-root "$state/roots/$n" -r "$path" > /dev/null || fail "no root for $path"
        nix-store -q --roots "$path" > "$state/seen" || fail "cannot query the roots of $path"
        grep -qF "$state/roots/$n -> " "$state/seen" ||
            fail "Nix's collector does not see the root $state/roots/$n, so it could delete $path"
    done
    rm -f "$state/seen"
    nix-store -qR "$@" > "$state/closure" || fail "cannot query the closure"
    [ -s "$state/closure" ] || fail "the closure is empty"
    sort -u -o "$state/closure" "$state/closure"
    if grep -q '\.drv$' "$state/closure"; then
        fail "the closure has a derivation: $(grep '\.drv$' "$state/closure" | head -n 1)"
    fi
    mkdir "$state/export"
    daemon=$(virtiofsd "$state")
    # The export, then virtiofsd in its place: the process unshare runs
    # becomes virtiofsd, whose PID is $!. The script's variables are its own.
    # shellcheck disable=SC2016
    python3 -I "$here/daemon.py" run "$state" \
        unshare --user --map-root-user --mount --propagation private sh -eu -c '
        state=$1
        daemon=$2
        mount -t tmpfs -o mode=0755,size=16m rach2-store "$state/export"
        while read -r path; do
            at=$state/export/${path#/nix/store/}
            if [ -L "$path" ]; then
                ln -s "$(readlink "$path")" "$at"
                continue
            elif [ -d "$path" ]; then
                mkdir "$at"
            else
                : > "$at"
            fi
            mount --bind "$path" "$at"
            mount -o remount,bind,ro "$at"
        done < "$state/closure"
        mount -o remount,bind,ro "$state/export"
        cd "$state"
        exec "$daemon" --shared-dir "$state/export" --socket-path socket --readonly \
            --sandbox chroot --rlimit-nofile 0 --cache auto --log-level warn \
            --translate-uid map:0:65534:1 --translate-gid map:0:65534:1
    ' share "$state" "$daemon" > "$state/virtiofsd.log" 2>&1 &
    listening "$state" $!
}

[ $# -ge 2 ] || usage
command=$1
state=$2
shift 2
case $command in
    start)
        [ $# -ge 1 ] || usage
        [ ! -e "$state" ] || fail "$state exists"
        mkdir -p "$(dirname "$state")"
        mkdir -m 700 "$state"
        state=$(cd "$state" && pwd -P)
        if [ "$1" = -s ]; then
            shift
            start_store "$state" "$@"
        elif [ "$1" = -w ]; then
            [ $# -eq 2 ] || usage
            start_dir "$state" "$2" -w
        else
            [ $# -eq 1 ] || usage
            start_dir "$state" "$1"
        fi
        ;;
    qemu)
        [ $# -eq 1 ] || usage
        echo "-chardev socket,id=share-$1,path=$state/socket -device vhost-user-fs-pci,chardev=share-$1,tag=$1,id=fs-$1"
        ;;
    stop)
        [ $# -eq 0 ] || usage
        [ -d "$state" ] || exit 0
        python3 -I "$here/daemon.py" terminate "$state" SIGTERM
        rm -rf "$state/roots" "$state/virtiofsd"
        rm -f "$state/socket" "$state/pid" "$state/closure"
        rmdir "$state/export" 2> /dev/null || :
        ;;
    *) usage ;;
esac

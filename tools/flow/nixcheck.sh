#!/bin/sh
# nixcheck.sh: the checks that release.sh makes of the new system on the
# Lenovo before it commits it; run on the machine, booted from the root image,
# as `sh -s VERB`, the script on stdin.
#
#   running TOPLEVEL
#            this boot runs TOPLEVEL, and not only by its record: the
#            generation behind /run/current-system, a root that is not the
#            data partition, and /nix and /home that are the data
#            partition's own directories
#   packages the test account adds a program of the store to its profile,
#            runs it from there, and removes it, with nothing fetched
#   docker   a container that runs the store's bash runs with its limits,
#            without a network and on Docker's bridge, a program above its
#            memory limit is killed, and its image goes again
#   fuse     the test account mounts a FUSE file system, fuse-overlayfs
#            through fusermount3, writes through it and unmounts it
#   apps     the test account runs the vendors' programs without a window:
#            both Javas, a frame that Blender renders on the processor, and
#            a PDF that LibreOffice makes of a text
#
# Each workload runs without a person, in minutes at most, from what the system
# has: nothing is downloaded. It removes what it made on every exit path.
# Each verb prints `nixcheck: VERB: ok` and exits 0, or exits 1 with the
# reason on stderr.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
user='test'
work=''
image=''
added=''

fail()
{
    echo "nixcheck: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$image" ] || command docker image rm -f "$image" > /dev/null 2>&1
    [ -z "$added" ] || as "nix profile remove $added" > /dev/null 2>&1
    if [ -n "$work" ]; then
        ! grep -q " $work/mnt " /proc/mounts || umount -l "$work/mnt"
        rm -rf "$work"
    fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# same A B: succeed when A and B are one directory of one file system.
same()
{
    [ "$(stat -L -c %d:%i "$1")" = "$(stat -L -c %d:%i "$2")" ]
}

# as COMMAND: run the shell text COMMAND as the test account, in its home,
# with none of root's session.
as()
{
    env -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u XDG_SESSION_ID \
        runuser -l "$user" -c "$1"
}

# scratch: make the directory $work for the test account to write in. Root
# makes it and takes its name from mktemp alone, since root removes it and the
# account's login may print anything.
scratch()
{
    work=$(mktemp -d /tmp/nixcheck.XXXXXX) && chown "$user" "$work"
}

# running TOPLEVEL: see the header.
running()
{
    [ -n "$1" ] || fail "running: no generation named"
    now=$(readlink -f /run/current-system) || fail "running: no /run/current-system"
    [ "$now" = "$1" ] || fail "running: this boot runs $now, not $1"
    mountpoint -q /data || fail "running: the data partition is not mounted at /data"
    [ "$(stat -c %d /)" != "$(stat -c %d /data)" ] ||
        fail "running: the root is the data partition, not its root image"
    for d in nix home; do
        mountpoint -q "/$d" || fail "running: /$d is no mount"
        same "/$d" "/data/$d" || fail "running: /$d is not /data/$d"
    done
    [ -e "/nix/store/${1#/nix/store/}" ] || fail "running: $1 is not in the store of /data"
}

# packages: see the header. The program is the system's own coreutils, which
# the store has and the account's profile does not.
packages()
{
    id "$user" > /dev/null 2>&1 || fail "packages: no account $user"
    path=$(readlink -f /run/current-system/sw/bin/true) || fail "packages: no true in the system"
    path=${path%/bin/*}
    case $path in
        /nix/store/*) ;;
        *) fail "packages: true is not a program of the store: $path" ;;
    esac
    as "nix profile list --json" > /dev/null || fail "packages: $user cannot read its profile"
    ! as "nix profile list" | grep -qF "$path" ||
        fail "packages: $user's profile already holds $path"
    as "nix profile add --offline $path" || fail "packages: $user could not add $path"
    added=$path
    # coreutils links bin/true to its one program, bin/coreutils.
    as "case \$(readlink -f ~/.nix-profile/bin/true) in $path/*) ~/.nix-profile/bin/true ;; *) false ;; esac" ||
        fail "packages: $path/bin/true does not run from $user's profile"
    as "nix profile remove $path" || fail "packages: $user could not remove $path"
    added=''
    ! as "test -e ~/.nix-profile/bin/true" ||
        fail "packages: $path/bin/true stays in $user's profile after its removal"
    as "nix profile wipe-history" > /dev/null || fail "packages: $user could not wipe its profile's history"
}

# docker: see the header. The image holds only an empty /nix/store, on which
# each container binds the system's store read-only: a layer of the store's
# programs would cost the storage driver a minute to copy at each start.
docker()
{
    systemctl is-active --quiet docker.service || fail "docker: the daemon is not active"
    bash=$(readlink -f /run/current-system/sw/bin/bash) || fail "docker: no bash in the system"
    work=$(mktemp -d) || fail "docker: no directory for the image"
    mkdir -p "$work/nix/store" || fail "docker: no directory for the image"
    image=rach2-nixcheck:$$
    tar -C "$work" -cf - . | command docker import - "$image" > /dev/null ||
        fail "docker: the image could not be made"
    store=type=bind,src=/nix/store,dst=/nix/store,readonly
    said=$(command docker run --rm --network none --memory 64m --memory-swap 64m --pids-limit 32 \
        --cpus 0.5 --mount "$store" "$image" "$bash" -c 'echo inside') ||
        fail "docker: a container with limits did not run"
    [ "$said" = inside ] || fail "docker: a container with limits said: $said"
    # shellcheck disable=SC2016 # the container's shell expands it
    said=$(command docker run --rm --mount "$store" "$image" "$bash" -c '
        while read -r i d rest; do [ "$d" = 00000000 ] && echo "route $i"; done < /proc/net/route') ||
        fail "docker: a container on the bridge did not run"
    [ "$said" = "route eth0" ] || fail "docker: a container on the bridge has no default route by eth0: $said"
    status=0
    command docker run --rm --network none --memory 64m --memory-swap 64m --mount "$store" "$image" "$bash" \
        -c 'a=$(printf "%*s" 200000000 ""); echo "${#a}"' > /dev/null 2>&1 || status=$?
    [ "$status" -eq 137 ] || fail "docker: 200 MB under a limit of 64 MiB ended with $status, not 137"
    command docker image rm "$image" > /dev/null || fail "docker: the image could not be removed"
    image=''
}

# fuse: see the header. fuse-overlayfs comes with the system's containers.
fuse()
{
    id "$user" > /dev/null 2>&1 || fail "fuse: no account $user"
    overlay=$(nix-store -qR /run/current-system | grep -- '-fuse-overlayfs-[0-9][^/]*$' | head -n 1)
    [ -x "$overlay/bin/fuse-overlayfs" ] || fail "fuse: the system has no fuse-overlayfs"
    scratch || fail "fuse: no directory for $user"
    as "cd $work && mkdir lower upper work mnt && echo lower > lower/a &&
        $overlay/bin/fuse-overlayfs -o lowerdir=lower,upperdir=upper,workdir=work mnt" ||
        fail "fuse: $user could not mount fuse-overlayfs"
    grep -q " $work/mnt fuse" /proc/mounts || fail "fuse: the mount is not in /proc/mounts"
    as "cd $work && test \"\$(cat mnt/a)\" = lower && echo upper > mnt/b && test \"\$(cat upper/b)\" = upper" ||
        fail "fuse: what was written through the mount did not reach its upper directory"
    as "fusermount3 -u $work/mnt" || fail "fuse: $user could not unmount it"
    ! grep -q " $work/mnt " /proc/mounts || fail "fuse: the mount stayed after fusermount3 -u"
}

# apps: see the header. The programs keep their settings in a home of the
# scratch directory, which goes with it, and not in the account's.
apps()
{
    id "$user" > /dev/null 2>&1 || fail "apps: no account $user"
    scratch || fail "apps: no directory for $user"
    as 'with-java8 java -version' 2>&1 | grep -q 'version "1\.8\.' ||
        fail "apps: with-java8 runs no Java 8"
    as 'with-java25 java -version' 2>&1 | grep -q 'version "25' ||
        fail "apps: with-java25 runs no Java 25"
    as "cat > $work/render.py" << EOF || fail "apps: no scene for Blender"
import bpy
scene = bpy.context.scene
scene.render.engine = "CYCLES"
scene.cycles.device = "CPU"
scene.cycles.samples = 4
scene.render.resolution_x = 160
scene.render.resolution_y = 120
scene.render.resolution_percentage = 100
scene.render.filepath = "$work/frame.png"
bpy.ops.render.render(write_still=True)
EOF
    as "cd $work && export HOME=$work && blender --background --factory-startup --threads 2 --python-exit-code 1 \
        --python render.py > blender.log 2>&1 && test -s frame.png" ||
        fail "apps: Blender rendered no frame: $(tail -n 1 "$work/blender.log" 2> /dev/null)"
    as "cd $work && export HOME=$work && echo 'Rach2 release' > note.txt &&
        libreoffice --headless --convert-to pdf note.txt > office.log 2>&1 &&
        test \"\$(head -c 5 note.pdf)\" = %PDF-" ||
        fail "apps: LibreOffice made no PDF: $(tail -n 1 "$work/office.log" 2> /dev/null)"
}

[ "$(id -u)" -eq 0 ] || fail "run as root"
verb=${1:-}
[ "$#" -gt 0 ] && shift
case $verb in
    running) running "${1:-}" ;;
    packages | docker | fuse | apps) "$verb" ;;
    *) fail "usage: nixcheck.sh running TOPLEVEL | packages | docker | fuse | apps" ;;
esac
echo "nixcheck: $verb: ok"

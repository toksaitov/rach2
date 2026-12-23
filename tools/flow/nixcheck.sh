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
#   packages the test account adds a program of the store to a profile made
#            for the check, runs it from there, and removes it, with nothing
#            fetched and the account's own profile left alone
#   docker   a container that runs the store's bash runs with its limits,
#            without a network and on Docker's bridge, a program above its
#            memory limit is killed, and its image goes again
#   fuse     the test account mounts a FUSE file system, fuse-overlayfs
#            through fusermount3, writes through it and unmounts it
#   apps     the test account runs the vendors' programs without a window:
#            both Javas, a frame that Blender renders on the processor, and
#            a PDF that LibreOffice makes of a text
#   desktop  the test account logs in at the login window by its keys, and
#            trial.sh judges the GPU's drawing in OpenGL and Vulkan by the
#            render ring's requests, 10 s of H.264 encoded and decoded through
#            VA-API by the video ring's, a tone played and a recording made
#            through PipeWire by the sound card's counters, the portals, and a
#            second login (tests/system/installed-desktop/trial.sh). Its
#            programs are those of /run/rach2-checks, which the release links
#            for the trial boot alone. For as long as the check runs, a copy
#            of /etc/shadow with a password of the check's own for the account
#            is mounted over it, and an empty home over the account's. The
#            password is made on the machine, in no file or log, and its hash
#            only in the copy. It sets the speaker to volume 1 and the panel's
#            light to its lowest, plays a tone for 5 s and takes the screen
#            for about a minute, so a release that runs it is announced as the
#            machine skill says. On every exit the account, the volume, the
#            light and the login window's last account are as they were.
#            Without a GPU of Intel's, in QEMU, it says that it leaves out the
#            GPU's and the video engine's steps. trial.sh has ten minutes.
#
# The test account is the system's `test`, or, on a system without one, as the
# owner's machine is, an account `test` made for the check, with its home in
# /home, which the exit removes with its home once its sessions have ended. A
# check finds one that an earlier check made and could not remove, as a power
# cut leaves, by its comment, and removes it first.
#
# Each workload runs without a person, in minutes at most, from what the system
# has, or desktop's from what the release brought: nothing is downloaded. It
# removes what it made on every exit path. Each verb prints `nixcheck: VERB:
# ok` and exits 0, or exits 1 with the reason on stderr.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
user='test'
# The comment of an account the check made, and whether this run made it.
mark='made by nixcheck.sh'
made=''
work=''
image=''
# What desktop changed, for the exit to put back: the directory of what it
# kept, only root's; the account's home and its copy mounted there; and the
# volume, empty until it was read.
checks=/run/rach2-checks
last=/var/lib/rach2-greeter/.cache/rach2-greeter/last
kept='' home='' fresh='' shadow='' bound='' volume=''

fail()
{
    echo "nixcheck: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$image" ] || command docker image rm -f "$image" > /dev/null 2>&1
    if [ -n "$work" ]; then
        ! grep -q " $work/mnt " /proc/mounts || umount -l "$work/mnt"
        rm -rf "$work"
    fi
    [ -z "$kept" ] || undo
    [ -z "$made" ] || drop
}

# undo: put back what desktop changed, the check's password first and the home
# once the account's sessions, which hold it, have ended.
undo()
{
    [ -z "$shadow" ] || umount /etc/shadow || umount -l /etc/shadow
    if [ -n "$bound" ]; then
        signout
        umount "$home" 2> /dev/null || umount -l "$home"
    fi
    [ -z "$fresh" ] || rm -rf "$fresh"
    if [ -f "$kept/last.state" ]; then
        if [ -f "$kept/last" ]; then
            cp -p "$kept/last" "$last"
        else
            rm -f "$last"
        fi
        # systemd makes the scope of the login window's session once the
        # account's manager has started. A restart of the window before that
        # leaves a scope with no process, which counts as a failed unit.
        i=0
        while systemctl is-active -q desktop-greeter.service && [ "$i" -lt 30 ] &&
            ! systemctl is-active -q "session-$(loginctl show-seat seat0 -P ActiveSession 2> /dev/null).scope"; do
            sleep 1
            i=$((i + 1))
        done
        systemctl reset-failed desktop-greeter.service 2> /dev/null
        systemctl restart desktop-greeter.service
    fi
    # SOUND_MIXER_WRITE_VOLUME.
    [ -z "$volume" ] || "$checks/bin/guest-python" -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open("/dev/mixer", os.O_RDWR), 0xC0044D00, struct.pack("i", int(sys.argv[1])))' "$volume"
    if [ -f "$kept/lights" ]; then
        while read -r level light; do
            echo "$level" > "$light"
        done < "$kept/lights"
    fi
    rm -rf "$kept"
}

# signout: end the test account's sessions and its manager, and wait a minute
# at most for them to go.
signout()
{
    systemctl stop "desktop-session@$user.service" 2> /dev/null
    loginctl terminate-user "$user" 2> /dev/null
    manager=user@$(id -u "$user").service
    i=0
    while { [ -n "$(loginctl show-user "$user" -P Sessions 2> /dev/null)" ] ||
        systemctl is-active -q "$manager"; } && [ "$i" -lt 60 ]; do
        sleep 1
        i=$((i + 1))
    done
}

# account: have the test account for the check: the system's own, or one made
# here when it has none, after the removal of one an earlier check left.
account()
{
    if id "$user" > /dev/null 2>&1; then
        [ "$(getent passwd "$user" | cut -d : -f 5)" = "$mark" ] || return 0
        drop || return 1
    fi
    # Before the account exists, so that the exit removes one made in part.
    made=1
    useradd -m -g users -s /run/current-system/sw/bin/bash -c "$mark" "$user" > /dev/null
}

# drop: remove the account the check made and its home, once its sessions,
# its manager and its other processes have ended.
drop()
{
    id "$user" > /dev/null 2>&1 || { made='' && return 0; }
    gone=$(getent passwd "$user" | cut -d : -f 6)
    signout
    pkill -KILL -u "$user" 2> /dev/null
    userdel -f -r "$user" 2> /dev/null
    if id "$user" > /dev/null 2>&1; then
        echo "nixcheck: the account $user that the check made could not be removed" >&2
        return 1
    fi
    case $gone in
        /home/?*) rm -rf --one-file-system "$gone" ;;
    esac
    rm -f "/var/lib/AccountsService/users/$user" "/var/lib/AccountsService/icons/$user"
    made=''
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
# the store has. The profile and the home that Nix writes to are in the scratch
# directory and go with it, so the account keeps its packages and their history.
packages()
{
    account || fail "packages: no account $user could be made"
    path=$(readlink -f /run/current-system/sw/bin/true) || fail "packages: no true in the system"
    path=${path%/bin/*}
    case $path in
        /nix/store/*) ;;
        *) fail "packages: true is not a program of the store: $path" ;;
    esac
    scratch || fail "packages: no directory for $user"
    profile=$work/profile
    as "export HOME=$work && nix profile add --profile $profile --offline $path" ||
        fail "packages: $user could not add $path"
    # coreutils links bin/true to its one program, bin/coreutils.
    as "case \$(readlink -f $profile/bin/true) in $path/*) $profile/bin/true ;; *) false ;; esac" ||
        fail "packages: $path/bin/true does not run from $user's profile"
    as "export HOME=$work && nix profile remove --profile $profile $path" ||
        fail "packages: $user could not remove $path"
    ! as "test -e $profile/bin/true" ||
        fail "packages: $path/bin/true stays in $user's profile after its removal"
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
        while read -r i d rest; do
            if [ "$d" = 00000000 ]; then echo "route $i"; fi
        done < /proc/net/route') ||
        fail "docker: a container on the bridge did not run or read its routes"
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
    account || fail "fuse: no account $user could be made"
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
    account || fail "apps: no account $user could be made"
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

# desktop: see the header.
desktop()
{
    account || fail "desktop: no account $user could be made"
    trial=$checks/share/rach2-checks/trial.sh
    { [ -r "$trial" ] && [ -x "$checks/bin/guest-python" ]; } ||
        fail "desktop: no trial.sh and its programs at $checks, which the release links on the trial boot"
    [ -z "$(loginctl show-user "$user" -P Sessions 2> /dev/null)" ] || fail "desktop: $user is signed in"
    home=$(getent passwd "$user" | cut -d : -f 6)
    [ -d "$home" ] || fail "desktop: $user has no home"
    kept=$(mktemp -d /run/nixcheck.XXXXXX) || fail "desktop: no directory for what it changes"

    # SOUND_MIXER_READ_VOLUME.
    volume=$("$checks/bin/guest-python" -c 'import fcntl, os, struct
print(struct.unpack("i", fcntl.ioctl(os.open("/dev/mixer", os.O_RDWR), 0x80044D00, bytes(4)))[0])') ||
        fail "desktop: the volume could not be read"
    for light in /sys/class/backlight/*/brightness; do
        [ ! -e "$light" ] || echo "$(cat "$light") $light" >> "$kept/lights" ||
            fail "desktop: the light could not be read"
    done
    [ ! -e "$last" ] || cp -p "$last" "$kept/last" || fail "desktop: the login window's last account could not be kept"
    : > "$kept/last.state"

    password=$(tr -dc 'A-Za-z0-9' < /dev/urandom | head -c 24)
    [ "${#password}" -eq 24 ] || fail "desktop: no password could be made"
    hash=$(printf '%s\n' "$password" | "$checks/bin/mkpasswd" -m sha-512 -s) ||
        fail "desktop: the password could not be hashed"
    awk -F : -v OFS=: -v u="$user" -v h="$hash" '$1 == u { $2 = h; n++ } { print } END { exit n != 1 }' \
        /etc/shadow > "$kept/shadow" || fail "desktop: /etc/shadow has no one line of $user"
    { chown --reference=/etc/shadow "$kept/shadow" && chmod --reference=/etc/shadow "$kept/shadow"; } ||
        fail "desktop: the copy of /etc/shadow could not be made like it"
    mount --bind "$kept/shadow" /etc/shadow || fail "desktop: the check's password could not be given to $user"
    shadow=1
    fresh=$(mktemp -d /tmp/nixcheck-home.XXXXXX) || fail "desktop: no home could be made for $user"
    { chown "$user:$(id -gn "$user")" "$fresh" && chmod 700 "$fresh"; } || fail "desktop: $fresh could not be given to $user"
    mount --bind "$fresh" "$home" || fail "desktop: the check's home could not be mounted over $home"
    bound=1

    intel=''
    for d in /sys/bus/pci/devices/*; do
        if [ "$(cat "$d/vendor" 2> /dev/null)" = 0x8086 ]; then
            case $(cat "$d/class") in
                0x03*) intel=1 ;;
            esac
        fi
    done
    if [ -z "$intel" ]; then
        echo "nixcheck: desktop: left out: the GPU's drawing, Vulkan and the video engine, since no GPU of Intel's is on the PCI bus"
        RACH2_TRIAL_RENDERER=llvmpipe
        export RACH2_TRIAL_RENDERER
    fi
    echo "nixcheck: desktop: plays a tone for 5 s at volume 1 and takes the screen for about a minute"
    # trial.sh sets no limit; ten minutes are ten times what it took on the
    # Lenovo, and a release must not wait for a window that never comes.
    status=0
    RACH2_TRIAL_PATH=$checks/bin RACH2_TRIAL_OUT=$kept/trial PATH="$checks/bin:$PATH" \
        timeout 600 bash "$trial" "$password" > "$kept/trial.log" 2>&1 || status=$?
    cat "$kept/trial.log"
    if [ "$status" -ne 0 ]; then
        said=$(grep '^trial: [a-z]*: fail: ' "$kept/trial.log" | tail -n 1)
        [ "$status" -ne 124 ] || said="trial.sh did not end in ten minutes: $(tail -n 1 "$kept/trial.log")"
        fail "desktop: ${said:-trial.sh ended with status $status: $(tail -n 1 "$kept/trial.log")}"
    fi
}

[ "$(id -u)" -eq 0 ] || fail "run as root"
verb=${1:-}
[ "$#" -gt 0 ] && shift
case $verb in
    running) running "${1:-}" ;;
    packages | docker | fuse | apps | desktop) "$verb" ;;
    *) fail "usage: nixcheck.sh running TOPLEVEL | packages | docker | fuse | apps | desktop" ;;
esac
# What desktop changed goes back, and the account the check made goes, before
# the verb passes, so that one that stays fails it.
if [ -n "$kept" ]; then
    undo
    kept=''
fi
[ -z "$made" ] || drop || fail "$verb: the account $user that the check made could not be removed"
echo "nixcheck: $verb: ok"

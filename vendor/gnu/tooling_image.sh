#!/usr/bin/env sh
#
# tooling_image.sh: make a root image of the GNU layer in etude's tooling
# machine, on a host that cannot build the layer itself.
#
# Usage: tooling_image.sh OUTPUT SIZE
#
# mk/gnu-image.mk runs it on such a host, where an x86-64 Linux host runs
# tools/image/mkext2.sh, with RACH2_ARCH, GNU_AGENTS, GNU_LINK, GNU_I386,
# GNU_DESKTOPS, GNU_APPS, GNU_DESKTOP_DEFAULT and GNU_DESKTOP_AUTOSTART set as
# for that rule, RACH2_PATH_MAP as the Makefile exports it, and
# MUSL_CRYPT_SRC, the file of the extracted musl that the KRFFS tools compile.
# GNU_PORTAL_WLR, 1 for an x86-64 root with the desktops closure, has the
# root take the rebuilt xdg-desktop-portal-wlr (portal-wlr/Readme.md): the
# package that debs.sha256 there pins, in vendor/gnu/downloads, is checked
# here, staged with the tree and unpacked by the job, since the machine runs
# no builder guest to build it. GNU_XFW does the same for the rebuilt
# libxfce4windowing (libxfce4windowing/Readme.md), and GNU_GLIB, 1 for any root
# when vendor/gnu/downloads has them, for the libraries of glib/Readme.md.
# GNU_ROOT_TYPE is the type of the image's file system, ext2 unless it is ext3
# or ext4.
# GNU_MANIFEST names the manifest the image is staged from,
# krffs/manifests/os-real-gnu.manifest unless given; the gnu-test image's is
# that one less /src, which mk/gnu-image.mk writes under build/. It stages the
# tree as one tar archive: the files git tracks or would track, the manifest,
# the products of this host that it names, and MUSL_CRYPT_SRC. An OUTPUT named
# gnu-host-products.tar or gnu-host-checks.tar is the archive of the helper's
# products or of the GNU host checks in place of an image, padded with zeros
# to SIZE MiB (tooling_job.sh). It then runs
# tooling_job.sh in the tooling machine (tools/etude/Readme.md, The tooling
# machine), made first if it is not, with a
# network and two raw disks: the layer's build disk, tooling.disk in the layer's
# build tree (build/vendor/gnu or build/x86_64/vendor/gnu), and a new sparse
# file of SIZE MiB that the job writes the image to. When the job succeeds and
# the file's SHA-256 is the one the job computed in the machine, the file is
# renamed OUTPUT.
#
# The build disk is a sparse file that keeps the layer's build tree, its
# downloads and the job's logs between jobs, so a job that stops or fails
# loses no more than the step it was in, and the next one goes on from the
# stamps the disk has; the machine trims it, so the file holds the blocks the
# volume uses. One job at a time uses it: a second waits, by a lock beside
# the disk, until the first ends. While the job runs, each line the machine's
# make writes is printed here as it comes, and at its end etude's account of
# the boot, its `etude provision: cost:` line.
#
# SIGHUP, SIGINT or SIGTERM, whether it reaches the script's process group or
# the script alone, stops the job: etude is given SIGTERM, and once
# it has ended the script removes its stage directory beside the disk and the
# lock, and exits with 128 plus the signal's number. A script killed outright
# leaves both, and its etude may go on; the next script waits until that
# etude has ended too, and then removes them.
#
# The environment sets the machine's shape:
#
#   GNU_TOOLING_CPUS     processors and make's jobs; ETUDE_BUILD_JOBS, or 8
#   GNU_TOOLING_MIB      memory in MiB; 1024 for each processor
#   GNU_TOOLING_DISK_GIB the build disk's size in GiB, 80; a disk smaller than
#                        this is grown, and its volume with it
#   GNU_TOOLING_SECONDS  the job's deadline, after which the machine is
#                        stopped; 345600, four days
#   GNU_TOOLING_DRY_RUN  when not empty, the machine runs make with -n, which
#                        prints what the layer's build would do, and makes no
#                        image; OUTPUT is not written
#   ETUDE_TOOLING_ARCH   the machine's architecture: arm64 on a Mac with Apple
#                        silicon, which builds the layer as a cross build there
#                        at the speed of the host, and amd64 elsewhere
#   RACH2_QEMU_ACCEL     QEMU's accelerator: hvf on a Mac that can accelerate
#                        the machine, an arm64 one on Apple silicon or an amd64
#                        one on an Intel Mac, and tcg elsewhere. On Apple
#                        silicon, unless ETUDE_TOOLING_ARCH is given, the arm64
#                        machine runs under hvf whatever this says, since the
#                        test machines' accelerator, which a caller such as the
#                        routine sets here, is tcg there
#   ETUDE_TOOLING_CACHE  the machine's cache, build/tooling
#

set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$DIR/../.." && pwd)"
. "$DIR/arch.sh"

OUT="${1:-}"
SIZE="${2:-}"
case "$SIZE" in
    '' | *[!0-9]*)
        echo "usage: tooling_image.sh OUTPUT SIZE" >&2
        exit 2
        ;;
esac
MANIFEST="${GNU_MANIFEST:-krffs/manifests/os-real-gnu.manifest}"
case "$MANIFEST" in
    /* | *..*) echo "gnu: tooling: the manifest is not a path in the tree: $MANIFEST" >&2; exit 2 ;;
esac
CPUS="${GNU_TOOLING_CPUS:-${ETUDE_BUILD_JOBS:-8}}"
case "$CPUS" in
    '' | *[!0-9]* | 0 | 0*) echo 'gnu: tooling: invalid processor count' >&2; exit 2 ;;
esac
if [ "$CPUS" -gt 64 ]; then CPUS=64; fi
minimum=$((CPUS * 1024))
[ "$minimum" -ge 3072 ] || minimum=3072
MIB="${GNU_TOOLING_MIB:-$minimum}"
case "$MIB" in
    '' | *[!0-9]* | 0 | 0*) echo 'gnu: tooling: invalid memory size' >&2; exit 2 ;;
esac
if [ "$MIB" -lt "$minimum" ] || [ "$MIB" -gt 1048576 ]; then
    echo 'gnu: tooling: memory must cover a GiB per processor and at least 3 GiB' >&2
    exit 2
fi
if [ -n "${ETUDE_BUILD_JOBS:-}" ]; then
    case "$ETUDE_BUILD_JOBS" in
        *[!0-9]* | 0 | 0*) echo 'gnu: tooling: invalid build grant' >&2; exit 2 ;;
    esac
    if [ "$CPUS" -gt "$ETUDE_BUILD_JOBS" ] || [ "$MIB" -gt "$((ETUDE_BUILD_JOBS * 1024))" ]; then
        echo 'gnu: tooling: the machine exceeds the build grant' >&2
        exit 2
    fi
fi
DISK_GIB="${GNU_TOOLING_DISK_GIB:-80}"
DEADLINE="${GNU_TOOLING_SECONDS:-345600}"
DRY="${GNU_TOOLING_DRY_RUN:-}"
CACHE="${ETUDE_TOOLING_CACHE:-$REPO/build/tooling}"
ETUDE="$REPO/build/tools/etude/etude"
SHA="$REPO/build/tools/verify/sha256"
DISK="$GNU_OUT/tooling.disk"
LOCK="$DISK.lock"
if [ -z "${ETUDE_TOOLING_ARCH:-}" ]; then
    ETUDE_TOOLING_ARCH=amd64
    if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
        ETUDE_TOOLING_ARCH=arm64
        if [ "$(sysctl -n kern.hv_support 2>/dev/null)" = 1 ]; then
            RACH2_QEMU_ACCEL=hvf
        fi
    fi
fi
if [ -z "${RACH2_QEMU_ACCEL:-}" ]; then
    RACH2_QEMU_ACCEL=tcg
    case "$(uname -m)/$ETUDE_TOOLING_ARCH" in
        x86_64/amd64 | arm64/arm64)
            if [ "$(uname -s)" = Darwin ] && [ "$(sysctl -n kern.hv_support 2>/dev/null)" = 1 ]; then
                RACH2_QEMU_ACCEL=hvf
            fi
            ;;
    esac
fi
if [ -z "${MUSL_CRYPT_SRC:-}" ]; then
    echo "gnu: tooling: MUSL_CRYPT_SRC is not set; make sets it" >&2
    exit 2
fi
for t in "$ETUDE" "$SHA" "$REPO/$MUSL_CRYPT_SRC"; do
    [ -f "$t" ] || { echo "gnu: tooling: $t is missing; run make first" >&2; exit 1; }
done
# The rebuilt packages, checked now, since the job unpacks them only once the
# layer is built.
REBUILT_DEBS=
# rebuilt_debs SETTING VALUE NAME: when VALUE is 1, check each package that
# NAME's list of digests pins, in vendor/gnu/downloads, and add it to
# REBUILT_DEBS.
rebuilt_debs()
{
    case $2 in
        '') return 0 ;;
        1) ;;
        *) echo "gnu: tooling: $1=$2: not 1 or empty" >&2; exit 2 ;;
    esac
    list=$DIR/$3/debs.sha256
    [ -f "$list" ] || list=$DIR/$3/libs.sha256
    while read -r want deb; do
        case $want in '' | '#'*) continue ;; esac
        f=vendor/gnu/downloads/$deb
        [ -f "$REPO/$f" ] || {
            echo "gnu: tooling: no $f, which the x86-64 desktops take; copy it from" \
                "build/x86_64/vendor/gnu/work/$3/debs of a clone on an x86-64 Linux host" >&2
            exit 1
        }
        got=$("$SHA" "$REPO/$f" | awk '{print $1}')
        [ "$got" = "$want" ] || {
            echo "gnu: tooling: refused: $f: sha256 $got, ${list##*/} has $want" >&2
            exit 1
        }
        REBUILT_DEBS="$REBUILT_DEBS $f"
    done < "$list"
}
rebuilt_debs GNU_PORTAL_WLR "${GNU_PORTAL_WLR:-}" portal-wlr
rebuilt_debs GNU_XFW "${GNU_XFW:-}" libxfce4windowing
rebuilt_debs GNU_GLIB "${GNU_GLIB:-}" glib

cd "$REPO"
mkdir -p "$GNU_OUT" "$(dirname "$OUT")"
STAGE=
FOLLOWER=
JOB=
LOCKED=
BREAKING=

# cleanup: stop the follower and the job, then remove the stage and the lock.
# A signal that reached this script alone, as make sends one, is passed on to
# etude, and the lock is kept until etude has ended, since its machine
# writes the build disk until then. etude removes its job's directory when a
# signal stops it, but not when it is killed outright, so the directory of a
# job that had not ended is removed here.
# Each step is taken even when one before it failed.
cleanup()
{
    set +e
    [ -z "$FOLLOWER" ] || kill "$FOLLOWER" 2>/dev/null
    if [ -n "$JOB" ]; then
        kill "$JOB" 2>/dev/null
        wait "$JOB"
        rm -rf "$CACHE/job-$JOB-"*
    fi
    [ -z "$STAGE" ] || rm -rf "$STAGE"
    [ -z "$LOCKED" ] || rm -f "$LOCK"
    [ -z "$BREAKING" ] || rmdir "$LOCK.break"
}

# stop STATUS: exit with STATUS for a signal, and ignore any later one, which
# would otherwise end cleanup part of the way through.
stop()
{
    trap '' HUP INT TERM
    exit "$1"
}
trap cleanup EXIT
trap 'stop 129' HUP
trap 'stop 130' INT
trap 'stop 143' TERM

# tooling ARG...: run `etude provision tooling` with the tree's recipe and
# cache.
tooling()
{
    "$ETUDE" provision tooling -r "$REPO/tools/etude/tooling" -C "$CACHE" -p "$ETUDE_TOOLING_ARCH" -a "$RACH2_QEMU_ACCEL" "$@"
}

# running: print the process ID of an etude that a stage beside the disk
# records and that is still running, and fail when there is none.
running()
{
    for old in "$GNU_OUT"/.tooling.*; do
        [ -s "$old/pid" ] || continue
        pid=$(cat "$old/pid")
        if kill -0 "$pid" 2>/dev/null; then
            echo "$pid"
            return 0
        fi
    done
    return 1
}

# break_lock HOLDER: remove the lock of HOLDER, a holder that is gone. One
# waiter at a time breaks it, under the directory LOCK.break, and only while
# the lock still names HOLDER, so that a waiter never removes the lock another
# has just taken. A breaker killed outright leaves the directory, which a
# waiter removes once it is a minute old.
break_lock()
{
    if mkdir "$LOCK.break" 2>/dev/null; then
        BREAKING=1
        [ "$(readlink "$LOCK" 2>/dev/null)" != "$1" ] || rm -f "$LOCK"
        BREAKING=
        rmdir "$LOCK.break"
    else
        [ -z "$(find "$LOCK.break" -prune -mmin +1 2>/dev/null)" ] || rmdir "$LOCK.break" 2>/dev/null
        sleep 1
    fi
}

# take_lock: wait until no other job uses the build disk, and take it. The
# lock is a symbolic link whose target is the holder's process ID, which a
# holder that is gone leaves for the next to remove once no etude that a
# stage records is running, since a holder killed outright leaves its etude
# and machine writing the disk.
take_lock()
{
    said=
    until ln -s "$$" "$LOCK" 2>/dev/null; do
        holder=$(readlink "$LOCK" 2>/dev/null) || continue
        if ! kill -0 "$holder" 2>/dev/null; then
            if etude=$(running); then
                holder=$etude
            else
                break_lock "$holder"
                continue
            fi
        fi
        if [ -z "$said" ]; then
            echo "gnu: tooling: waiting for $DISK, which process $holder uses" >&2
            said=1
        fi
        sleep 30
    done
    LOCKED=1
}

# sweep: remove the stages that jobs killed outright left, with the job
# directories they name, but not a stage whose etude is still running. Only
# the lock's holder has a stage, so once the lock is taken every stage here
# is such a one.
sweep()
{
    for old in "$GNU_OUT"/.tooling.*; do
        [ -d "$old" ] || continue
        if [ -s "$old/pid" ]; then
            pid=$(cat "$old/pid")
            kill -0 "$pid" 2>/dev/null && continue
            rm -rf "$CACHE/job-$pid-"*
        fi
        rm -rf "$old"
    done
}

# stage_tree: write STAGE/tree.tar.gz, the files git tracks or would track
# with the host's products the manifest names, each with its mode and time.
stage_tree()
{
    if ! git rev-parse --git-dir > /dev/null 2>&1; then
        echo "gnu: tooling: the tree is not a git checkout, whose files are the ones sent" >&2
        exit 1
    fi
    git ls-files -z -c -o --exclude-standard | tr '\0' '\n' > "$STAGE/git"
    mkdir -p "$STAGE/build"
    git ls-files -z -c -o --exclude-standard -- Makefile CLAUDE.md AGENTS.md Readme.md \
        tests tools mk utils krffs rach2 ish ports term vendor bed > "$STAGE/build/gnu-source-files"
    sh krffs/manifest_deps.sh "$MANIFEST" > "$STAGE/products" || :
    echo "$MANIFEST" >> "$STAGE/products"
    echo "$MUSL_CRYPT_SRC" >> "$STAGE/products"
    for f in $REBUILT_DEBS; do
        echo "$f" >> "$STAGE/products"
    done
    if [ "$(basename "$OUT")" = gnu-host-checks.tar ]; then
        echo build/tests/host/exfat_writer >> "$STAGE/products"
        find build/tests/host-suite/tools/exfat_external -type f >> "$STAGE/products"
    fi
    LC_ALL=C sort -u "$STAGE/git" "$STAGE/products" | while IFS= read -r f; do
        if [ -f "$f" ] || [ -L "$f" ]; then
            printf '%s\n' "$f"
        fi
    done > "$STAGE/list"
    case "$(tar --version 2>/dev/null)" in
        *bsdtar*) set -- --no-xattrs --no-mac-metadata ;;
        *) set -- ;;
    esac
    # bsdtar applies a later -C to the list of -T, so this file is appended.
    COPYFILE_DISABLE=1 tar -c -f "$STAGE/tree.tar" "$@" -T "$STAGE/list"
    COPYFILE_DISABLE=1 tar -r -f "$STAGE/tree.tar" "$@" -C "$STAGE" build/gnu-source-files
    gzip -n "$STAGE/tree.tar"
    echo "gnu: tooling: staged $(wc -l < "$STAGE/list" | tr -d ' ') files," \
        "$(($(wc -c < "$STAGE/tree.tar.gz") / 1048576)) MiB compressed"
}

# write_env: write STAGE/job.env, the job's settings, as shell assignments.
write_env()
{
    for v in "$RACH2_ARCH" "${GNU_AGENTS:-}" "${GNU_LINK:-}" "${GNU_DESKTOPS:-}" "${GNU_APPS:-}" \
        "${GNU_DESKTOP_DEFAULT:-}" "${GNU_DESKTOP_AUTOSTART:-}" "${RACH2_PATH_MAP:-}" "$MUSL_CRYPT_SRC" "$MANIFEST"; do
        case "$v" in
            *"'"*)
                echo "gnu: tooling: a setting has a quote: $v" >&2
                exit 1
                ;;
        esac
    done
    cat > "$STAGE/job.env" << EOF
RACH2_ARCH='$RACH2_ARCH'
GNU_AGENTS='${GNU_AGENTS:-}'
GNU_LINK='${GNU_LINK:-}'
GNU_I386='${GNU_I386:+1}'
GNU_DESKTOPS='${GNU_DESKTOPS:-}'
GNU_APPS='${GNU_APPS:-}'
GNU_DESKTOP_DEFAULT='${GNU_DESKTOP_DEFAULT:-}'
GNU_DESKTOP_AUTOSTART='${GNU_DESKTOP_AUTOSTART:-}'
GNU_PORTAL_WLR='${GNU_PORTAL_WLR:-}'
GNU_XFW='${GNU_XFW:-}'
GNU_GLIB='${GNU_GLIB:-}'
GNU_ROOT_TYPE='${GNU_ROOT_TYPE:-ext2}'
GNU_TEST_PRODUCTS='${GNU_TEST_PRODUCTS:+1}'
RACH2_PATH_MAP='${RACH2_PATH_MAP:-}'
MUSL_CRYPT_SRC='$MUSL_CRYPT_SRC'
MANIFEST='$MANIFEST'
IMAGE='$(basename "$OUT")'
SIZE='$SIZE'
JOBS='$CPUS'
DRY_RUN='$DRY'
IMAGE_TIME='$(printf '%s' "${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct HEAD)}" | tr -cd 0-9)'
EOF
}

# sparse FILE MIB: make FILE at least MIB MiB long, as a hole.
sparse()
{
    have=0
    [ ! -f "$1" ] || have=$(($(wc -c < "$1") / 1048576))
    [ "$have" -ge "$2" ] || dd if=/dev/null of="$1" bs=1048576 count=0 seek="$2" 2> /dev/null
}

# follow: print the lines the job marked as the build's, from the channel of
# the job whose etude's process ID is in STAGE/pid, until
# STAGE/ended exists. The channel's file is read through a link in STAGE,
# which keeps it after etude removes the job's directory, so the
# lines of a job's last seconds are printed too.
follow()
{
    log=
    shown=0
    while :; do
        ended=
        [ ! -e "$STAGE/ended" ] || ended=1
        if [ -z "$log" ] && [ -s "$STAGE/pid" ]; then
            for d in "$CACHE/job-$(cat "$STAGE/pid")-"*; do
                [ -f "$d/channel.log" ] || continue
                log=$d/channel.log
                ! ln "$log" "$STAGE/channel.log" 2> /dev/null || log=$STAGE/channel.log
            done
        fi
        if [ -n "$log" ] && [ -f "$log" ]; then
            lines=$(wc -l < "$log" 2> /dev/null) || lines=$shown
            if [ "$lines" -gt "$shown" ]; then
                sed -n -e "$((shown + 1)),${lines}s/^gnu-vm: //p" -e "${lines}q" "$log" | tr -d '\r'
                shown=$lines
            fi
        fi
        [ -z "$ended" ] || return 0
        sleep 5
    done
}

take_lock
sweep
# The old image goes now, once make has chosen to build it again, so that it
# and the new one never fill the disk together; a stopped build leaves no image,
# which the next make builds again. A dry run writes no image and keeps it.
[ -n "$DRY" ] || rm -f "$OUT"
STAGE=$(mktemp -d "$GNU_OUT/.tooling.XXXXXX")
tooling check > /dev/null 2>&1 || tooling prepare -c "$CPUS"
stage_tree
write_env
sparse "$DISK" $((DISK_GIB * 1024))
set -- -d "$DISK"
if [ -z "$DRY" ]; then
    sparse "$STAGE/image" "$SIZE"
    set -- "$@" -d "$STAGE/image" -o digest
fi
volume=$(($(wc -c < "$STAGE/tree.tar.gz") / 1048576 + 64))
echo "gnu: tooling: $RACH2_ARCH: the job runs in the $ETUDE_TOOLING_ARCH tooling machine under $RACH2_QEMU_ACCEL with $CPUS processors and $MIB MiB, on $DISK"
follow &
FOLLOWER=$!
"$ETUDE" provision tooling -r "$REPO/tools/etude/tooling" -C "$CACHE" -p "$ETUDE_TOOLING_ARCH" -a "$RACH2_QEMU_ACCEL" run -n \
    -c "$CPUS" -m "$MIB" -s "$volume" -t "$DEADLINE" -i "$STAGE/tree.tar.gz" -i "$STAGE/job.env" \
    "$@" -O "$STAGE" "$DIR/tooling_job.sh" &
JOB=$!
echo "$JOB" > "$STAGE/pid"
status=0
wait "$JOB" || status=$?
JOB=
touch "$STAGE/ended"
wait "$FOLLOWER" || :
FOLLOWER=
if [ "$status" -ne 0 ]; then
    echo "gnu: tooling: the job failed with status $status; $DISK keeps what it built, and the next make goes on from there" >&2
    exit 1
fi
[ -z "$DRY" ] || exit 0
want=$(cat "$STAGE/digest")
got=$("$SHA" "$STAGE/image" | awk '{print $1}')
if [ "$got" != "$want" ]; then
    echo "gnu: tooling: the image arrived with sha256 $got, and the machine made $want" >&2
    exit 1
fi
mv "$STAGE/image" "$OUT"
echo "gnu: tooling: wrote $OUT, sha256 $got"

#!/bin/sh
# test_nixstage.sh: cases of nixstage.sh on a data partition made up here, for
# how a release's install keeps and puts back what the machine has selected.
#
#   listing    the pins do not read in `save`: it fails, and `restore` keeps
#              them all
#   running    the image's running record does not read in `restore`: it
#              fails, keeps what it saved, and puts it all back when run again
#   saved      a record that `save` kept does not read in `restore`, after
#              the trial adopted the candidate: the same
#   published  somebody publishes a candidate after the trial and the commit:
#              `restore` puts back the rest and keeps that one with its pin
#   collected  somebody collects Nix's garbage after the trial, which took
#              the pins of the old candidate and fallback: they are kept, and
#              `restore` puts back all that was selected
#   exchange   a cut left the image between its running record and the end
#              of an exchange: the trial adopts the release's candidate, and
#              `restore` puts back the exchange ended
#   mark       a release fails after its mark and before its image, and
#              another installation's image is put there: the next release
#              keeps it, and replaces only an image of its own that it did
#              not commit
#   root       `stage`, whole or stopped in the middle, leaves nothing on the
#              root or in /dev/shm, no mount and no loop device, and a new
#              image has no hole
#
# Usage: sh tools/flow/test_nixstage.sh [SCRIPT] [CASE ...]
#
# SCRIPT is the nixstage.sh to judge, by default the one beside this file;
# with no CASE, every case runs. It runs as the caller, an ordinary user,
# with /data, /dev/shm and /proc/loop moved to a scratch directory. A root
# image is a file with the UUID of an ext2 file system at its place, and its
# file system a directory that the UUID names. Programs named mount, umount,
# loopctl and chroot stand for the real ones, a mount being a link in the place
# of its directory, and one named mkdir notes each directory asked for outside
# the scratch. A system is a directory of the store with an init and programs
# named nix-store and nix-env that do the little that `stage` asks of them; a
# trial boot is judged by the tree's own rach2-generation, `healthy`. A file or
# directory whose mode keeps it from the caller stands for one whose inode
# does not read. Each case prints `test_nixstage: CASE: pass` or its failure,
# and the status is 1 after any.

here=$(cd "$(dirname "$0")" && pwd)
script=$here/nixstage.sh
generation=$here/../../nix/activation/rach2-generation.sh
case ${1:-} in
    */* | *.sh) script=$1 && shift ;;
esac
[ "$(id -u)" != 0 ] || { echo "test_nixstage: run it as an ordinary user, whom a mode stops" >&2; exit 2; }
mkdir -p "${TMPDIR:-build/tmp}" || exit 1
w=$(mktemp -d "$(cd "${TMPDIR:-build/tmp}" && pwd)/nixstage.XXXXXX") || exit 1
trap 'chmod -R u+rwx "$w" 2> /dev/null; rm -rf "$w"' EXIT
trap 'exit 1' HUP INT TERM
data=$w/data
pins=$data/nix/var/nix/gcroots/rach2
profiles=$data/nix/var/nix/profiles
stage=$data/nixos/stage
image=$data/nixos/root.ext2
status=0

# verdict CASE [FAILURE]: print the case's outcome.
verdict()
{
    if [ -z "${2:-}" ]; then
        echo "test_nixstage: $1: pass"
    else
        echo "test_nixstage: $1: failed: $2"
        status=1
    fi
}

# program FILE: make FILE a program from standard input.
program()
{
    { echo '#!/bin/sh'; cat; } > "$1" && chmod +x "$1"
}

# uuid FILE: print the UUID of the made-up ext2 file system FILE.
uuid()
{
    od -An -tx1 -j1128 -N16 "$1" | tr -d ' \n'
}

# fs: print the directory of the file system of the root image.
fs()
{
    echo "$w/fs/$(uuid "$image")"
}

# sys KIND: print the store path of the made-up system KIND.
sys()
{
    printf '/nix/store/%s-nixos-system-%s\n' "$(printf %032d 0 | tr 0 "$(echo "$1" | tr rfctdabx 01234567)")" "$1"
}

mkdir -p "$w/bin" || exit 1
sed -e "s|/data\([/ ;]\)|$data\1|g" -e "s|/dev/shm|$w/shm|g" -e "s|/proc/loop|$w/loop|g" \
    "$script" > "$w/rewritten" || exit 1
cat > "$w/stubs" << EOF || exit 1
on_data() { data=/dev/disk0p5 of=/dev/disk0p3; }
spec() { echo UUID=made-up,5; }
EOF
awk -v stubs="$w/stubs" '/^case "\$\{1:-\} \$#" in$/ { while ((getline l < stubs) > 0) print l } { print }' \
    "$w/rewritten" > "$w/nixstage.sh" || exit 1
grep -q '^spec() { echo' "$w/nixstage.sh" || { echo "test_nixstage: $script has no dispatch to stub" >&2; exit 2; }
# stop WHAT: send SIGTERM to the script when $w/at names WHAT, the program that
# has just done its work, with its first argument.
program "$w/bin/stop" << EOF || exit 1
[ "\$*" != "\$(cat "$w/at" 2> /dev/null)" ] || kill -TERM "\$(cat "$w/pid")"
EOF
program "$w/bin/mount" << EOF || exit 1
# -o bind FROM DIR, or -t TYPES LOOP DIR for the root image.
from=\$3
if [ "\$1" = -t ]; then
    u=\$(od -An -tx1 -j1128 -N16 "$image" | tr -d ' \\n')
    [ -n "\$u" ] && from=$w/fs/\$u && [ -d "\$from" ] || exit 1
fi
rmdir "\$4" && ln -s "\$from" "\$4" || exit 1
stop "mount \$1"
EOF
program "$w/bin/umount" << 'EOF' || exit 1
for d; do { [ -L "$d" ] && rm -f "$d" && mkdir "$d"; } || exit 1; done
EOF
program "$w/bin/loopctl" << EOF || exit 1
case \$1 in
    attach) [ ! -s "$w/loop" ] && echo "loop0 \$2" > "$w/loop" ;;
    detach) : > "$w/loop" ;;
esac || exit 1
stop "loopctl \$1"
EOF
program "$w/bin/chroot" << EOF || exit 1
export HOME="\$1\$HOME"
[ -L "\$1/nix" ] && [ -L "\$1/proc" ] || exit 1
p=\$2
shift 2
"$data\$p" "\$@" || exit 1
stop "\${p##*/} \$1"
EOF
real=$(command -v mkdir) || exit 1
program "$w/bin/mkdir" << EOF || exit 1
for a; do
    case \$a in
        -* | "$w"/*) ;;
        *) echo "\$a" >> "$w/made" ;;
    esac
done
exec $real "\$@"
EOF
program "$w/bin/nix-store" << 'EOF' || exit 1
[ "$1" != --load-db ] || cat > /dev/null
EOF
program "$w/bin/nix-env" << EOF || exit 1
# -p PROFILE --set PATH: a generation of the profile system that selects PATH.
# Like Nix's it makes .nix-defexpr in its home.
mkdir -p "$profiles" "\$HOME/.nix-defexpr" || exit 1
ln -sfn /nix/var/nix/profiles/per-user/root/channels "\$HOME/.nix-defexpr/channels" || exit 1
n=1
while [ -L "$profiles/system-\$n-link" ]; do n=\$((n + 1)); done
ln -s "\$4" "$profiles/system-\$n-link" && ln -sfn "system-\$n-link" "$profiles/.new" &&
    mv -fT "$profiles/.new" "$profiles/system"
EOF
program "$w/bin/bootctl" << 'EOF' || exit 1
# What rach2-generation reads of a boot that took the candidate's record.
[ "$*" != generation ] || echo 'bootctl: generation: empty'
EOF

# image_file FILE GENERATION: make FILE a root image whose file system starts
# GENERATION, as mkroot.sh makes one.
image_file()
{
    { head -c 1128 /dev/zero && head -c 16 /dev/urandom && head -c 3145728 /dev/zero; } > "$1" || exit 1
    mkdir -p "$w/fs/$(uuid "$1")/etc/rach2" &&
        echo "$2" > "$w/fs/$(uuid "$1")/etc/rach2/generation" || exit 1
}

# machine: make a data partition with the made-up systems in its store and
# what release.sh copies for `stage` of the system t, but no image, pin or
# profile.
machine()
{
    chmod -R u+rwx "$data" "$w/fs" 2> /dev/null
    rm -rf "$data" "${w:?}/fs" "${w:?}/shm" "${w:?}/home" || exit 1
    mkdir -p "$stage" "$data/nix/var/nix" "$w/fs" "$w/shm" "$w/home" || exit 1
    : > "$w/loop" && : > "$w/made" && : > "$w/at" || exit 1
    for k in r f c t d a b x; do
        at=$data$(sys "$k")
        mkdir -p "$at/sw/bin" && echo ': made up' | program "$at/init" &&
            cp "$w/bin/nix-store" "$w/bin/nix-env" "$at/sw/bin/" || exit 1
    done
    echo "4 1 $(sys t)" > "$stage/closure" && sys t > "$stage/registration" || exit 1
    image_file "$w/new" "$(sys t)"
    gzip -c "$w/new" > "$stage/root.ext2.gz" || exit 1
}

# installed: make a machine whose image runs r with f as its fallback, each
# pinned, and whose system profile selects r.
installed()
{
    machine
    image_file "$image" "$(sys r)"
    sys f > "$(fs)/etc/rach2/generation.fallback" || exit 1
    echo "healthy $(sys r) 2026-12-17T00:00:00Z" > "$(fs)/etc/rach2/health" || exit 1
    mkdir -p "$pins" "$profiles" && ln -s "$(sys r)" "$pins/running" &&
        ln -s "$(sys f)" "$pins/fallback" && ln -s "$(sys r)" "$profiles/system-1-link" &&
        ln -s system-1-link "$profiles/system" || exit 1
}

# selection: print the image's records, the pins and the profile's links.
selection()
{
    for f in "$(fs)"/etc/rach2/*; do
        [ ! -f "$f" ] || echo "${f##*/} $(cat "$f")"
    done
    for l in "$pins"/* "$profiles"/*; do
        [ ! -L "$l" ] || echo "${l#"$data"/nix/var/nix/} $(readlink "$l")"
    done
}

# same BEFORE: print what differs when the selection is not BEFORE.
same()
{
    now=$(selection)
    [ "$now" = "$1" ] || echo "the selection was: $(echo "$1" | tr '\n' ';') and is: $(echo "$now" | tr '\n' ';')"
}

# nixstage VERB [ARG]: run the script, its output to $w/log and its number to
# $w/pid, with $w/home for the home of the root that it runs on.
nixstage()
{
    # shellcheck disable=SC2016 # the inner shell's own words
    HOME=$w/home PATH=$w/bin:$PATH sh -c 'echo $$ > "$0/pid" && exec sh "$0/nixstage.sh" "$@"' "$w" "$@" \
        > "$w/log" 2>&1
}

# said: print the script's last line.
said()
{
    tail -n 1 "$w/log"
}

# trial: judge the boot of the image's candidate that passed its checks, as
# the system does on the release's trial boot, by the tree's rach2-generation.
trial()
{
    # shellcheck disable=SC2016 # the script's own words
    sed -e "s|^RECORDS=.*|RECORDS=$(fs)/etc/rach2|" -e "s|^PINS=.*|PINS=$pins|" \
        -e "s|^LOCK=.*|LOCK=$w/lock|" -e "s|/proc/cmdline|$w/cmdline|" \
        -e 's|"$(id -u)" = 0|0 = 0|' "$generation" > "$w/generation.sh" || exit 1
    echo 'rach2.rootimage=made-up rach2.slot=candidate rach2.generation=candidate' > "$w/cmdline"
    RACH2_BOOTCTL=$w/bin/bootctl sh "$w/generation.sh" healthy > "$w/log" 2>&1
}

case_listing()
{
    why=
    installed
    was=$(selection)
    chmod 0444 "$pins"
    ! nixstage stage "$(sys t)" || why="stage passed with the pins unread"
    chmod 0755 "$pins"
    nixstage restore || why="restore failed: $(said)"
    [ -n "$why" ] || why=$(same "$was")
}

case_running()
{
    why=
    installed
    was=$(selection)
    nixstage stage "$(sys t)" || { why="stage failed: $(said)"; return; }
    chmod 0 "$(fs)/etc/rach2/generation"
    ! nixstage restore || why="restore passed with the running record unread"
    chmod 0644 "$(fs)/etc/rach2/generation"
    nixstage restore || why="restore failed: $(said)"
    [ -n "$why" ] || why=$(same "$was")
}

case_saved()
{
    why=
    installed
    was=$(selection)
    { nixstage stage "$(sys t)" && trial; } || { why="the trial failed: $(said)"; return; }
    chmod 0 "$data/nixos/before/records/generation.fallback"
    ! nixstage restore || why="restore passed with a saved record unread"
    chmod 0644 "$data/nixos/before/records/generation.fallback"
    nixstage restore || why="restore failed: $(said)"
    [ -n "$why" ] || why=$(same "$was")
}

# has SELECTION LINE ...: print what is not in SELECTION of the lines LINE.
has()
{
    h=$1
    shift
    for want; do
        printf '%s\n' "$h" | grep -qxF "$want" || echo "no '$want' in: $(echo "$h" | tr '\n' ';')"
    done
}

case_published()
{
    why=
    installed
    { nixstage stage "$(sys t)" && trial; } || { why="the trial failed: $(said)"; return; }
    # What rach2-generation publish does: the pin, then the record.
    { ln -sfn "$(sys d)" "$pins/candidate" && sys d > "$(fs)/etc/rach2/generation.candidate"; } || exit 1
    nixstage restore || { why="restore failed: $(said)"; return; }
    why=$(has "$(selection)" "generation $(sys r)" "generation.fallback $(sys f)" \
        "generation.candidate $(sys d)" "gcroots/rach2/running $(sys r)" \
        "gcroots/rach2/fallback $(sys f)" "gcroots/rach2/candidate $(sys d)" \
        "profiles/system system-1-link")
}

# collect_garbage: remove the profile's generations but the one it selects,
# then each path of the store that no link under gcroots or the profile leads
# to, as nix-collect-garbage -d does.
collect_garbage()
{
    s=$(readlink "$profiles/system") || exit 1
    for l in "$profiles"/system-*-link; do
        [ "${l##*/}" = "$s" ] || rm -f "$l" || exit 1
    done
    find "$data/nix/var/nix/gcroots" "$profiles" -type l -exec readlink '{}' ';' > "$w/live" || exit 1
    for p in "$data"/nix/store/*; do
        grep -qxF "/nix/store/${p##*/}" "$w/live" || rm -rf "$p" || exit 1
    done
}

case_collected()
{
    why=
    installed
    { ln -s "$(sys c)" "$pins/candidate" && sys c > "$(fs)/etc/rach2/generation.candidate"; } || exit 1
    was=$(selection)
    { nixstage stage "$(sys t)" && trial; } || { why="the trial failed: $(said)"; return; }
    collect_garbage
    nixstage restore || { why="restore failed: $(said)"; return; }
    why=$(same "$was")
    for k in r f c; do
        [ -d "$data$(sys "$k")" ] || why="$why $(sys "$k") was collected;"
    done
}

case_exchange()
{
    why=
    installed
    # A cut in the adoption of b, after its record and before its fallback's.
    { sys a > "$(fs)/etc/rach2/generation.previous" && sys b > "$(fs)/etc/rach2/generation" &&
        ln -sfn "$(sys a)" "$pins/previous" && ln -sfn "$(sys b)" "$pins/running"; } || exit 1
    { nixstage stage "$(sys t)" && trial; } || { why="the trial failed: $(said)"; return; }
    why=$(has "$(selection)" "generation $(sys t)" "generation.fallback $(sys b)")
    [ -z "$why" ] || return
    nixstage restore || { why="restore failed: $(said)"; return; }
    why=$(has "$(selection)" "generation $(sys b)" "generation.fallback $(sys a)" \
        "gcroots/rach2/running $(sys b)" "gcroots/rach2/fallback $(sys a)")
    ! selection | grep -q 'previous ' || why="$why the previous record or pin is back"
}

case_mark()
{
    why=
    machine
    # The image cannot be written after the mark.
    mkdir "$image.new" || exit 1
    ! nixstage stage "$(sys t)" || why="stage passed with no room for the image"
    grep -q 'did not arrive whole' "$w/log" || why="$why stage failed elsewhere: $(said)"
    rmdir "$image.new" || exit 1
    nixstage restore || why="restore failed: $(said)"
    # As stage.sh makes one.
    image_file "$image" "$(sys x)"
    nixstage have || why="have failed: $(said)"
    grep -qx 'image kept' "$w/log" || why="$why the next release replaces another installation's image"
    [ -z "$why" ] || return
    rm -f "$image" || exit 1
    { nixstage stage "$(sys t)" && nixstage restore && nixstage have; } || { why="it failed: $(said)"; return; }
    grep -qx 'image new' "$w/log" || why="the next release keeps the image of a release that did not commit it"
}

# left: print what the script left on the root, in memory and attached.
left()
{
    [ ! -s "$w/made" ] || echo "directories asked for on the root: $(sort -u "$w/made" | tr '\n' ' ')"
    for d in home shm; do
        l=$(find "$w/$d" ! -path "$w/$d")
        [ -z "$l" ] || echo "left in $d: $(echo "$l" | tr '\n' ' ')"
    done
    [ ! -s "$w/loop" ] || echo "left attached: $(cat "$w/loop")"
}

# holes: print what is wrong when the image has fewer blocks than its length
# needs.
holes()
{
    # shellcheck disable=SC2046 # the words are the image's blocks and bytes
    set -- $(stat -c '%b %s' "$image")
    [ $(($1 * 512)) -ge "$2" ] || echo "the image has blocks for $(($1 * 512)) of its $2 bytes"
}

# Every stop is tried on a machine that gets a new image, which `stage` mounts
# to set its time zone, and on one whose image stays.
case_root()
{
    for m in machine installed; do
        for when in '' 'mount -o' 'nix-store --load-db' 'nix-store --verify-path' 'nix-env -p' 'loopctl attach' \
            'mount -t' 'loopctl detach'; do
            "$m"
            was=$(selection 2> /dev/null)
            echo "$when" > "$w/at"
            root_zone=Asia/Bishkek nixstage stage "$(sys t)"
            s=$?
            : > "$w/at"
            why=$(left)
            [ "$s" -eq "$([ -z "$when" ] && echo 0 || echo 143)" ] || why="stage ended with $s: $(said) $why"
            [ -n "$why$when" ] || [ "$m" = installed ] || why=$(holes)
            [ -n "$why" ] || nixstage restore || why="restore failed: $(said)"
            [ -n "$why" ] || why=$(left)
            [ -n "$why" ] || [ "$m" = machine ] || why=$(same "$was")
            [ -z "$why" ] || { why="$m, ${when:+stopped after }${when:-whole}: $why"; return; }
        done
    done
}

[ $# -gt 0 ] || set -- listing running saved published collected exchange mark root
for c; do
    case $c in
        listing) case_listing ;;
        running) case_running ;;
        saved) case_saved ;;
        published) case_published ;;
        collected) case_collected ;;
        exchange) case_exchange ;;
        mark) case_mark ;;
        root) case_root ;;
        *) echo "test_nixstage: no case $c" >&2 && exit 2 ;;
    esac
    verdict "$c" "$why"
done
exit "$status"

#!/bin/sh
#
# rach2-generation: choose which NixOS generation the root image starts.
#
# Usage: rach2-generation publish PATH   start PATH once at the next boot
#        rach2-generation healthy        record that this boot passed its checks
#        rach2-generation rollback       start the fallback generation once
#        rach2-generation cancel         drop the candidate
#        rach2-generation status         print the records and their state
#
# The image holds up to three records in /etc/rach2, each one line with a
# generation's store path, as nix-init(8) reads them:
#
#   generation            the running generation, which a boot takes unless
#                         the boot entry names another: the last that passed
#                         its checks
#   generation.candidate  the one a switch published, tried for one boot
#   generation.fallback   the one that ran before the running one
#
# and, while the running one changes, generation.previous, the one that ran
# until then, which no boot takes. Each is pinned apart by a link of its name
# under PINS, a root of Nix's garbage collector, so that all stay bootable
# whatever happens to the system profile's links. /etc/rach2/health says how
# the last judged boots went, a line each: `healthy PATH TIME` and `failed PATH
# TIME`.
#
# The order of the writes is what a power cut tests. A generation is
# published in four steps, each on the disk before the next: its store paths,
# its pin, its record, and last the key of GRUB's block that takes the record
# for one boot (`bootctl generation candidate`). Cut anywhere before the
# last, the next boot starts the running generation. A candidate or a fallback
# that passed is adopted in the same way: the generation that ran before it is
# kept as the previous one, then the new one becomes the running one and the
# previous one the fallback, then the mark of a failed boot is cleared, and
# last the previous record goes. Cut between, the next boot starts whichever of
# the two the running record names, and both have passed; that boot's
# judgement finds the previous record and ends the exchange.
#
# RACH2_BOOTCTL names the bootctl to run, bootctl by default; NixOS's
# bootctl is systemd's, another program. Exit 0 on success, 1 having said why
# not on standard error, 2 for a wrong use.

set -uf
umask 022

RECORDS=/etc/rach2
PINS=/nix/var/nix/gcroots/rach2
LOCK=/run/rach2-generation.lock
BOOTCTL=${RACH2_BOOTCTL:-bootctl}
NL='
'

die() {
    echo "rach2-generation: $1" >&2
    exit 1
}

# record NAME: print the store path in record NAME, `running` being the
# image's own, and nothing for a record that is not there. One that is there
# and does not read, or is not one store path and its newline as nix-init(8)
# reads it, byte for byte, ends the command, which would otherwise take it for
# one that is not there or for a generation and change the others by that;
# since it runs in a shell of its own, the caller writes `x=$(record NAME) ||
# exit 1`. A NUL byte, which the shell drops from what a command prints, is
# read as a space, which no store path has. [ -e ] is false as well for a name
# whose inode does not read, so a name the directory lists is there.
record() {
    f=$(record_file "$1")
    if [ -e "$f" ]; then
        r=$(tr '\0' ' ' < "$f" && echo .) || die "the record $1 does not read"
        r=${r%.}
        case $r in
            *"$NL") r=${r%"$NL"} ;;
            *) die "the record $1 is not one store path and its newline" ;;
        esac
        store_path "$r" || die "the record $1 is not one store path and its newline"
        echo "$r"
    elif listed "$f"; then
        die "the record $1 does not read"
    fi
}

# listed FILE: whether RECORDS lists the name of FILE, a record in it.
listed() {
    names=$(ls -a "$RECORDS") || die "$RECORDS does not read"
    case $NL$names$NL in
        *"$NL${1##*/}$NL"*) return 0 ;;
    esac
    return 1
}

# store_path PATH: whether PATH is a store path as nix-init(8) takes one:
# /nix/store/, a hash of 32 characters of Nix's base-32 alphabet, a dash and a
# name of 1 to 211 letters, digits and `+-._?=` that does not begin with a dot.
store_path() {
    base=${1#/nix/store/}
    hash=${base%%-*}
    rest=${base#*-}
    [ "/nix/store/$hash-$rest" = "$1" ] && [ ${#hash} -eq 32 ] && [ ${#rest} -le 211 ] || return 1
    case $hash in
        *[!0123456789abcdfghijklmnpqrsvwxyz]*) return 1 ;;
    esac
    case $rest in
        "" | .* | *[!0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ+._?=-]*)
            return 1
            ;;
    esac
}

record_file() {
    case $1 in
        running) echo "$RECORDS/generation" ;;
        *) echo "$RECORDS/generation.$1" ;;
    esac
}

# write_file FILE: replace FILE, in RECORDS, by standard input, so that a
# power cut leaves the old file or the new one, whole. A directory named FILE
# fails it, where mv without -T would move the file into it. At the end of a
# pipe it runs in a shell of its own, which is all that `die` ends there, so the
# caller must end when it fails.
write_file() {
    { cat > "$RECORDS/.new" && sync "$RECORDS/.new" && mv -fT "$RECORDS/.new" "$1" &&
        sync "$RECORDS"; } || die "$1 could not be written"
}

# pin NAME PATH: keep PATH from the garbage collector as NAME. The link is
# renamed into place, since `ln -f` removes the old one before it makes the
# new. A directory of pins just made is named in its parent only once the
# parent is written: a cut before that leaves the directory on the disk with no
# name, which e2fsck -p will not mend.
pin() {
    { [ -d "$PINS" ] || { mkdir -p "$PINS" && sync "$PINS" "${PINS%/*}"; }; } ||
        die "$PINS could not be made"
    { ln -sfn "$2" "$PINS/.new" && mv -fT "$PINS/.new" "$PINS/$1" && sync "$PINS"; } ||
        die "$2 could not be kept from the garbage collector as $1"
}

# put NAME PATH: pin PATH as NAME, then write it as record NAME.
put() {
    pin "$1" "$2"
    printf '%s\n' "$2" | write_file "$(record_file "$1")" || exit 1
}

# drop NAME: remove record NAME, then its pin. Either may be missing, since a
# cut between a pin and its record leaves the pin alone. The removal is checked
# by the listing, as [ -e ] is false for a name whose inode does not read, and
# is on the disk before the pin goes, also when an earlier try removed the name
# and failed to write the directory.
drop() {
    f=$(record_file "$1")
    if listed "$f" || [ -e "$PINS/$1" ] || [ -L "$PINS/$1" ]; then
        { rm -f "$f" && ! listed "$f" && sync "$RECORDS"; } ||
            die "the record $1 could not be removed"
    fi
    rm -f "$PINS/$1" || die "the pin $1 could not be removed"
}

# repin NAME PATH: pin PATH as NAME unless it is pinned so already; nothing
# for an empty PATH, a record that is not there.
repin() {
    [ -z "$2" ] || [ "$(readlink "$PINS/$1")" = "$2" ] || pin "$1" "$2"
}

# read_line: read the boot line into `line`, once, since a later read that
# failed would be taken for a line without the word that is looked for. The
# line must end in the newline the kernel ends it with: one cut short may lack
# that word.
read_line() {
    line=$(cat /proc/cmdline && echo .) || die "/proc/cmdline does not read"
    line=${line%.}
    case $line in
        *"$NL") line=${line%"$NL"} ;;
        *) die "/proc/cmdline is not a whole line" ;;
    esac
    [ -n "$line" ] || die "/proc/cmdline is empty"
}

# boot_word PREFIX: print what follows PREFIX in the last word of the boot
# line that begins with it.
boot_word() {
    for w in $line; do
        case $w in "$1"*) echo "${w#"$1"}" ;; esac
    done | tail -n 1
}

# armed: print `candidate` or `fallback` when the next boot takes that
# record, `tried` and that name when a boot took one and nothing judged it, or
# `none`. A bootctl that gives no name armed the candidate.
armed() {
    a=$("$BOOTCTL" generation) || die "bootctl does not say what is armed"
    case $a in
        *": absent") echo none ;;
        *": empty"*": fallback") echo tried fallback ;;
        *": empty"*) echo tried candidate ;;
        *) echo "${a##*: }" ;;
    esac
}

on_image() {
    [ -n "$(boot_word rach2.rootimage=)" ] && [ -f "$RECORDS/generation" ]
}

need_image() {
    [ "$(id -u)" = 0 ] || die "only root may do this"
    read_line
    on_image || die "this system was not started from a root image"
    { exec 9> "$LOCK" && flock 9; } || die "$LOCK could not be locked"
}

# check_generation PATH: refuse what nix-init would not start.
check_generation() {
    case $1 in
        /nix/store/*/*) die "$1 is inside a store path and not one" ;;
    esac
    store_path "$1" || die "$1 is not a store path"
    { [ -f "$1/init" ] && [ -x "$1/init" ]; } || die "$1 has no init to start"
    [ ! -e "$1/prepare-root" ] ||
        die "$1 was built for an initrd; its configuration needs boot.initrd.enable = false"
}

# adopt PATH: make PATH, which passed, the running generation, and the one
# that ran before it the fallback. `settle` ends what a power cut leaves of it.
adopt() {
    [ "$1" != "$running" ] || return 0
    put previous "$running"
    put running "$1"
    put fallback "$running"
}

# settle: mend what a power cut, or a step that failed, left of a change of
# the records, before any command removes a record or a pin by them, and set
# `running`, `candidate`, `fallback` and `previous` to the records. Each is
# read before any is changed. An exchange is ended when the new running
# generation had its record: the previous record names another generation,
# which becomes the fallback, and `adopted` is set. Left before that, it has
# not begun for a boot. Then each record gets its pin back where a cut fell
# between the pin of another generation and the record, as one in the running
# record's place leaves the running generation pinned only as the previous one.
settle() {
    adopted=
    running=$(record running) || exit 1
    candidate=$(record candidate) || exit 1
    fallback=$(record fallback) || exit 1
    previous=$(record previous) || exit 1
    if [ -n "$previous" ] && [ "$previous" != "$running" ]; then
        put fallback "$previous"
        fallback=$previous
        adopted=1
    fi
    repin running "$running"
    repin candidate "$candidate"
    repin fallback "$fallback"
    repin previous "$previous"
}

# forget_previous: drop the previous record, once the exchange is ended and
# nothing is left to judge by it.
forget_previous() {
    drop previous
}

publish() {
    need_image
    new=$(readlink -f "$1") || die "$1 is not there"
    check_generation "$new"
    settle
    "$BOOTCTL" generation none > /dev/null || die "bootctl could not take back the last candidate"
    forget_previous
    if [ "$new" = "$running" ]; then
        drop candidate
        echo "rach2-generation: $new is the running generation; the next boot starts it"
        return
    fi
    # The whole file system, since the paths this one needs are many.
    sync -f /nix/store || die "the store could not be written to the disk"
    put candidate "$new"
    "$BOOTCTL" generation candidate > /dev/null ||
        die "$new is recorded, but bootctl did not arm it; the next boot starts $running"
    echo "rach2-generation: the next boot tries $new once, and $running after it unless \
it passes its checks"
}

# The judgement of this boot. A candidate or a fallback that ran becomes the
# running generation; it is adopted once, while GRUB's block has the empty key
# of a record that was tried. One that was tried, when the image's own record
# is what runs now, did not come up. A previous record that `settle` found to
# be another's than the running one says that the tried one was adopted
# already, before a cut or a step that failed: whatever arms a record drops it
# first. A candidate that was tried is dropped, and so is one whose publishing
# was cut off before it was armed, or that a rollback took the place of, once
# the health record names it if it failed, since until then only its record
# does. The health record is a report: one that does not read loses its last
# failure, and is written whole again.
healthy() {
    need_image
    [ "$(boot_word rach2.slot=)" != fallback ] || {
        "$BOOTCTL" booted || die "bootctl could not clear the mark of a failed boot"
        echo "rach2-generation: the previous kernel runs this system; nothing is recorded"
        return
    }
    [ "$(boot_word rach2.slot=)" = candidate ] || {
        echo "rach2-generation: a trial of the root image; nothing is recorded"
        return
    }
    name=$(boot_word rach2.generation=)
    state=$(armed) || exit 1
    settle
    now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    failed=$(sed -n 's/^failed //p' "$RECORDS/health" 2> /dev/null)
    [ -n "$adopted" ] || case ${name:-running}:$state in
        candidate:tried* | fallback:tried*)
            this=$(record "$name") || exit 1
            [ -n "$this" ] || die "the record $name, which this boot took, is not there"
            adopt "$this"
            ;;
        running:tried*)
            this=$(record "${state#tried }") || exit 1
            [ -z "$this" ] || {
                failed="$this $now"
                echo "rach2-generation: $this did not come up; $running runs"
            }
            ;;
    esac
    running=$(record running) || exit 1
    [ "${failed%% *}" != "$running" ] || failed=
    {
        echo "healthy $running $now"
        [ -z "$failed" ] || echo "failed $failed"
    } | write_file "$RECORDS/health" || exit 1
    case ${name:-running}:$state in
        candidate:tried* | fallback:tried* | running:tried* | running:none)
            drop candidate
            ;;
    esac
    # After the records, since it clears the mark that this boot is not proved.
    "$BOOTCTL" booted || die "bootctl could not clear the mark of a failed boot"
    # And this after the mark, since a boot that finds both judges by it.
    forget_previous
    echo "rach2-generation: healthy: $running"
}

rollback() {
    need_image
    settle
    [ -n "$fallback" ] || die "there is no fallback generation"
    check_generation "$fallback"
    forget_previous
    "$BOOTCTL" generation fallback > /dev/null || die "bootctl did not arm the fallback"
    echo "rach2-generation: the next boot tries $fallback once, and $running after it unless \
it passes its checks"
}

cancel() {
    need_image
    running=$(record running) || exit 1
    "$BOOTCTL" generation none > /dev/null || die "bootctl could not take back the candidate"
    drop candidate
    echo "rach2-generation: the next boot starts $running"
}

status() {
    read_line
    on_image || die "this system was not started from a root image"
    state=$(armed) || exit 1
    for name in running candidate fallback; do
        path=$(record "$name") || exit 1
        echo "$name: ${path:-none}"
    done
    echo "booted: $(n=$(boot_word rach2.generation=); echo "${n:-running}")"
    case $state in none | tried*) state=running ;; esac
    echo "next boot: $state"
    [ ! -f "$RECORDS/health" ] || cat "$RECORDS/health"
}

case "${1:-} $#" in
    "publish 2") publish "$2" ;;
    "healthy 1") healthy ;;
    "rollback 1") rollback ;;
    "cancel 1") cancel ;;
    "status 1") status ;;
    *)
        echo "usage: rach2-generation publish PATH | healthy | rollback | cancel | status" >&2
        exit 2
        ;;
esac

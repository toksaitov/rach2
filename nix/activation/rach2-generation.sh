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
# Each is pinned apart by a link of its name under PINS, a root of Nix's
# garbage collector, so that all three stay bootable whatever happens to the
# system profile's links. /etc/rach2/health says how the last judged boots
# went, a line each: `healthy PATH TIME` and `failed PATH TIME`.
#
# The order of the writes is what a power cut tests. A generation is
# published in four steps, each on the disk before the next: its store paths,
# its pin, its record, and last the key of GRUB's block that takes the record
# for one boot (`bootctl generation candidate`). Cut anywhere before the
# last, the next boot starts the running generation. A candidate that passed
# is adopted in the same way: the generation that ran before it becomes the
# fallback, then the candidate the running one, and only then is the mark of
# a failed boot cleared. Cut between, the next boot starts whichever of the
# two the running record names, and both have passed.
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

die() {
    echo "rach2-generation: $1" >&2
    exit 1
}

# record NAME: print the store path in record NAME, `running` being the
# image's own; nothing for a record that is not there.
record() {
    f=$(record_file "$1")
    [ ! -f "$f" ] || cat "$f"
}

record_file() {
    case $1 in
        running) echo "$RECORDS/generation" ;;
        *) echo "$RECORDS/generation.$1" ;;
    esac
}

# write_file FILE: replace FILE, in RECORDS, by standard input, so that a
# power cut leaves the old file or the new one, whole.
write_file() {
    { cat > "$RECORDS/.new" && sync "$RECORDS/.new" && mv -f "$RECORDS/.new" "$1" &&
        sync "$RECORDS"; } || die "$1 could not be written"
}

# put NAME PATH: pin PATH as NAME, then write it as record NAME. A directory
# of pins just made is named in its parent only once the parent is written:
# a cut before that leaves the directory on the disk with no name, which
# e2fsck -p will not mend.
put() {
    { [ -d "$PINS" ] || { mkdir -p "$PINS" && sync "$PINS" "${PINS%/*}"; }; } ||
        die "$PINS could not be made"
    { ln -sfn "$2" "$PINS/$1" && sync "$PINS"; } ||
        die "$2 could not be kept from the garbage collector as $1"
    printf '%s\n' "$2" | write_file "$(record_file "$1")"
}

# drop NAME: remove record NAME, then its pin.
drop() {
    { rm -f "$(record_file "$1")" && sync "$RECORDS" && rm -f "$PINS/$1"; } ||
        die "the record $1 could not be removed"
}

# boot_word PREFIX: print what follows PREFIX in the last word of the boot
# line that begins with it.
boot_word() {
    # shellcheck disable=SC2013 # the line's words are wanted, not its lines
    for w in $(cat /proc/cmdline); do
        case $w in "$1"*) echo "${w#"$1"}" ;; esac
    done | tail -n 1
}

# armed: print `candidate` or `fallback` when the next boot takes that
# record, `tried` when a boot took one and nothing judged it, or `none`.
armed() {
    a=$("$BOOTCTL" generation) || die "bootctl does not say what is armed"
    case $a in
        *": absent") echo none ;;
        *": empty"*) echo tried ;;
        *) echo "${a##*: }" ;;
    esac
}

on_image() {
    [ -n "$(boot_word rach2.rootimage=)" ] && [ -f "$RECORDS/generation" ]
}

need_image() {
    [ "$(id -u)" = 0 ] || die "only root may do this"
    on_image || die "this system was not started from a root image"
    { exec 9> "$LOCK" && flock 9; } || die "$LOCK could not be locked"
}

# check_generation PATH: refuse what nix-init would not start.
check_generation() {
    case $1 in
        /nix/store/*/*) die "$1 is inside a store path and not one" ;;
        /nix/store/?*-?*) ;;
        *) die "$1 is not a store path" ;;
    esac
    { [ -f "$1/init" ] && [ -x "$1/init" ]; } || die "$1 has no init to start"
    [ ! -e "$1/prepare-root" ] ||
        die "$1 was built for an initrd; its configuration needs boot.initrd.enable = false"
}

publish() {
    need_image
    new=$(readlink -f "$1") || die "$1 is not there"
    check_generation "$new"
    "$BOOTCTL" generation none > /dev/null || die "bootctl could not take back the last candidate"
    if [ "$new" = "$(record running)" ]; then
        drop candidate
        echo "rach2-generation: $new is the running generation; the next boot starts it"
        return
    fi
    # The whole file system, since the paths this one needs are many.
    sync -f /nix/store || die "the store could not be written to the disk"
    put candidate "$new"
    "$BOOTCTL" generation candidate > /dev/null ||
        die "$new is recorded, but bootctl did not arm it; the next boot starts $(record running)"
    echo "rach2-generation: the next boot tries $new once, and $(record running) after it unless \
it passes its checks"
}

# The judgement of this boot. A candidate or a fallback that ran becomes the
# running generation; it is adopted once, while GRUB's block has the empty key
# of a record that was tried. A candidate that was tried, when the image's own
# record is what runs now, did not come up, and is dropped; so is one whose
# publishing was cut off before it was armed.
healthy() {
    need_image
    [ "$(boot_word rach2.slot=)" = candidate ] || {
        echo "rach2-generation: a trial of the root image; nothing is recorded"
        return
    }
    name=$(boot_word rach2.generation=)
    state=$(armed) || exit 1
    running=$(record running)
    now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    failed=$(sed -n 's/^failed //p' "$RECORDS/health" 2> /dev/null)
    this=$(record "${name:-candidate}")
    case ${name:-running}:$state in
        candidate:tried)
            [ "$this" = "$running" ] || put fallback "$running"
            put running "$this"
            drop candidate
            ;;
        fallback:tried)
            put running "$this"
            [ "$this" = "$running" ] || put fallback "$running"
            ;;
        running:tried)
            [ -z "$this" ] || {
                failed="$this $now"
                echo "rach2-generation: $this did not come up; $running runs"
                drop candidate
            }
            ;;
        running:none) [ -z "$this" ] || drop candidate ;;
    esac
    running=$(record running)
    [ "${failed%% *}" != "$running" ] || failed=
    {
        echo "healthy $running $now"
        [ -z "$failed" ] || echo "failed $failed"
    } | write_file "$RECORDS/health"
    # Last, since it clears the mark that this boot is not proved.
    "$BOOTCTL" booted || die "bootctl could not clear the mark of a failed boot"
    echo "rach2-generation: healthy: $running"
}

rollback() {
    need_image
    old=$(record fallback)
    [ -n "$old" ] || die "there is no fallback generation"
    check_generation "$old"
    "$BOOTCTL" generation fallback > /dev/null || die "bootctl did not arm the fallback"
    echo "rach2-generation: the next boot tries $old once, and $(record running) after it unless \
it passes its checks"
}

cancel() {
    need_image
    "$BOOTCTL" generation none > /dev/null || die "bootctl could not take back the candidate"
    drop candidate
    echo "rach2-generation: the next boot starts $(record running)"
}

status() {
    on_image || die "this system was not started from a root image"
    for name in running candidate fallback; do
        path=$(record "$name")
        echo "$name: ${path:-none}"
    done
    echo "booted: $(n=$(boot_word rach2.generation=); echo "${n:-running}")"
    echo "next boot: $(a=$(armed); case $a in none | tried) echo running ;; *) echo "$a" ;; esac)"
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

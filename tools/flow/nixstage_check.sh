#!/bin/sh
# nixstage_check.sh: try what nixstage.sh does to a machine's generations and
# store on a made-up data partition in a scratch directory, with no machine.
#
# Usage: sh tools/flow/nixstage_check.sh [CASE ...]
#
# Each case runs in a mount namespace of its own (unshare -rm) with a
# directory of its own under TMPDIR, build/tmp by default, as /nix/store, and
# loads the functions of nixstage.sh with /data, /etc/rach2 and /run moved
# into that directory, an on_data that passes and an `inside` that runs its
# program as it is. Its machine has generations 1 and 2 of the system profile,
# 2 the profile's own, running and pinned, and generation 1 of the profile
# system-backup; its nix-store collects nothing, and generation 2's verifies
# every path. The cases, all by default:
#
#   profile    collect expires generation 1 and keeps system-backup's
#   unread     collect keeps generation 1 when a record selects it whose
#              inode does not read, which `there` finds not there
#   grep       collect expires nothing when grep cannot read what is selected
#   list       judge refuses a list of the store's paths that does not read
#              whole, and list_paths a closure that has a line of no path or
#              lacks the system
#   writeback  keep fails when the removal of the mark `unfinished` did not
#              reach the disk, as syncfs(2) says and sync(2) does not
#   record     the readers of the image's records, nixstage.sh's and that of
#              rach2-generation under bash, as it is installed, refuse a store
#              path followed by a NUL byte and a newline, as nix-init does
#
# Each prints `check: CASE: pass` or `check: CASE: fail: WHY`. Exit 0 when all
# pass, 1 when one fails, 2 for a wrong use. Needs unshare and a /nix/store.

# shellcheck disable=SC2329 # the cases are called by name, at the end
CASES="profile unread grep list writeback record"
here=$(cd "$(dirname "$0")" && pwd -P)

# machine: make the case's machine in $t, and $t/nixstage.sh, the functions of
# nixstage.sh with its paths moved there.
machine()
{
    p=$t/data/nix/var/nix/profiles
    g1=/nix/store/11111111111111111111111111111111-nixos-system-1
    g2=/nix/store/22222222222222222222222222222222-nixos-system-2
    gb=/nix/store/33333333333333333333333333333333-nixos-system-b
    mkdir -p "$g1" "$g2" "$gb" "$p" "$t/data/nix/var/nix/gcroots/rach2" "$t/data/nixos" \
        "$t/etc/rach2" "$t/run" "$t/bin" &&
        ln -s "$g1" "$p/system-1-link" && ln -s "$g2" "$p/system-2-link" &&
        ln -s system-2-link "$p/system" && ln -s "$gb" "$p/system-backup-1-link" &&
        ln -s system-backup-1-link "$p/system-backup" &&
        ln -s "$g2" "$t/data/nix/var/nix/gcroots/rach2/running" &&
        echo "$g2" > "$t/etc/rach2/generation" && ln -s "$g2" "$t/run/current-system" &&
        printf '#!/bin/sh\necho "0 store paths deleted, 0.00 MiB freed"\n' > "$t/bin/nix-store" &&
        chmod 755 "$t/bin/nix-store" &&
        sed -e '/^case "${1:-} $#" in$/,$d' -e "s|/data|$t/data|g" -e "s|/run|$t/run|g" \
            -e "s|\\([^t]\\)/etc/rach2|\\1$t/etc/rach2|g" "$here/nixstage.sh" > "$t/nixstage.sh"
}

# nixstage FUNCTION [ARG ...]: run FUNCTION of nixstage.sh on the case's
# machine, with the commands of $t/bin first, its output in $t/out. The
# commands in `more` run after the functions are loaded.
nixstage()
{
    (
        PATH=$t/bin:$PATH
        . "$t/nixstage.sh"
        on_data() { :; }
        inside() { "$@"; }
        eval "${more:-}"
        "$@"
    ) > "$t/out" 2>&1
}

# reader NAME: run rach2-generation's reader of its record NAME under bash on
# the case's machine, its output in $t/out.
reader()
{
    # shellcheck disable=SC2016 # bash expands it
    bash -c '. "$1/generation.sh" && RECORDS=$1/etc/rach2 && record "$2"' sh "$t" "$1" > "$t/out" 2>&1
}

# has NAME ...: fail unless the profiles still have each link NAME.
has()
{
    for n; do
        [ -L "$p/$n" ] || { echo "the link $n is gone: $(tail -n 1 "$t/out")"; return 1; }
    done
}

case_profile()
{
    nixstage collect || { echo "collect failed: $(tail -n 1 "$t/out")"; return 1; }
    [ ! -L "$p/system-1-link" ] || { echo "generation 1 was not expired"; return 1; }
    has system-2-link system system-backup-1-link system-backup
}

case_unread()
{
    echo "$g1" > "$t/etc/rach2/generation.fallback"
    # shellcheck disable=SC2016 # nixstage expands it
    more='there() { [ "${1##*/}" != generation.fallback ] && { [ -e "$1" ] || [ -L "$1" ]; }; }'
    nixstage collect
    has system-1-link system-2-link
}

case_grep()
{
    real=$(command -v grep) || return 1
    cat > "$t/bin/grep" << EOF || return 1
#!/bin/sh
[ "\$1" != -qxF ] || { echo "grep: \$3: input/output error" >&2; exit 2; }
exec $real "\$@"
EOF
    chmod 755 "$t/bin/grep" || return 1
    ! nixstage collect || { echo "collect passed"; return 1; }
    has system-1-link system-2-link
}

case_list()
{
    s=$t/data/nixos/stage
    # shellcheck disable=SC2016 # the made-up nix-store expands it
    mkdir -p "$s" "$g2/sw/bin" &&
        printf '#!/bin/sh\n[ "$1" = --verify-path ]\n' > "$g2/sw/bin/nix-store" &&
        chmod 755 "$g2/sw/bin/nix-store" && echo "$g1" > "$s/paths" || return 1
    more="top=$g2 count=2"
    ! nixstage judge || { echo "judge passed with 1 of the 2 paths"; return 1; }
    rm "$s/paths" || return 1
    ! nixstage judge || { echo "judge passed with no list"; return 1; }
    printf '1 1 %s\n1 1 %s\n' "$g1" "$g2" > "$s/closure" || return 1
    more="top=$g2; list_paths"
    nixstage judge || { echo "judge refused the whole list: $(tail -n 1 "$t/out")"; return 1; }
    printf '1 1 %s\n1 1\n1 1 %s\n' "$g1" "$g2" > "$s/closure" || return 1
    ! nixstage judge || { echo "list_paths took a line of no path"; return 1; }
    printf '1 1 %s\n' "$g1" > "$s/closure" || return 1
    ! nixstage judge || { echo "list_paths took a closure without the system"; return 1; }
}

case_writeback()
{
    echo made-up > "$t/data/nixos/unfinished" &&
        cat > "$t/bin/sync" << 'EOF' && chmod 755 "$t/bin/sync" || return 1
#!/bin/sh
[ $# -eq 0 ] || { echo "sync: error syncing '$2': input/output error" >&2; exit 1; }
EOF
    ! nixstage keep || { echo "keep passed"; return 1; }
}

case_record()
{
    f=$t/etc/rach2/generation.previous
    sed '/^case "${1:-} $#" in$/,$d' "$here/../../nix/activation/rach2-generation.sh" > "$t/generation.sh" &&
        echo "$g1" > "$f" || return 1
    { nixstage record "$f" && [ "$(cat "$t/out")" = "$g1" ]; } ||
        { echo "nixstage.sh refused a whole record: $(tail -n 1 "$t/out")"; return 1; }
    { reader previous && [ "$(cat "$t/out")" = "$g1" ]; } ||
        { echo "rach2-generation refused a whole record: $(tail -n 1 "$t/out")"; return 1; }
    printf '%s\0\n' "$g1" > "$f" || return 1
    ! nixstage record "$f" || { echo "nixstage.sh took a record with a NUL byte"; return 1; }
    ! reader previous || { echo "rach2-generation took a record with a NUL byte"; return 1; }
}

if [ "${1:-}" = --in ]; then
    t=$3
    { mount --bind "$t/store" /nix/store && machine; } || exit 1
    "case_$2"
    exit
fi
for c; do
    case " $CASES " in
        *" $c "*) ;;
        *)
            echo "usage: sh tools/flow/nixstage_check.sh [$(echo "$CASES" | sed 's/ / | /g') ...]" >&2
            exit 2
            ;;
    esac
done
# shellcheck disable=SC2086 # the cases are words
[ $# -gt 0 ] || set -- $CASES
work=''
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
: "${TMPDIR:=$here/../../build/tmp}"
{ mkdir -p "$TMPDIR" && work=$(mktemp -d "$TMPDIR/nixstage.XXXXXX"); } || exit 1
status=0
for c; do
    t=$work/$c
    mkdir "$t" "$t/store" || exit 1
    if why=$(unshare -rm sh "$0" --in "$c" "$t" 2>&1); then
        echo "check: $c: pass"
    else
        echo "check: $c: fail: $(echo "$why" | tail -n 1)"
        status=1
    fi
done
exit $status

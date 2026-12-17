#!/bin/sh
# test_nixcheck.sh: cases of nixcheck.sh on an account and a machine made up
# here, for the faults that a release's own machine does not show.
#
#   login    the test account's login prints the path of its home and stops;
#            fuse and apps fail and the home stays
#   history  packages passes, and the account's profile keeps its generations,
#            whether or not the selected one has the program of the check
#   route    docker passes when another route follows the default one, and
#            fails when there is no default route or no table
#
# Usage: sh tools/flow/test_nixcheck.sh [SCRIPT]
#
# SCRIPT is the nixcheck.sh to judge, by default the one beside this file. It
# runs as the caller, with its paths under /run and /tmp moved to a scratch
# directory, where programs stand in for runuser, docker and systemctl. Nix is
# the host's own, with a coreutils in its store. Each case prints
# `test_nixcheck: CASE: pass` or its failure, and the status is 1 after any.

script=${1:-$(dirname "$0")/nixcheck.sh}
mkdir -p "${TMPDIR:-build/tmp}" || exit 1
w=$(mktemp -d "$(cd "${TMPDIR:-build/tmp}" && pwd)/nixcheck.XXXXXX") || exit 1
trap 'rm -rf "$w"' EXIT
trap 'exit 1' HUP INT TERM
bin=$w/run/wrappers/bin
home=$w/home
status=0
NIX_CONFIG='experimental-features = nix-command flakes'
export NIX_CONFIG

# verdict CASE [FAILURE]: print the case's outcome.
verdict()
{
    if [ -z "${2:-}" ]; then
        echo "test_nixcheck: $1: pass"
    else
        echo "test_nixcheck: $1: failed: $2"
        status=1
    fi
}

# check VERB: run the script's VERB, its output to $w/log.
check()
{
    sh "$w/nixcheck.sh" "$1" > "$w/log" 2>&1
}

# program NAME: make the program NAME of the machine from standard input.
program()
{
    { echo '#!/bin/sh'; cat; } > "$bin/$1" && chmod +x "$bin/$1"
}

mkdir -p "$bin" "$home" "$w/run/current-system/sw/bin" "$w/a-fuse-overlayfs-1/bin" || exit 1
sed -e "s|/tmp/nixcheck|$w/nixcheck|g" -e "s|/run/|$w/run/|g" \
    -e "s|^user='test'|user=$(id -un)|" "$script" > "$w/nixcheck.sh" || exit 1
ln -s "$(command -v bash)" "$w/run/current-system/sw/bin/bash"
echo '[ "$*" != -u ] || { echo 0; exit; }; exec /usr/bin/id "$@"' | program id
echo 'exit 0' | program systemctl
echo "echo $w/a-fuse-overlayfs-1" | program nix-store
echo 'exit 1' | program ../../../a-fuse-overlayfs-1/bin/fuse-overlayfs

# The account's login shell, which while $w/stops is there says where it is
# and runs no command.
program runuser << EOF2
HOME=$home
export HOME
[ ! -e $w/stops ] || { echo $home; exit 0; }
cd && exec sh -c "\$4"
EOF2

# A container has the routes of $w/route, and is killed for its memory.
program docker << EOF2
for last; do :; done
case "\$1 \$*" in
    import*) cat > /dev/null ;;
    run*200000000*) exit 137 ;;
    run*) exec bash -c "\$(printf '%s\n' "\$last" | sed 's|/proc/net/route|$w/route|')" ;;
esac
EOF2

why=
touch "$w/stops"
for verb in fuse apps; do
    mkdir -p "$home" && echo saved > "$home/save"
    ! check "$verb" || why="$verb passed"
    grep -q "^nixcheck: $verb: " "$w/log" || why="$verb did not run: $(tail -n 1 "$w/log")"
    [ -f "$home/save" ] || why="$verb removed the account's home"
done
rm -f "$w/stops"
mkdir -p "$home"
verdict login "$why"

why=
true=$(find /nix/store -maxdepth 1 -name '*-coreutils-[0-9]*' -exec test -x '{}/bin/true' \; -print -quit)
ln -s "$true/bin/true" "$w/run/current-system/sw/bin/true"
# profile WORDS: run `nix profile WORDS` on the account's own profile.
profile()
{
    HOME=$home nix profile "$@" > "$w/log" 2>&1
}
# generations: print the generations of the account's profile.
generations()
{
    find "$home/.local/state/nix/profiles" -type l -printf '%f %l\n' | sort
}
if [ -z "$true" ] || ! profile add --offline "$true" || ! profile remove "$true"; then
    why="no profile could be made: $(tail -n 1 "$w/log")"
else
    generations > "$w/before"
    check packages || why="it failed: $(tail -n 1 "$w/log")"
    generations | cmp -s - "$w/before" || why="the account's generations changed"
    profile add --offline "$true" || why="the program could not be added"
    generations > "$w/before"
    [ -n "$why" ] || check packages || why="it failed with the program there: $(tail -n 1 "$w/log")"
    [ -n "$why" ] || generations | cmp -s - "$w/before" || why="the account's generations changed"
fi
verdict history "$why"

why=
printf 'Iface\tDestination\neth0\t00000000\neth0\t000011AC\n' > "$w/route"
check docker || why="a route after the default one: $(tail -n 1 "$w/log")"
printf 'Iface\tDestination\neth0\t000011AC\n' > "$w/route"
! check docker || why='it passed without a default route'
rm "$w/route"
! check docker || why='it passed without a table'
verdict route "$why"
exit "$status"

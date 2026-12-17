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
#   desktop  in a namespace of its own, where the caller is root: trial.sh
#            finds the account's /etc/shadow line with the hash of the
#            password it was given and an empty home, and is told of no GPU of
#            Intel's; after it passes, and after it fails, which the last line
#            names, nothing is mounted, and /etc/shadow, the home, the login
#            window's last account, the volume and the light are as before
#
# Usage: sh tools/flow/test_nixcheck.sh [SCRIPT]
#
# SCRIPT is the nixcheck.sh to judge, by default the one beside this file. It
# runs as the caller, with its paths under /run and /tmp, and the files of the
# machine that desktop reads and puts back, moved to a scratch directory, where
# programs stand in for runuser, docker, systemctl, loginctl, getent, chown and
# the programs that desktop is given. Nix is the host's own, with a coreutils
# in its store, and desktop runs under unshare -rm, which needs a kernel that
# gives an ordinary user a mount namespace. Each case prints `test_nixcheck:
# CASE: pass` or its failure, and the status is 1 after any.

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
    -e "s|/etc/shadow|$w/etc/shadow|g" -e "s|/var/lib/rach2-greeter|$w/greeter|g" \
    -e "s|/sys/class/backlight|$w/backlight|g" -e "s|/sys/bus/pci/devices|$w/pci|g" \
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

# The desktop's case runs last, since its programs stand in for chown and
# systemctl too. trial.sh stands in for itself: it judges what the check gives
# it and changes what the real one changes.
why=
me=$(id -un)
acct=$w/acct
tools=$w/run/rach2-checks
mkdir -p "$acct" "$w/etc" "$w/greeter/.cache/rach2-greeter" "$w/backlight/panel" "$w/pci/0000:00:02.0" \
    "$tools/bin" "$tools/share/rach2-checks" || exit 1
echo kept > "$acct/own"
printf '%s\n' 'root:!:1::::::' "$me:\$6\$old\$hash:1::::::" > "$w/etc/shadow"
echo alice > "$w/greeter/.cache/rach2-greeter/last"
echo 937 > "$w/backlight/panel/brightness"
echo 0x8086 > "$w/pci/0000:00:02.0/vendor"
echo 0x030000 > "$w/pci/0000:00:02.0/class"
for f in "$w/etc/shadow" "$w/greeter/.cache/rach2-greeter/last" "$w/backlight/panel/brightness"; do
    cp "$f" "$f.before" || exit 1
done
echo "echo $me:x:1099:100::$acct:/bin/sh" | program getent
# shellcheck disable=SC2016 # the program's own words
echo 'case $1 in show-user) exit 1 ;; esac' | program loginctl
echo "echo \"\$*\" >> $w/systemctl.log; case \$1 in is-active) exit 3 ;; esac" | program systemctl
echo 'exit 0' | program chown
cat > "$tools/bin/mkpasswd" << 'EOF2'
#!/bin/sh
read -r p && echo "h$p"
EOF2
cat > "$tools/bin/guest-python" << EOF2
#!/bin/sh
case \$2 in *0x80044D00*) echo 257 ;; *) echo "\$3" > $w/volume ;; esac
EOF2
cat > "$tools/share/rach2-checks/trial.sh" << EOF2
[ "\$(sed -n 's/^$me:\([^:]*\):.*/\1/p' $w/etc/shadow)" = "h\$1" ] && [ -n "\$1" ] ||
    { echo 'trial: login: fail: no such password in /etc/shadow'; exit 1; }
[ -z "\$(find $acct -mindepth 1)" ] || { echo 'trial: login: fail: the home is not empty'; exit 1; }
echo "\${RACH2_TRIAL_RENDERER:-hd} \$RACH2_TRIAL_PATH" > $w/trial.env
echo trial > $acct/made
echo $me > $w/greeter/.cache/rach2-greeter/last
echo 1 > $w/backlight/panel/brightness
exec sh $w/trial.end
EOF2
chmod +x "$tools/bin/mkpasswd" "$tools/bin/guest-python"
# desktop_run: run desktop in a namespace and print, after its own output, what
# it left mounted under the scratch directory.
desktop_run()
{
    # shellcheck disable=SC2016 # the namespace's shell expands it
    unshare -rm sh -c 'sh "$1/nixcheck.sh" desktop; echo "status $?"; grep -c " $1" /proc/self/mounts' sh "$w" \
        > "$w/log" 2>&1
}
# restored: print what of the account and the machine the run did not put back.
restored()
{
    for f in "$w/etc/shadow" "$w/greeter/.cache/rach2-greeter/last" "$w/backlight/panel/brightness"; do
        cmp -s "$f" "$f.before" || echo "$f changed"
    done
    held=$(find "$acct" -mindepth 1 -printf '%f ')
    [ "$held" = 'own ' ] || echo "the home holds $held"
    [ "$(cat "$w/volume" 2> /dev/null)" = 257 ] || echo "the volume was not written back"
    grep -qx 'restart desktop-greeter.service' "$w/systemctl.log" || echo "the login window was not restarted"
    for d in "$w"/run/nixcheck.* "$w"/nixcheck-home.*; do
        [ ! -e "$d" ] || echo "$d stayed"
    done
    rm -f "$w/volume" "$w/systemctl.log"
}
echo 'echo "trial: passed"' > "$w/trial.end"
desktop_run
said=$(restored)
if ! grep -qx 'status 0' "$w/log" || ! grep -qx 'nixcheck: desktop: ok' "$w/log"; then
    why="it failed: $(grep -v '^[0-9]*$' "$w/log" | tail -n 2 | tr '\n' ' ')"
elif [ "$(tail -n 1 "$w/log")" != 0 ]; then
    why="it left $(tail -n 1 "$w/log") mounts"
elif [ -n "$said" ]; then
    why="after a pass: $said"
elif [ "$(cat "$w/trial.env")" != "hd $tools/bin" ]; then
    why="trial.sh was given $(cat "$w/trial.env")"
fi
rm "$w/pci/0000:00:02.0/vendor"
printf 'echo "trial: codec: fail: 3 requests"\nexit 1\n' > "$w/trial.end"
desktop_run
said=$(restored)
if [ -z "$why" ]; then
    if ! grep -qx 'status 1' "$w/log" ||
        [ "$(tail -n 3 "$w/log" | head -n 1)" != 'nixcheck: desktop: trial: codec: fail: 3 requests' ]; then
        why="a failure ended otherwise: $(tail -n 3 "$w/log" | tr '\n' ' ')"
    elif [ "$(tail -n 1 "$w/log")" != 0 ]; then
        why="it left $(tail -n 1 "$w/log") mounts after a failure"
    elif [ -n "$said" ]; then
        why="after a failure: $said"
    elif ! grep -q '^nixcheck: desktop: left out: .*no GPU of Intel' "$w/log" ||
        [ "$(cat "$w/trial.env")" != "llvmpipe $tools/bin" ]; then
        why="without an Intel GPU it did not leave the GPU out: $(cat "$w/trial.env")"
    fi
fi
verdict desktop "$why"
exit "$status"

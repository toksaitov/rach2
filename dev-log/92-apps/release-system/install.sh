#!/bin/sh
#
# install.sh: install the fix-up of the release 5abdd7f231 on the LENOVO: the
# system 32cf2zjg with the kernel f10c39b0fe56 in the place of jvx87vp0 with
# 5a2a9b70ff62. The new system's paths and the kernel's file KERNEL are on the
# machine already. It sends step.sh there, whose header has the verbs.
#
# Usage: install.sh before KERNEL DAY
#        install.sh install KERNEL DAY
#        install.sh check
#        install.sh commit
#        install.sh accept COMMIT
#        install.sh undo
#
# In this order, with a restart that a person gives by hand, `systemctl reboot`,
# at each R: before, install, R, check, commit, R, check, accept. undo goes back
# from anywhere: undo, and when it says so R, undo.
#
# before   writes nothing but pins of Nix's collector: ends unless the machine
#          is as the release left it, nobody is signed in, the sign-ins were
#          copied on DAY, YYYY-MM-DD, which is today, there is room, and all
#          that the new system needs is there, each new path with its digest.
# install  runs before again, puts the installed kernel and the release's record
#          in DIR, and arms one trial of the new system and kernel.
# check    after a restart, waits for the boot's checks and says which of the
#          three boots it is: the trial, the committed system or the old one.
#          Ends with 1 unless it passed, with the records as they should be.
# commit   on the trial that passed: the new system and kernel from now on.
# accept   on the committed system that passed: the kernel in the fallback slot
#          too, the system profile, and COMMIT in the release's record.
# undo     back to jvx87vp0 with 5a2a9b70ff62 in both slots and its record.
#
# A step that a power cut or a failure ended before its last line is not begun
# again but undone: undo, and then before. accept and undo themselves are run
# again.
#
# What starts next when the power goes, or when a check fails and nothing more
# is run; "old" is jvx87vp0 with 5a2a9b70ff62 and "new" 32cf2zjg with
# f10c39b0fe56:
#
#   before    old: nothing of the boot was written.
#   install   old, until its last write, which arms the trial. After it the
#             trial, once, and then old.
#   R         a trial that does not come up, hangs or fails its checks gives way
#             to old at the next restart, which it makes itself after three
#             minutes when its checks failed and nobody, root's ssh among them,
#             is signed in. A kernel that hangs needs its reset pressed.
#   check     old, as for R.
#   commit    old, until its last write, the menu's. After it new.
#   R         new. If it fails its checks once, the old system on the new kernel;
#             if that fails too, partition 3 with the old kernel. When power
#             cuts had damaged the root image, it mends that and starts the new
#             system again, once; otherwise it stays, and `bootctl trial
#             candidate` there and a restart start the old system once more.
#   check     new once it has passed; before that as for R.
#   accept    new: the candidate slot is not written. A cut in the middle leaves
#             the fallback slot, partition 3's, without a kernel until accept
#             runs again, which undo asks for first.
#   undo      on the trial, old. On the new system, the new system, with either
#             kernel, until the old one is armed; after that old, which its
#             boot's checks keep.
#
# A power cut may also leave the data partition for e2fsck, which recovery then
# runs by itself at the next restart, for minutes: do not reset it meanwhile.
#
# The machine is RACH2_MACHINE_ADDRESS, by the key RACH2_MACHINE_KEY, or as
# ~/.config/rach2/machine names them, at the ssh port RACH2_MACHINE_PORT, 22 by
# default. Exit 0; 1 with the reason on stderr; 2 for a wrong usage; 255 when
# ssh did not reach the machine.

set -eu
OLD=/nix/store/jvx87vp03v8algjvdy6wwx55i4mmgjni-nixos-system-rach2-27.05pre-git
NEW=/nix/store/32cf2zjg85yyd3ihvlnp87a7agbb6hpg-nixos-system-rach2-27.05pre-git
PREVIOUS=/nix/store/hvzy0x0dhl5c0nfddsg7p7gfcgvacc1k-nixos-system-rach2-27.05pre-git
OLD_KERNEL=5a2a9b70ff62bed62d959c0e14cec4ace3c6fae64c26ffb731d3ec6620c69b5f
NEW_KERNEL=f10c39b0fe56d3a812392bfc3a53dc0202f0f54f57046f9feeb377dde814f21b
NAME=fixup-5abdd7f231
DIR=/data/nixos/$NAME
# The services that a release waits for, of `lenovo system-units` in
# tools/flow/machines.
UNITS="containerd.service desktop-front.service docker.service rdpd.service tailscaled.service"
here=$(cd "$(dirname "$0")" && pwd)

fail()
{
    echo "install: $*" >&2
    exit 1
}

usage()
{
    sed -n 's/^# Usage: /usage: /p; s/^#        install/       install/p' "$0" >&2
    exit 2
}

# on COMMAND: run a command on the machine as root.
on()
{
    ssh -F none -i "$key" -p "${RACH2_MACHINE_PORT:-22}" -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=4 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$1"
}

# step WORDS: run step.sh there.
step()
{
    on "sh -s $1" < "$here/step.sh"
}

# before KERNEL DAY: as the header says.
before()
{
    today=$(on 'date +%F')
    [ "$today" = "$2" ] || fail "the sign-ins were copied on $2, and the machine's day is $today"
    step "ready $OLD $OLD_KERNEL $NEW '$1' $NEW_KERNEL $PREVIOUS"
    # The new paths are there, so the room is for the kernel's copy and what
    # two starts write.
    step "before $OLD $NEW 65536 1000"
    # The paths of the new system alone, since each of the old one's comes twice.
    said=$(step "whole $NEW \$({ nix-store -qR $OLD; nix-store -qR $OLD; nix-store -qR $NEW; } | sort | uniq -u)")
    echo "$said" | tail -n 1
}

# check: as the header says.
check()
{
    # shellcheck disable=SC2016 # the machine's shell expands it
    said=$(on 'tr " " "\n" < /proc/cmdline | sed -n "s/^rach2.slot=/slot /p"
        echo "runs $(readlink -f /run/current-system)"
        rach2-generation status | sed -n "s/^fallback: /fallback /p"')
    back=$(echo "$said" | sed -n 's/^fallback //p')
    case $(echo "$said" | sed -n 's/^slot //p; s/^runs //p' | tr '\n' ' ') in
        "trialroot $NEW ")
            step "tried $NEW $OLD $back"
            what="the trial of the new system" ;;
        "candidate $NEW ")
            step "judge $NEW $OLD"
            what="the new system, committed" ;;
        "candidate $OLD ")
            step "judge $OLD $back"
            what="the old system" ;;
        *) fail "this boot is none of the three: $(echo "$said" | tr '\n' ' ')" ;;
    esac
    end=$(($(date +%s) + 120))
    until said=$(on "for u in $UNITS; do echo \"\$u \$(systemctl is-active \$u)\"; done") &&
        [ -n "$said" ] && ! echo "$said" | grep -qv ' active$'; do
        [ "$(date +%s)" -lt "$end" ] || fail "a service is not active: $(echo "$said" | grep -v ' active$' | tr '\n' ' ')"
        sleep 2
    done
    echo "install: passed: $what"
}

if [ -z "${RACH2_MACHINE_ADDRESS:-}" ] && [ -f ~/.config/rach2/machine ]; then
    # shellcheck source=/dev/null
    . ~/.config/rach2/machine
fi
[ -n "${RACH2_MACHINE_ADDRESS:-}" ] || fail "RACH2_MACHINE_ADDRESS names no machine"
key=${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}

case "${1:-} $#" in
    "before 3")
        before "$2" "$3"
        echo "install: the machine is ready" ;;
    "install 3")
        before "$2" "$3"
        step "keep $OLD_KERNEL $DIR"
        step "try $NEW '$2' $NEW_KERNEL $OLD_KERNEL"
        echo "install: restart the machine by hand, then: install.sh check" ;;
    "check 1") check ;;
    "commit 1")
        check
        step "commit $NEW $NEW_KERNEL $OLD_KERNEL"
        echo "install: restart the machine by hand, then: install.sh check" ;;
    "accept 2")
        [ "${#2}" -eq 40 ] || fail "'$2' is not a commit's whole hash"
        check
        step "accept $NEW $OLD $NEW_KERNEL $2 $NAME"
        echo "install: done" ;;
    "undo 1") step "undo $OLD $OLD_KERNEL $NEW $DIR" ;;
    *) usage ;;
esac

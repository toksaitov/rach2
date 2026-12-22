#!/bin/sh
#
# install.sh: install the fix-up of the release 5abdd7f231 on the LENOVO: the
# system 32cf2zjg with the kernel 698c5e7fb443 in the place of jvx87vp0 with
# 5a2a9b70ff62. The new system's paths and the kernel's file KERNEL are on the
# machine already. It sends step.sh there, whose header has the verbs.
#
# Usage: install.sh before KERNEL DAY
#        install.sh install KERNEL DAY [noncq]
#        install.sh restart
#        install.sh check trial|new|old
#        install.sh commit
#        install.sh accept
#        install.sh volumes
#        install.sh undo
#
# In this order: before, install, restart, check trial, commit, restart, check
# new, accept, volumes. undo goes back from any start that answers: undo, and
# when it says so restart, undo.
#
# before   writes nothing but pins of Nix's collector: ends unless the machine
#          is as the release left it, nobody is signed in, the sign-ins were
#          copied on DAY, YYYY-MM-DD, which is today, there is room, and all
#          that the new system needs is there, each new path with its digest.
# install  runs before again, puts the installed kernel, the release's record,
#          grub.cfg and the line's words in DIR, and arms one trial of the new
#          system and kernel. Its line is the installed one without rach2.noncq,
#          or with it when the third word is noncq.
# restart  restarts the machine when nobody is signed in, waits for the next
#          start to answer, and says its slot and the seconds.
# check    after a restart, waits for the boot's checks. Ends with 1 unless it is
#          the start that is asked for, the trial, the committed new system or
#          the old one, and it passed, with the records as they should be. It
#          names each word that this boot's line has not of the installed one.
# commit   on the trial that passed: the new system and kernel from now on. When
#          the trial had no rach2.noncq, the word goes from grub.cfg's lines of
#          the candidate and the fallback, nothing else of the file is written,
#          and it says for each line, read back, which words are gone.
# accept   on the committed system that passed: the kernel in the fallback slot
#          too, the system profile, and the commit in the release's record.
# volumes  starts recovery once, runs `e2fsck -fn` there on the data partition
#          and partition 3, which writes nothing, starts the system again and
#          runs check.
# undo     back to jvx87vp0 with 5a2a9b70ff62 in both slots and its record.
#
# A step that a power cut or a failure ended before its last line is not begun
# again but undone: undo, and then before. accept and undo themselves are run
# again.
#
# What starts next when the power goes, or when a check fails and nothing more
# is run; "old" is jvx87vp0 with 5a2a9b70ff62 and "new" 32cf2zjg with
# 698c5e7fb443:
#
#   before    old: nothing of the boot was written.
#   install   old, until its last write, which arms the trial. After it the
#             trial, once, and then old.
#   restart   a trial that does not come up, hangs or fails its checks gives way
#             to old at the next restart, which it makes itself after three
#             minutes when its checks failed and nobody, root's ssh among them,
#             is signed in. A kernel that hangs needs its reset pressed.
#   check     old, as for restart.
#   commit    old, until its last write, the menu's. After it new.
#   restart   new. If it fails its checks once, the old system on the new kernel;
#             if that fails too, partition 3 with the old kernel. When power
#             cuts had damaged the root image, it mends that and starts the new
#             system again, once; otherwise it stays, and undo goes back.
#   check     new once it has passed; before that as for restart.
#   accept    new: the candidate slot is not written. From here on partition 3
#             has the new kernel. A cut in the middle leaves the fallback slot,
#             partition 3's, without a kernel until accept runs again, which
#             undo asks for first.
#   volumes   recovery, if it was armed and has not started, and else new. When a
#             volume is not clean, the machine stays in recovery for a decision,
#             and restart there starts new.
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
NEW_KERNEL=698c5e7fb443f987af568cf8ba17c5dc9b52565eec49bc9e64b4ca242e276413
COMMIT=58310f9c657070a036695d6dd33b0cb2c6aeaa25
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
    step "lines show"
    said=$(step "whole $NEW \$({ nix-store -qR $OLD; nix-store -qR $OLD; nix-store -qR $NEW; } | sort | uniq -u)")
    echo "$said" | tail -n 1
}

# restart: as the header says; `slot` is then the next start's.
restart()
{
    step alone
    was=$(on 'cat /proc/sys/kernel/random/boot_id')
    begin=$(date +%s)
    on 'sync; setsid sh -c "sleep 1; reboot" > /dev/null 2>&1 < /dev/null &'
    until now=$(on 'cat /proc/sys/kernel/random/boot_id' 2> /dev/null) && [ -n "$now" ] && [ "$now" != "$was" ]; do
        [ $(($(date +%s) - begin)) -lt 600 ] ||
            fail "no start answered in 10 minutes; press the reset, wait for the machine, then: install.sh check old"
        sleep 1
    done
    slot=$(on 'tr " " "\n" < /proc/cmdline | sed -n "s/^rach2.slot=//p"')
    echo "install: the next start, of the slot $slot, answered after $(($(date +%s) - begin)) s"
}

# check WHAT: as the header says.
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
            what=trial ;;
        "candidate $NEW ")
            step "judge $NEW $OLD"
            what=new ;;
        "candidate $OLD ")
            step "judge $OLD $back"
            what=old ;;
        "fallback "*) fail "partition 3 runs, since the starts before it failed; next: install.sh undo" ;;
        *) fail "this boot is none of the three: $(echo "$said" | tr '\n' ' ')" ;;
    esac
    # shellcheck disable=SC2310 # a boot before the first install has none
    if on "test -s $DIR/words"; then step "line $DIR"; fi
    end=$(($(date +%s) + 120))
    until said=$(on "for u in $UNITS; do echo \"\$u \$(systemctl is-active \$u)\"; done") &&
        [ -n "$said" ] && ! echo "$said" | grep -qv ' active$'; do
        [ "$(date +%s)" -lt "$end" ] || fail "a service is not active: $(echo "$said" | grep -v ' active$' | tr '\n' ' ')"
        sleep 2
    done
    [ "$what" = "$1" ] || fail "this start passed, but it is $what and not $1"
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
    "install 3" | "install 4")
        case ${4-out} in
            out) less=-rach2.noncq ;;
            noncq) less='' ;;
            *) usage ;;
        esac
        before "$2" "$3"
        step "keep $OLD_KERNEL $DIR"
        step "try $NEW '$2' $NEW_KERNEL $OLD_KERNEL $less"
        echo "install: next: install.sh restart, then install.sh check trial" ;;
    "restart 1") restart ;;
    "check 2")
        case $2 in trial | new | old) check "$2" ;; *) usage ;; esac ;;
    "commit 1")
        check trial
        step "commit $NEW $NEW_KERNEL $OLD_KERNEL $DIR"
        echo "install: next: install.sh restart, then install.sh check new" ;;
    "accept 1")
        check new
        step "accept $NEW $OLD $NEW_KERNEL $COMMIT $NAME"
        echo "install: accepted; next: install.sh volumes" ;;
    "volumes 1")
        said=$(step recovery)
        echo "$said"
        said=$(echo "$said" | sed -n 's/^step: volumes: //p')
        restart
        [ "$slot" = recovery ] || fail "the start is not recovery's"
        step "volumes $said" ||
            fail "the machine stays in recovery, which wrote nothing; install.sh restart starts the installed system"
        restart
        check new ;;
    "undo 1") step "undo $OLD $OLD_KERNEL $NEW $DIR" ;;
    *) usage ;;
esac

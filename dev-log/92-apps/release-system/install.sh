#!/bin/sh
#
# install.sh: install the twenty-first part of the fix-up of the release
# 5abdd7f231 on the LENOVO: the system NEW with the kernel NEW_KERNEL in the
# place of the nineteenth part's, OLD with OLD_KERNEL. The values are below, in
# one place. The new system's paths and the kernel's file KERNEL are on the
# machine already. It sends step.sh there, whose header has the verbs. While NEW
# is empty there is nothing to install, and every verb is refused.
#
# Usage: install.sh before KERNEL DAY
#        install.sh install KERNEL DAY [noncq]
#        install.sh check trial|new|old
#        install.sh commit
#        install.sh accept
#        install.sh volumes
#        install.sh undo
#        install.sh restart
#        install.sh last
#
# In this order: before, install, check trial, commit, check new, accept,
# volumes. undo goes back from any start that answers: undo, check old, and undo
# again when it said so.
#
# What writes runs on the machine by itself, one step at a time, and restarts it
# when a restart comes next: install, commit, undo, and volumes twice. This
# computer only reads what it says. When this computer or its connection is lost
# in the middle, the step goes on to its end; `last` then shows what it said, and
# the next command of the order follows, as if nothing had happened. The one
# place that waits for this computer is recovery, between the restart into it and
# its e2fsck: `volumes` is for a connection that holds.
#
# before   writes nothing but pins of Nix's collector: ends unless the machine
#          is as the release left it, nobody is signed in, the sign-ins were
#          copied on DAY, YYYY-MM-DD, which is today, there is room, and all
#          that the new system needs is there, each new path with its digest.
# install  runs before again, puts the installed kernel, the release's record,
#          grub.cfg and the line's words in DIR, and arms one trial of the new
#          system and kernel. Its line is the installed one without rach2.noncq,
#          or with it when the third word is noncq. Then it restarts the machine
#          when nobody is signed in, waits for the next start to answer, and says
#          its slot and the seconds.
# check    after a restart, waits for the boot's checks. Ends with 1 unless it is
#          the start that is asked for, the trial, the committed new system or
#          the old one, and it passed, with the records as they should be. It
#          names each word that this boot's line has not of the installed one.
#          On the new system, trial or not, it also looks at what this install
#          adds, as step.sh's `added` says; commit and accept run it first.
# commit   on the trial that passed: the new system and kernel from now on. When
#          the trial had no rach2.noncq, the word goes from grub.cfg's lines of
#          the candidate and the fallback, nothing else of the file is written,
#          and it says for each line, read back, which words are gone. Then the
#          restart, as install's.
# accept   on the committed system that passed: the kernel in the fallback slot
#          too, the system profile, and the commit in the release's record.
# volumes  starts recovery once, runs `e2fsck -fn` there on the data partition
#          and partition 3, which writes nothing, starts the system again and
#          runs check.
# undo     back to OLD with OLD_KERNEL in both slots and its record. It restarts
#          the machine when the old system does not run yet, and once more undo
#          then ends it.
# restart  the restart alone, for a step that ended before its own since somebody
#          was signed in, and to leave recovery.
# last     what the last step said, once it has ended, and which start runs now.
#          Ends with 1 when that step failed or was cut off.
#
# A step that a power cut or a failure ended before its last line is not begun
# again but undone: undo, and then before. accept and undo themselves are run
# again.
#
# What starts next when the power goes, or when a check fails and nothing more
# is run; "old" is OLD with OLD_KERNEL and "new" NEW with NEW_KERNEL:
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
#             volume is not clean, or this computer is lost before e2fsck began,
#             the machine stays in recovery, and any restart there starts new.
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
# What a later head of the branch changes: the digest of the kernel's file, the
# system's path, and the head that both were built from, which goes into the
# release's record. NEW must be another path than OLD; empty, it is not built yet.
NEW_KERNEL=57689818e1948e45d2ed91996da63cc19d330827b8c77771a715929951a0ff07
NEW=/nix/store/ryz3106hidcks2cijd8pka3wg8i9s9k8-nixos-system-rach2-27.05pre-git
COMMIT=c6294dd20fb545553a8a9eb30d421cc8d2caab5e
# The end of the nineteenth install, where this one begins, since the twentieth
# was built and not installed, and the system behind it, the eighteenth part's,
# from which the nineteenth was installed.
OLD=/nix/store/z3c1raabk9dqpi1n2382h5nan0kqhl4d-nixos-system-rach2-27.05pre-git
OLD_KERNEL=51d73722785a127719faacb60b22df034d7d42f2d6cf776b7e657297676ea6bc
PREVIOUS=/nix/store/847qziigfndb8k3ja6cvigjm2wcjcysb-nixos-system-rach2-27.05pre-git
NAME=fixup-7c843e1bb7-21
me=install.sh
# trykernel.sh tries one kernel, whose digest is TRYKERNEL, on the system of this
# install once it stands, which OLD then is. NEW is that system under another
# path: built from COMMIT with an empty line more at the end of nix/Readme.md.
if [ -n "${TRYKERNEL:-}" ]; then
    PREVIOUS=$OLD
    OLD=$NEW
    OLD_KERNEL=$NEW_KERNEL
    NEW=/nix/store/d5rps4vbqangdvb8r4sc16kvf2spw1lv-nixos-system-rach2-27.05pre-git
    NEW_KERNEL=$TRYKERNEL
    NAME=trykernel-ryz3106h
    me=trykernel.sh
fi
DIR=/data/nixos/$NAME
# The services that a release waits for, of `lenovo system-units` in
# tools/flow/machines.
UNITS="containerd.service desktop-front.service docker.service rdpd.service tailscaled.service"
here=$(cd "$(dirname "$0")" && pwd)

# Where step.sh and what it says are in recovery, which mounts no volume.
RECOVERY=/tmp/step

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

# step WORDS: run a step of step.sh there that writes nothing of the boot.
step()
{
    on "sh -s $1" < "$here/step.sh"
}

# start DIR STEP...: have the machine run the STEPs by itself, as step.sh's start
# does, from a copy of step.sh in DIR that has arrived whole. Print what they say
# until their end, across a lost connection too, and end when one failed. After a
# restart of theirs, wait for the next start. `told` is then all they said.
#
# Two starts have not what the steps before them said: recovery, which mounts no
# volume, after the step that starts it, and the one after recovery, whose memory
# is gone. A step that fails restarts nothing, so that recovery's answer says that
# its step passed. What e2fsck said there has to be read.
start()
{
    at=$1
    shift
    case "$at $1" in
        "$DIR recovery") blind='grep -qw rach2.slot=recovery /proc/cmdline' ;;
        "$RECOVERY "*) blind=: ;;
        *) blind=false ;;
    esac
    step idle
    size=$(($(wc -c < "$here/step.sh")))
    was=$(on 'cat /proc/sys/kernel/random/boot_id')
    on "mkdir -p $at && cat > $at/step.new && [ \$(wc -c < $at/step.new) -eq $size ] && mv $at/step.new $at/step.sh" \
        < "$here/step.sh" || fail "step.sh did not reach the machine whole; nothing was begun"
    id=$(date +%s).$$
    steps=''
    for words; do steps="$steps '$words'"; done
    on "sh $at/step.sh start $at $id$steps" || fail "that step was not begun, or the connection was lost; see: $me last"
    begin=$(date +%s) told='' have=0
    until echo "$told" | grep -q '^step: end: '; do
        if said=$(on "sed -n '$((have + 1)),\$p' $at/said.$id" 2> /dev/null); then
            begin=$(date +%s)
            if [ -n "$said" ]; then
                echo "$said" | grep -v -e '^step: boot: ' -e '^step: end: ' || :
                have=$((have + $(echo "$said" | wc -l)))
                told="$told
$said"
                continue
            fi
        elif now=$(on "$blind && [ ! -e $at/said.$id ] && cat /proc/sys/kernel/random/boot_id" 2> /dev/null) &&
            [ -n "$now" ] && [ "$now" != "$was" ]; then
            case $1 in
                volumes*) fail "the machine restarted before what e2fsck said was read; next: $me volumes" ;;
            esac
            next "$was"
            return
        fi
        [ $(($(date +%s) - begin)) -lt 600 ] || fail "nothing answered in 10 minutes; when it does: $me last"
        sleep 1
    done
    [ "$(echo "$told" | sed -n 's/^step: end: //p')" = 0 ] || fail "that step failed"
    ! echo "$told" | grep -qx 'step: the machine restarts' || next "$was"
}

# before KERNEL DAY: as the header says.
before()
{
    # The words of a step are parted at blanks.
    case $1 in *[!A-Za-z0-9/._-]*) fail "the kernel's name, $1, has a character that a step cannot take" ;; esac
    step idle
    today=$(on 'date +%F')
    [ "$today" = "$2" ] || fail "the sign-ins were copied on $2, and the machine's day is $today"
    step "ready $OLD $OLD_KERNEL $NEW $1 $NEW_KERNEL $PREVIOUS"
    # The new paths are there, so the room is for the kernel's copy and what
    # two starts write.
    step "before $OLD $NEW 65536 1000"
    # The paths of the new system alone, since each of the old one's comes twice.
    step "lines show"
    said=$(step "whole $NEW \$({ nix-store -qR $OLD; nix-store -qR $OLD; nix-store -qR $NEW; } | sort | uniq -u)")
    echo "$said" | tail -n 1
}

# next ID: wait for another start than the one of the boot ID; `slot` is its slot.
next()
{
    begin=$(date +%s)
    until now=$(on 'cat /proc/sys/kernel/random/boot_id' 2> /dev/null) && [ -n "$now" ] && [ "$now" != "$1" ]; do
        [ $(($(date +%s) - begin)) -lt 600 ] ||
            fail "no start answered in 10 minutes; press the reset, wait for the machine, then: $me check old"
        sleep 1
    done
    slot=$(on 'tr " " "\n" < /proc/cmdline | sed -n "s/^rach2.slot=//p"')
    echo "install: the next start, of the slot $slot, answered after $(($(date +%s) - begin)) s"
}

# last: as the header says. A machine that does not answer may be restarting.
last()
{
    begin=$(date +%s)
    while :; do
        s=0
        # In recovery the step's file is in memory.
        told=$(step "last \$(grep -qw rach2.slot=recovery /proc/cmdline && echo $RECOVERY || echo $DIR) 2>&1" \
            2> /dev/null) || s=$?
        case $s in
            0) ! echo "$told" | grep -q '^step: end: ' || break ;;
            255) ;;
            *)
                echo "$told"
                fail "no end of a step was read" ;;
        esac
        [ $(($(date +%s) - begin)) -lt 600 ] || fail "no end of a step was read in 10 minutes"
        sleep 1
    done
    echo "$told"
    [ "$(echo "$told" | sed -n 's/^step: end: //p')" = 0 ] || fail "that step failed"
    if echo "$told" | grep -qx 'step: the machine restarts'; then
        next "$(echo "$told" | sed -n 's/^step: boot: //p')"
    fi
}

# check WHAT: as the header says.
check()
{
    step idle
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
            # After an undo the checks of this boot write the fallback's record,
            # so they end before it is read.
            back=$(on 'systemctl start rach2-health > /dev/null 2>&1 || :
                rach2-generation status | sed -n "s/^fallback: //p"')
            step "judge $OLD $back"
            what=old ;;
        "fallback "*) fail "partition 3 runs, since the starts before it failed; next: $me undo" ;;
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
    [ "$what" = old ] || step "added $NEW"
    echo "install: passed: $what"
}

# commit, accept, volumes: as the header says.
commit()
{
    check trial
    start $DIR "commit $NEW $NEW_KERNEL $OLD_KERNEL $DIR" alone restart
    echo "install: next: $me check new"
}

accept()
{
    check new
    start $DIR "accept $NEW $OLD $NEW_KERNEL $COMMIT $NAME"
    echo "install: accepted; next: $me volumes"
}

volumes()
{
    check new
    # This computer keeps the disk's name and the entries for recovery, which can
    # read no file of the system's.
    where=$(step where | sed -n 's/^step: volumes: //p')
    [ -n "$where" ] || fail "the disk of the volumes is not known"
    start $DIR recovery alone restart
    [ "$slot" = recovery ] || fail "the start is not recovery's"
    echo "install: while this fails, the machine stays in recovery, which wrote nothing, until: $me restart"
    start $RECOVERY "volumes $where" restart
    check new
}

[ -n "$NEW" ] && [ -n "$OLD" ] || fail "the twenty-first install has no system yet"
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
        start $DIR "keep $OLD_KERNEL $DIR" "try $NEW $2 $NEW_KERNEL $OLD_KERNEL $less" alone restart
        echo "install: next: $me check trial" ;;
    "restart 1")
        slot=$(on 'tr " " "\n" < /proc/cmdline | sed -n "s/^rach2.slot=//p"')
        if [ "$slot" = recovery ]; then start $RECOVERY alone restart; else start $DIR alone restart; fi ;;
    "last 1") last ;;
    "check 2")
        case $2 in trial | new | old) check "$2" ;; *) usage ;; esac ;;
    "commit 1" | "accept 1" | "volumes 1")
        [ -z "${TRYKERNEL:-}" ] || fail "a trial of a kernel alone is never committed; next: $me restart"
        "$1" ;;
    "undo 1") start $DIR "undo $OLD $OLD_KERNEL $NEW $DIR" alone restart ;;
    *) usage ;;
esac

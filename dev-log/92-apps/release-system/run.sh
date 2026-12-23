#!/bin/sh
#
# run.sh: the sixth install on the LENOVO in its verbs, by install.sh,
# trykernel.sh and step.sh beside it, which hold the values and the steps. While
# install.sh names no new system, try and untry alone run.
#
# Usage: run.sh try DAY
#        run.sh untry
#        run.sh load
#        run.sh trial DAY
#        run.sh commit
#        run.sh back
#
# try      the new kernel alone, for one start, on the installed system under
#          another path: loads that system's paths and the kernel's file, then
#          before, install and check trial, by trykernel.sh. DAY, YYYY-MM-DD, is
#          the day the sign-ins were copied, which must be the machine's.
# untry    from that trial to the installed system and kernel: restart, check old
#          and undo.
# load     copies the new system's paths and the kernel's file from the testing
#          host to the machine and compares each with its digest. It writes
#          nothing of the boot. The installed system must run, not a trial.
# trial    one start of the new system and kernel: before, install and check
#          trial.
# commit   the install, on a trial that passed: commit, check new, accept and
#          volumes.
# back     from the trial, or from any later start, to the system and the kernel
#          of before: undo and check old, twice.
#
# A verb ends with the status of the first command that fails; install.sh's
# header says what starts next then, and `sh install.sh last` what the last step
# said, or `trykernel.sh last` with NEW_KERNEL set after try and untry. The ssh
# names of the testing host and of the machine are WSL and LENOVO, or what the
# variables WSL and LENOVO say.

set -eu
cd "$(dirname "$0")"
wsl=${WSL:-WSL}
lenovo=${LENOVO:-LENOVO}
# The files on the testing host: the kernel, and the export of each system.
FILES=/tmp/rach2-6900-sixth

fail()
{
    echo "run: $*" >&2
    exit 1
}

# The value of install.sh named $1, after the blanks $2.
value()
{
    sed -n "s/^${2:-}$1=//p" install.sh
}

old=$(value OLD) new=$(value NEW) twin=$(value NEW '    ') want=$(value NEW_KERNEL)
[ -n "$old" ] && [ -n "$twin" ] && [ ${#want} -eq 64 ] || fail "install.sh has not its values"
short=$(echo "$want" | cut -c1-12)
file=/data/trial/kernel-$short

# load SYSTEM SHA256 PATHS KIB INODES: bring SYSTEM's PATHS new paths, whose
# export has SHA256 and which take KIB and INODES on the machine, and the
# kernel's file.
load()
{
    from=$FILES/$(basename "$1" | cut -c1-8).export
    is=$(ssh "$wsl" "sha256sum < $from")
    [ "${is%% *}" = "$2" ] || fail "the export is another: $is"
    ssh "$lenovo" "sh -s before $old $1 $4 $5" < step.sh
    paths=$(ssh "$wsl" "cat $from" | ssh "$lenovo" "nix-store --import" | tr '\n' ' ')
    [ "$(echo "$paths" | wc -w)" -eq "$3" ] || fail "the import gave other paths: $paths"
    ssh "$lenovo" "sh -s whole $1 $paths" < step.sh
    ssh "$wsl" "cat $FILES/k-$short" | ssh "$lenovo" "mkdir -p /data/trial; cat > $file; sync"
    is=$(ssh "$lenovo" "sha256sum < $file")
    [ "${is%% *}" = "$want" ] || fail "the kernel's file is another: $is"
    echo "run: loaded: $1 and $file"
}

case ${1:-} in
    load | trial | commit | back)
        [ -n "$new" ] || fail "the sixth install has no system yet; only try and untry run" ;;
esac

export NEW_KERNEL="$want"
case "${1:-} $#" in
    "try 2")
        load "$twin" 8d07cada27d989412a132c63eeaa5c233bb3dfb37111cc4026c0f15f7a57a6e1 5 13472 1084
        sh trykernel.sh before "$file" "$2"
        sh trykernel.sh install "$file" "$2"
        sh trykernel.sh check trial ;;
    "untry 1")
        sh trykernel.sh restart
        sh trykernel.sh check old
        sh trykernel.sh undo ;;
    "load 1")
        # The digest of the new system's export comes with the system.
        load "$new" none 5 13472 1084 ;;
    "trial 2")
        sh install.sh before "$file" "$2"
        sh install.sh install "$file" "$2"
        sh install.sh check trial ;;
    "commit 1")
        for verb in commit "check new" accept volumes; do
            # shellcheck disable=SC2086 # a verb and its word
            sh install.sh $verb
        done ;;
    "back 1")
        for verb in undo "check old" undo "check old"; do
            # shellcheck disable=SC2086 # a verb and its word
            sh install.sh $verb
        done ;;
    *) sed -n 's/^#[A-Za-z: ]*\(run\.sh [a-z].*\)$/\1/p' run.sh >&2; exit 2 ;;
esac

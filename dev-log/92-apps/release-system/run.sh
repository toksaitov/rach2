#!/bin/sh
#
# run.sh: the seventeenth install on the LENOVO in its verbs, by install.sh,
# trykernel.sh and step.sh beside it, which hold the values and the steps, and
# after it the starts of one kernel alone on the system that it left.
#
# Usage: run.sh load
#        run.sh trial DAY
#        run.sh commit
#        run.sh back
#        run.sh try DAY SHA256
#        run.sh untry SHA256
#
# load     copies the new system's paths and the kernel's file from the testing
#          host to the machine and compares each with its digest. It writes
#          nothing of the boot. The installed system must run, not a trial.
# trial    one start of the new system and kernel: before, install and check
#          trial. DAY, YYYY-MM-DD, is the day the sign-ins were copied, which
#          must be the machine's.
# commit   the install, on a trial that passed: commit, check new, accept and
#          volumes.
# back     from the trial, or from any later start, to the system and the kernel
#          of before: undo and check old, twice.
# try      once the install stands: the kernel with the digest SHA256 alone, for
#          one start, on the installed system under another path. Loads that
#          system's paths and the kernel's file, k- and the digest's first twelve
#          digits beside the exports, then before, install and check trial, by
#          trykernel.sh.
# untry    from that trial to the installed system and kernel: restart, check old
#          and undo.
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
FILES=/tmp/rach2-6899-seventeenth-system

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
case "${1:-} $#" in
    "try 3") old=$new want=$3 ;;
    "untry 2") want=$2 ;;
esac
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
    load | trial | commit | back | try)
        [ -n "$new" ] || fail "the seventeenth install has no system yet" ;;
esac

export NEW_KERNEL="$want"
case "${1:-} $#" in
    "try 3")
        load "$twin" bdd4ebe94b7f1615ba0d39acd626f7cf12049d8f2434e0956973d8a75b1d7814 5 13488 1084
        sh trykernel.sh before "$file" "$2"
        sh trykernel.sh install "$file" "$2"
        sh trykernel.sh check trial ;;
    "untry 2")
        sh trykernel.sh restart
        sh trykernel.sh check old
        sh trykernel.sh undo ;;
    "load 1")
        load "$new" 808fc1748802d7df21919841adb7d77a8d88dd20046c0b9378efdc6ad62bfded 5 13488 1084 ;;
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

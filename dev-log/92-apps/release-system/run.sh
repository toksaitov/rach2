#!/bin/sh
#
# run.sh: the fourth install on the LENOVO in four verbs, by install.sh and
# step.sh beside it, which hold the values and the steps.
#
# Usage: run.sh load
#        run.sh trial DAY
#        run.sh commit
#        run.sh back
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
#
# A verb ends with the status of the first command that fails; install.sh's
# header says what starts next then, and `sh install.sh last` what the last step
# said. The ssh names of the testing host and of the machine are WSL and LENOVO,
# or what the variables WSL and LENOVO say.

set -eu
cd "$(dirname "$0")"
wsl=${WSL:-WSL}
lenovo=${LENOVO:-LENOVO}
# The files on the testing host, and what the five paths take on the machine.
FILES=/home/toksaitov-m/rach2/build/trial/6900-fourth
EXPORT=8e93d9ce56d14b554054665b1af65baad43401f1e291d01d59b6d59077dcb6b4
KIB=13472
INODES=1084

fail()
{
    echo "run: $*" >&2
    exit 1
}

# The value of install.sh named $1.
value()
{
    sed -n "s/^$1=//p" install.sh
}

old=$(value OLD) new=$(value NEW) want=$(value NEW_KERNEL)
[ -n "$old" ] && [ -n "$new" ] && [ ${#want} -eq 64 ] || fail "install.sh has not its values"
short=$(echo "$want" | cut -c1-12)
file=/data/trial/kernel-$short

load()
{
    is=$(ssh "$wsl" "sha256sum < $FILES/szmi5121.export")
    [ "${is%% *}" = $EXPORT ] || fail "the export is another: $is"
    ssh "$lenovo" "sh -s before $old $new $KIB $INODES" < step.sh
    paths=$(ssh "$wsl" "cat $FILES/szmi5121.export" | ssh "$lenovo" "nix-store --import" | tr '\n' ' ')
    [ "$(echo "$paths" | wc -w)" -eq 5 ] || fail "the import gave other paths: $paths"
    ssh "$lenovo" "sh -s whole $new $paths" < step.sh
    ssh "$wsl" "cat $FILES/k-$short" | ssh "$lenovo" "mkdir -p /data/trial; cat > $file; sync"
    is=$(ssh "$lenovo" "sha256sum < $file")
    [ "${is%% *}" = "$want" ] || fail "the kernel's file is another: $is"
    echo "run: loaded: $new and $file"
}

case "${1:-} $#" in
    "load 1") load ;;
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

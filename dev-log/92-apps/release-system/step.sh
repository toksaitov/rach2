#!/bin/sh
#
# step.sh: take a machine that runs one LENOVO system to a trial boot of
# another, and back. Run on the machine as root, on its stdin over ssh.
#
# Usage: step.sh before OLD NEW KIB INODES
#        step.sh whole NEW PATH...
#        step.sh publish OLD NEW
#        step.sh judge RUNS FALLBACK
#        step.sh back OLD NEW
#
# OLD is the store path of the system that runs, NEW of the one to try.
#
# before   changes nothing but pins: ends unless OLD runs and is the running
#          record, no candidate is published, nobody is signed in, and the
#          store's partition and the root image have room, KIB and INODES for
#          the paths to come and a twentieth of the partition beside them, and
#          64 MiB in the image, which gets /etc and /var alone. Then it pins
#          OLD, NEW and the fallback, which NEW will take the place of.
# whole    hashes each PATH, just imported, and asks the database for all that
#          NEW needs.
# publish  makes NEW the candidate of the next boot, by rach2-generation(8).
# judge    waits for this boot's checks, prints them and the records, and ends
#          with 1 unless RUNS runs, passed, and has FALLBACK behind it.
# back     has the next boot start OLD, the fallback once NEW has passed. A NEW
#          that failed its checks has gone back by itself.
#
# None restarts the machine. Exit 0 when all is as it should be; otherwise 1,
# the reason on stderr.

set -eu
pins=/nix/var/nix/gcroots/release-system

fail()
{
    echo "step: $*" >&2
    exit 1
}

# record NAME: the store path of a record of rach2-generation, or `none`.
record()
{
    rach2-generation status | sed -n "s/^$1: //p"
}

# alone: end when somebody is signed in, by the sessions of accounts from 1000
# on, which the health check's own account and the login window's are not.
alone()
{
    who=$(loginctl list-sessions --no-legend --no-pager) || fail "logind does not tell who is signed in"
    n=$(echo "$who" | awk '$2 >= 1000 && $2 < 60000' | wc -l)
    [ "$n" -eq 0 ] || fail "somebody is signed in"
}

# room DIR: the KiB and the inodes that DIR's file system has free.
room()
{
    echo "$(df -Pk "$1" | awk 'NR == 2 { print $4 }') $(df -Pi "$1" | awk 'NR == 2 { print $4 }')"
}

verb=${1:-}
[ $# -eq 0 ] || shift
case "$verb $#" in
    "before 4")
        old=$1 new=$2 kib=$3 inodes=$4
        alone
        [ "$(readlink -f /run/current-system)" = "$old" ] || fail "$old does not run"
        [ "$(record running)" = "$old" ] || fail "the running record is $(record running)"
        [ "$(record candidate)" = none ] || fail "a candidate is published: $(record candidate)"
        # shellcheck disable=SC2046 # two numbers
        set -- $(room /nix/store) $(df -Pk /nix/store | awk 'NR == 2 { printf "%d", $2 / 20 }') $(room /)
        echo "step: the store's partition has $1 KiB and $2 inodes free, and the paths take $kib and $inodes"
        echo "step: the root image has $4 KiB and $5 inodes free"
        [ "$(($1 - kib))" -gt "$3" ] && [ "$(($2 - inodes))" -gt "$inodes" ] || fail "the store's partition is too full"
        [ "$4" -gt 65536 ] && [ "$5" -gt 1000 ] || fail "the root image is too full"
        mkdir -p $pins
        ln -sfn "$old" $pins/old
        ln -sfn "$new" $pins/new
        back=$(record fallback)
        [ "$back" = none ] || ln -sfn "$back" $pins/fallback
        sync -f $pins
        rach2-generation status
        rach2-bootctl status | grep -E 'booted|saved_entry|next_entry|recordfail|root image|candidate:|fallback:' || :
        ;;
    "whole "[2-9] | "whole "[1-9][0-9]*)
        new=$1
        shift
        nix-store --verify-path "$@" || fail "a path differs from the build's"
        nix-store --check-validity $(nix-store -qR "$new") || fail "a path that $new needs is missing"
        echo "step: $# paths hash as the build's, and the database has the $(nix-store -qR "$new" | wc -l) that the system needs"
        ;;
    "publish 2")
        alone
        [ "$(record running)" = "$1" ] || fail "the running record is $(record running)"
        rach2-generation publish "$2"
        [ "$(record candidate)" = "$2" ] || fail "the candidate is $(record candidate)"
        ;;
    "judge 2")
        systemctl start rach2-health || :
        journalctl -b -u rach2-health -o cat --no-pager | grep '^rach2-' || :
        rach2-generation status
        systemctl is-system-running --wait || systemctl --failed --no-legend --plain
        [ "$(readlink -f /run/current-system)" = "$1" ] || fail "$1 does not run"
        [ "$(record running)" = "$1" ] || fail "$1 was not kept"
        [ "$(record fallback)" = "$2" ] || fail "the fallback is $(record fallback)"
        [ "$(record candidate)" = none ] || fail "a candidate is left: $(record candidate)"
        [ -z "$(systemctl --failed --no-legend --plain)" ] || fail "a unit failed"
        ;;
    "back 2")
        alone
        [ "$(record running)" = "$2" ] || fail "the running record is $(record running)"
        [ "$(record fallback)" = "$1" ] || fail "the fallback is $(record fallback)"
        rach2-generation rollback
        ;;
    *)
        sed -n 's/^# Usage: /usage: /p; s/^#        step/       step/p' "$0" >&2
        exit 2
        ;;
esac

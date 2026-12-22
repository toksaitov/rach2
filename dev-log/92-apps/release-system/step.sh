#!/bin/sh
#
# step.sh: take a machine that runs one LENOVO system to a trial boot of
# another, and back. Run on the machine as root, on its stdin over ssh.
#
# Usage: step.sh before OLD NEW KIB INODES
#        step.sh whole NEW PATH...
#        step.sh publish OLD NEW
#        step.sh try NEW KERNEL SHA256 INSTALLED [WORD...]
#        step.sh tried NEW RUNNING FALLBACK
#        step.sh untry INSTALLED
#        step.sh judge RUNS FALLBACK
#        step.sh back OLD NEW
#        step.sh ready OLD INSTALLED NEW KERNEL SHA256 PREVIOUS
#        step.sh keep INSTALLED DIR
#        step.sh commit NEW SHA256 INSTALLED
#        step.sh accept NEW OLD SHA256 COMMIT NAME
#        step.sh undo OLD INSTALLED NEW DIR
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
# try      arms one boot of NEW with the kernel of the file KERNEL, whose digest
#          is SHA256, that no check and no restart turns into the running
#          system: its records stay as they are. INSTALLED is the digest of the
#          installed kernel, which the fallback slot must hold. The boot line is
#          this boot's, with the WORDs. On such a boot the same command arms
#          another, with the kernel that is in the candidate slot.
# tried    waits for the checks of a boot that try armed, prints them, and ends
#          with 1 unless NEW runs and passed, no unit failed, and the records
#          are RUNNING and FALLBACK as before.
# untry    on the running system after its restart, puts the installed kernel
#          back in the candidate slot, makes it the saved default and takes
#          try's lines out of the menu.
# judge    waits for this boot's checks, prints them and the records, and ends
#          with 1 unless RUNS runs, passed, and has FALLBACK behind it.
# back     has the next boot start OLD, the fallback once NEW has passed. A NEW
#          that failed its checks has gone back by itself.
#
# Five more make an install of a system and a kernel out of a trial. install.sh
# calls them in their order and says what a power cut between them leaves.
#
# ready    reads alone: ends unless OLD runs from the candidate slot as the
#          release left it, passed, with INSTALLED in both slots, nothing armed,
#          an empty menu slot, PREVIOUS or NEW as the fallback, and the file
#          KERNEL of the digest SHA256.
# keep     puts what undo needs in DIR: the installed kernel, from its slot, and
#          the release's record.
# commit   on a trial that passed, has the disk's own menu start NEW with the
#          trial's kernel from the next boot on. That boot is judged: its checks
#          make NEW the running record and OLD the fallback.
# accept   on that boot, passed, copies its kernel to the fallback slot, makes
#          NEW the system profile and writes the release's record with COMMIT and
#          NAME.
# undo     goes back to OLD and INSTALLED from any of these states. It says when
#          a restart comes next, after which it runs again, and ends with `step:
#          back` once all is as it was. The fallback record is then NEW if NEW
#          was ever kept.
#
# try writes two blocks in the menu slot, since `bootctl kernel` puts KERNEL in
# place of the installed kernel and makes partition 3 the saved default. The
# first starts NEW, once. The second starts the image's own record with the
# installed kernel, from the fallback slot, at every other boot until untry: the
# restart of a trial, or of one that failed its checks or hung. Its line says
# rach2.slot=candidate, so that this boot is judged and drops NEW's record; on
# it, `bootctl commit` would keep the trial's kernel, which untry is for. A boot
# of it that does not pass its checks leaves its mark, and the next is partition
# 3 with the installed kernel. A check that recovery has to run goes first.
#
# None restarts the machine. Exit 0 when all is as it should be; otherwise 1,
# the reason on stderr.

set -eu
pins=/nix/var/nix/gcroots/release-system
begin='# step.sh try: begin'
end='# step.sh try: end'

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

# raw NAME: the bytes of a file of the boot partition, by the sectors that
# `bootctl status` gives.
raw()
{
    runs=$(rach2-bootctl status | awk -v n="$1:" '
        $2 == n && $3 == "first" { sub(",", "", $5); r = $5 "+" $6 }
        $2 == n && $3 == "runs:" { r = ""; for (i = 4; i <= NF; i++) r = r " " $i }
        END { print r }')
    [ -n "$runs" ] || fail "bootctl status does not say where $1 is"
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done
}

# kernel SLOT: the bytes of the kernel in a slot, whose end its ELF64 header
# gives.
kernel()
{
    size=$(raw "$1" | head -c 64 | od -An -tu1 -v | awk '
        { for (i = 1; i <= NF; i++) b[n++] = $i }
        function le(at, len,   v, i) { v = 0; for (i = len - 1; i >= 0; i--) v = v * 256 + b[at + i]; return v }
        END {
            if (n < 64 || b[0] != 127 || b[1] != 69 || b[2] != 76 || b[3] != 70 || b[4] != 2) exit 1
            printf "%d\n", le(40, 8) + le(58, 2) * le(60, 2)
        }') || fail "the $1 slot holds no x86-64 kernel"
    raw "$1" | head -c "$size"
}

# slot SLOT: the digest of that kernel.
slot()
{
    kernel "$1" | sha256sum | cut -c 1-64
}

# menu: the text of the menu slot, without the `#` that pad it and try's lines.
# A write that the power cut off leaves the new text, padded to the end of a
# sector, and then the rest of the old one, whose end has no begin; that rest is
# left out too.
menu()
{
    raw boot.cfg | LC_ALL=C awk -v b="$begin" -v e="$end" '
        function stray(t,   l, n, i, own) {
            n = split(t, l, "\n")
            for (i = 1; i <= n; i++)
                if (l[i] == b) own = 1
                else if (l[i] == e && !own) return 1
                else if (l[i] == e) own = 0
            return 0
        }
        # The text before the first line of `#` that reaches the end of a sector.
        function whole(t,   p, at) {
            for (p = 1; match(substr(t, p), /\n#+/); p = at + RLENGTH - 1) {
                at = p + RSTART
                if (int((at + RLENGTH - 2) / 512) * 512 >= at) return substr(t, 1, at - 1)
            }
            return t
        }
        BEGIN { RS = "^$" }
        {
            t = stray($0) ? whole($0) : $0
            sub(/#+$/, "", t)
            n = split(t, l, "\n")
            for (i = 1; i <= n; i++) {
                if (l[i] == b) own = 1
                if (!own && (i < n || l[i] != "")) print l[i]
                if (l[i] == e) own = 0
            }
        }'
}

# entry KERNEL WORD...: the lines that start a kernel of the boot partition,
# whose serial is every Rach2 disk's.
entry()
{
    k=$1
    shift
    echo "    search --no-floppy --fs-uuid --set=root 1ACE-F00D"
    echo "    multiboot2 $k $*"
    # shellcheck disable=SC2016 # GRUB expands the variable
    echo '    if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi'
    echo '    boot'
}

# line WORD...: set `image` to the word of this boot's root image, and `words` to
# its other words, but those that choose a record and a slot, and the WORDs.
line()
{
    image='' words=''
    # shellcheck disable=SC2013 # words, not lines
    for w in $(cat /proc/cmdline); do
        case $w in
            /* | rach2.generation=* | rach2.slot=*) ;;
            rach2.rootimage=*) image=$w ;;
            *) words="$words $w" ;;
        esac
    done
    [ -n "$image" ] || fail "this boot has no root image"
    case "$words $*" in
        *[\;\|\&\<\>\$\"\'\\{}]*) fail "the boot line has a character that GRUB's script would take" ;;
    esac
}

# own: the lines that start the image's own record with the kernel of the
# fallback slot at every boot that no trial and no check takes, once `line` ran.
own()
{
    # shellcheck disable=SC2016 # GRUB expands the variables
    printf '%s' 'if [ -z "${next_entry}" -a "${recordfail}" != "1" -a "${saved_entry}" != "recovery"'
    # shellcheck disable=SC2016
    printf ' -a "${rach2_fsck}" != "armed-%s"' 1 2 3
    echo ' ]; then'
    echo '    set recordfail=1'
    echo '    save_env recordfail'
    entry /boot/fallback "$image rach2.slot=candidate$words"
    echo 'fi'
}

# net: have every boot from here on start the running record with the kernel of
# the fallback slot, whatever becomes of the candidate slot meanwhile.
net()
{
    line
    f=/run/step-menu
    rest=$(menu)
    {
        [ -z "$rest" ] || printf '%s\n' "$rest"
        echo "$begin"
        own
        echo "$end"
    } > $f
    stage $f
}

# clear: take try's lines out of the menu slot.
clear()
{
    f=/run/step-menu
    rest=$(menu)
    printf '%s\n' "${rest:-# empty}" > $f
    stage $f
}

# armed: whether the menu slot has lines of try, a torn write's among them.
armed()
{
    raw boot.cfg | grep -qxF -e "$begin" -e "$end"
}

# passed: end unless this boot has passed its checks and no unit failed.
passed()
{
    systemctl is-active --quiet rach2-health || fail "this boot has not passed its checks"
    [ -z "$(systemctl --failed --no-legend --plain)" ] || fail "a unit failed"
}

# unmarked: end unless the mark of a failed boot is gone, which a boot from a
# slot takes away once it has passed.
unmarked()
{
    rach2-bootctl status | grep -qx 'bootctl: recordfail: absent' || fail "this boot has not passed its checks"
}

# profile PATH: make PATH the system profile, as a release does.
profile()
{
    [ "$(readlink -f /nix/var/nix/profiles/system)" = "$1" ] || nix-env -p /nix/var/nix/profiles/system --set "$1" ||
        fail "$1 could not be made the system profile"
    sync -f /nix/var/nix/profiles
}

# release: make standard input the release's record.
release()
{
    r=/etc/rach2/release
    { cat > $r.new && sync $r.new && mv $r.new $r && sync $r /etc/rach2; } || fail "$r could not be written"
}

# installed DIGEST: on the running system's own boot, put the kernel of the
# fallback slot, which is DIGEST, in the candidate slot, make it the saved
# default, and clear what is armed and try's lines.
installed()
{
    [ "$(slot fallback)" = "$1" ] || fail "the fallback slot does not hold $1"
    if [ "$(slot candidate)" != "$1" ]; then
        net
        f=/run/step-kernel
        kernel fallback > $f
        rach2-bootctl kernel $f
        rm -f $f
        [ "$(slot candidate)" = "$1" ] || fail "the candidate slot does not read back"
    fi
    rach2-bootctl env saved_entry candidate
    rach2-bootctl cancel
    rach2-generation cancel
    clear
    ! armed || fail "the menu slot still has lines of try"
    sync
}

# stage FILE: write FILE in the menu slot, once bootctl has checked its lines.
stage()
{
    { rach2-bootctl check-config "$1" && rach2-bootctl config "$1"; } || fail "the menu slot was not written"
    raw boot.cfg | head -c "$(wc -c < "$1")" | cmp -s - "$1" || fail "the menu slot does not read back"
    rm -f "$1"
}

# has WORD: whether this boot's line has WORD.
has()
{
    grep -qwF -- "$1" /proc/cmdline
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
    "try "[4-9] | "try "[1-9][0-9]*)
        new=$1 file=$2 want=$3 installed=$4
        shift 4
        alone
        [ ${#want} -eq 64 ] && [ ${#installed} -eq 64 ] || fail "a digest has not 64 digits"
        [ -x "$new/init" ] || fail "$new has no init"
        [ "$(slot fallback)" = "$installed" ] || fail "the fallback slot does not hold $installed"
        if has rach2.slot=trialroot; then
            [ $# -eq 0 ] || fail "the menu has the line of this trial; new words need a restart first"
            [ "$(record candidate)" = "$new" ] || fail "the candidate is $(record candidate)"
            [ "$(slot candidate)" = "$want" ] ||
                fail "the candidate slot does not hold $want, and bootctl writes no kernel on a trial; restart first"
            raw boot.cfg | grep -qxF "$begin" || fail "the menu slot has no lines of try"
            rach2-bootctl trial candidate
            echo "step: armed again: the next boot is $new with $want"
            exit 0
        fi
        has rach2.slot=candidate || fail "this boot is not the candidate's"
        [ "$(sha256sum < "$file" | cut -c 1-64)" = "$want" ] || fail "$file is not $want"
        old=$(record running)
        [ "$(readlink -f /run/current-system)" = "$old" ] || fail "the running record, $old, does not run"
        case $(record candidate) in none | "$new") ;; *) fail "a candidate is published: $(record candidate)" ;; esac
        line "$@"
        rest=$(menu)
        ! printf '%s\n' "$rest" | sed '/^# bootctl fsck: armed at /,/^# bootctl fsck: end$/d' | grep -q multiboot ||
            fail "the menu slot starts something else"
        f=/run/step-menu
        # shellcheck disable=SC2016 # GRUB expands the variables
        {
            [ -z "$rest" ] || printf '%s\n' "$rest"
            echo "$begin"
            echo 'if [ "${next_entry}" = "candidate" ]; then'
            echo '    set next_entry='
            echo '    save_env next_entry'
            entry /boot/kernel "$image rach2.generation=candidate rach2.slot=trialroot$words${*:+ $*}"
            echo 'fi'
            own
            echo "$end"
        } > $f
        # In this order a cut between two of the writes starts OLD with the
        # installed kernel: the second block takes no record that is armed.
        stage $f
        rach2-generation publish "$new"
        rach2-bootctl generation none
        rach2-bootctl kernel "$file"
        [ "$(slot candidate)" = "$want" ] && [ "$(slot fallback)" = "$installed" ] || {
            rach2-bootctl cancel
            fail "a slot does not read back; the next boot is $old with the installed kernel"
        }
        sync
        echo "step: armed: the next boot is $new with $want; any after it is $old with $installed"
        ;;
    "tried 3")
        systemctl start rach2-health || fail "the checks failed"
        journalctl -b -u rach2-health -o cat --no-pager | grep '^rach2-' || :
        rach2-generation status
        systemctl is-system-running --wait || systemctl --failed --no-legend --plain
        has rach2.slot=trialroot || fail "this boot is no trial"
        [ "$(readlink -f /run/current-system)" = "$1" ] || fail "$1 does not run"
        [ "$(record running)" = "$2" ] || fail "the running record is $(record running)"
        [ "$(record fallback)" = "$3" ] || fail "the fallback is $(record fallback)"
        [ -z "$(systemctl --failed --no-legend --plain)" ] || fail "a unit failed"
        ;;
    "untry 1")
        alone
        [ "$(readlink -f /run/current-system)" = "$(record running)" ] && has rach2.slot=candidate ||
            fail "this is not the running system's own boot"
        unmarked
        installed "$1"
        echo "step: both slots hold $1, the candidate is the saved default, and the menu has no trial"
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
    "ready 6")
        old=$1 installed=$2 new=$3 file=$4 want=$5 previous=$6
        alone
        has rach2.slot=candidate || fail "this boot is not the candidate's"
        [ "$(readlink -f /run/current-system)" = "$old" ] || fail "$old does not run"
        [ "$(record running)" = "$old" ] || fail "the running record is $(record running)"
        [ "$(record candidate)" = none ] || fail "a candidate is published: $(record candidate)"
        case $(record fallback) in "$previous" | "$new") ;; *) fail "the fallback is $(record fallback)" ;; esac
        passed
        unmarked
        said=$(rach2-bootctl status)
        echo "$said" | grep -qx 'bootctl: saved_entry: candidate' || fail "the candidate is not the saved default"
        echo "$said" | grep -Eq '^bootctl: next_entry: (empty|absent)' || fail "a trial is armed"
        ! echo "$said" | grep -E "^bootctl: (trial root|recovery's check|rach2_fsck)" || fail "something is armed"
        ! raw boot.cfg | grep -q multiboot || fail "the menu slot starts something"
        for s in candidate fallback; do
            [ "$(slot $s)" = "$installed" ] || fail "the $s slot holds $(slot $s)"
        done
        grep -qxF "system $old" /etc/rach2/release || fail "the release's record does not name $old"
        [ -x "$new/init" ] || fail "$new has no init"
        [ "$(sha256sum < "$file" | cut -c 1-64)" = "$want" ] || fail "$file is not $want"
        echo "step: $old runs with $installed in both slots, and nothing is armed"
        ;;
    "keep 2")
        mkdir -p "$2"
        kernel fallback > "$2/kernel.new"
        [ "$(sha256sum < "$2/kernel.new" | cut -c 1-64)" = "$1" ] || fail "the fallback slot does not hold $1"
        sync "$2/kernel.new"
        mv "$2/kernel.new" "$2/kernel"
        [ -s "$2/release" ] || { cp /etc/rach2/release "$2/release.new" && sync "$2/release.new" &&
            mv "$2/release.new" "$2/release"; }
        sync -f "$2"
        echo "step: $2 has the installed kernel and the release's record"
        ;;
    "commit 3")
        new=$1 want=$2 installed=$3
        alone
        has rach2.slot=trialroot || fail "this boot is no trial"
        [ "$(readlink -f /run/current-system)" = "$new" ] || fail "$new does not run"
        passed
        armed || fail "the menu slot has no lines of try; the trial is committed already, or undone"
        [ "$(slot candidate)" = "$want" ] || fail "the candidate slot does not hold $want"
        [ "$(slot fallback)" = "$installed" ] || fail "the fallback slot does not hold $installed"
        # Until the last write, which is the commit, every boot is the running
        # record's with the installed kernel, by try's second block.
        rach2-generation publish "$new"
        rach2-bootctl env saved_entry candidate
        clear
        sync
        echo "step: committed: every boot is now $new with $want, once the next has passed its checks"
        ;;
    "accept 5")
        new=$1 old=$2 want=$3 commit=$4 name=$5
        alone
        has rach2.slot=candidate || fail "this boot is not the candidate's"
        [ "$(readlink -f /run/current-system)" = "$new" ] || fail "$new does not run"
        [ "$(record running)" = "$new" ] || fail "$new was not kept"
        [ "$(record fallback)" = "$old" ] || fail "the fallback is $(record fallback)"
        passed
        unmarked
        ! armed || fail "the menu slot has lines of try"
        [ "$(slot candidate)" = "$want" ] || fail "the candidate slot does not hold $want"
        root=$(grep -E '^(root|gnu) ' /etc/rach2/release) || fail "the release's record names no GNU root"
        [ "$(slot fallback)" = "$want" ] || rach2-bootctl fallback
        [ "$(slot fallback)" = "$want" ] || fail "the fallback slot does not read back"
        profile "$new"
        printf 'commit %s\nmilestone %s\nfull \n%s\nsystem %s\n' "$commit" "$name" "$root" "$new" | release
        sync
        echo "step: accepted: both slots hold $want, and the release's record names $commit"
        ;;
    "undo 4")
        old=$1 installed=$2 new=$3 dir=$4
        alone
        now=$(readlink -f /run/current-system)
        if has rach2.slot=trialroot; then
            [ "$(record running)" = "$old" ] || fail "the running record is $(record running)"
            [ "$(slot fallback)" = "$installed" ] || fail "the fallback slot does not hold $installed"
            net
            rach2-bootctl env saved_entry fallback
            rach2-bootctl cancel
            rach2-generation cancel
            sync
            echo "step: restart, then undo again: the next boot is $old with $installed"
            exit 0
        fi
        has rach2.slot=candidate || fail "this boot is not the candidate's"
        unmarked
        [ "$(record running)" = "$now" ] || fail "the running record, $(record running), does not run"
        case $now in
            "$new")
                [ "$(record fallback)" = "$old" ] || fail "the fallback is $(record fallback)"
                [ "$(sha256sum < "$dir/kernel" | cut -c 1-64)" = "$installed" ] || fail "$dir/kernel is not $installed"
                # An accept that was cut off leaves none there for net to start.
                kernel fallback > /dev/null
                net
                rach2-bootctl kernel "$dir/kernel"
                [ "$(slot candidate)" = "$installed" ] || fail "the candidate slot does not read back"
                rach2-generation rollback
                rach2-bootctl env saved_entry candidate
                clear
                sync
                echo "step: restart, then undo again: the next boot is $old with $installed"
                ;;
            "$old")
                if [ "$(slot fallback)" != "$installed" ]; then
                    ! armed || fail "the menu slot has lines of try and the fallback slot another kernel"
                    [ "$(slot candidate)" = "$installed" ] || fail "no slot holds $installed"
                    rach2-bootctl env saved_entry candidate
                    rach2-bootctl cancel
                    rach2-bootctl fallback
                fi
                installed "$installed"
                profile "$old"
                [ ! -s "$dir/release" ] || release < "$dir/release"
                sync
                echo "step: back: $old runs, and both slots hold $installed"
                ;;
            *) fail "$now runs" ;;
        esac
        ;;
    *)
        sed -n 's/^# Usage: /usage: /p; s/^#        step/       step/p' "$0" >&2
        exit 2
        ;;
esac

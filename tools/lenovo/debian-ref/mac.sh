#!/bin/sh
# shellcheck disable=SC2086,SC2046 # no path or word list here has a space
# mac.sh CMD: the Mac's side of the 80-2 session on the Lenovo's Debian, and of
# its rehearsal in a Debian 13 guest under QEMU.
#   lock | unlock     take or give back the Lenovo's lock (lenovo_lock.sh)
#   arm               from Rach2: save p1, copy GRUB's linux and ext2
#                     modules into its current FAT, stage boot.cfg, which
#                     boots Debian's kernel and initrd from p5, with
#                     bootctl config, arm one boot with bootctl trial
#                     recovery, and reboot into Debian
#   wait-debian | wait-rach2   wait up to 6 min for the system to answer SSH
#   push              the scripts and the games layer's replays to
#                     /root/ref80, the pinned sources to /srv/ref80/cache
#   run STEP ARGS     sh /root/ref80/STEP.sh ARGS on the target
#   sh CMD            any command on the target
#   fetch             the target's /srv/ref80/out into build/runs/80-2/
#   leave             leave.sh --now on Debian: end state, rtcwake
#   restore           from Rach2: put p1 back as arm found it and check it
#   rehearse-up | rehearse-down   the rehearsal guest
# REHEARSE=1 points push, run, sh and fetch at the rehearsal guest. CARD, #2560
# unless given, is the card the Lenovo's lock names.
set -eu
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
M=$(cd "$(git -C "$T" rev-parse --git-common-dir)/.." && pwd)
KEY=$(sh "$T/tools/flow/machine_key.sh")
K2=$M/build/flow/coordinator/graphics-research/run2
C=$M/build/cache/80-2
OUTDIR=$M/build/runs/80-2
LOCK="sh $T/tools/flow/lenovo_lock.sh"
CARD=${CARD:-#2560}
HOST=192.168.0.106
SSHO="-i $KEY -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR -o StrictHostKeyChecking=accept-new -o ServerAliveInterval=15"
rssh() { /usr/bin/ssh -o StrictHostKeyChecking=yes $SSHO -o UserKnownHostsFile=$K2/lenovo-known root@$HOST "$@"; }
if [ "${REHEARSE:-0}" = 1 ]; then
	OUTDIR=$M/build/runs/80-2-rehearsal
	tssh() { /usr/bin/ssh $SSHO -o UserKnownHostsFile=$C/rehearse/known -p 2280 root@127.0.0.1 "$@"; }
else
	tssh() { /usr/bin/ssh $SSHO -o UserKnownHostsFile=$K2/lenovo-known-debian root@$HOST "$@"; }
fi
say() { echo "$(date +%T) mac: $*"; }
# waitfor FN: until FN true answers, at most 360 s.
waitfor() {
	t0=$(date +%s)
	while [ $(($(date +%s) - t0)) -lt 360 ]; do
		$1 true 2> /dev/null && { say "answered $(($(date +%s) - t0)) s after the wait began"; return 0; }
		sleep 5
	done
	say "no answer in 360 s"; return 1
}
# grubmods: GRUB's linux, ext2 and fshelp modules in $C/grub, from the
# grub-efi-amd64-bin package that vendor/grub/manifest.txt pins, whose build
# made the boot partition's BOOTX64.EFI.
grubmods() {
	[ -s $C/grub/ext2.mod ] && [ -s $C/grub/fshelp.mod ] && [ -s $C/grub/linux.mod ] && return 0
	snap=$(awk '$1 == "snapshot" { print $2 }' $T/vendor/grub/manifest.txt)
	set -- $(awk '$1 == "package" && $2 == "grub-efi-amd64-bin" { print $3, $5 }' $T/vendor/grub/manifest.txt)
	g=$(mktemp -d "$C/grub-deb.XXXXXX")
	curl -sSfL -o $g/bin.deb "$snap/pool/main/g/grub2-unsigned/grub-efi-amd64-bin_${1}_amd64.deb"
	[ "$(shasum -a 256 $g/bin.deb | cut -d' ' -f1)" = "$2" ] || { echo "mac: grub-efi-amd64-bin $1: wrong SHA-256" >&2; rm -rf $g; exit 1; }
	(cd $g && ar x bin.deb data.tar.xz && tar xf data.tar.xz ./usr/lib/grub/x86_64-efi/linux.mod \
	    ./usr/lib/grub/x86_64-efi/ext2.mod ./usr/lib/grub/x86_64-efi/fshelp.mod)
	mkdir -p $C/grub
	cp $g/usr/lib/grub/x86_64-efi/linux.mod $g/usr/lib/grub/x86_64-efi/ext2.mod $g/usr/lib/grub/x86_64-efi/fshelp.mod $C/grub/
	rm -rf $g
}
case ${1:-} in
grubmods) grubmods ;;
lock)
	$LOCK take "$CARD" && say "lock taken for $CARD" ;;
unlock) $LOCK free "$CARD" && say "lock given back" ;;
arm)
	[ "${REHEARSE:-0}" != 1 ] && $LOCK take "$CARD" || exit 1
	grubmods
	rssh 'cat /etc/rach2/release; if command -v rach2-bootctl > /dev/null; then rach2-bootctl status; else bootctl status; fi' \
	    > "$C/rach2-before.txt"
	cat "$C/rach2-before.txt"
	stage_cmd=$(cat <<'REMOTE'
set -eu
stage=
finished=
trap 'rc=$?; [ -z "$stage" ] || rm -rf "$stage" || rc=1; [ -n "$finished" ] || [ "$rc" -ne 0 ] || rc=1; exit "$rc"' EXIT
trap 'exit 1' HUP INT TERM
stage=$(mktemp -d /dev/shm/debian-ref.XXXXXX)
tar -xf - -C "$stage"
sh "$stage/bootpart.sh" arm "$stage"
finished=1
REMOTE
)
	rc=0
	COPYFILE_DISABLE=1 tar --no-xattrs --uid 0 --gid 0 -cf - \
	    -C "$D" bootpart.sh boot.cfg p1runs.py -C "$C/grub" linux.mod ext2.mod fshelp.mod |
	    rssh "$stage_cmd" > "$C/arm.txt" || rc=$?
	cat "$C/arm.txt"
	before=$(sed -n 's/^debian-boot: before: //p' "$C/arm.txt")
	if [ -n "$before" ]; then printf '%s\n' "$before" > "$C/p1-before.sha256"; fi
	[ "$rc" -eq 0 ] || exit "$rc"
	printf '%s\n' "$before" | grep -Eq '^[0-9a-f]{64}$'
	grep -Fxq 'bootctl: next_entry: recovery' "$C/arm.txt"
	say "rebooting Rach2 into Debian"
	rssh 'nohup sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &' </dev/null
	;;
wait-debian) waitfor tssh ;;
wait-rach2) waitfor rssh ;;
push)
	tssh 'mkdir -p /root/ref80 /srv/ref80/cache'
	tar --no-xattrs --no-mac-metadata -cf - -C $D --exclude mac.sh --exclude rehearse.sh . | tssh 'tar xf - -C /root/ref80'
	# The games' fixed replays are the games layer's, which Rach2 plays too.
	tar --no-xattrs --no-mac-metadata -cf - -C $T/vendor/gnu/games replays | tssh 'tar xf - -C /root/ref80'
	[ "${REHEARSE:-0}" = 1 ] && tssh 'touch /root/ref80/rehearse'
	tssh 'set -e; . /root/ref80/lib.sh; gfx true'
	cut -d' ' -f3 $D/SHA256SUMS | while read -r f; do
		tssh "test -s /srv/ref80/cache/$f" < /dev/null 2> /dev/null || cat $C/$f | tssh "cat > /srv/ref80/cache/$f"
	done
	tssh 'cd /srv/ref80/cache && sha256sum -c /root/ref80/SHA256SUMS'
	;;
run) shift; s=$1; shift; tssh "sh /root/ref80/$s.sh $*" ;;
sh) shift; tssh "$@" ;;
fetch)
	mkdir -p $OUTDIR
	tssh 'tar cf - -C /srv/ref80 out' | tar xf - -C $OUTDIR
	tssh 'tar cf - -C /root/ref80 replays' 2> /dev/null | tar xf - -C $OUTDIR 2> /dev/null || true
	say "fetched into $OUTDIR: $(du -sh $OUTDIR | cut -f1)"
	;;
leave) tssh 'sh /root/ref80/leave.sh --now' ;;
restore)
	[ "${REHEARSE:-0}" != 1 ] && $LOCK take "$CARD" || exit 1
	if ! rssh 'sh -s restore' < "$D/bootpart.sh" > "$C/restore.txt"; then
	    cat "$C/restore.txt" >&2
	    exit 1
	fi
	cat "$C/restore.txt"
	if [ -s "$C/p1-before.sha256" ]; then
	    want=$(awk 'NR == 1 {print $1}' "$C/p1-before.sha256")
	    grep -Fxq "debian-boot: restored: $want" "$C/restore.txt"
	fi
	;;
rehearse-up) sh $D/rehearse.sh up ;;
rehearse-down) sh $D/rehearse.sh down ;;
*) sed -n '2,23p' "$0" >&2; exit 1 ;;
esac

#!/bin/sh
# mktrial.sh: put what trial.sh needs into one directory, to copy to a machine.
#
# Usage: mktrial.sh GUEST OUTDIR
#
# GUEST is the directory that ../../kvm/guests/mkdebian.sh made. OUTDIR gets
# trial.sh, ../gpu.sh, the guest's vmlinuz, its initrd with guest-init as /init,
# and SHA256SUMS of the four, which trial.sh checks. It needs MKCPIO, the
# archive writer of tests/system/wifi/mkcpio.c, built.
set -e
here=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$here/../../.." && pwd)
[ $# -eq 2 ] || { echo 'usage: mktrial.sh GUEST OUTDIR' >&2; exit 2; }
mkcpio=${MKCPIO:-$REPO/build/tools/wifi/mkcpio}
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$2" "$REPO/build/tmp"
work=$(mktemp -d "$REPO/build/tmp/gpu-trial.XXXXXX")

printf 'f\t755\tinit\t%s\n' "$here/guest-init" > "$work/list"
"$mkcpio" "$work/more" "$work/list"
# Linux unpacks both archives in turn, so the later /init is the one that runs.
cat "$1/initrd" "$work/more" > "$2/initrd"
cp "$1/vmlinuz" "$2/vmlinuz"
cp "$here/trial.sh" "$here/../gpu.sh" "$2/"
(cd "$2" && sha256sum trial.sh gpu.sh vmlinuz initrd > SHA256SUMS)
echo "mktrial: result: $2"

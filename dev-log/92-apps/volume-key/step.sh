#!/bin/sh
# step.sh: run lenovo.sh on an installed machine, fetch its files and print
# their figures.
#
# Usage: step.sh OUT PRESSES SSH...
#
# SSH is the command that runs a line as root on the machine, such as
# `ssh -i KEY root@LENOVO`; the caller holds the machine's lock. OUT is a
# directory here for the files. The programs are those of build/volume/tools,
# which ../volume-key.md says how to build. The status is lenovo.sh's.
set -u
here=$(cd "$(dirname "$0")" && pwd)
tools=$here/../../../build/volume/tools/bin
out=$1 presses=$2
shift 2
mkdir -p "$out"
tar --owner=0 --group=0 -chf "$out/step.tar" -C "$tools" tone lat wtype -C "$here" session.sh lenovo.sh || exit 1
"$@" "umask 077; s=/run/volume-key-step; mkdir \$s && cat > \$s/tar && tar -C \$s -xf \$s/tar lenovo.sh &&
    sh \$s/lenovo.sh /run/volume-key-out $presses < \$s/tar; rc=\$?; rm -rf \$s; exit \$rc" < "$out/step.tar"
status=$?
"$@" 'cd /run/volume-key-out && tar -cf - . ; rm -rf /run/volume-key-out' < /dev/null | tar -C "$out" -mxf -
echo "step: status $status"
python3 "$here/sums.py" "$out"
exit $status

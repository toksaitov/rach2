#!/bin/sh
#
# trykernel.sh: try one kernel alone on the LENOVO, on the system that install.sh
# has installed, and go back. It is install.sh with the values of such a trial,
# whose new system is the installed one under another store path, since
# `rach2-generation publish` takes no system that runs already.
#
# Usage: NEW_KERNEL=SHA256 trykernel.sh before|install KERNEL DAY
#        NEW_KERNEL=SHA256 trykernel.sh check trial|old
#        NEW_KERNEL=SHA256 trykernel.sh restart|undo|last
#
# NEW_KERNEL is the digest of the kernel in the machine's file KERNEL. The order
# is before, install, check trial, the measurement, restart, check old, undo, and
# the next kernel then begins with before. undo ends the trial from its own boot
# too: undo, check old, undo. install.sh's header says what each does.
#
# A trial that hangs or fails its checks gives way to the installed system and
# kernel at the next restart. The records never change, and commit, accept and
# volumes are refused. Never run install.sh's own undo for a trial: it takes the
# installed system away.

set -eu
case "${NEW_KERNEL:-}" in
    '' | *[!0-9a-f]*) echo "trykernel: NEW_KERNEL is no digest of a kernel" >&2; exit 2 ;;
esac
[ ${#NEW_KERNEL} -eq 64 ] || { echo "trykernel: NEW_KERNEL has not 64 digits" >&2; exit 2; }
TRYKERNEL=$NEW_KERNEL exec sh "$(dirname "$0")/install.sh" "$@"

#!/bin/sh
# guest.sh KERNEL PROGRAM OUT "WORDS": guest.py, by the name the other scripts call
exec python3 "$(dirname "$0")/guest.py" "$@"

#!/usr/bin/env sh
#
# host.sh: run the bash script on its input where Nix is, and pass on what it
# writes, byte for byte: here, when this machine has Nix, and otherwise in
# WSL on the testing host.
#
# Usage: host.sh < SCRIPT
#
set -eu

if command -v nix > /dev/null 2>&1; then
    exec bash -s
fi
exec ssh -o BatchMode=yes -o ConnectTimeout=20 -o ServerAliveInterval=15 \
    -o ServerAliveCountMax=4 testing 'MSYS_NO_PATHCONV=1 wsl.exe -- bash -s'

#!/bin/sh
# machine_key.sh: print the path of the private key that signs in as root to
# the owner's machine, the Lenovo, for the tools that work on it.
#
# Usage: machine_key.sh [-p]
#
# RACH2_MACHINE_KEY names the key, ~/.ssh/id_ed25519_rach2_lenovo when it is
# not set.
# The owner makes it once, outside the repository, whose keys a real machine
# never takes:
#
#     ssh-keygen -t ed25519 -N '' -C rach2-lenovo \
#         -f ~/.ssh/id_ed25519_rach2_lenovo
#
# -p prints instead the public half, TYPE KEY without its comment, which a
# release gives the systems it builds for the machine. Exit 0; 1 with the
# reason when there is no such pair or anyone has its private half
# (utils/published-keys); 2 for a usage error.
set -u

fail()
{
    echo "machine-key: $*" >&2
    exit 1
}

case $# in
    0) public= ;;
    1) public=1; [ "$1" = -p ] || { echo 'usage: machine_key.sh [-p]' >&2; exit 2; } ;;
    *) echo 'usage: machine_key.sh [-p]' >&2; exit 2 ;;
esac
key=${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}
[ -f "$key" ] && [ -f "$key.pub" ] ||
    fail "no key pair at $key: make the machine's own, as this script's header says, or name it in RACH2_MACHINE_KEY"
found=0
sh "$(dirname "$0")/../../utils/published-keys" "$key.pub" > /dev/null || found=$?
case $found in
    0) fail "anyone has the private half of $key; make the machine a key of its own" ;;
    1) ;;
    *) fail "$key.pub could not be searched for published keys" ;;
esac
# ssh refuses a private key that others can read.
chmod 600 "$key" || fail "$key could not be made private"
if [ -z "$public" ]; then
    printf '%s\n' "$key"
    exit 0
fi
half=$(awk '$1 ~ /^(ssh|ecdsa|sk)-[a-z0-9@.-]+$/ && $2 ~ /^[A-Za-z0-9+\/=]+$/ { print $1, $2; exit }' "$key.pub")
[ -n "$half" ] || fail "$key.pub has no public key"
printf '%s\n' "$half"

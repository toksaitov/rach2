#!/usr/bin/env sh

#
# gen_demo_key.sh: write authorized_keys and test_authorized_keys, the SSH
# keys the images' root and test accounts accept.
#
# There is a key pair for each account: rach2_demo_ed25519 for root and
# rach2_test_ed25519 for the test account. Each clone makes its own, which git
# ignores, so that an image accepts the keys of the clone that built it and no
# other's. Their public halves become authorized_keys and
# test_authorized_keys, which the manifests stage into each account's
# ~/.ssh. A key pair is made only when it is absent, or when
# RACH2_REPLACE_KEYS=1 asks for new ones.
#
# From 2026-10-09 to 2026-12-17 one pair for each account was committed, and
# the repository is public, so anyone has their private halves
# (utils/published-keys). A clone that still has one of them gets a pair of
# its own in its place, and a list with one is refused. With the argument
# `stale` the script only removes what a clone has left of those pairs, which
# the Makefile asks for as it starts, so that its rules make them again.
#
#   ssh -i krffs/rach2_demo_ed25519 -p 2222 root@localhost
#   ssh -i krffs/rach2_test_ed25519 -p 2222 test@localhost
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# published FILE: succeed when FILE, a list of keys, has one whose private half
# is public; a search that fails ends the script.
published() {
    found=0
    sh ../utils/published-keys "$1" > /dev/null || found=$?
    [ "$found" -lt 2 ] || exit 1
    return "$found"
}

# drop_published: remove each key pair of this clone that is a published one,
# with the list made from it, and take the published keys out of the recovery
# system's list, which goes too when that leaves it no key.
drop_published() {
    for pair in rach2_demo_ed25519:authorized_keys rach2_test_ed25519:test_authorized_keys; do
        key=${pair%%:*}
        list=${pair#*:}
        if [ -f "$key.pub" ] && published "$key.pub"; then
            rm -f "$key" "$key.pub" "$list"
            echo "gen_demo_key: krffs/$key was a key pair that anyone has; this clone makes its own" >&2
        elif [ -f "$list" ] && published "$list"; then
            rm -f "$list"
        fi
    done
    list=recovery_authorized_keys
    if [ -f "$list" ] && published "$list"; then
        (umask 077 && sh ../utils/published-keys -r "$list" > "$list.$$") || exit 1
        if grep -q '^[[:space:]]*[^#[:space:]]' "$list.$$"; then
            mv "$list.$$" "$list"
        elif [ -f authorized_keys ]; then
            cat authorized_keys > "$list.$$"
            mv "$list.$$" "$list"
        else
            # The tree has a recovery key, so the one it gets is its own.
            rm -f "$list.$$"
            make_keys
            cp authorized_keys "$list"
        fi
        echo "gen_demo_key: took the published keys out of krffs/$list" >&2
    fi
}

# gen_key KEY PUB USER: make the key pair KEY and its public half PUB for a
# login as USER, unless the pair is present.
gen_key() {
    key="$1"
    pub="$2"
    user="$3"

    if [ -f "$key" ] && [ -f "$key.pub" ] && [ -z "${RACH2_REPLACE_KEYS:-}" ]; then
        return 0
    fi
    if [ -f "$key" ]; then
        echo "gen_demo_key: replacing the keypair already in krffs/" >&2
    fi
    if ! command -v ssh-keygen >/dev/null 2>&1; then
        echo "gen_demo_key: no krffs/$pub and no ssh-keygen to make one." >&2
        echo "gen_demo_key: the os-real image stages the key for its SSH login, so this is fatal." >&2
        echo "gen_demo_key: install openssh, or drop a public key at krffs/$pub." >&2
        exit 1
    fi
    rm -f "$key" "$key.pub"
    ssh-keygen -t ed25519 -N "" -C "rach2-$user" -f "$key" >/dev/null
    # The public half is copied to a temporary and renamed into place, so an
    # interrupted run leaves no partial $pub that a later run would accept.
    cp "$key.pub" "$pub.tmp"
    [ -s "$pub.tmp" ] || { echo "gen_demo_key: empty public key for $user." >&2; exit 1; }
    mv "$pub.tmp" "$pub"
    echo "gen_demo_key: wrote krffs/$key" >&2
    echo "gen_demo_key: log in with ssh -i krffs/$key -p 2222 $user@localhost" >&2
}

# add_local_keys KEY PUB: write PUB as the public half of KEY followed by
# krffs/PUB.extra, if it exists: the public keys of whoever works on this
# machine, or of the machine that an image is for. The .extra file is ignored
# by git, so a clone builds images that accept its own key alone.
#
# PUB is written whole each time, not appended to, so a rebuild gives the
# same file and deleting the .extra file takes its keys out again. Nothing
# is written when the public half of KEY is absent, the case of a public key
# put in PUB by hand.
add_local_keys() {
    key="$1"
    pub="$2"
    extra="$pub.extra"

    [ -f "$key.pub" ] || return 0

    # A private key here would be staged into the image, so every line but a
    # blank or a comment must begin with a key type, and the words PRIVATE
    # KEY, which every private key format has, must not appear.
    if [ -f "$extra" ]; then
        if grep -q 'PRIVATE KEY' "$extra"; then
            echo "gen_demo_key: krffs/$extra has a PRIVATE key; use the .pub half" >&2
            exit 1
        fi
        if grep -qvE '^[[:space:]]*($|#|(ssh-(rsa|ed25519|dss)|ecdsa-sha2-|sk-)[^[:space:]]*[[:space:]])' \
               "$extra"; then
            echo "gen_demo_key: krffs/$extra has a line that is not a public key" >&2
            exit 1
        fi
        if published "$extra"; then
            echo "gen_demo_key: krffs/$extra has a key whose private half is public (utils/published-keys)" >&2
            exit 1
        fi
    fi

    {
        cat "$key.pub"
        [ -f "$extra" ] && cat "$extra"
    } > "$pub.tmp"
    [ -s "$pub.tmp" ] || { echo "gen_demo_key: composed an empty krffs/$pub" >&2; exit 1; }
    # PUB is replaced only when its contents change, so that it keeps its
    # time and a rebuild does not restage the images that have it.
    if [ -f "$pub" ] && cmp -s "$pub.tmp" "$pub"; then
        rm -f "$pub.tmp"
    else
        mv "$pub.tmp" "$pub"
    fi
    if [ -f "$extra" ]; then
        echo "gen_demo_key: krffs/$pub has this clone's key and krffs/$extra" >&2
    fi
}

# make_keys: make what is absent of the pairs and the lists. One run at a time:
# the targets of a make -j must not interleave their writes. The lock is a file
# that the shell creates under noclobber, with O_EXCL; mkdir(1) is no lock
# where it is uutils', as on Ubuntu, which lets two runs make one directory.
make_keys() {
    until (set -C && : > .gen_demo_key.lock) 2> /dev/null; do
        sleep 1
    done
    trap 'rm -f .gen_demo_key.lock' EXIT
    gen_key rach2_demo_ed25519 authorized_keys      root
    gen_key rach2_test_ed25519 test_authorized_keys test
    add_local_keys rach2_demo_ed25519 authorized_keys
    add_local_keys rach2_test_ed25519 test_authorized_keys
    rm -f .gen_demo_key.lock
    trap - EXIT
}

drop_published
[ "${1:-}" = stale ] || make_keys

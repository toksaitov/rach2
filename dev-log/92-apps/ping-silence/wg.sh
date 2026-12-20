#!/bin/sh
# wg.sh VERB: a WireGuard tunnel from the host's side of ahci.sh's guest to
# the guest, with wireguard-go at both ends, so that a ping reaches the guest
# through a Go program in user space, as it reaches the LENOVO through
# tailscaled, whose data path is wireguard-go. From the worktree, with the
# guest up (../stall-runaway/ahci.sh up):
#
#   keys          two key pairs, made with openssl, in build/tmp/6672/wg
#   guest         copy wireguard-go into the guest's /run and start it as
#                 root with an oom_score_adj of -1000, as tailscaled runs, on
#                 wg0 with 10.79.0.1, listening on UDP 51820, which the
#                 firewall opens as nix/tailscale opens tailscaled's port
#   ping SECONDS  start wireguard-go on wgh, 10.79.0.2, in the namespace of
#                 dryrun.sh's tap, in a mount namespace of its own whose /run
#                 holds its socket, and ping 10.79.0.1 every 0.2 s through it
#                 for SECONDS, printing `ping -D`'s lines
#
# wireguard-go and the tools come from the pinned nixpkgs (nix/lock); the
# guest's store has the same glibc. The exit status is 0 when the verb did
# its work and 1 when it did not.

set -u
here=$(cd "$(dirname "$0")" && pwd)
K=build/tmp/6672/wg
AHCI="sh $here/../stall-runaway/ahci.sh"
mkdir -p "$K"

fail()
{
    echo "wg: $*" >&2
    exit 1
}

# hex FILE: the raw key at the end of the DER FILE, private or public, in hex.
hex()
{
    tail -c 32 "$1" | od -An -tx1 | tr -d ' \n'
}

# G CMD: CMD as root in the guest.
G()
{
    # shellcheck disable=SC2016 # the namespace's shell expands them
    $AHCI in sh -c 'ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
        -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$1"' sh "$1"
}

WG=$(nix-build --no-out-link -E '(import (import ./nix/lock) {}).wireguard-go')/bin/wireguard-go ||
    fail "no wireguard-go"
case ${1:-} in
    keys)
        for side in guest host; do
            openssl genpkey -algorithm X25519 -outform DER -out "$K/$side.key" || fail "openssl failed"
            openssl pkey -inform DER -in "$K/$side.key" -pubout -outform DER -out "$K/$side.pub" ||
                fail "openssl failed"
        done
        ;;
    guest)
        G "cat > /run/wireguard-go && chmod 755 /run/wireguard-go" < "$WG" || fail "the copy failed"
        G '(setsid sh -c "echo -1000 > /proc/self/oom_score_adj;
                exec env WG_I_PREFER_BUGGY_USERSPACE_TO_POLISHED_KMOD=1 /run/wireguard-go -f wg0" \
                > /run/wg.log 2>&1 < /dev/null &); sleep 2
            nft add rule inet nixos-fw input-allow udp dport 51820 accept' || fail "wireguard-go did not start"
        G "cat > /run/wgconf.sh && . /run/wgconf.sh && conf /run/wireguard/wg0.sock $(hex "$K/guest.key") 51820 \
            $(hex "$K/host.pub") && ip addr add 10.79.0.1/32 dev wg0 && ip link set wg0 up &&
            ip route add 10.79.0.2/32 dev wg0 && cat /run/wg.log" < "$here/wgconf.sh" || fail "wg0 is not configured"
        ;;
    ping)
        [ -n "${2:-}" ] || fail "ping needs SECONDS"
        # shellcheck disable=SC2016 # the inner shell expands them
        $AHCI in unshare -m sh -c '
            . "$1"
            hex() { tail -c 32 "$1" | od -An -tx1 | tr -d " \n"; }
            mount -t tmpfs tmpfs /run && mkdir -p /run/wireguard || exit 1
            WG_I_PREFER_BUGGY_USERSPACE_TO_POLISHED_KMOD=1 "$2" -f wgh > "$3/host.log" 2>&1 &
            w=$!
            sleep 2
            conf /run/wireguard/wgh.sock "$(hex "$3/host.key")" 51821 "$(hex "$3/guest.pub")" 10.77.0.2:51820 &&
                ip addr add 10.79.0.2/32 dev wgh && ip link set wgh up && ip route add 10.79.0.1/32 dev wgh || {
                kill $w
                exit 1
            }
            ping -D -i 0.2 -w "$4" 10.79.0.1
            kill $w' sh "$here/wgconf.sh" "$WG" "$K" "$2"
        ;;
    *)
        echo "usage: wg.sh keys|guest|ping SECONDS" >&2
        exit 2
        ;;
esac

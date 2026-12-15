#!/bin/sh
#
# ram_ssh.sh: SSH to a system that runs from RAM, over a userspace Tailscale
# node, on a tailnet of the test's own.
#
# The guest is the metal kernel with the rach2-tailscale image in QEMU, with
# a USB stick that keeps the node's identity: exFAT on x86-64, as Rach2's
# sticks have, and FAT32 on i686. Its network is restricted: it reaches the
# control server and the relay of build_tailnet.sh's program, and nothing
# else. SSH goes from the host through a peer of that tailnet, its relay and
# the guest's node to Dropbear. Port `direct` is QEMU's own forward to the
# guest's Dropbear, by which the script sets the guest up and reads its log.
#
# The rows:
#
#   enrol      an auth key on the stick lets the machine in, with nobody
#              there, and the key's file is gone afterwards
#   allowed    the allowed peer opens a shell and reads the guest's boot_id
#   denied     the denied peer's connection does not open, and the guest's
#              own filter is what dropped it
#   outbound   the guest reaches a peer's web server, by `tailscale nc` and
#              through the node's HTTP proxy
#   reboot     after a reboot the boot_id is another, and the node's key and
#              address and the SSH host key are the same
#   clock      with the machine's clock at 2001 the node still comes back
#   lost       without its state the machine is a new node with a new host
#              key, which waits until the address on its console is approved
#
# Usage: RACH2_ARCH=i686|x86_64 sh tests/system/tailscale/userspace/ram_ssh.sh
#
# Needs qemu, ssh, curl and, for i686, mformat; `make rach2-tailscale-image`
# and build_tailnet.sh run first. Its files are in a directory of build/tmp,
# removed at the end and kept, and named, after a failure.
#

set -u

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$DIR/../../../.." && pwd)"
. "$REPO/mk/arch.sh"
TAILNET="$REPO/build/tests/system/tailscale/tailnet"
GUEST=10.0.2.100

WORK=
QEMU_PID=
TAILNET_PID=
PASSED=

# Stop QEMU, if it runs, and wait for its end.
stop_guest() {
    [ -n "$QEMU_PID" ] || return 0
    kill "$QEMU_PID" 2>/dev/null
    wait "$QEMU_PID" 2>/dev/null
    QEMU_PID=
}

cleanup() {
    stop_guest
    if [ -n "$TAILNET_PID" ]; then
        kill "$TAILNET_PID" 2>/dev/null
        wait "$TAILNET_PID" 2>/dev/null
    fi
    [ -n "$WORK" ] || return 0
    if [ -n "$PASSED" ]; then
        rm -rf "$WORK"
    else
        echo "ram-ssh: kept: $WORK" >&2
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

fail() {
    echo "ram-ssh: FAIL: $RACH2_ARCH: $*" >&2
    exit 1
}

row() {
    echo "ram-ssh: ok: $RACH2_ARCH: $*"
}

port() {
    awk -v n="$1" '$1 == n { print $2 }' "$WORK/ports"
}

# login KNOWN PORT COMMAND: run COMMAND as root through PORT, the host key
# checked against the file KNOWN, or taken into it when the file is new.
login() {
    known=$1
    to=$2
    shift 2
    new=accept-new
    [ ! -s "$known" ] || new=yes
    ssh -q -i "$WORK/key" -p "$to" -o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=40 \
        -o HostKeyAlias=guest -o StrictHostKeyChecking="$new" -o UserKnownHostsFile="$known" \
        root@127.0.0.1 "$@" < /dev/null
}

# The same by QEMU's forward, whose host key nothing depends on.
direct() {
    ssh -q -i "$WORK/key" -p "$DIRECT" -o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=10 \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"
}

# Wait until COMMAND succeeds. The guest is given up when QEMU has ended or
# its console and the log of its services have both stood still for long.
await() {
    what=$1
    shift
    still=0
    size=
    until "$@" > "$WORK/await" 2>&1; do
        kill -0 "$QEMU_PID" 2>/dev/null || fail "$what: QEMU ended"
        now=$(wc -c < "$WORK/console")$(direct 'wc -c < /var/log/services' 2>/dev/null)
        [ "$now" != "$size" ] || still=$((still + 1))
        [ "$now" = "$size" ] || still=0
        size=$now
        [ "$still" -lt 60 ] || fail "$what: $(tail -n 3 "$WORK/await")"
        sleep 2
    done
}

# Boot the guest; the arguments go to QEMU.
start_guest() {
    "$ARCH_QEMU" -cpu max -m 512 -smp 2 -display none -serial "file:$WORK/console" \
        -kernel "$ARCH_BUILD/rach2-metal/kernel" -initrd "$ARCH_BUILD/images/rach2-tailscale.krffs" \
        -append "rach2.ip=none" \
        -netdev "user,id=net,restrict=on,hostfwd=tcp:127.0.0.1:$DIRECT-:22,guestfwd=tcp:$GUEST:$CONTROL-cmd:$TAILNET pipe $CONTROL,guestfwd=tcp:$GUEST:$RELAY-cmd:$TAILNET pipe $RELAY" \
        -device virtio-net-pci,netdev=net -device qemu-xhci \
        -drive "if=none,id=stick,format=raw,file=$WORK/stick.img" -device usb-storage,drive=stick \
        "$@" > "$WORK/qemu.log" 2>&1 &
    QEMU_PID=$!
}

nodes() {
    curl -sS "http://127.0.0.1:$ADMIN/nodes"
}

# Whether the newest node under test is number $1 and Dropbear answers on it.
reachable() {
    [ "$(nodes | wc -l | tr -d ' ')" = "$1" ] && login "$2" "$ALLOWED" true
}

boot_id() {
    login "$WORK/known" "$ALLOWED" cat /proc/sys/kernel/random/boot_id
}

for file in "$TAILNET" "$ARCH_BUILD/rach2-metal/kernel" "$ARCH_BUILD/images/rach2-tailscale.krffs"; do
    [ -s "$file" ] || fail "no $file"
done
mkdir -p "$REPO/build/tmp"
WORK=$(mktemp -d "$REPO/build/tmp/rach2-ram-ssh.XXXXXX")
cp "$REPO/krffs/rach2_demo_ed25519" "$WORK/key"
chmod 600 "$WORK/key"
: > "$WORK/console"

if [ "$RACH2_ARCH" = x86_64 ]; then
    make -s -C "$REPO" build/tests/host/mkexfatfixture build/tools/image/mkmbr || fail "the stick's tools"
    "$REPO/build/tests/host/mkexfatfixture" --make "$WORK/volume" --sectors 65536 --offset 2048 > /dev/null ||
        fail "the exFAT volume"
    dd if=/dev/zero of="$WORK/stick.img" bs=1048576 count=1 2>/dev/null
    cat "$WORK/volume" >> "$WORK/stick.img"
    "$REPO/build/tools/image/mkmbr" --lba "$WORK/stick.img" 2048:65536:07 > /dev/null || fail "mkmbr"
else
    make -s -C "$REPO" build/tools/image/mkmbr || fail "the stick's tools"
    dd if=/dev/zero of="$WORK/stick.img" bs=1048576 count=64 2>/dev/null
    "$REPO/build/tools/image/mkmbr" --lba "$WORK/stick.img" 2048:129024:0c > /dev/null || fail "mkmbr"
    mformat -i "$WORK/stick.img@@1048576" -F -T 129024 -v RACH2 :: || fail "mformat"
fi

"$TAILNET" serve "$WORK" 2> "$WORK/tailnet.log" &
TAILNET_PID=$!
until [ -s "$WORK/ports" ]; do
    kill -0 "$TAILNET_PID" 2>/dev/null || fail "tailnet: $(tail -n 3 "$WORK/tailnet.log")"
    sleep 1
done
CONTROL=$(port control)
RELAY=$(port derp)
ADMIN=$(port admin)
ALLOWED=$(port allowed)
DENIED=$(port denied)
DIRECT=$("$TAILNET" port)

# What the owner of a stick writes on it, from within the guest here.
start_guest
await "the first boot" direct 'test -s /var/lib/rach2-state/rach2/tailscale/ssh/dropbear_rsa_host_key'
state=/var/lib/rach2-state/rach2/tailscale
direct "tailscale-node stop; sleep 1" || fail "tailscale-node stop"
direct "mount -t \$(blkid | sed -n 's/.*LABEL=\"RACH2\".* TYPE=\"\([a-z]*\)\".*/\1/p') -o umask=177 \$(findfs LABEL=RACH2) /var/lib/rach2-state &&
        cat > $state/ca.pem" < "$WORK/ca.pem" || fail "writing the CA"
direct "cat > $state/authkey" < "$WORK/authkey" || fail "writing the auth key"
direct "printf 'login-server=https://$GUEST:$CONTROL\nhostname=ram\n' > $state/node.conf; sync; tailscale-node start" ||
    fail "writing node.conf"
await "enrol" reachable 1 "$WORK/known"
direct "test ! -e $state/authkey" || fail "enrol: the auth key is still on the stick"
node=$(nodes)
row "enrol: node $node"

here=$(direct cat /proc/sys/kernel/random/boot_id)
first=$(boot_id) || fail "allowed: no login"
[ -n "$first" ] && [ "$first" = "$here" ] || fail "allowed: boot_id [$first], not [$here]"
row "allowed: boot_id $first"

if login "$WORK/known" "$DENIED" true 2> /dev/null; then
    fail "denied: the denied peer logged in"
fi
denied=$(sed -n 's/.*denied: dial .*/&/p' "$WORK/tailnet.log" | tail -n 1)
direct 'grep "Drop: TCP{100" /var/log/services' > "$WORK/drops" || fail "denied: the guest dropped nothing: $denied"
row "denied: $(tail -n 1 "$WORK/drops" | sed 's/^[0-9/]* [0-9:]* //')"

peer=$(curl -sS "http://127.0.0.1:$ADMIN/peer")
# nc ends at the end of its input, so the input stays open for the answer.
got=$(direct "(printf 'GET / HTTP/1.0\r\n\r\n'; sleep 10) | tailscale nc $peer 80" | tail -n 1)
[ "$got" = "hello from the tailnet" ] || fail "outbound: tailscale nc gave [$got]"
got=$(direct "http_proxy=http://127.0.0.1:1055 wget -q -O - http://$peer/")
[ "$got" = "hello from the tailnet" ] || fail "outbound: the proxy gave [$got]"
row "outbound: $peer answered twice"

direct reboot 2> /dev/null
again() {
    reachable 1 "$WORK/known" && [ "$(boot_id)" != "$first" ]
}
await "reboot" again
second=$(boot_id)
[ -n "$second" ] || fail "reboot: no boot_id"
[ "$(nodes)" = "$node" ] || fail "reboot: the node is [$(nodes)], not [$node]"
row "reboot: boot_id $second, the same node and host key"

direct sync
stop_guest
start_guest -rtc base=2001-01-01T00:00:00
first=$second
await "clock" again
direct 'grep "clock: moved" /var/log/services' > "$WORK/clock" || fail "clock: the clock was not moved"
[ "$(nodes)" = "$node" ] || fail "clock: the node is [$(nodes)], not [$node]"
row "clock: $(cat "$WORK/clock")"

curl -sS "http://127.0.0.1:$ADMIN/approvals"
direct "kill \$(cat /var/run/tailscale/node.pid); sleep 3; rm -rf $state/ssh $state/tailscaled.state; sync" ||
    fail "lost: removing the state"
stop_guest
start_guest
shown() {
    sed -n 's/.*to let this machine in, open \(https:[^ ]*\).*/\1/p' "$WORK/console" | tr -d '\r' | grep .
}
await "lost" shown
curl -sSf "http://127.0.0.1:$ADMIN/approve" --get --data-urlencode "url=$(shown | tail -n 1)" ||
    fail "lost: the approval"
await "lost" reachable 2 "$WORK/known.new"
[ "$(nodes | sed -n 1p)" = "$node" ] || fail "lost: the first node changed"
if login "$WORK/known" "$ALLOWED" true 2> /dev/null; then
    fail "lost: the new machine has the old host key"
fi
row "lost: approved as node $(nodes | sed -n 2p), with a new host key"

direct poweroff 2> /dev/null
wait "$QEMU_PID"
QEMU_PID=
PASSED=yes
echo "ram-ssh: PASS: $RACH2_ARCH"

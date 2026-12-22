# nic.sh PROGRAM: run nic32, built for i686, on the network card of the
# default route, with the card's hardware address, IPv4 address, flags and
# index as the machine's own 64-bit ip(8) shows them. None of them is
# printed. The exit status is nic32's, or 2 with no default route.
#
# The program is built on the testing host and is static:
#   RACH2_ARCH=i686 sh vendor/musl/muslgcc -O2 -static -o nic32 nic32.c
card=$(ip route show default | sed -n 's/.* dev \([^ ]*\).*/\1/p' | head -n 1)
[ -n "$card" ] || {
    echo "nic: no default route" >&2
    exit 2
}
line=$(ip -o link show dev "$card")
index=${line%%:*}
hw=$(echo "$line" | sed -n 's/.*link\/ether \([0-9a-f:]*\).*/\1/p')
flags=0
for name in $(echo "$line" | sed -n 's/^[^<]*<\([^>]*\)>.*/\1/p' | tr , ' '); do
    case $name in
        UP) flags=$((flags | 1)) ;;
        BROADCAST) flags=$((flags | 2)) ;;
        LOOPBACK) flags=$((flags | 8)) ;;
        POINTOPOINT) flags=$((flags | 16)) ;;
        NOARP) flags=$((flags | 128)) ;;
        PROMISC) flags=$((flags | 256)) ;;
        MULTICAST) flags=$((flags | 4096)) ;;
    esac
done
ip4=$(ip -o -4 addr show dev "$card" | sed -n 's/.* inet \([0-9.]*\).*/\1/p' | head -n 1)
class=$(od -An -tu1 -j4 -N1 "$(readlink -f "$(command -v ip)")" | tr -d ' ')
echo "nic: ip is $((class * 32))-bit"
"$1" "$card" "$hw" "$flags" "$index" ${ip4:+"$ip4"}

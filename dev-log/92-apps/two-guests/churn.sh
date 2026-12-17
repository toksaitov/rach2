#!/bin/bash
#
# churn.sh SECONDS: bring a bridge with an address, a veth pair in it and a
# masquerade rule up and down for SECONDS, as Docker's start and stop do.
end=$((SECONDS + ${1:-10}))
n=0
while [ $SECONDS -lt $end ]; do
    {
        ip link add t6414br type bridge
        ip addr add 172.31.199.1/24 dev t6414br
        ip link set t6414br up
        ip link add t6414a type veth peer name t6414b
        ip link set t6414a master t6414br
        ip link set t6414a up
        ip link set t6414b up
        nft add table ip t6414
        nft add chain ip t6414 post "{ type nat hook postrouting priority 100; }"
        nft add rule ip t6414 post ip saddr 172.31.199.0/24 oifname != t6414br masquerade
        sleep 0.5
        nft delete table ip t6414
        ip link del t6414a
        ip link del t6414br
    } 2>> /tmp/churn.err
    n=$((n + 1))
done
echo "churned $n"

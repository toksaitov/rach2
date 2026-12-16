#!/usr/bin/env bash
# Docker's networks: published ports reached from the host and from a peer
# outside, the bridge's DNS, outgoing NAT, isolation between networks and of
# an internal one, a daemon's restart, and removal that leaves the host's
# routes, rules and tables, a tailnet's among them, as they were. Where
# Tailscale is up, with its routes in table 52, tailscale0 is the tailnet;
# elsewhere the script makes one as Tailscale would, beside a daemon that is
# not signed in. check.py puts lib.sh before it.
# shellcheck disable=SC2016 # until_ok expands its argument itself

F=/etc/rach2/docker-fixture
export DOCKER_HOST=unix:///run/docker.sock DOCKER_CONFIG=/run/nk-docker
mkdir -p "$DOCKER_CONFIG"

# get NETWORK URL: what a client container on the network fetches; when the
# client ran and could not fetch it within five seconds, `unnamed` for a name
# the network's DNS does not give, `unreached` for an address no connection
# reaches, in glibc's words or musl's, or `error: WHY` for another of wget's
# complaints; and `no client: WHY` when the client never ran, so that a
# failed launch is no proof of isolation.
get() {
    local said
    said=$(docker run --rm --network "$1" "$img" /bin/busybox sh -c '
        echo client
        if said=$(/bin/busybox wget -T 5 -qO- "$1" 2>&1); then
            echo "$said"
        else
            echo "error: $said"
        fi' get "$2" 2> /dev/null) || {
        echo "no client: docker run's status $?"
        return
    }
    case $said in
        client) ;;
        client?*) printf '%s\n' "${said#client?}" | sed \
            -e 's/^error: wget: bad address .*/unnamed/' \
            -e 's/^error: wget: download timed out$/unreached/' \
            -e 's/^error: wget: can.t connect to remote host .*: \(Connection refused\|Connection timed out\|Operation timed out\|No route to host\|Host is unreachable\|Network is unreachable\|Network unreachable\)$/unreached/' ;;
        *) echo "no client: $said" | head -n 1 ;;
    esac
}

# until_up COMMAND: until_ok for as long as a daemon takes to start again,
# at most 1200 tries.
until_up() {
    for _ in $(seq 1200); do
        if eval "$1" > /dev/null 2>&1; then return 0; fi
        sleep 0.05
    done
    return 1
}

# host_state: the host's routes, rules and tables other than Docker's, and
# other than the link-local ones dhcpcd adds to a new link when it likes.
host_state() {
    ip route show table all | sed 's/ expires [0-9]*sec//' |
        grep -v '^local\|^broadcast\|^multicast\|^169\.254\.\|linkdown\|veth\|nk-[aci] '
    ip rule
    nft list tables | grep -v docker
}

python3 "$F/registry.py" 127.0.0.1 /run/nk-registry "$F/busybox" > /run/nk-registry.log 2>&1 &
registry=$!
until [ -s /run/nk-registry ] || ! kill -0 "$registry" 2> /dev/null; do
    sleep 0.2
done
read -r port pin < /run/nk-registry
img=127.0.0.1:$port/fixture@$pin
docker pull -q "$img" > /dev/null
is "docker pull" 0 "$?"

# A peer outside the machine, in a namespace of its own behind a veth pair,
# which reports the source address of what reaches it.
ip netns add nk-peer
ip link add nk-p type veth peer name eth0 netns nk-peer
ip addr add 192.0.2.1/30 dev nk-p
ip link set nk-p up
ip -n nk-peer addr add 192.0.2.2/30 dev eth0
ip -n nk-peer link set eth0 up
ip -n nk-peer link set lo up
ip -n nk-peer route add default via 192.0.2.1
ip netns exec nk-peer python3 "$F/registry.py" 192.0.2.2 /run/nk-peer > /run/nk-peer.log 2>&1 &
peer=$!
until [ -s /run/nk-peer ] || ! kill -0 "$peer" 2> /dev/null; do
    sleep 0.2
done
read -r peer_port _ < /run/nk-peer

# A tailnet's interface, routes, rule and table, as Tailscale makes them.
if ip route show table 52 2> /dev/null | grep -q ' dev tailscale0'; then
    ts=tailscale0
    ts_addr=100.100.100.100
else
    ts=nk-ts
    ts_addr=100.64.1.1
    ip tuntap add dev nk-ts mode tun
    ip addr add 100.64.0.1/32 dev nk-ts
    ip link set nk-ts up
    ip route add 100.64.0.0/10 dev nk-ts table 52
    ip rule add pref 5270 table 52
    nft add table ip nk-ts
    nft add chain ip nk-ts forward '{ type filter hook forward priority 0; policy accept; }'
    nft add rule ip nk-ts forward iifname nk-ts counter accept
fi
before=$(host_state)

docker network create -o com.docker.network.bridge.name=nk-a nk-a > /dev/null
docker network create -o com.docker.network.bridge.name=nk-c nk-c > /dev/null
docker network create --internal -o com.docker.network.bridge.name=nk-i nk-i > /dev/null
is "three networks and their bridges" "nk-a nk-c nk-i" \
    "$(for b in nk-a nk-c nk-i; do ip link show "$b" > /dev/null && printf '%s ' "$b"; done | sed 's/ $//')"

docker run -d --name nk-srv --network nk-a --network-alias web --restart unless-stopped \
    -p 127.0.0.1::8080 -p 18080:8080 "$img" /bin/busybox sh -c \
    '/bin/busybox mkdir /www; echo served > /www/index.html; exec /bin/busybox httpd -f -p 8080 -h /www' \
    > /dev/null
until_ok 'docker exec nk-srv /bin/busybox wget -qO- http://127.0.0.1:8080/'
local_port=$(docker port nk-srv 8080/tcp | sed -n 's/^127\.0\.0\.1://p')
card=$(ip route show default | awk '{ print $5; exit }')
host_ip=$(ip -4 -o addr show dev "$card" | awk '{ sub("/.*", "", $4); print $4; exit }')
is "a port published on loopback" served "$(curl -fsS -m 5 "http://127.0.0.1:$local_port/")"
is "a port published on every address, from the host's own address" served \
    "$(curl -fsS -m 5 "http://$host_ip:18080/")"
is "a port published on every address, from a peer outside" served \
    "$(ip netns exec nk-peer curl -fsS -m 5 http://192.0.2.1:18080/)"
is "the bridge's DNS names a container" served "$(get nk-a http://nk-srv:8080/)"
is "the bridge's DNS names an alias" served "$(get nk-a http://web:8080/)"
is "the bridge's DNS answers at 127.0.0.11" 1 \
    "$(docker run --rm --network nk-a "$img" /bin/busybox nslookup nk-srv 127.0.0.11 |
        grep -c "^Address: $(docker inspect -f '{{(index .NetworkSettings.Networks "nk-a").IPAddress}}' nk-srv)")"
is "a container's connection out is translated to the host's address" 192.0.2.1 \
    "$(get nk-a "http://192.0.2.2:$peer_port/source")"
is "the host's routes and tailnet stay beside the bridges" "$ts" \
    "$(ip route get "$ts_addr" | sed -n 's/.* dev \([^ ]*\).*/\1/p')"

srv_ip=$(docker inspect -f '{{(index .NetworkSettings.Networks "nk-a").IPAddress}}' nk-srv)
is "another network cannot reach the container" unreached "$(get nk-c "http://$srv_ip:8080/")"
is "another network's DNS does not name it" unnamed "$(get nk-c http://nk-srv:8080/)"
docker network connect nk-c nk-srv
is "a container connected to a second network is reached there" served \
    "$(get nk-c http://nk-srv:8080/)"
docker network disconnect nk-c nk-srv
is "and not once it is disconnected" unnamed "$(get nk-c http://nk-srv:8080/)"

docker run -d --name nk-in --network nk-i "$img" /bin/busybox sh -c \
    '/bin/busybox mkdir /www; echo inside > /www/index.html; exec /bin/busybox httpd -f -p 8080 -h /www' \
    > /dev/null
until_ok 'docker exec nk-in /bin/busybox wget -qO- http://127.0.0.1:8080/'
is "an internal network reaches its own containers" inside "$(get nk-i http://nk-in:8080/)"
routes=$(docker run --rm --network nk-i "$img" /bin/busybox ip route)
is "a container of the internal network lists its routes" 0 "$?"
is "an internal network has its own route and no default route" "1 0" \
    "$(printf '%s\n' "$routes" | grep -c ' dev eth0 ') $(printf '%s\n' "$routes" | grep -c '^default')"
is "an internal network reaches nothing outside" unreached \
    "$(get nk-i "http://192.0.2.2:$peer_port/source")"
docker rm -f nk-in > /dev/null

started=$(docker inspect -f '{{.State.StartedAt}}' nk-srv)
invocation=$(show docker InvocationID)
systemctl restart docker
is "systemctl restart docker" 0 "$?"
is "a new invocation of docker runs" "new active" \
    "$([ -n "$invocation" ] && [ "$(show docker InvocationID)" != "$invocation" ] && echo new) $(show docker ActiveState)"
until_up '[ "$(docker inspect -f "{{.State.StartedAt}}" nk-srv)" != "'"$started"'" ]'
is "the restart policy starts the container after dockerd's restart" 0 "$?"
until_up 'curl -fsS -m 5 http://127.0.0.1:$(docker port nk-srv 8080/tcp | sed -n "s/^127\.0\.0\.1://p")/'
is "the published port serves again after dockerd's restart" served \
    "$(curl -fsS -m 5 "http://127.0.0.1:$(docker port nk-srv 8080/tcp |
        sed -n 's/^127\.0\.0\.1://p')/")"

docker stop nk-srv > /dev/null
is "a stopped container's port is closed" 7 \
    "$(curl -sS -m 5 -o /dev/null "http://$host_ip:18080/" 2> /dev/null; echo $?)"
is "and its translation is gone" 0 "$(nft list ruleset | grep -c 'dport 18080')"
is "and its proxy" "" "$(pgrep -f 'docker-proxy.*-host-port 18080')"
docker rm nk-srv > /dev/null
docker network rm nk-a nk-c nk-i > /dev/null
is "removal leaves no bridge or veth" "" \
    "$(ip -o link | awk -F': ' '$2 ~ /^(nk-[aci]|veth)/ { print $2 }')"
is "removal leaves no rule of the networks" 0 "$(nft list ruleset | grep -c 'nk-[aci]')"
is "removal leaves no network namespace of Docker's" "" "$(ls /run/docker/netns)"
is "the host's routes, rules and tables are as they were" "$before" "$(host_state)"

if [ "$ts" = nk-ts ]; then
    nft delete table ip nk-ts
    ip rule del pref 5270 table 52
    ip tuntap del dev nk-ts mode tun
fi
kill "$peer" "$registry"
wait "$peer" "$registry" 2> /dev/null
ip link delete nk-p
ip netns delete nk-peer
docker image rm "$img" > /dev/null
is "docker leaves no container" "" "$(docker ps -aq)"
rm -rf /run/nk-registry /run/nk-registry.log /run/nk-peer /run/nk-peer.log "$DOCKER_CONFIG"

#!/bin/sh
# Exercise ordinary Docker use on a dedicated machine with the fixture module.
set -eu
export LC_ALL=C
unset DOCKER_CONTEXT
export DOCKER_HOST=unix:///run/docker.sock

work=
registry_pid=
peer_pid=
base=
result=
name=
net=
inside=
volume=
server=
client=
peer=
link=
bridge=
internal_bridge=

# Remove the objects this run named, and restore the scratch namespace.
cleanup()
{
    status=$?
    trap - EXIT
    if [ -n "$server" ]; then
        docker rm -f "$server" "$client" >/dev/null 2>&1 || :
        docker network rm "$inside" "$net" >/dev/null 2>&1 || :
        docker volume rm "$volume" >/dev/null 2>&1 || :
    fi
    [ -z "$result" ] || docker image rm "$result" >/dev/null 2>&1 || :
    [ -z "$base" ] || docker image rm "$base" >/dev/null 2>&1 || :
    for pid in "$peer_pid" "$registry_pid"; do
        if [ -n "$pid" ]; then
            kill "$pid" 2>/dev/null || :
            wait "$pid" 2>/dev/null || :
        fi
    done
    [ -z "$link" ] || ip link delete "$link" 2>/dev/null || :
    [ -z "$peer" ] || ip netns delete "$peer" 2>/dev/null || :
    if [ -n "$work" ]; then
        if [ "$status" -ne 0 ]; then
            for log in "$work"/*.log; do
                [ ! -f "$log" ] || cat "$log" >&2
            done
        fi
        rm -rf "$work"
    fi
    exit "$status"
}

# End the case with the failed condition in its output.
fail()
{
    printf 'docker-proof: %s\n' "$*" >&2
    exit 1
}

# Wait for a fixture's socket to bind, or report that the process exited.
ready()
{
    until [ -s "$1" ]; do
        kill -0 "$2" 2>/dev/null || fail "fixture exited before listening"
        sleep 1
    done
}

trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

[ "$(id -u)" = 0 ] || fail "run as root on a dedicated test system"
fixture=/etc/rach2/docker-fixture
driver=${1:-native}
[ "$#" -le 1 ] || fail "usage: prove.sh [native|overlayfs]"

systemctl is-active --quiet containerd
systemctl is-active --quiet docker
[ "$(docker info -f '{{.Driver}} {{.CgroupDriver}} {{.CgroupVersion}}')" = "$driver systemd 2" ] ||
    fail "expected the $driver snapshotter and the systemd cgroup v2 driver"
[ "$(stat -c '%a %U %G' /run/docker.sock)" = '660 root docker' ] ||
    fail "wrong Docker socket permissions"
[ "$(getent group docker | cut -d: -f4)" = test ] ||
    fail "expected only the development login in the docker group"
root=$(docker info -f '{{.DockerRootDir}}')
df -Pk "$root" | awk 'NR == 2 { good = $4 >= 65536 + ($2 / 20 > 1048576 ? $2 / 20 : 1048576) }
    END { exit !good }' || fail "need 64 MiB beyond the Docker volume reserve"

work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-docker.XXXXXX")
name=rd$(printf '%s' "${work##*.}" | tr '[:upper:]' '[:lower:]')
net=$name-net
inside=$name-internal
volume=$name-volume
server=$name-server
client=$name-client
bridge=$name-b
internal_bridge=$name-i
peer=$name-peer
link=$name-p
outside=192.0.2.2
outgoing=192.0.2.1
export DOCKER_CONFIG="$work/client"
mkdir "$DOCKER_CONFIG" "$work/build"

python3 "$fixture/registry.py" 127.0.0.1 "$work/registry" "$fixture/busybox" >"$work/registry.log" 2>&1 &
registry_pid=$!
ready "$work/registry" "$registry_pid"
read -r port pin < "$work/registry"
[ "$pin" = "$(cat "$fixture/digest")" ] || fail "the local fixture differs from its pin"
base=127.0.0.1:$port/fixture@$pin
docker pull "$base"
docker image inspect -f '{{range .RepoDigests}}{{println .}}{{end}}' "$base" |
    grep -Fx "$base" >/dev/null || fail "the pulled digest differs from the fixture"
printf 'docker-proof: pull passed (%s)\n' "$pin"

result=$name:built
cat > "$work/build/Dockerfile" <<EOF_BUILD
FROM $base AS build
RUN ["/bin/sh", "-c", "echo hello-from-docker > /index.html"]
FROM $base
COPY --from=build /index.html /www/index.html
EOF_BUILD
docker build --provenance=false --no-cache --progress=plain \
    -t "$result" "$work/build" >"$work/build.log" 2>&1
first=$(docker image inspect -f '{{.Id}}' "$result")
docker build --provenance=false --progress=plain \
    -t "$result" "$work/build" >"$work/cache.log" 2>&1
[ "$(docker image inspect -f '{{.Id}}' "$result")" = "$first" ] ||
    fail "the second build changed the image"
awk '/ (RUN|COPY) / { step[$1] = 1 } / CACHED$/ && step[$1] { ++cached }
    END { exit cached != 2 }' "$work/cache.log" || fail "the second build missed the RUN or COPY cache"
printf 'docker-proof: two-stage build and cache passed\n'

ip netns add "$peer"
ip link add "$link" type veth peer name eth0 netns "$peer"
ip addr add "$outgoing/30" dev "$link"
ip link set "$link" up
ip -n "$peer" addr add "$outside/30" dev eth0
ip -n "$peer" link set eth0 up
ip netns exec "$peer" python3 "$fixture/registry.py" "$outside" "$work/peer" >"$work/peer.log" 2>&1 &
peer_pid=$!
ready "$work/peer" "$peer_pid"
read -r peer_port unused < "$work/peer"

docker network create -o "com.docker.network.bridge.name=$bridge" "$net"
docker network create --internal -o "com.docker.network.bridge.name=$internal_bridge" "$inside"
docker volume create "$volume"
docker create --name "$server" --network "$net" --restart unless-stopped \
    --memory 64m --cpus 0.5 --pids-limit 32 --mount "source=$volume,target=/state" \
    --publish 127.0.0.1::8080 "$result" /bin/busybox httpd -f -p 8080 -h /www
docker start "$server"
docker exec "$server" /bin/sh -ec '
    [ "$(/bin/busybox cat /sys/fs/cgroup/memory.max)" = 67108864 ]
    [ "$(/bin/busybox cat /sys/fs/cgroup/pids.max)" = 32 ]
    [ "$(/bin/busybox cat /sys/fs/cgroup/cpu.max)" = "50000 100000" ]
    [ "$(/bin/busybox cat /proc/1/comm)" = busybox ]
    /bin/busybox grep -Eq "^Seccomp:[[:space:]]+2$" /proc/1/status
    caps=$(/bin/busybox awk "/^CapEff:/ {print \$2}" /proc/1/status)
    [ "$((0x$caps & 0x201000))" = 0 ]
    /bin/busybox mknod /fuse c 10 229
    error=$(/bin/sh -c ": </fuse" 2>&1) && exit 1
    case "$error" in *"Operation not permitted"*) ;; *) exit 1 ;; esac
    echo saved > /state/value
'
printf 'docker-proof: private pid namespace, default security and cgroup limits passed\n'

published=$(docker port "$server" 8080/tcp)
[ "$(curl -fsS --retry 5 --retry-connrefused "http://$published/")" = hello-from-docker ] ||
    fail "the published port did not serve the built file"
[ "$(docker run --rm --name "$client" --network "$net" "$base" \
    /bin/busybox wget -qO- "http://$server:8080/")" = hello-from-docker ] ||
    fail "bridge DNS or traffic failed"
[ "$(docker run --rm --name "$client" --network "$net" "$base" \
    /bin/busybox wget -qO- "http://$outside:$peer_port/source")" = "$outgoing" ] ||
    fail "the outside peer did not see a masqueraded source"
docker run --rm --name "$client" --network "$inside" "$base" /bin/sh -ec '
    routes=$(/bin/busybox ip route)
    if printf "%s\n" "$routes" | /bin/busybox grep -q "^default "; then
        echo "docker-proof: the internal network has a default route" >&2
        exit 1
    fi
    if /bin/busybox nslookup "$1" 127.0.0.11; then
        echo "docker-proof: the internal network resolves an outside name" >&2
        exit 1
    fi
' sh "$server" || fail "the internal network reached outside its bridge"
nft list table ip docker-bridges | grep -F "$bridge" >/dev/null ||
    fail "nftables did not show the bridge rules"
printf 'docker-proof: bridge DNS, published port, egress NAT and isolation passed\n'

docker stop "$server"
[ "$(docker inspect -f '{{.State.Running}}' "$server")" = false ] || fail "container did not stop"
docker start "$server"
docker restart "$server"
systemctl restart docker
docker exec "$server" /bin/busybox grep -Fx saved /state/value ||
    fail "container or volume did not survive the daemon restart"
printf 'docker-proof: stop, start, restart and volume passed\n'

docker rm -f "$server"
docker network rm "$inside" "$net"
docker volume rm "$volume"
docker image rm "$result" "$base"
result=
base=
for device in "$bridge" "$internal_bridge"; do
    if ip link show "$device" >/dev/null 2>&1; then
        fail "the $device interface remains"
    fi
done
rules=$(nft list table ip docker-bridges)
case $rules in
    *"$bridge"*|*"$internal_bridge"*) fail "the fixture's nftables rules remain" ;;
esac
printf 'docker-proof: removal passed\n'

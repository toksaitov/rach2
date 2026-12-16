#!/usr/bin/env sh
#
# prove.sh: prove the package cache from a clean Nix client, on a machine
# with Nix, a Python that has compression.zstd, openssl, curl and zstd.
#
# It makes a cache, keys and clients of its own under TMPDIR, serves them on
# a port of the loopback, and installs from them into stores of its own, as a
# client that trusts only the keys it is given. The packages are GNU hello
# and what it needs, from NixOS's cache, and five built here: one that may be
# public, two more with the same contents, one private, and one that needs the
# private one. It prints
# `prove: pass: CASE` for each case, and stops at the first that fails.
#
# Usage: prove.sh
#
set -eu

repo=$(cd "$(dirname "$0")/../.." && pwd)
work='' finished='' silent='' relay=''
stop() {
    status=$?
    for server in $silent $relay; do
        kill "$server" 2> /dev/null || :
    done
    if [ -n "$work" ]; then
        python3 -B "$repo/tools/nix/cache.py" serve stop > /dev/null 2>&1 || :
        chmod -R u+w "$work"
        rm -rf "$work"
    fi
    # bash 3.2 enters the trap of a failed command with status 0.
    [ -n "$finished" ] || [ "$status" -ne 0 ] || status=1
    exit "$status"
}
trap stop EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-nixprove.XXXXXX")

export RACH2_NIX_CACHE="$work/cache" RACH2_NIX_KEYS="$work/secrets"
export RACH2_NIX_POLICY="$work/policy" RACH2_NIX_LOCK="$work/lock"
RACH2_NIX_PORT=$(python3 -c 'import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
export RACH2_NIX_PORT
url=http://127.0.0.1:$RACH2_NIX_PORT
mkdir "$work/cache" "$work/policy" "$work/secrets"
printf 'StoreDir: /nix/store\nWantMassQuery: 1\nPriority: 30\n' > "$work/cache/nix-cache-info"
echo 'rach2-*' > "$work/policy/public"

pass() {
    echo "prove: pass: $*"
}

fail() {
    echo "prove: fail: $*" >&2
    [ ! -s "$work/out" ] || sed 's/^/prove:   /' "$work/out" >&2
    exit 1
}

cache() {
    python3 -B "$repo/tools/nix/cache.py" -r 1 "$@"
}

# refused WORDS COMMAND...: the command must fail and say WORDS.
refused() {
    words=$1
    shift
    if "$@" > "$work/out" 2>&1; then
        fail "not refused: $*"
    fi
    grep -q -e "$words" "$work/out" || fail "refused for another reason: $*"
}

# install STORE KEYS URL PATH [OPTION...]: copy PATH's closure to a store of
# the proof's own, trusting KEYS alone.
install() {
    store=$work/$1 keys=$2 from=$3 path=$4
    shift 4
    nix --extra-experimental-features nix-command copy --from "$from" --to "$store" \
        --option trusted-public-keys "$keys" --option require-sigs true \
        --option narinfo-cache-negative-ttl 0 --option narinfo-cache-positive-ttl 0 \
        --option connect-timeout 5 --option download-attempts 1 "$@" "$path"
}

# port FILE PID: wait until the server PID has written its port to FILE, and
# print it.
port() {
    while [ ! -s "$1" ]; do
        kill -0 "$2" 2> /dev/null || fail 'a server of the proof did not start'
        sleep 0.1
    done
    cat "$1"
}

# shim PROGRAM: make a stand-in for PROGRAM from standard input, in a directory
# of its own, $work/shim-PROGRAM, for the front of a PATH.
shim() {
    mkdir -p "$work/shim-$1"
    cat > "$work/shim-$1/$1"
    chmod +x "$work/shim-$1/$1"
}

# build NAME TEXT [PATH]: build a package with the file TEXT that needs PATH.
build() {
    nix-build --no-out-link -E "derivation {
        name = \"$1\"; system = builtins.currentSystem; builder = \"/bin/sh\";
        args = [ \"-c\" \"echo '$2' \${${3:-\"\"}} > \$out\" ]; }" 2> "$work/out" ||
        fail "$1 was not built"
}

hello=$(nix --extra-experimental-features nix-command eval --raw --impure --expr \
    "(import (import $repo/nix/lock) { system = \"x86_64-linux\"; }).hello.outPath")
tag=$(basename "$work" | tr -d '.')
good=$(build "rach2-proof" "$tag" "builtins.storePath \"$hello\"" 2> /dev/null) || {
    nix-store --realise "$hello" > /dev/null
    good=$(build "rach2-proof" "$tag" "builtins.storePath \"$hello\"")
}
vendor=$(build "vendor-proof" "$tag")
mixed=$(build "rach2-mixed-proof" "$tag" "builtins.storePath \"$vendor\"")
nixos='cache.nixos.org-1:6NCHdD59X431o0gWypbMrAURkbJ16ZPMQFGspcDShjY='

cache key new > "$work/out" 2>&1 || fail 'no key was made'
[ "$(find "$work/secrets" -name '*.secret' -perm 0600 | wc -l)" -eq 1 ] || fail 'the key has another mode'
first=$(cache key list)
cache serve start > "$work/out" || fail 'the server did not start'

# The fill, stopped and begun again.
refused 'and a reserve of' python3 -B "$repo/tools/nix/cache.py" -r 99999999 fill "$hello"
pass 'a download that would not leave the reserve is refused'
# The relay passes on NixOS's cache and holds the first archive of more than
# 1 MiB at its half, so that the fill is stopped in the middle of it. It writes
# a line for each request that asks for the rest of a file.
python3 -c 'import http.server, sys, threading, time, urllib.error, urllib.request
first = threading.Lock()
class Relay(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        rest = self.headers.get("Range")
        ask = urllib.request.Request("https://cache.nixos.org" + self.path,
            headers={"User-Agent": "nix-cache-fill", **({"Range": rest} if rest else {})})
        try: answer = urllib.request.urlopen(ask, timeout=60)
        except urllib.error.HTTPError as error: answer = error
        with answer: data = answer.read()
        self.send_response(answer.status)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if rest: print(self.path.split("/")[-1], rest, file=sys.stderr, flush=True)
        if len(data) > 1 << 20 and first.acquire(blocking=False):
            self.wfile.write(data[:len(data) // 2])
            self.wfile.flush()
            time.sleep(3600)
        self.wfile.write(data)
    def log_message(self, *rest): pass
server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Relay)
print(server.server_port, flush=True)
server.serve_forever()' > "$work/relayport" 2> "$work/rests" &
relay=$!
RACH2_NIX_UPSTREAM=http://127.0.0.1:$(port "$work/relayport" "$relay")
export RACH2_NIX_UPSTREAM
python3 -B "$repo/tools/nix/cache.py" -r 1 fill "$hello" > "$work/out" 2>&1 &
fill=$!
# The held archive is the one left in .partial once the others are in.
held=''
while :; do
    kill -0 "$fill" 2> /dev/null || fail 'the fill ended before it was stopped'
    before=$held
    held=$(find "$work/cache/.partial" -name '*.nar' -size +0 -exec wc -c {} + 2> /dev/null) || :
    [ -z "$held" ] || [ "$held" != "$before" ] || break
    sleep 1
done
kill -INT "$fill"
status=0
wait "$fill" || status=$?
[ "$status" -eq 130 ] || fail "the stopped fill ended with status $status"
part=$(find "$work/cache/.partial" -name '*.nar' -size +0)
[ "$(echo "$part" | wc -l)" -eq 1 ] || fail "not one partial archive: $part"
size=$(wc -c < "$part" | tr -d ' ')
digits=$(basename "$part" .nar)
[ ! -e "$work/cache/$digits.narinfo" ] || fail 'the path whose archive was cut is published'
cache fill "$hello" > "$work/out" 2>&1 || fail 'the fill did not go on'
grep -q "bytes=$size-\$" "$work/rests" || fail "the rest after byte $size was not asked for"
whole=$(sed -n 's/^FileSize: //p' "$work/cache/$digits.narinfo")
[ "$size" -lt "$whole" ] || fail "the archive was whole at $size bytes when the fill was stopped"
kill "$relay"
relay=''
unset RACH2_NIX_UPSTREAM
cache check > "$work/out" 2>&1 || fail 'check finds a fault after the stopped fill'
pass "a fill stopped at byte $size of $whole goes on from there: $(tail -n 1 "$work/out")"

refused 'vendor-proof is not on the list' cache pull "$mixed"
grep -q 'rach2-mixed-proof needs it' "$work/out" || fail 'the user of the private path is not named'
[ ! -e "$work/cache/$(basename "$mixed" | cut -c1-32).narinfo" ] || fail 'a refused path was published'
pass 'an unlisted private dependency is refused before publication'

cache pull "$good" > "$work/out" 2>&1 || fail 'the public package did not come'
install client "$nixos $first" "$url" "$good" > "$work/out" 2>&1 || fail 'the client took no package'
grep -q "$tag" "$work/client$good" || fail 'the package is not the one that was built'
nix --extra-experimental-features nix-command store verify -r --store "$work/client" \
    --option trusted-public-keys "$nixos $first" "$good" > "$work/out" 2>&1 ||
    fail 'the installed paths do not verify'
pass 'a clean client installs the project'"'"'s package and NixOS'"'"'s, and verifies them'

# Two new paths of the same contents, and xargs running the export once for
# each, as it does for a list too long for one command.
one=$(build "rach2-twin-one" "$tag")
two=$(build "rach2-twin-two" "$tag")
shim xargs << EOF
#!/bin/sh
exec $(command -v xargs) -n 1 "\$@"
EOF
PATH=$work/shim-xargs:$PATH cache pull "$one" "$two" > "$work/out" 2>&1 ||
    fail 'two paths of the same contents did not come'
for twin in "$one" "$two"; do
    sed -n 's/^URL: //p' "$work/cache/$(basename "$twin" | cut -c1-32).narinfo"
    install twins "$nixos $first" "$url" "$twin" > "$work/out" 2>&1 || fail "$twin is not served"
done > "$work/urls"
[ "$(sort -u "$work/urls" | wc -l)" -eq 1 ] || fail 'the two paths have an archive each'
pass 'two paths of the same contents, exported apart, share one archive'

refused 'signature' install stranger "$nixos" "$url" "$good"
pass 'a client without the key refuses the package'

cache pull -p "$mixed" > "$work/out" 2>&1 || fail 'the private package did not come'
refused 'is in the private part' cache pull "$vendor"
pass 'a private path cannot be made public'
refused 'no substituter that can build it' install private "$nixos $first" "$url" "$vendor"
refused 'HTTP error 401' install private "$nixos $first" "$url/private" "$vendor"
[ ! -e "$work/private$vendor" ] || fail 'an unauthorized client has the private package'
cache client add proof | sed 's/MAC/127.0.0.1/' > "$work/netrc"
install private "$nixos $first" "$url/private" "$mixed" --option netrc-file "$work/netrc" \
    > "$work/out" 2>&1 || fail 'a listed client took no private package'
cache client remove proof
digits=$(basename "$vendor" | cut -c1-32)
[ "$(curl -s -o /dev/null -w '%{http_code}' --netrc-file "$work/netrc" \
    "$url/private/$digits.narinfo")" = 401 ] || fail 'a removed client still reads'
pass 'a listed client reads the private part; an unlisted and a removed one are refused'

for name in / /.lock /nar /private/ /../secrets/clients /.server.log; do
    [ "$(curl -s -o /dev/null -w '%{http_code}' --path-as-is "$url$name")" = 404 ] ||
        fail "the server answers for $name"
done
pass 'the server gives the files of the cache and nothing else'

# Faults in what the cache holds.
record=$work/cache/$(basename "$good" | cut -c1-32).narinfo
archive=$work/cache/$(sed -n 's/^URL: //p' "$record")
cp "$archive" "$work/archive"
cp "$record" "$work/record"
printf 'x' | dd of="$archive" bs=1 seek=40 conv=notrunc 2> /dev/null
refused 'corruption detected' install corrupt "$nixos $first" "$url" "$good"
[ ! -e "$work/corrupt$good" ] || fail 'a corrupt archive was installed'
refused 'the archive' cache check
cp "$work/archive" "$archive"
pass 'a corrupt archive is refused by the client and found by check'
sed 's/^References: .*/References: /' "$work/record" > "$record"
refused 'signature' install altered "$nixos $first" "$url" "$good"
refused 'no key in use signed it' cache check
cp "$work/record" "$record"
pass 'an altered record is refused by the client and found by check'

# The next key, and the first one's end.
cache key new > "$work/out" 2>&1 || fail 'no second key was made'
second=$(cache key list | sed -n 2p)
install old "$nixos $first" "$url" "$good" > "$work/out" 2>&1 || fail 'the old key no longer serves'
install new "$nixos $second" "$url" "$good" > "$work/out" 2>&1 || fail 'the new key does not serve'
cache key withdraw "${first%%:*}" > "$work/out" 2>&1 || fail 'the key was not withdrawn'
[ ! -e "$work/secrets/${first%%:*}.secret" ] || fail 'the withdrawn secret is still there'
refused 'signature' install withdrawn "$nixos $first" "$url" "$good"
install later "$nixos $second" "$url" "$good" > "$work/out" 2>&1 || fail 'the second key does not serve'
pass 'a new key signs beside the old one, and a withdrawn one signs nothing'
cache check > "$work/out" 2>&1 || fail 'check finds a fault'
pass "$(tail -n 1 "$work/out")"

# The client's check of its space.
space() {
    sh "$repo/tools/nix/space.sh" -u "$url" -R "$work/space" "$@"
}
figure() {
    sed -n 's/.*needs \([0-9]*\) MiB.* \([0-9]*\) files.*/\1 \2/p' "$work/out"
}
mkdir -p "$work/space/nix/store"
refused ': refused' space -r 99999999 "$good" -- touch "$work/ran"
[ ! -e "$work/ran" ] || fail 'the command ran without its space'
space -r 1 "$good" -- touch "$work/ran" > "$work/out" 2>&1 || fail 'the space check failed'
[ -e "$work/ran" ] || fail 'the command did not run'
need=$(figure)
# The listings as NixOS's cache has them, compressed and not said to be so;
# then one that is damaged, whose path is estimated and never counted as empty.
squeeze() {
    python3 -c 'import sys
from compression import zstd
for name in sys.argv[1:]:
    with open(name, "rb") as plain: data = plain.read()
    with open(name, "wb") as packed: packed.write(zstd.compress(data))' "$@"
}
listing=$work/cache/$(basename "$hello" | cut -c1-32).ls
cp "$listing" "$work/listing"
space -r 1 "$hello" 2> "$work/out" || fail 'the space check failed on hello'
plain=$(figure)
squeeze "$work/cache/"*.ls
space -r 1 "$good" 2> "$work/out" || fail 'the space check failed on compressed listings'
[ "$(figure)" = "$need" ] || fail "compressed listings gave $(figure), plain ones $need"
if grep -q 'no listing' "$work/out"; then fail 'a compressed listing was not read'; fi
for fault in compressed plain inner; do
    cp "$work/listing" "$work/part"
    [ "$fault" != compressed ] || squeeze "$work/part"
    if [ "$fault" = inner ]; then
        # Cut after the first object inside it, so that it ends with a brace.
        sed 's/}.*/}/' "$work/part" > "$listing"
    else
        head -c $(($(wc -c < "$work/part") / 2)) "$work/part" > "$listing"
    fi
    space -r 1 "$hello" 2> "$work/out" || fail "the space check failed on a cut $fault listing"
    grep -q "no listing of 1 paths, the first $(basename "$hello")" "$work/out" ||
        fail "a cut $fault listing was read"
    least=$(figure)
    if [ "${least% *}" -lt "${plain% *}" ] || [ "${least#* }" -lt "${plain#* }" ]; then
        fail "a cut $fault listing gave $least, the whole one $plain"
    fi
done
pass 'compressed listings count as plain ones do, and a cut one for the most its path may take'
# A store or a volume that does not answer.
shim nix-store << 'EOF'
#!/bin/sh
exit 1
EOF
shim df << EOF
#!/bin/sh
case \$1 in *i*) exit 1 ;; esac
exec $(command -v df) "\$@"
EOF
rm -f "$work/ran"
PATH=$work/shim-nix-store:$PATH refused 'cannot ask Nix' space -r 1 "$good" -- touch "$work/ran"
PATH=$work/shim-df:$PATH refused 'cannot read the inodes' space -r 1 "$good" -- touch "$work/ran"
[ ! -e "$work/ran" ] || fail 'the command ran without an answer from the store or the volume'
pass 'a store that fails and a volume whose inodes cannot be read are refused'
# A cache that leaves the first request for a listing without an answer, and
# one that nobody serves.
cp "$work/listing" "$listing"
python3 -c 'import functools, http.server, sys, time
asked = set()
class Silent(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        if self.path.endswith(".ls") and self.path not in asked:
            asked.add(self.path)
            time.sleep(3600)
        super().do_GET()
    def log_message(self, *rest): pass
server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
    functools.partial(Silent, directory=sys.argv[1]))
print(server.server_port, flush=True)
server.serve_forever()' "$work/cache" > "$work/port" &
silent=$!
sh "$repo/tools/nix/space.sh" -u http://127.0.0.1:1 -u "http://127.0.0.1:$(port "$work/port" "$silent")" \
    -R "$work/space" -r 1 "$good" 2> "$work/out" || fail 'the space check failed on a silent cache'
[ "$(grep -c 'no answer from http://127.0.0.1:1$' "$work/out")" -eq 1 ] ||
    fail 'the cache that is off is not named once'
[ "$(figure)" = "$need" ] || fail "a silent cache gave $(figure), another $need"
if grep -q 'no listing' "$work/out"; then fail 'a listing was not asked for again'; fi
kill "$silent"
silent=''
pass 'a request without an answer is made again, and a cache that is off is left out'
before=$(du -sk "$work/space" | cut -f1)
install space "$nixos $second" "$url" "$good" > "$work/out" 2>&1 || fail 'the install failed'
used=$((($(du -sk "$work/space" | cut -f1) - before) / 1024))
files=$(find "$work/space/nix/store" | wc -l)
[ "$used" -le "${need% *}" ] || fail "the check said ${need% *} MiB and the install took $used"
[ $((files - 2)) -le "${need#* }" ] || fail "the check said ${need#* } files and there are $files"
space -r 1 "$good" 2> "$work/out" || fail 'the space check failed on an installed path'
grep -q '^space: 0 paths' "$work/out" || fail 'installed paths are counted again'
pass "the space check refuses, and its ${need% *} MiB hold the $used that the install took"
echo 'prove: pass: all'
finished=1

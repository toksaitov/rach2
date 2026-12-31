#!/bin/bash

#
# gnu_rows.sh: the rows of `tests/run gnu` that run on the machine.
#
# Usage: gnu_rows.sh NAME [ARCH] [ARGUMENT...]
#
# Each case of tests/cases/machine.gnu.json that is a row puts this script on
# a machine of its own, booted on the GNU system's ext2 root, and runs the
# row there as root under /bin/bash, bounded on the host and in a directory
# of the row's own (tests/cases/machine/gnu_scenario.c). A row has a port,
# or a tool built beside the ports, do its main job as a person would ask
# for it, and compares what it printed or wrote with what it must be. A
# program a row runs as its job, and whose output a crash could follow, must
# also end with status 0: the programs built by make and by GCC, GDB, the
# SpiderMonkey shell and the browser. It prints `GNUROW OK NAME` when every
# comparison holds, and otherwise `GNUROW FAIL NAME: ` with the first that
# did not. The path has /usr/bin first, so each name finds the GNU program,
# and bash runs no BusyBox applet for a name. ARCH is the architecture the
# case booted, i686 unless it is given, which decides what a row expects of
# glibc's loader, of the class `file` names a program by and of the triple
# config.guess names. `kernel=ARCH` names the kernel's architecture, which
# `uname -m` must name: ARCH unless given, and x86_64 for the i686 programs on
# the x86-64 kernel of the ia32 profile, as on Linux.
#
# A native run, on a Rach2 that is already up, gives ARGUMENTs of the form
# NAME=VALUE, as tests/native/Readme.md says: `work=DIR` and `home=DIR`,
# relative to the starting directory, in place of the row's directory and
# /root;
# `stage=DIR` for the files the case stages in /tmp/gnu; `ports=OLD:NEW,...`
# for the ports a row listens on; `ifname=`, `addr=` and `gateway=` for the
# machine's interface, its ADDRESS/PREFIX and its gateway in place of QEMU's
# eth0, 10.0.2.15/24 and 10.0.2.2; and `machine=native`, under which a row
# leaves out the checks that change the machine or count all of it.
#

set -u
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
export HOME=/root LC_ALL=C

ROW=${1:-}
MACHINE=i686
KERNEL=
WORK=
STAGE=/tmp/gnu
PORTS=
IFNAME=eth0
ADDR=10.0.2.15/24
GATEWAY=10.0.2.2
NATIVE=
[ $# -lt 2 ] || case "$2" in *=*) ;; *) MACHINE=$2 ;; esac
for arg in "${@:2}"; do
    case "$arg" in
        work=*) WORK=$(realpath -m -- "${arg#work=}") ;;
        home=*) HOME=$(realpath -m -- "${arg#home=}") ;;
        stage=*) STAGE=$(realpath -m -- "${arg#stage=}") ;;
        ports=*) PORTS=${arg#ports=} ;;
        ifname=*) IFNAME=${arg#ifname=} ;;
        addr=*) ADDR=${arg#addr=} ;;
        gateway=*) GATEWAY=${arg#gateway=} ;;
        machine=native) NATIVE=1 ;;
        kernel=*) KERNEL=${arg#kernel=} ;;
    esac
done
[ -n "$KERNEL" ] || KERNEL=$MACHINE
# A row works in /tmp/gnu/NAME, on the tmpfs init mounts at /tmp, but for
# the rows that test ext2's own flags, allocation and page cache, which work
# on the root's ext2, in /var/tmp/gnu/NAME.
if [ -z "$WORK" ]; then
    case "$ROW" in
        chattr | fallocate | filecache) WORK=/var/tmp/gnu/$ROW ;;
        *) WORK=/tmp/gnu/$ROW ;;
    esac
fi
mkdir -p "$HOME"
case "$MACHINE" in
    x86_64)
        LOADER=/lib64/ld-linux-x86-64.so.2
        ELF_CLASS="ELF 64-bit LSB"
        TRIPLE=x86_64-pc-linux-gnu
        ;;
    *)
        LOADER=/lib/ld-linux.so.2
        ELF_CLASS="ELF 32-bit LSB"
        TRIPLE=i686-pc-linux-gnu
        ;;
esac
FAILED=
OUT=
ABC=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad

# fail WHAT: record WHAT unless an earlier comparison already failed.
fail() {
    [ -n "$FAILED" ] || FAILED=$1
}

# same WHAT GOT WANT: require GOT to be WANT.
same() {
    [ "$2" = "$3" ] || fail "$1: got [$2], want [$3]"
}

# has WHAT GOT WANT: require GOT to contain WANT.
has() {
    case "$2" in
        *"$3"*) ;;
        *) fail "$1: [$(printf '%s' "$2" | tail -n 3 | tr '\n' ' ')] has no [$3]" ;;
    esac
}

# port OLD: the port a native run maps OLD to, or OLD.
port() {
    local pair
    for pair in ${PORTS//,/ }; do
        [ "${pair%%:*}" != "$1" ] || { echo "${pair#*:}"; return; }
    done
    echo "$1"
}

# runs WHAT COMMAND...: require COMMAND to exit with status 0.
runs() {
    local what=$1
    shift
    "$@" > "$WORK/out" 2>&1 || fail "$what: status $?: $(tail -n 3 "$WORK/out" | tr '\n' ' ')"
}

# output WHAT COMMAND...: keep what COMMAND prints on both streams in OUT,
# and require it to exit with status 0, so output a crash follows fails.
output() {
    local what=$1
    shift
    OUT=$("$@" 2>&1) || fail "$what: status $?: $(printf '%s' "$OUT" | tail -n 3 | tr '\n' ' ')"
}

# The names the path finds: GNU make and GCC as `make` and `cc`, the GNU
# tools before anything of /bin, /bin/bash and /bin/sh as bash, which finds
# GNU's grep by the path, each program under its name in /bin and in /usr/bin,
# as Debian's merged /usr has it, and Debian's account and group of nobody.
row_names() {
    same "make" "$(type -P make)" "/usr/bin/make"
    same "cc" "$(type -P cc)" "/usr/bin/cc"
    same "grep" "$(type -P grep)" "/usr/bin/grep"
    same "/bin/bash" "$(readlink /bin/bash)" "../usr/bin/bash"
    has "/bin/sh" "$(/bin/sh --version 2>&1 | head -n 1)" "GNU bash"
    has "grep in /bin/sh" "$(/bin/sh -c 'grep --version' 2>&1 | head -n 1)" "GNU grep"
    same "/bin/true" "$(readlink /bin/true)" "../usr/bin/true"
    same "/usr/sbin/ldconfig" "$(readlink /usr/sbin/ldconfig)" "../../sbin/ldconfig"
    same "nobody" "$(getent passwd nobody | cut -d: -f3,4) $(getent group nogroup | cut -d: -f3)" \
        "65534:65534 65534"
}

# The game's fixed route, its chosen prefix and its side-effect-free print.
row_game_launcher() {
    output "the game launcher" env PROTON_USE_WOW64=0 PROTON_USE_WINED3D=0 \
        WINE_D3D_CONFIG=renderer=vulkan PROTON_NO_FSYNC=1 PROTON_LOG=0 \
        rach2-game --id 80 --prefix "$WORK/compat" --print
    local setting
    for setting in PROTON_USE_WOW64=1 PROTON_USE_WINED3D=1 \
        WINE_D3D_CONFIG=renderer=gl PROTON_NO_FSYNC=0 SteamGameId=80 SteamAppId=80 \
        PROTON_LOG=1 "STEAM_COMPAT_DATA_PATH=$WORK/compat"; do
        same "the game's $setting" "$(printf '%s\n' "$OUT" | grep -Fx -- "$setting")" "$setting"
    done
    [ ! -e "$WORK/compat" ] || fail 'printing made a prefix'
    if rach2-game --id ../bad --print > "$WORK/invalid" 2>&1; then
        fail 'the launcher accepted a nonnumeric game id'
    fi
}

# glibc, its databases of service, protocol and network names, which
# Debian's netbase gives, and the zone the clocks show: /etc/localtime a link
# to the zone /etc/timezone names, whose time glibc gives. The image's zone is
# Etc/UTC; an installed machine has the zone rach2-install gave it.
row_glibc() {
    same "getconf" "$(getconf GNU_LIBC_VERSION)" "glibc 2.44"
    has "the loader" "$("$LOADER" --version 2>&1 | head -n 1)" "2.44"
    has "the cache" "$(ldconfig -p | head -n 1)" "libs found in cache"
    same "a locale of the archive" "$(LC_ALL=en_US.UTF-8 locale charmap)" "UTF-8"
    same "a service by its name" "$(getent services https | tr -s ' ')" "https 443/tcp"
    same "a protocol by its name" "$(getent protocols tcp | tr -s ' ')" "tcp 6 TCP"
    same "a port by its name in Perl" "$(perl -e 'print scalar getservbyname("ssh", "tcp")')" "22"
    zone=$(cat /etc/timezone)
    [ -n "$NATIVE" ] || same "the image's zone" "$zone" "Etc/UTC"
    same "the zone" "$(readlink /etc/localtime)" "../usr/share/zoneinfo/$zone"
    has "the zone's file" "$(file -L /etc/localtime)" "timezone data"
    same "the local time" "$(date -d @0 '+%F %T %z')" "$(TZ=":$zone" date -d @0 '+%F %T %z')"
}

# OpenSSL's version and a SHA-256 digest, the number of certificates in
# /etc/ssl/cert.pem, and a root of Debian's bundle verified against the
# default store.
row_openssl() {
    same "a zlib round trip" "$(printf 'zlib row' | openssl zlib | openssl zlib -d)" "zlib row"
    has "the version" "$(openssl version)" "OpenSSL 4.0.2"
    has "SHA-256" "$(printf abc | openssl dgst -sha256)" "$ABC"
    same "the bundle" "$(grep -c 'BEGIN CERTIFICATE' /etc/ssl/cert.pem)" "121"
    awk '/BEGIN CERT/ { p = 1 } p { print } /END CERT/ { exit }' \
        /etc/ssl/certs/ca-certificates.crt > "$WORK/root.pem"
    same "a root of the bundle in the default store" "$(openssl verify "$WORK/root.pem" 2>&1)" \
        "$WORK/root.pem: OK"
}

# The clients against the machine's own server, with a key made here; a
# session on a terminal of the server's is in the login records `who` reads.
row_openssh() {
    local opts=(-i "$WORK/id" -o BatchMode=yes -o StrictHostKeyChecking=no -o LogLevel=ERROR
                -o "UserKnownHostsFile=$WORK/known")

    has "the version" "$(ssh -V 2>&1)" "OpenSSH_10.5p1"
    runs "ssh-keygen" ssh-keygen -q -t ed25519 -N '' -f "$WORK/id"
    [ -z "$NATIVE" ] || return 0
    cat "$WORK/id.pub" >> /root/.ssh/authorized_keys
    same "ssh" "$(ssh "${opts[@]}" root@127.0.0.1 echo ssh row 2>&1)" "ssh row"
    # shellcheck disable=SC2016 # the dollar is the remote shell's
    same "a command's path" "$(ssh "${opts[@]}" root@127.0.0.1 'echo $PATH' 2>&1)" \
        "/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin"
    has "who in a session with a terminal" "$(ssh -tt "${opts[@]}" root@127.0.0.1 who 2>&1)" "root     pts/"
    printf 'scp row\n' > "$WORK/scp.in"
    runs "scp" scp "${opts[@]}" "$WORK/scp.in" "root@127.0.0.1:$WORK/scp.out"
    same "the file scp wrote" "$(cat "$WORK/scp.out" 2>&1)" "scp row"
    printf 'get %s %s\n' "$WORK/scp.out" "$WORK/sftp.out" > "$WORK/sftp.batch"
    runs "sftp" sftp "${opts[@]}" -b "$WORK/sftp.batch" root@127.0.0.1
    same "the file sftp fetched" "$(cat "$WORK/sftp.out" 2>&1)" "scp row"
}

# ncurses: tput moves the cursor on a vt100, and infocmp names its entry.
row_ncurses() {
    has "tput" "$(tput -T vt100 cup 5 10 | od -An -c | tr -s ' ')" "033 [ 6 ; 1 1 H"
    has "infocmp" "$(infocmp -1 vt100 | sed -n 2p)" "vt100|vt100-am"
}

# less copies a file to an output that is not a terminal, and its version.
row_less() {
    printf 'less row\n' > "$WORK/less.txt"
    same "a file through less" "$(less "$WORK/less.txt")" "less row"
    has "the version" "$(less --version | head -n 1)" "less 710"
}

# vim edits a file in ex mode, and gives up a search at its time limit. The
# pattern matches the first line at once, but on the second, sixty a's, the
# backtracking engine would try more ways than it could in a lifetime, so
# the search ends only when the timer Vim starts with timer_create, which
# strace must see succeed, expires.
row_vim() {
    printf 'hello world\n' > "$WORK/vim.txt"
    runs "an edit in ex mode" vim -Nu NONE -i NONE -es -c '%s/world/Rach2/' -c wq "$WORK/vim.txt"
    same "the edited file" "$(cat "$WORK/vim.txt")" "hello Rach2"
    { echo aaac; printf '%060d\n' 0 | tr 0 a; } > "$WORK/slow.txt"
    output "a timed search" strace -f -e trace=timer_create -o "$WORK/trace" \
        vim -Nu NONE -i NONE -es -c 'set regexpengine=1' -c 'call cursor(1, 1)' \
        -c "call writefile([search('\\v^(a|aa)*c', 'cW'), search('\\v^(a|aa)*c', 'W', 0, 100)], '$WORK/found')" \
        -c 'qa!' "$WORK/slow.txt"
    same "the lines the searches found" "$(tr '\n' ' ' < "$WORK/found")" "1 0 "
    has "vim's timer" "$(grep 'timer_create(CLOCK_MONOTONIC' "$WORK/trace")" ") = 0"
}

# Perl: a hash and a sort, Digest::SHA, a gzip round trip through
# IO::Compress, and threads that add to a shared counter.
row_perl() {
    # shellcheck disable=SC2016 # the dollars are Perl's
    same "a hash and a sort" "$(perl -e 'my %h = map { $_ => $_ * $_ } 1 .. 5;
        print join(",", map { $h{$_} } sort { $a <=> $b } keys %h)')" "1,4,9,16,25"
    same "Digest::SHA" "$(perl -MDigest::SHA=sha256_hex -e 'print sha256_hex("abc")')" "$ABC"
    # shellcheck disable=SC2016 # the dollars are Perl's
    same "IO::Compress::Gzip" "$(perl -MIO::Compress::Gzip=gzip -MIO::Uncompress::Gunzip=gunzip \
        -e 'my $in = "perl row"; my ($z, $out); gzip(\$in => \$z) or die;
            gunzip(\$z => \$out) or die; print $out')" "perl row"
    # shellcheck disable=SC2016 # the dollars are Perl's
    same "threads" "$(perl -Mthreads -Mthreads::shared -e 'my $n :shared = 0;
        $_->join for map { threads->create(sub { lock $n; $n += 10 }) } 1 .. 4; print $n')" "40"
}

# A file URL, and HTTPS from openssl's test server on this machine, whose
# certificate curl is given. The server prints ACCEPT once it listens, and
# curl asks it once after that; the row keeps the FIFO of the server's output
# open until the server has ended, so that a later line cannot end it.
row_curl() {
    has "curl's zlib" "$(curl -V | head -n 1)" "zlib/1.3.2"
    local server name=rach2 https line accept
    https=$(port 4433)

    [ -z "$NATIVE" ] || name=$(cat /etc/hostname)
    same "a file URL" "$(curl -sS file:///etc/hostname)" "$name"
    runs "a certificate" openssl req -x509 -newkey ed25519 -keyout "$WORK/key.pem" \
        -out "$WORK/cert.pem" -days 1 -nodes -subj /CN=localhost -addext subjectAltName=DNS:localhost
    mkfifo "$WORK/accept"
    openssl s_server -accept "127.0.0.1:$https" -key "$WORK/key.pem" -cert "$WORK/cert.pem" \
        -www > "$WORK/accept" 2> "$WORK/server.log" &
    server=$!
    exec {accept}< "$WORK/accept"
    while IFS= read -r line <&"$accept" && [ "$line" != ACCEPT ]; do
        :
    done
    same "the server listening" "$line" "ACCEPT"
    has "HTTPS" "$(curl -sS --cacert "$WORK/cert.pem" "https://localhost:$https/" 2>&1)" "TLSv1.3"
    kill "$server"
    wait "$server" 2> /dev/null
    exec {accept}<&-
}

# git makes a repository with one commit, clones it, and finds a Perl
# pattern with git grep -P.
row_git() {
    local git=(git -c user.name=rach2 -c user.email=root@rach2)

    runs "git init" "${git[@]}" init -q "$WORK/repo"
    printf 'git row\n' > "$WORK/repo/file"
    runs "git add" "${git[@]}" -C "$WORK/repo" add file
    runs "git commit" "${git[@]}" -C "$WORK/repo" commit -qm first
    same "git log" "$(git -C "$WORK/repo" log --format=%s)" "first"
    runs "git clone" "${git[@]}" clone -q "$WORK/repo" "$WORK/clone"
    same "the clone's file" "$(cat "$WORK/clone/file" 2>&1)" "git row"
    same "git grep -P" "$(git -C "$WORK/repo" grep -oP 'g\w+(?= row)')" "file:git"
}

# coreutils: its version, a pipeline, a digest, dates in the zones of the
# database, and the boot time `who -b` takes from init's record in utmp. The
# record, the first of utmp, has the initial btime of /proc/stat, which the
# kernel logs at boot. Subtracting the log's uptime from the RTC reading
# loses the fractions of the seconds, and ntpd's steps move /proc/stat's btime.
row_coreutils() {
    local record epoch
    has "the version" "$(cat --version | head -n 1)" "(GNU coreutils) 9.12"
    same "seq, sort and head" "$(seq 1 10 | sort -rn | head -n 1)" "10"
    same "sha256sum" "$(printf abc | sha256sum)" "$ABC  -"
    same "date" "$(date -u -d @0 +%Y-%m-%d)" "1970-01-01"
    same "a zone of the database" "$(TZ=Europe/Berlin date -d @0 +%H:%M:%Z)" "01:00:CET"
    same "a zone's old name" "$(TZ=US/Eastern date -d @0 +%H:%Z)" "19:EST"
    same "the boot record" "$(od -An -t d2 -N 2 /var/run/utmp | tr -d ' ')" "2"
    record=$(od -An -t u4 -j 340 -N 4 /var/run/utmp | tr -d ' ')
    same "who -b" "$(LC_ALL=C who -b | sed 's/^ *system boot *//')" \
        "$(LC_ALL=C date -d @"$record" '+%b %e %H:%M')"
    epoch=$(dmesg | sed -n 's/^[^[]*\[ *[0-9]*\.[0-9]*\] rtc: boot epoch: \([0-9][0-9]*\)$/\1/p' | head -n 1)
    # A machine that has run long may have evicted its boot records from
    # the ring, and with them the reference.
    if [ -z "$epoch" ] && [ -n "$NATIVE" ] &&
        ! dmesg | head -n 1 | grep -q '^[^[]*\[ *0\.'; then
        return
    fi
    if [ -z "$epoch" ]; then
        fail "the kernel's log has no boot epoch"
        return
    fi
    same "the boot record's second" "$record" "$epoch"
}

# bash with the answers its configure could not find in a cross build:
# the status of a pipeline's last command under lastpipe, printf's %a, which
# formats a long double, 0x8p-3 for 1 on x86 as on Linux, the real-time
# signals, and its directory as a user who may not search it; a program
# run through /proc/self/fd/3, as Codex runs its bwrap; and one run through a
# relative link to an absolute one, whose /proc/PID/exe is the file's path
# with no link in it, as realpath(3) finds it and Codex reads it.
row_bash() {
    # shellcheck disable=SC2016 # the dollars are the inner bash's
    same "an associative array" "$(bash -c 'declare -A m=([k]=v); echo "${m[k]}"')" "v"
    # shellcheck disable=SC2016 # the dollars are the inner bash's
    same "lastpipe's status" "$(bash -c 'shopt -s lastpipe; true | false; echo $?')" "1"
    same "printf %a" "$(bash -c 'printf "%a" 1')" "0x8p-3"
    same "a real-time signal's name" "$(bash -c 'kill -l 40')" "RTMIN+6"
    mkdir -m 700 "$WORK/closed"
    same "pwd where the user may not search" "$(cd "$WORK/closed" && su test -c pwd 2>&1)" "$WORK/closed"
    # shellcheck disable=SC2016 # the dollars are the inner bash's
    same "the version" "$(/bin/bash -c 'echo "${BASH_VERSINFO[0]}.${BASH_VERSINFO[1]}"')" "5.3"
    same "a program run through its descriptor" \
        "$(bash -c 'exec 3</usr/bin/true; /proc/self/fd/3 && echo ran' 2>&1)" "ran"
    ln -s /bin/bash "$WORK/bash-abs"
    ln -s bash-abs "$WORK/bash-rel"
    # shellcheck disable=SC2016 # the dollars are the inner bash's
    same "/proc/PID/exe through links" "$("$WORK/bash-rel" -c 'readlink /proc/$$/exe; exit $?' 2>&1)" \
        "$(readlink -f "$WORK/bash-rel")"
    # shellcheck disable=SC2016 # the dollars are the inner bash's
    same "a here-document longer than a pipe holds" "$(bash -c 'doc=$(head -c 5000 /dev/zero | tr "\0" a)
cat << EOF | wc -c
$doc
EOF')" "5001"
}

# GNU grep: an extended pattern, a Perl pattern, a match from a pipe written
# to /dev/null, as configure runs it, and its version.
row_grep() {
    same "an extended pattern" "$(printf 'a1\nb22\nc333\n' | grep -E -c '[0-9]{2}')" "2"
    same "a Perl pattern" "$(printf 'a1\nb22\nc333\n' | grep -oP '(?<=b)\d+')" "22"
    runs "a match from a pipe into /dev/null, as configure asks" \
        bash -c 'printf "a\nb\n" | grep -E a > /dev/null'
    has "the version" "$(grep --version | head -n 1)" "3.12"
}

# GNU sed makes a substitution with an extended pattern, and its version.
row_sed() {
    same "a substitution" "$(echo hello | sed -E 's/(l+)/[\1]/')" "he[ll]o"
    has "the version" "$(sed --version | head -n 1)" "4.10"
}

# gawk formats a time with strftime and does arithmetic, and its version.
row_gawk() {
    same "strftime" "$(gawk 'BEGIN { print strftime("%Y", 0, 1), 6 * 7 }')" "1970 42"
    has "the version" "$(gawk --version | head -n 1)" "GNU Awk 5.4.1"
}

# find prints a match by its name, xargs splits its input, and the version.
row_findutils() {
    same "find" "$(find /usr/share/terminfo -name vt100 -printf '%f\n' | head -n 1)" "vt100"
    same "xargs" "$(printf 'a b c' | xargs -n 1 | wc -l)" "3"
    # shellcheck disable=SC2185 # --version names no path to walk
    has "the version" "$(find --version | head -n 1)" "(GNU findutils) 4.11.0"
}

# diff reports two files that differ with status 1 and a unified difference,
# cmp finds a file equal to itself, and the version.
row_diffutils() {
    printf 'one\ntwo\nthree\n' > "$WORK/a"
    printf 'one\n2\nthree\n' > "$WORK/b"
    diff -u "$WORK/a" "$WORK/b" > "$WORK/ab.diff"
    same "diff's status for two files that differ" "$?" "1"
    has "the difference" "$(cat "$WORK/ab.diff")" "+2"
    runs "cmp" cmp "$WORK/a" "$WORK/a"
    has "the version" "$(diff --version | head -n 1)" "(GNU diffutils) 3.12"
}

# patch applies a unified difference to a file, and its version.
row_patch() {
    printf 'one\ntwo\nthree\n' > "$WORK/a"
    printf -- '--- a\n+++ b\n@@ -1,3 +1,3 @@\n one\n-two\n+2\n three\n' > "$WORK/ab.diff"
    runs "patch" patch -s -o "$WORK/c" "$WORK/a" "$WORK/ab.diff"
    same "the patched file" "$(tr '\n' ' ' < "$WORK/c")" "one 2 three "
    has "the version" "$(patch --version | head -n 1)" "GNU patch 2.8"
}

# GNU tar makes a gzip archive of a tree, lists it and extracts it, and its
# version.
row_tar() {
    mkdir -p "$WORK/dir" "$WORK/x"
    seq 1 1000 > "$WORK/dir/file"
    runs "tar -c" tar -czf "$WORK/t.tgz" -C "$WORK" dir
    same "tar -t" "$(tar -tzf "$WORK/t.tgz" | sort | tr '\n' ' ')" "dir/ dir/file "
    runs "tar -x" tar -xzf "$WORK/t.tgz" -C "$WORK/x"
    same "the extracted file" "$(cksum < "$WORK/x/dir/file")" "$(cksum < "$WORK/dir/file")"
    has "gzip's version" "$(gzip --version | head -n 1)" "1.15"
    has "the version" "$(tar --version | head -n 1)" "(GNU tar) 1.35"
}

# xz compresses and decompresses a file unchanged, and its version.
row_xz() {
    seq 1 1000 > "$WORK/in"
    same "a round trip" "$(xz -c "$WORK/in" | xz -dc | cksum)" "$(cksum < "$WORK/in")"
    has "the version" "$(xz --version | head -n 1)" "5.8.4"
}

# iproute2 through the netlink route socket: the interfaces, addresses,
# routes and neighbours, a link asked for by its name with its counters, a
# route looked up, the rules, the queueing disciplines and the interfaces'
# configuration. Then the sockets through the socket diagnostics, which ss
# asks first and complains of when it cannot, a listener among them, and the
# counts of ss -s; and lspci, which reads the PCI devices from /sys. A native
# run takes the host bridge's class and vendor from its uevent, the one file
# Rach2's /sys gives a device.
row_iproute2() {
    local pid line listen class vendor bridge="00:00.0 Class 0600: 8086:"
    local uevent=/sys/bus/pci/devices/0000:00:00.0/uevent
    has "ip addr" "$(ip -4 addr show 2>&1)" "inet $ADDR"
    has "ip route" "$(ip route show 2>&1)" "default via $GATEWAY"
    has "ip link" "$(ip -o link show 2>&1)" "$IFNAME: <"
    has "lo" "$(ip -o addr show lo 2>&1)" "inet 127.0.0.1/8 scope host lo"
    has "ip link of one interface by its name" "$(ip link show "$IFNAME" 2>&1)" "link/ether"
    has "ip -s link's counters" "$(ip -s link show "$IFNAME" 2>&1)" "RX:"
    has "ip neigh" "$(ip neigh show 2>&1)" "$GATEWAY dev $IFNAME lladdr"
    has "ip route get" "$(ip route get "$GATEWAY" 2>&1)" "$GATEWAY dev $IFNAME src ${ADDR%/*}"
    has "ip rule" "$(ip rule 2>&1)" "32766:	from all lookup main"
    has "tc qdisc" "$(tc qdisc 2>&1)" "qdisc noqueue 0: dev $IFNAME root"
    has "ip netconf" "$(ip netconf 2>&1)" "inet all forwarding off rp_filter off"
    listen=$(port 5999)
    mkfifo "$WORK/bound"
    LISTEN=$listen perl -MIO::Socket::INET -e '$| = 1; my $s = IO::Socket::INET->new(LocalPort => $ENV{LISTEN}, Listen => 1) or die; print "bound\n"; sleep' > "$WORK/bound" &
    pid=$!
    read -r line < "$WORK/bound"
    same "the listener" "$line" "bound"
    has "the listener in /proc/net/tcp" "$(cat /proc/net/tcp)" "$(printf ':%04X ' "$listen")"
    has "ss -tln" "$(ss -tln 2>&1)" "0.0.0.0:$listen"
    same "what ss -a says on stderr" "$(ss -a 2>&1 >/dev/null)" ""
    has "ss -s" "$(ss -s 2>&1)" "TCP:   "
    same "what ss -s says on stderr" "$(ss -s 2>&1 >/dev/null)" ""
    kill "$pid"
    if [ -n "$NATIVE" ]; then
        class=$(sed -n 's/^PCI_CLASS=//p' "$uevent")
        vendor=$(sed -n 's/^PCI_ID=\([0-9A-Fa-f]*\):.*/\1/p' "$uevent" | tr A-F a-f)
        bridge="00:00.0 Class $(printf '%04x' $((0x${class:-0} >> 8))): $vendor:"
    fi
    has "lspci, from /sys" "$(lspci 2>&1)" "$bridge"
}

# loopctl attaches a file named relative to the current directory, which it
# resolves, since the kernel takes an absolute path, and detaches it; the
# file is an ext2 volume that util-linux's mkfs made through mkfs.ext2.
row_loopctl() {
    local dev
    truncate -s 1M "$WORK/loop.img"
    runs "mkfs -t ext2" mkfs -t ext2 -q -F "$WORK/loop.img"
    has "the volume mkfs made" "$(file "$WORK/loop.img")" "ext2 filesystem"
    runs "loopctl attach of a relative name" loopctl attach loop.img
    dev=$(loopctl | awk -v f="$WORK/loop.img" '$NF == f { sub(/^loop/, "", $1); print $1 }')
    has "the attachment" "$(loopctl)" " $WORK/loop.img"
    runs "loopctl detach" loopctl detach "${dev:-none}"
}

# util-linux's losetup attaches an image to the first free loop device and lists
# it, mkfs makes a file system on the device, blockdev reads what the device
# says of itself, and mount -o loop mounts the image by itself, learning its
# type from the device. Unmount leaves an open loop device attached until
# its last close. Settle udev, which opens the device to probe it. A root that
# is an image is on a loop device itself, which the list has before and after.
row_losetup() {
    local dev before
    before=$(losetup -a 2>&1)
    truncate -s 4M "$WORK/lo.img"
    dev=$(losetup -f --show "$WORK/lo.img" 2>&1)
    has "losetup -f --show" "$dev" "/dev/loop"
    has "losetup -a" "$(losetup -a 2>&1)" "$WORK/lo.img"
    runs "mkfs.ext2 on the device" mkfs.ext2 -q "$dev"
    same "blockdev" "$(blockdev --getro --getra --getbsz --getss "$dev" 2>&1 | tr '\n' ' ')" \
        "0 256 4096 512 "
    runs "losetup -d" losetup -d "$dev"
    runs "udev after detach" udevadm settle --timeout=infinity
    mkdir -p "$WORK/mnt"
    runs "mount -o loop" mount -o loop "$WORK/lo.img" "$WORK/mnt"
    same "the mount's type" "$(findmnt -no FSTYPE "$WORK/mnt")" "ext2"
    dev=$(findmnt -no SOURCE "$WORK/mnt")
    if exec 9<"$dev"; then
        runs "umount" umount "$WORK/mnt"
        has "the device until its last close" "$(losetup -a 2>&1)" "$WORK/lo.img"
        exec 9<&-
    else
        fail "open mounted loop device: $dev"
        runs "umount" umount "$WORK/mnt"
    fi
    runs "udev after last close" udevadm settle --timeout=infinity
    same "the device given back" "$(losetup -a 2>&1)" "$before"
}

# e2fsprogs: tune2fs labels a volume in a file and e2label reads the label,
# resize2fs grows the volume and dumpe2fs lists its new size, and fsck checks
# it through fsck.ext2.
row_e2fsprogs() {
    truncate -s 8M "$WORK/v.ext2"
    runs "mke2fs" mke2fs -q -F "$WORK/v.ext2"
    runs "tune2fs -L" tune2fs -L rowvol "$WORK/v.ext2"
    same "e2label" "$(e2label "$WORK/v.ext2" 2>&1)" "rowvol"
    truncate -s 16M "$WORK/v.ext2"
    runs "resize2fs" resize2fs "$WORK/v.ext2"
    same "dumpe2fs -h" "$(dumpe2fs -h "$WORK/v.ext2" 2>/dev/null |
        awk -F: '/^Block count/ { gsub(/ /, "", $2); print $2 }')" "4096"
    runs "fsck through fsck.ext2" fsck -t ext2 -n "$WORK/v.ext2"
}

# file names a program, a text and a gzip file from the magic database, and
# looks into the gzip file with -z.
row_file() {
    printf 'plain text\n' > "$WORK/t.txt"
    gzip -c "$WORK/t.txt" > "$WORK/t.gz"
    output "file" file -L /bin/bash "$WORK/t.txt" "$WORK/t.gz"
    has "the program" "$OUT" "$ELF_CLASS"
    has "the text" "$OUT" "t.txt: ASCII text"
    has "the gzip file" "$OUT" "gzip compressed data"
    output "file -z" file -bz "$WORK/t.gz"
    has "the text inside" "$OUT" "ASCII text"
    output "file --mime-type" file -bL --mime-type /bin/bash
    has "the program's type" "$OUT" "application/x-"
}

# pkg-config answers for the root's libraries with the flags a build needs.
row_pkgconf() {
    same "a library's flags" "$(pkg-config --libs zlib)" "-lz"
    has "the version" "$(pkg-config --version)" "2.5.1"
}

# procps-ng's programs read the processes and the memory from /proc: ps and
# pgrep take the options BusyBox's lack, and the rest print what they must.
row_procps() {
    same "ps -p" "$(ps -p 1 -o pid=,comm= | tr -s ' ')" " 1 init"
    has "ps -u" "$(ps -u root -o comm=)" "sshd"
    same "pgrep -u" "$(pgrep -u root -P 1 -x sshd | wc -l)" "1"
    has "pgrep -c" "$(pgrep -c -P 1 -x sshd)" "1"
    has "uptime -p" "$(uptime -p)" "up "
    has "free" "$(free -k)" "Mem:"
    same "vmstat" "$(vmstat 1 2 | wc -l)" "4"
    has "w" "$(w)" "load average:"
    same "kill -l" "$(kill -l 15)" "TERM"
    same "sysctl" "$(sysctl -n kernel.hostname)" "$(cat /proc/sys/kernel/hostname)"
    has "pmap" "$(pmap $$ | tail -n 1)" "total"
}

# util-linux's programs: the disks and mounts from /sys and /proc and the root
# /etc/fstab names, a lock taken and waited for, the limits and the I/O class of
# a process, the login history, with a session on a terminal of the machine's
# own server, or in a native run the history alone, and the record of the
# boot that init writes, the formatting and
# terminal tools jq's tests and scripts use, uuidgen, dmesg, newgrp's
# set-user-ID mode, and the namespaces unshare makes, nsenter enters and lsns
# lists.
row_utillinux() {
    local pid line verify
    local opts=(-i "$WORK/id" -o BatchMode=yes -o StrictHostKeyChecking=no -o LogLevel=ERROR
                -o "UserKnownHostsFile=$WORK/known")
    has "lsblk" "$(lsblk -dno NAME,TYPE)" "disk"
    # The type is the machine's: a root is ext2, ext3 or ext4.
    same "findmnt" "$(findmnt -no FSTYPE /)" \
        "$(awk '$2 == "/" { t = $3 } END { print t }' /proc/self/mounts)"
    # libblkid names ext4 an ext2 volume with extra_isize, as mkext2.sh
    # makes every root, which is one of the types /etc/fstab lists for it.
    # On a disk without the data partition, util-linux calls its line, which
    # has no noauto, an error, although init passes over it for its nofail.
    verify=$(findmnt --verify 2>&1)
    if [ -n "$(blkid -L 'Rach2 data' 2>/dev/null)" ]; then
        same "findmnt --verify of /etc/fstab" "$verify" "Success, no errors or warnings detected"
    else
        has "findmnt --verify of /etc/fstab" "$verify" "0 parse errors, 1 error, 0 warnings"
        has "findmnt --verify of /etc/fstab" "$verify" \
            "[E] unreachable on boot required source: LABEL=Rach2 data"
    fi
    mkfifo "$WORK/held" "$WORK/release"
    # shellcheck disable=SC2016 # the dollar is the inner shell's
    flock "$WORK/lock" sh -c 'echo held; read -r _ < "$1"' sh "$WORK/release" > "$WORK/held" &
    pid=$!
    read -r line < "$WORK/held"
    same "the holder" "$line" "held"
    flock -w 1 "$WORK/lock" true
    same "flock -w on a held lock" "$?" "1"
    echo > "$WORK/release"
    wait "$pid"
    runs "flock on a free lock" flock -w 1 "$WORK/lock" true
    has "prlimit" "$(prlimit --pid $$ --nofile)" "NOFILE"
    same "ionice" "$(ionice -c 2 -n 5 ionice)" "best-effort: prio 5"
    if [ -z "$NATIVE" ]; then
        runs "ssh-keygen" ssh-keygen -q -t ed25519 -N '' -f "$WORK/id"
        cat "$WORK/id.pub" >> /root/.ssh/authorized_keys
        runs "a session with a terminal" ssh -tt "${opts[@]}" root@127.0.0.1 true
        has "last" "$(last -n 1 root)" "root"
    else
        has "last" "$(last -n 1)" "wtmp begins"
    fi
    has "the boot's record in utmp" "$(utmpdump /var/run/utmp 2>/dev/null)" "[reboot"
    has "last -x" "$(last -x reboot)" "system boot"
    same "column -t" "$(printf 'a b\nccc d\n' | column -t)" "$(printf 'a    b\nccc  d')"
    script -q -e -c 'exit 3' /dev/null
    same "script -e's status" "$?" "3"
    same "uuidgen" "$(uuidgen | grep -cE '^[0-9a-f]{8}-([0-9a-f]{4}-){3}[0-9a-f]{12}$')" "1"
    has "dmesg" "$(dmesg | head -n 1)" "]"
    same "newgrp's mode" "$(stat -c '%a %U' /usr/bin/newgrp)" "4755 root"
    same "unshare -r as the test account" "$(su test -c 'unshare -r id -u')" "0"
    same "unshare -pf --mount-proc" "$(unshare -pf --mount-proc sh -c 'echo $$; ps -e -o pid= | wc -l')" \
        "$(printf '1\n3')"
    same "unshare -u" "$(unshare -u sh -c 'hostname inner; hostname'; hostname)" \
        "$(printf 'inner\n%s' "$(hostname)")"
    same "nsenter -t 1 -u" "$(unshare -u sh -c 'hostname inner; nsenter -t 1 -u hostname')" "$(hostname)"
    has "lsns" "$(lsns -n -o TYPE)" "user"
}

# bubblewrap as the Steam runtime's container needs it, past the limits
# Rach2 once had: forty sandboxes at once, each in a mount namespace of its
# own with a tmpfs that it alone sees, all in one user namespace whose uid
# map has 340 extents, the most Linux takes, written by root from outside it
# as newuidmap writes one. A 341st extent is EINVAL, the map reads back
# sorted by the first id, and every sandbox reads the whole map.
row_bwrapns() {
    local holder='' i line ok=0 maps=0 own=0 pids=() rfd gfd
    trap '[ -z "$holder" ] || kill "$holder" 2>/dev/null; [ ${#pids[@]} -eq 0 ] || kill "${pids[@]}" 2>/dev/null; wait' EXIT
    same "a limit of mount namespaces past 40" "$(( $(cat /proc/sys/user/max_mnt_namespaces) > 40 ))" "1"
    unshare -U sleep infinity &
    holder=$!
    while [ "$(readlink /proc/$holder/ns/user)" = "$(readlink /proc/self/ns/user)" ]; do
        kill -0 "$holder" 2>/dev/null || { fail "unshare -U did not start"; return; }
        sleep 0.1
    done
    for ((i = 339; i >= 0; i--)); do
        printf '%d %d 1\n' $((2 * i)) $((3 * i))
    done > "$WORK/map"
    { printf '680 1020 1\n'; cat "$WORK/map"; } > "$WORK/map341"
    dd if="$WORK/map341" of=/proc/$holder/uid_map bs=8192 conv=notrunc status=none 2> "$WORK/dd341"
    has "a uid map of 341 extents" "$(cat "$WORK/dd341")" "Invalid argument"
    runs "a uid map of 340 extents" \
        dd if="$WORK/map" of=/proc/$holder/uid_map bs=8192 conv=notrunc status=none
    echo '0 0 65536' > "$WORK/gidmap"
    runs "its gid map" dd if="$WORK/gidmap" of=/proc/$holder/gid_map bs=64 conv=notrunc status=none
    same "the map's lines" "$(wc -l < /proc/$holder/uid_map)" "340"
    same "its first line, the lowest first id" "$(sed -n 1p /proc/$holder/uid_map)" \
        "$(printf '%10u %10u %10u' 0 0 1)"
    same "its 201st line" "$(sed -n 201p /proc/$holder/uid_map)" "$(printf '%10u %10u %10u' 400 600 1)"
    mkdir "$WORK/bw"
    mkfifo "$WORK/ready" "$WORK/go"
    exec {rfd}<> "$WORK/ready" {gfd}<> "$WORK/go"
    for ((i = 0; i < 40; i++)); do
        # shellcheck disable=SC2016 # the dollars are the sandbox's shell's
        { bwrap --userns 3 --dev-bind / / --tmpfs "$WORK/bw" -- /bin/bash -c '
              touch "$2/bw/$1" &&
              echo "ok $1 $(readlink /proc/self/ns/mnt) $(wc -l < /proc/self/uid_map)" > "$2/ready" &&
              read -r _ < "$2/go" && ls "$2/bw" > "$2/seen-$1"' bash "$i" "$WORK" \
              3< /proc/$holder/ns/user 2> "$WORK/err-$i" || echo "fail $i" > "$WORK/ready"; } &
        pids+=($!)
    done
    for ((i = 0; i < 40; i++)); do
        read -r line <&"$rfd"
        echo "$line" >> "$WORK/lines"
    done
    ok=$(grep -c '^ok ' "$WORK/lines")
    maps=$(grep -c ' 340$' "$WORK/lines")
    same "sandboxes made at once" "$ok" "40"
    same "their mount namespaces" "$(grep '^ok ' "$WORK/lines" | cut -d ' ' -f 3 | sort -u | wc -l)" "40"
    same "sandboxes that read the whole map" "$maps" "40"
    same "their mounts seen outside" "$(find "$WORK/bw" -mindepth 1 | wc -l)" "0"
    for ((i = 0; i < 40; i++)); do
        echo >&"$gfd"
    done
    wait "${pids[@]}"
    pids=()
    for ((i = 0; i < 40; i++)); do
        [ "$(cat "$WORK/seen-$i" 2>/dev/null)" != "$i" ] || own=$((own + 1))
    done
    same "sandboxes that saw their own file alone" "$own" "40"
    [ "$ok" = 40 ] || fail "the first refusal: $(cat "$WORK"/err-* | head -n 1)"
    exec {rfd}<&- {gfd}<&-
    kill "$holder"
    wait "$holder"
    trap - EXIT
}

# zstd compresses and decompresses, in its own format and in gzip's, and
# tar calls it for --zstd.
row_zstd() {
    seq 1 1000 > "$WORK/in"
    same "a round trip" "$(zstd -c "$WORK/in" | zstd -dc | cksum)" "$(cksum < "$WORK/in")"
    same "gzip's format" "$(zstd -c --format=gzip "$WORK/in" | gzip -dc | cksum)" "$(cksum < "$WORK/in")"
    mkdir "$WORK/dir"
    cp "$WORK/in" "$WORK/dir/in"
    runs "tar --zstd" tar --zstd -cf "$WORK/t.tar.zst" -C "$WORK" dir
    same "tar --zstd -t" "$(tar --zstd -tf "$WORK/t.tar.zst" | sort | tr '\n' ' ')" "dir/ dir/in "
    has "the version" "$(zstd --version)" "v1.5.7"
}

# rsync copies a tree, then only what changed, and deletes what was removed
# from the source; and over SSH to the machine's own server.
row_rsync() {
    local rsh="ssh -i $WORK/id -o BatchMode=yes -o StrictHostKeyChecking=no -o LogLevel=ERROR -o UserKnownHostsFile=$WORK/known"
    mkdir -p "$WORK/src/d"
    seq 1 1000 > "$WORK/src/d/a"
    printf 'b\n' > "$WORK/src/b"
    runs "rsync -a" rsync -a "$WORK/src/" "$WORK/dst/"
    runs "the copy" diff -r "$WORK/src" "$WORK/dst"
    printf 'c\n' > "$WORK/src/c"
    rm "$WORK/src/b"
    output "rsync -a --delete" rsync -ai --delete "$WORK/src/" "$WORK/dst/"
    same "what changed" "$(printf '%s\n' "$OUT" | awk '$2 != "./" { print $2 }' | sort | tr '\n' ' ')" \
        "b c "
    has "the version" "$(rsync --version | head -n 1)" "version 3.5.1"
    [ -z "$NATIVE" ] || return 0
    runs "ssh-keygen" ssh-keygen -q -t ed25519 -N '' -f "$WORK/id"
    cat "$WORK/id.pub" >> /root/.ssh/authorized_keys
    runs "rsync over ssh" rsync -a -e "$rsh" "$WORK/src/" "root@127.0.0.1:$WORK/remote/"
    runs "the copy over ssh" diff -r "$WORK/src" "$WORK/remote"
}

# nano edits a file on a terminal script gives it: the text typed, then
# ^X, which with -t saves the file without asking.
row_nano() {
    printf 'hello nano\030' | script -q -c "nano -t $WORK/n.txt" /dev/null > /dev/null
    same "the file nano saved" "$(cat "$WORK/n.txt" 2>&1)" "hello nano"
    has "the syntax files /etc/nanorc includes" "$(grep -c '^include' /etc/nanorc)" "1"
    has "the version" "$(nano --version | head -n 1)" "9.2"
}

# makeinfo turns a Texinfo file into an Info file, and info reads a node of
# it and a node of a manual the root has.
row_texinfo() {
    printf '\\input texinfo\n@setfilename t.info\n@settitle T\n@node Top\n@top T\n\nTexinfo row.\n@bye\n' \
        > "$WORK/t.texi"
    runs "makeinfo" makeinfo -o "$WORK/t.info" "$WORK/t.texi"
    has "info" "$(info -o - -f "$WORK/t.info" 2>&1)" "Texinfo row."
    has "a manual of the root" "$(info -o - sed 'Invoking sed' 2>&1 | head -n 5)" "sed"
    has "the version" "$(info --version | head -n 1)" "7.3"
}

# strace traces a program's calls, and a child's with -f.
row_strace() {
    output "strace" strace -f -e trace=write,execve -o "$WORK/log" \
        bash -c 'echo strace row; /usr/bin/true; echo done'
    has "the write" "$(tr -s ' ' < "$WORK/log")" 'write(1, "strace row\n", 11) = 11'
    has "the child's execve" "$(cat "$WORK/log")" 'execve("/usr/bin/true"'
    has "strace -c" "$(strace -c -o /dev/stdout true 2>&1)" "total"
}

# lsof lists a process's open file, the process that has a file open, in a
# scan of every process, epoll descriptors among them, and the server's
# listening socket. The holder, Perl, says that it has the file open before
# lsof looks.
row_lsof() {
    local pid line
    : > "$WORK/held"
    mkfifo "$WORK/holding"
    perl -e 'open(my $f, "<", $ARGV[0]) or die; $| = 1; print "held\n"; sleep' "$WORK/held" \
        > "$WORK/holding" &
    pid=$!
    read -r line < "$WORK/holding"
    same "the holder" "$line" "held"
    has "lsof -p" "$(lsof -p "$pid" 2>&1)" "$WORK/held"
    has "lsof FILE" "$(lsof "$WORK/held" 2>&1)" "perl"
    has "lsof -i" "$(lsof -nP -i TCP:22 -s TCP:LISTEN 2>&1)" "sshd"
    kill "$pid"
}

# pane_shows PANE TEXT: wait until tmux's PANE shows TEXT, or, with TEXT
# empty, anything at all, such as a shell's prompt.
pane_shows() {
    local pattern="${2:-[^ ]}"
    until tmux capture-pane -p -t "$1" 2>/dev/null | grep -q -- "$pattern"; do
        sleep 0.1
    done
}

# tmux runs a command in a detached session, and the pane shows what it
# printed; a window's login shell starts in the directory the window names,
# which /etc/profile leaves as it is.
row_tmux() {
    runs "tmux new-session" tmux new-session -d -s row -x 80 -y 24 'echo tmux row; sleep infinity'
    pane_shows row "tmux row"
    has "the pane" "$(tmux capture-pane -p -t row)" "tmux row"
    runs "tmux new-window" tmux new-window -t row -n here -c "$WORK"
    pane_shows row:here ""
    tmux send-keys -t row:here pwd Enter
    pane_shows row:here "$WORK"
    has "a window's directory" "$(tmux capture-pane -p -t row:here)" "$WORK"
    runs "tmux kill-server" tmux kill-server
}

# cron runs a user's crontab: crontab, set-id to its group, installs the
# test account's into the spool, and the daemon init started runs its job
# at the next minute and logs no error, as it does at each change of a
# crontab when /etc/crontab or /etc/cron.d is missing.
row_cron() {
    same "the daemon" "$(pgrep -x crond | wc -l)" "1"
    rm -f /tmp/cron-row.out
    echo '* * * * * echo cron row > /tmp/cron-row.out' | su test -c 'crontab -'
    same "the crontab" "$(su test -c 'crontab -l')" "* * * * * echo cron row > /tmp/cron-row.out"
    same "its owner" "$(stat -c '%U %G' /var/spool/cron/crontabs/test)" "test crontab"
    until [ -s /tmp/cron-row.out ]; do
        sleep 1
    done
    same "the job's output" "$(cat /tmp/cron-row.out 2>&1)" "cron row"
    same "the daemon's errors" "$(grep -c 'cron.err crond' /var/log/messages)" "0"
    su test -c 'crontab -r'
}

# init gives acpid and crond its path, with the sbin directories, so that in
# acpid's environment bash finds util-linux's rfkill, which the airplane
# action /etc/acpi/wifi runs: /sbin comes first, and its rfkill is a link
# to /usr/sbin/rfkill. acpid is an applet of /bin/busybox, which is its
# process's name, so pgrep finds it by the command line init gives it.
row_acpid() {
    local env
    same "the daemon" "$(pgrep -fx 'acpid -d' | wc -l)" "1"
    env=$(tr '\0' '\n' < "/proc/$(pgrep -fx 'acpid -d')/environ")
    same "acpid's path" "$(sed -n 's/^PATH=//p' <<< "$env")" "/sbin:/usr/sbin:/bin:/usr/bin"
    same "crond's path" "$(tr '\0' '\n' < "/proc/$(pgrep -x crond)/environ" | sed -n 's/^PATH=//p')" \
        "/sbin:/usr/sbin:/bin:/usr/bin"
    # shellcheck disable=SC2016,SC2086 # bash's dollars; a word per variable
    same "rfkill in acpid's environment" \
        "$(env -i $env /bin/bash -c 'readlink -f "$(type -P rfkill)"')" "/usr/sbin/rfkill"
}

# zip makes an archive of a tree, and unzip lists it and extracts it.
row_zip() {
    mkdir -p "$WORK/z/d"
    seq 1 1000 > "$WORK/z/d/a"
    (cd "$WORK" && zip -qr z.zip z) || fail "zip: status $?"
    has "unzip -l" "$(unzip -l "$WORK/z.zip")" "z/d/a"
    runs "unzip" unzip -q "$WORK/z.zip" -d "$WORK/unz"
    runs "the extracted tree" diff -r "$WORK/z" "$WORK/unz/z"
    has "zipinfo" "$(zipinfo -1 "$WORK/z.zip")" "z/d/a"
    has "the version" "$(zip -v | head -n 2)" "Zip 3.0"
}

# htop draws a screen of the processes on a terminal and ends after it, as
# -n asks, with the load averages in its header.
row_htop() {
    has "the version" "$(htop --version)" "htop 3.5.3"
    output "a screen" script -qec "TERM=xterm-256color htop -n 1" /dev/null < /dev/null
    has "the screen" "$OUT" "Load average"
}

# Chawan draws a page as text: a table's cells on one line, the boxes of a
# flex container side by side, and a paragraph that a script changes only
# when scripting is turned on.
row_chawan() {
    has "the version" "$(cha -v)" "Chawan"
    printf '%s' '<table><tr><td>left cell</td><td>right cell</td></tr></table>' \
        '<div style="display:flex"><div>first box</div><div>second box</div></div>' \
        '<p id="p">static text</p>' \
        '<script>document.getElementById("p").textContent = "script " + 6 * 7</script>' \
        >"$WORK/c.html"
    output "a page" cha -d "$WORK/c.html"
    has "the table's row" "$(printf '%s\n' "$OUT" | grep 'left cell')" "right cell"
    has "the flex row" "$(printf '%s\n' "$OUT" | grep 'first box')" "second box"
    has "the page without scripts" "$OUT" "static text"
    output "a page with scripts" cha -d -o buffer.scripting=true "$WORK/c.html"
    has "the script's text" "$OUT" "script 42"
}

# dosfstools makes a FAT volume in a file, checks it, and names it again.
row_dosfstools() {
    runs "a file" dd if=/dev/zero of="$WORK/v.img" bs=1M count=16 status=none
    runs "mkfs.vfat" mkfs.vfat -n ROWVOL "$WORK/v.img"
    output "fsck.vfat" fsck.vfat -n "$WORK/v.img"
    has "the check" "$OUT" "files"
    runs "fatlabel" fatlabel "$WORK/v.img" RENAMED
    same "the label" "$(fatlabel "$WORK/v.img")" "RENAMED"
}

# Autoconf and Automake make a package's build from configure.ac and
# Makefile.am, as autoreconf runs them, and the package configures, builds
# and runs.
row_autoreconf() {
    mkdir -p "$WORK/ar"
    printf 'AC_INIT([hi], [1.0])\nAM_INIT_AUTOMAKE([foreign])\nAC_PROG_CC\nAC_CONFIG_FILES([Makefile])\nAC_OUTPUT\n' \
        > "$WORK/ar/configure.ac"
    printf 'bin_PROGRAMS = hi\nhi_SOURCES = hi.c\n' > "$WORK/ar/Makefile.am"
    printf '#include <stdio.h>\nint main(void) { puts("hi from automake"); return 0; }\n' \
        > "$WORK/ar/hi.c"
    runs "autoreconf" sh -c "cd '$WORK/ar' && autoreconf -i"
    runs "configure" sh -c "cd '$WORK/ar' && ./configure"
    runs "make" make -C "$WORK/ar"
    output "the program" "$WORK/ar/hi"
    same "the program" "$OUT" "hi from automake"
}

# Bison makes a parser of a grammar of sums, which GCC compiles.
row_bison() {
    cat > "$WORK/sum.y" << 'EOF'
%{
#include <stdio.h>
int yylex(void);
void yyerror(const char *s) { fputs(s, stderr); }
%}
%token NUM
%%
line: expr '\n' { printf("%d\n", $1); } ;
expr: expr '+' NUM { $$ = $1 + $3; } | NUM ;
%%
int yylex(void)
{
    int c = getchar();
    if (c >= '0' && c <= '9') { yylval = c - '0'; return NUM; }
    return c == EOF ? 0 : c;
}
int main(void) { return yyparse(); }
EOF
    runs "bison" bison -o "$WORK/sum.c" "$WORK/sum.y"
    runs "the parser's compile" cc -o "$WORK/sum" "$WORK/sum.c"
    output "a sum" "$WORK/sum" <<< '1+2+3'
    same "a sum" "$OUT" "6"
}

# flex makes a scanner that counts the words of its input, which GCC
# compiles against flex's library.
row_flex() {
    printf '%%{\nint words;\n%%}\n%%%%\n[a-z]+ { words++; }\n.|\\n ;\n%%%%\nint main(void) { yylex(); printf("%%d\\n", words); return 0; }\n' \
        > "$WORK/words.l"
    runs "flex" flex -o "$WORK/words.c" "$WORK/words.l"
    runs "the scanner's compile" cc -o "$WORK/words" "$WORK/words.c" -lfl
    output "the words" "$WORK/words" <<< 'one two three'
    same "the words" "$OUT" "3"
}

# jq reads JSON, adds an array and matches a regular expression with the
# Oniguruma its release carries.
row_jq() {
    same "a sum" "$(echo '{"a":[1,2,3]}' | jq '.a | add')" "6"
    same "a regular expression" "$(jq -n '"abbbc" | test("b+")')" "true"
}

# screen starts a detached session, lists it and ends it.
row_screen() {
    runs "a detached session" screen -dmS row sleep infinity
    output "the list" screen -ls
    has "the session" "$OUT" ".row"
    runs "the end" screen -S row -X quit
}

# sudo runs a command as another user by /etc/sudoers, which gives root
# every command, and is set-id root with the rules read-only.
row_sudo() {
    same "a command as test" "$(sudo -u test id -un)" "test"
    same "the program and the rules" "$(stat -c '%a %U' /usr/bin/sudo /etc/sudoers)" "4755 root
440 root"
}

# CMake configures and builds a project of one program.
row_cmake() {
    mkdir -p "$WORK/cm"
    printf 'cmake_minimum_required(VERSION 3.20)\nproject(hi C)\nadd_executable(hi hi.c)\n' \
        > "$WORK/cm/CMakeLists.txt"
    printf '#include <stdio.h>\nint main(void) { puts("hi from cmake"); return 0; }\n' \
        > "$WORK/cm/hi.c"
    runs "configure" cmake -S "$WORK/cm" -B "$WORK/cm/b"
    runs "build" cmake --build "$WORK/cm/b"
    output "the program" "$WORK/cm/b/hi"
    same "the program" "$OUT" "hi from cmake"
}

# dig and host ask a name server, here a responder in Python on 127.0.0.1
# that answers every question with 192.0.2.1. The responder says that it has
# bound its port, 5353 or the one a native run maps it to, before either asks,
# since a question sent before then is refused at once; each then asks once.
row_dig() {
    local server line dns
    dns=$(port 5353)

    cat > "$WORK/dns.py" << 'EOF'
import socket, struct, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", int(sys.argv[2])))
print("bound", flush=True)
for _ in range(int(sys.argv[1])):
    q, peer = s.recvfrom(512)
    end = 12
    while q[end]:
        end += q[end] + 1
    question = q[12:end + 5]
    head = q[:2] + struct.pack(">HHHHH", 0x8180, 1, 1, 0, 0)
    answer = struct.pack(">HHHIH", 0xC00C, 1, 1, 60, 4) + socket.inet_aton("192.0.2.1")
    s.sendto(head + question + answer, peer)
EOF
    mkfifo "$WORK/bound"
    python3 "$WORK/dns.py" 20 "$dns" > "$WORK/bound" &
    server=$!
    read -r line < "$WORK/bound"
    same "the responder" "$line" "bound"
    same "dig" "$(dig +short +tries=1 +time=30 -p "$dns" @127.0.0.1 row.example A)" "192.0.2.1"
    has "host" "$(host -W 30 -p "$dns" -t A row.example 127.0.0.1)" "has address 192.0.2.1"
    kill "$server" 2> /dev/null
    wait "$server" 2> /dev/null
}

# fallocate gives a file on ext2 its blocks ahead of its writes, as zeros,
# and keeps the bytes a file has; it gives one in /dev/shm its pages, and
# punches a hole in the second, which frees the pages it covers.
row_fallocate() {
    runs "a range on ext2" fallocate -l 1M "$WORK/fa"
    same "its size" "$(stat -c %s "$WORK/fa")" "1048576"
    [ "$(stat -c %b "$WORK/fa")" -ge 2048 ] || fail "its blocks: $(stat -c %b "$WORK/fa")"
    printf data > "$WORK/fb"
    runs "a range over a file's bytes" fallocate -l 8192 "$WORK/fb"
    same "the bytes it had" "$(head -c 4 "$WORK/fb")" "data"
    runs "a range in /dev/shm" fallocate -l 1M /dev/shm/rowfa
    runs "a punched hole" fallocate -p -o 0 -l 512K /dev/shm/rowfa
    same "its size and blocks" "$(stat -c '%s %b' /dev/shm/rowfa)" "1048576 1024"
    rm -f /dev/shm/rowfa
}

# ext2's attributes: chattr +i makes a file immutable, which refuses a write,
# a removal and a rename even to root, and lsattr lists the flag; +a makes it
# append-only, which takes an append and refuses an overwrite; and an owner
# who is not privileged may not set either, as on Linux.
row_chattr() {
    echo data > "$WORK/attr"
    runs "chattr +i" chattr +i "$WORK/attr"
    has "lsattr" "$(lsattr "$WORK/attr")" "----i"
    if echo more >> "$WORK/attr" 2> /dev/null || rm -f "$WORK/attr" 2> /dev/null ||
        mv "$WORK/attr" "$WORK/attr2" 2> /dev/null; then
        fail "an immutable file was changed"
    fi
    runs "chattr -i +a" chattr -i +a "$WORK/attr"
    runs "an append" sh -c "echo more >> '$WORK/attr'"
    if echo over 2> /dev/null > "$WORK/attr"; then
        fail "an append-only file was overwritten"
    fi
    same "the data" "$(cat "$WORK/attr")" "data
more"
    runs "chattr -a" chattr -a "$WORK/attr"
    runs "the removal" rm "$WORK/attr"
    echo mine > "$WORK/rowattr"
    chown test "$WORK/rowattr"
    has "an owner's chattr +i" "$(su test -c "chattr +i $WORK/rowattr" 2>&1)" \
        "Operation not permitted"
    rm -f "$WORK/rowattr"
}

# The file page cache: a page of an ext2 file that a private mapping read,
# which the cache keeps, is read again after a write changes it in place,
# though the size and the modification time, which is put back, are the
# same, so that only the write's dropping of the pages tells them apart.
row_filecache() {
    local when map='import mmap, sys
f = open(sys.argv[1], "rb")
print(mmap.mmap(f.fileno(), 0, flags=mmap.MAP_PRIVATE, prot=mmap.PROT_READ)[:5].decode())'

    printf first > "$WORK/fc"
    when=$(stat -c %Y "$WORK/fc")
    same "the first mapping" "$(python3 -c "$map" "$WORK/fc")" "first"
    printf other | dd of="$WORK/fc" conv=notrunc status=none
    touch -m -d "@$when" "$WORK/fc"
    same "a mapping after a write" "$(python3 -c "$map" "$WORK/fc")" "other"
}

# The system's name as uname gives it: Linux, whose interface the kernel
# follows and whose name config.guess and scripts match, with Rach2 in the
# release and the version, and the machine the kernel's architecture.
row_uname() {
    same "the system" "$(uname -s)" "Linux"
    same "the machine" "$(uname -m)" "$KERNEL"
    same "the release" "$(uname -r)" "6.18.0-rach2"
    has "the version" "$(uname -v)" "Rach2 1.0.0"
}

# A pseudo-terminal belongs to the group tty with mode 620, as Linux's devpts
# gives it, and write and wall run as that group to write to one.
row_ttygroup() {
    # shellcheck disable=SC2016 # the shell that script starts expands it
    output "a terminal's group and mode" script -qc 'stat -c "%G %a" "$(tty)"' /dev/null
    has "the group tty, mode 620" "$OUT" "tty 620"
    same "write's and wall's" "$(stat -c '%G %a' /usr/bin/write /usr/bin/wall)" "tty 2755
tty 2755"
}

# The root's disk has its whole-disk node, root's alone, which reads from
# sector zero as Linux's /dev/sda does; an open of it for writing over the
# mounted root is EBUSY (disk(7)), and the write would put back the sector
# just read, which changes nothing should it go through.
row_disknode() {
    same "the node" "$(stat -c '%F %a %U' /dev/disk0)" "block special file 400 root"
    same "its first sector" "$(dd if=/dev/disk0 bs=512 count=1 2>/dev/null | wc -c)" "512"
    [ -z "$NATIVE" ] || return 0
    has "a write refused" \
        "$(dd if=/dev/disk0 bs=512 count=1 2>/dev/null | dd of=/dev/disk0 bs=512 count=1 conv=notrunc 2>&1)" \
        "Device or resource busy"
}

# shadow's tools add an account with a home, saying nothing, change its
# comment, shell and group, and remove it with its home.
row_shadow() {
    runs "groupadd" groupadd -g 1777 rowgroup
    output "useradd" useradd -m -u 1777 -g rowgroup -s /bin/bash rowuser
    same "useradd's report" "$OUT" ""
    has "the account" "$(getent passwd rowuser)" "rowuser:x:1777:1777::/home/rowuser:/bin/bash"
    runs "usermod" usermod -c "Row User" -aG test rowuser
    has "the comment" "$(getent passwd rowuser)" ":Row User:"
    has "the group" "$(id -nG rowuser)" "test"
    runs "chsh" chsh -s /bin/sh rowuser
    has "the shell" "$(getent passwd rowuser)" ":/bin/sh"
    runs "pwck" pwck -r -q
    runs "userdel" userdel -r rowuser
    runs "groupdel" groupdel rowgroup
    same "the account gone" "$(getent passwd rowuser)" ""
    same "the home gone" "$(ls -d /home/rowuser 2>/dev/null)" ""
}

# Python with the modules of its standard library that link the root's
# libraries, ctypes calling into the C library, sqlite3, a pool of worker
# processes, which share POSIX semaphores, a virtual environment, and byte
# code checked against a hash of its source, which the image's file times
# leave valid.
row_python() {
    runs "Debian modules" python3 -c 'import mako, markupsafe._speedups'
    same "the version" "$(python3.14 -c 'import sys; print(sys.version_info[:2])')" "(3, 14)"
    output "the modules" python3.14 -c 'import zlib, bz2, lzma, ssl, hashlib, ctypes, sqlite3, readline, curses, uuid, json, pyexpat, decimal; print("imported")'
    same "the modules" "$OUT" "imported"
    same "hashlib" "$(python3.14 -c 'import hashlib; print(hashlib.sha256(b"abc").hexdigest())')" "$ABC"
    same "ctypes" "$(python3.14 -c 'import ctypes, os; print(ctypes.CDLL(None).getpid() == os.getpid())')" "True"
    same "sqlite3" "$(python3.14 -c 'import sqlite3; c = sqlite3.connect(":memory:"); c.execute("create table t(x)"); c.executemany("insert into t values (?)", [(1,), (41,)]); print(c.execute("select sum(x) from t").fetchone()[0])')" "42"
    same "a pool of processes" "$(python3.14 -c 'from multiprocessing import Pool
if __name__ == "__main__":
    with Pool(2) as p:
        print(sum(p.map(abs, [-1, -2, 3])))')" "6"
    has "ssl" "$(python3.14 -c 'import ssl; print(ssl.OPENSSL_VERSION)')" "OpenSSL 4.0.2"
    runs "venv" python3.14 -m venv --without-pip "$WORK/venv"
    same "the venv's python" "$("$WORK/venv/bin/python" -c 'import sys; print(sys.prefix)')" "$WORK/venv"
    same "the byte code's flags" "$(python3.14 -c 'import importlib.util as u, traceback; print(open(u.cache_from_source(traceback.__file__), "rb").read(5)[4])')" "3"
}

# GLib's g_file_replace_contents, with which the desktop's programs save a
# file: a save that finds no room, here past the limit of a file's size, says
# so and leaves the old file, with no other beside it (vendor/gnu/glib).
row_glib() {
    local save='import ctypes, resource, signal, sys
gio = ctypes.CDLL("libgio-2.0.so.0")
gio.g_file_new_for_path.restype = ctypes.c_void_p
signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
resource.setrlimit(resource.RLIMIT_FSIZE, (4096, 4096))
file = ctypes.c_void_p(gio.g_file_new_for_path(sys.argv[1].encode()))
text = b"x" * int(sys.argv[2])
print(gio.g_file_replace_contents(file, text, ctypes.c_size_t(len(text)), None, 0, 0, None, None, None))'

    mkdir "$WORK/saves"
    printf 'old text\n' > "$WORK/saves/note"
    same "a save with no room" "$(python3 -c "$save" "$WORK/saves/note" 8192)" "0"
    same "the file after it" "$(head -c 20 "$WORK/saves/note")" "old text"
    same "the directory after it" "$(ls -A "$WORK/saves")" "note"
    same "a save with room" "$(python3 -c "$save" "$WORK/saves/note" 100)" "1"
    same "the file's size after it" "$(stat -c %s "$WORK/saves/note")" "100"
}

# GnuPG makes a key, signs with it and verifies the signature, and encrypts
# and decrypts with a passphrase, with its agent started for the home it
# is given and the passphrase given on the command line.
row_gnupg() {
    local g="--homedir $WORK/g --batch --pinentry-mode loopback"
    mkdir -m 700 "$WORK/g"
    has "the version" "$(gpg --version | head -n 1)" "gpg (GnuPG) 2.5.24"
    same "the system configuration directory" "$(gpgconf --list-dirs sysconfdir)" "/etc/gnupg"
    # shellcheck disable=SC2086 # g is a list of options
    runs "a key" gpg $g --passphrase '' --quick-gen-key 'Row <row@example.org>' ed25519 sign never
    printf 'signed row\n' > "$WORK/msg"
    # shellcheck disable=SC2086
    runs "a signature" gpg $g --passphrase '' -o "$WORK/msg.asc" --clearsign "$WORK/msg"
    # shellcheck disable=SC2086
    has "its check" "$(gpg $g --verify "$WORK/msg.asc" 2>&1)" "Good signature from \"Row <row@example.org>\""
    # shellcheck disable=SC2086
    runs "encryption" gpg $g --passphrase row -o "$WORK/msg.gpg" -c "$WORK/msg"
    # shellcheck disable=SC2086
    same "decryption" "$(gpg $g --passphrase row -d "$WORK/msg.gpg" 2>/dev/null)" "signed row"
    gpgconf --homedir "$WORK/g" --kill all
}

# An autoconf package built on the machine as a user builds one: GNU sed's
# configure in a login shell, for a prefix of the user's own, whose
# config.guess names the build from uname, then make, and the sed it made.
row_autotools() {
    runs "the tarball" tar -xJf "$STAGE/sed.tar.xz" -C "$WORK"
    cd "$WORK"/sed-* || {
        fail "no sed directory"
        return
    }
    output "configure" bash -lc "./configure --prefix=$WORK/inst"
    has "the build, which config.guess names" "$OUT" "checking build system type... $TRIPLE"
    runs "make" make -j2
    output "the sed made" ./sed/sed --version
    has "its version" "$OUT" "(GNU sed)"
    same "a substitution" "$(echo hello | ./sed/sed 's/l/L/g')" "heLLo"
}

# GNU make over a project of two objects and a pattern rule, run twice.
row_make() {
    mkdir -p "$WORK/p"
    printf 'int twenty(void) { return 20; }\n' > "$WORK/p/a.c"
    printf '#include <stdio.h>\nint twenty(void);\nint main(void) { printf("%%d\\n", twenty() + 22); return 0; }\n' \
        > "$WORK/p/main.c"
    # shellcheck disable=SC2016 # the dollars are make's
    printf 'prog: main.o a.o\n\t$(CC) -o $@ main.o a.o\n%%.o: %%.c\n\t$(CC) -O2 -c -o $@ $<\n' \
        > "$WORK/p/Makefile"
    runs "make" make -C "$WORK/p" -j2
    output "the program" "$WORK/p/prog"
    same "the program" "$OUT" "42"
    has "a second make" "$(make -C "$WORK/p" 2>&1)" "is up to date"
}

# GCC and G++ compile and link a C and a C++ program, and both run; `cc`
# is GCC.
row_gcc() {
    printf '#include <stdio.h>\nint main(void) { printf("hello from gcc\\n"); return 0; }\n' \
        > "$WORK/hello.c"
    cat > "$WORK/hello.cc" << 'EOF'
#include <iostream>
#include <vector>

int main()
{
    std::vector<int> v{1, 2, 3};
    int s = 0;
    for (int x : v)
        s += x;
    std::cout << "hello from g++ " << s << std::endl;
    return 0;
}
EOF
    runs "gcc" gcc -O2 -o "$WORK/hello" "$WORK/hello.c"
    output "the C program" "$WORK/hello"
    same "the C program" "$OUT" "hello from gcc"
    runs "cc" cc -o "$WORK/hello-cc" "$WORK/hello.c"
    output "the program cc linked" "$WORK/hello-cc"
    same "the program cc linked" "$OUT" "hello from gcc"
    has "cc's version" "$(cc --version | head -n 1)" "16.2.0"
    runs "g++" g++ -O2 -o "$WORK/hello++" "$WORK/hello.cc"
    output "the C++ program" "$WORK/hello++"
    same "the C++ program" "$OUT" "hello from g++ 6"
    has "the C++ program's libraries" "$(ldd "$WORK/hello++")" "libstdc++.so.6"
}

# GDB runs a program, stops at a breakpoint, steps, prints a variable and
# a backtrace, and lets it run to its end; it stops at a system call named
# in a catchpoint; on x86-64 it reads the vDSO's symbols from the stopped
# process, as it does a system-supplied DSO; and it is built with its text
# user interface.
row_gdb() {
    cat > "$WORK/g.c" << 'EOF'
int f(int x)
{
    int y = x * 2;
    return y + 1;
}

int main(void)
{
    return f(20) == 41 ? 0 : 1;
}
EOF
    runs "gcc -g" gcc -g -O0 -o g g.c
    output "gdb" gdb -nx -batch -ex 'break f' -ex run -ex next -ex 'print y' -ex bt -ex continue ./g
    has "the breakpoint" "$OUT" "Breakpoint 1, f (x=20)"
    has "the step" "$OUT" "return y + 1;"
    has "the variable" "$OUT" "\$1 = 40"
    has "the backtrace" "$OUT" "in main () at g.c:"
    has "the end" "$OUT" "exited normally"
    output "gdb's catch syscall" gdb -nx -batch -ex 'catch syscall exit_group' -ex run -ex continue ./g
    has "a catchpoint of a call by its name" "$OUT" "Catchpoint 1 (call to syscall exit_group)"
    if [ "$MACHINE" = x86_64 ]; then
        output "gdb and the vDSO" gdb -nx -batch -ex 'break f' -ex run \
            -ex 'info symbol __vdso_clock_gettime' ./g
        has "the vDSO's symbols read from the process" "$OUT" "of system-supplied DSO at 0x"
    fi
    has "gdb's text user interface" "$(gdb --configuration)" "--enable-tui"
}

# The SpiderMonkey shell runs a loop often enough that the JIT compiles it,
# and reports that the loop ran in JIT code and in Ion.
row_js() {
    cat > "$WORK/jit.js" << 'EOF'
function sum(n) {
    let s = 0;
    for (let i = 0; i < n; i++)
        s += i;
    return [s, inJit(), inIon()];
}
let r;
for (let k = 0; k < 5000; k++)
    r = sum(1000);
print("sum(1000) = " + r[0]);
print("inJit() = " + r[1] + ", inIon() = " + r[2]);
EOF
    output "js" js "$WORK/jit.js"
    has "the sum" "$OUT" "sum(1000) = 499500"
    has "the JIT" "$OUT" "inJit() = true, inIon() = true"
}

# D-Bus's system bus, which init starts as its own user: it answers a call
# from root and names that user as its owner, and the machine has the
# identity the bus reads, 32 hex digits. A login shell has a session bus of
# its user's, which /etc/profile starts, and the bus answers there.
row_dbus() {
    output "dbus-send" dbus-send --system --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.GetConnectionUnixUser string:org.freedesktop.DBus
    has "the bus's user" "$OUT" "uint32 $(id -u messagebus)"
    same "the machine's identity" "$(grep -cxE '[0-9a-f]{32}' /etc/machine-id)" "1"
    output "the session bus" bash -lc 'dbus-send --session --print-reply \
        --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.GetId'
    has "the session bus's answer" "$OUT" 'string "'
}

# The browser's libraries are found through the loader's cache, and the
# browser, run by the test account from its login shell with its sandbox,
# prints the DOM of a local page whose script writes into it, with the
# system bus found and the session bus of the login shell: it prints no
# "Failed to connect to the bus". Its other D-Bus messages are not judged:
# the session bus starts the desktop portal at the browser's call, and in a
# console login the portal has no file chooser and no host registry, which
# the browser logs from dbus/object_proxy.cc and components/dbus/xdg/, as on
# a Debian console with xdg-desktop-portal installed. The browser
# refuses to start when it has no sandbox it can use, so the DOM shows that
# its namespaces, its chroot and its seccomp filters took. A second start
# takes its program of 200 MB and its libraries from the file page cache,
# where the first left them: a few reads of the root disk, which
# /proc/diskstats counts, not the thousands the file needs. Its writes, to
# its profile and the logs, are not counted.
row_chromium() {
    local before after
    cat > "$WORK/page.html" << 'EOF'
<!DOCTYPE html>
<html><body><p id="out">not run</p>
<script>document.getElementById("out").textContent = "script ran: " + 6 * 7;</script>
</body></html>
EOF
    same "the libraries not found" "$(ldd /usr/lib/chromium/chromium-headless-shell | grep -c 'not found')" "0"
    mkdir "$WORK/profile"
    chown test "$WORK/profile"
    OUT=$(su test -c "bash -lc 'chromium-headless-shell --headless --dump-dom \
        --user-data-dir=$WORK/profile file://$WORK/page.html'" 2> "$WORK/chromium.err") ||
        fail "chromium-headless-shell: status $?: $(tail -n 3 "$WORK/chromium.err" | tr '\n' ' ')"
    has "the dumped DOM" "$OUT" '<p id="out">script ran: 42</p>'
    same "the browser's failures to reach a bus" "$(grep 'Failed to connect to the bus' "$WORK/chromium.err" | tr '\n' ' ')" ""
    [ -z "$NATIVE" ] || return 0
    before=$(awk '$3 == "disk0" {print $4}' /proc/diskstats)
    [ -n "$before" ] || { fail "/proc/diskstats has no line of disk0"; return; }
    su test -c "bash -lc 'chromium-headless-shell --headless --dump-dom \
        --user-data-dir=$WORK/profile file://$WORK/page.html'" > /dev/null 2>&1
    after=$(awk '$3 == "disk0" {print $4}' /proc/diskstats)
    [ $((after - before)) -lt 200 ] || fail "a second start read the disk $((after - before)) times"
}

# elf_class FILE: the class, byte order and machine file(1) gives FILE, as
# "ELF 32-bit LSB, Intel i386", whether it is a position-independent
# executable or not.
elf_class() {
    file -bL "$1" | cut -d, -f1-2 | sed -e 's/ pie executable//' -e 's/ executable//'
}

# On x86-64, the root's i386 layer runs 32-bit programs on the 64-bit kernel:
# Debian's i386 eglinfo and vulkaninfo find Mesa's i386 llvmpipe and
# lavapipe, and GE-Proton in its default mode makes a prefix and runs the
# 32-bit cmd.exe in its i386 Wine, not through WoW64. The program reports
# itself as an x86 process on an AMD64 system and then waits for a file the
# row makes once it has read the program's process: an i386 executable whose
# map has i386 Wine's ntdll. The row reads the map itself, since Wine's
# server opens a file for its clients and Z:\proc\self would be the
# server's. Proton runs as the test account, in a prefix of the row's own.
row_ia32() {
    local p=/opt/proton bat dos pid cmd
    same "the machine" "$MACHINE" "x86_64"
    same "eglinfo's class" "$(elf_class /usr/bin/eglinfo.i386-linux-gnu)" "ELF 32-bit LSB, Intel i386"
    output "eglinfo" /usr/bin/eglinfo.i386-linux-gnu -B -p surfaceless
    has "eglinfo's renderer" "$OUT" "OpenGL core profile renderer: llvmpipe"
    same "vulkaninfo's class" "$(elf_class /usr/bin/vulkaninfo.i386-linux-gnu)" \
        "ELF 32-bit LSB, Intel i386"
    output "vulkaninfo" env VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json \
        /usr/bin/vulkaninfo.i386-linux-gnu --summary
    has "vulkaninfo's device" "$OUT" "DRIVER_ID_MESA_LLVMPIPE"
    mkdir -p "$WORK/steam" "$WORK/compat" "$WORK/run"
    chmod 0700 "$WORK/run"
    dos="Z:${WORK//\//\\}"
    bat="$WORK/arch.bat"
    printf '@echo %%PROCESSOR_ARCHITECTURE%% %%PROCESSOR_ARCHITEW6432%%> %s\\arch.txt\r\n' "$dos" > "$bat"
    printf ':wait\r\n@if not exist %s\\go goto wait\r\n' "$dos" >> "$bat"
    chown -R test "$WORK"
    su test -c "env -u PROTON_USE_WOW64 STEAM_COMPAT_CLIENT_INSTALL_PATH=$WORK/steam \
        STEAM_COMPAT_DATA_PATH=$WORK/compat XDG_RUNTIME_DIR=$WORK/run WINEDEBUG=-all \
        python3 $p/proton run 'c:\\windows\\syswow64\\cmd.exe' /c '$dos\\arch.bat'" \
        > "$WORK/proton.out" 2>&1 &
    pid=$!
    while [ ! -s "$WORK/arch.txt" ] && kill -0 "$pid" 2> /dev/null; do
        sleep 1
    done
    cmd=$(pgrep -n -u test -x cmd.exe)
    if [ -n "$cmd" ]; then
        same "the 32-bit program's class" "$(elf_class "/proc/$cmd/exe")" "ELF 32-bit LSB, Intel i386"
        has "the 32-bit program's map" "$(cat "/proc/$cmd/maps")" "/i386-unix/ntdll.so"
    else
        fail "no process of the test account is named cmd.exe: $(ps -u test -o pid=,comm=,args= | tr '\n' ' ')"
    fi
    touch "$WORK/go"
    wait "$pid" || fail "proton: status $?: $(tail -n 3 "$WORK/proton.out" | tr '\n' ' ')"
    same "the 32-bit program's report" "$(tr -d '\r' < "$WORK/arch.txt" 2> /dev/null)" "x86 AMD64"
    su test -c "WINEPREFIX=$WORK/compat/pfx $p/files/bin/wineserver -k" > /dev/null 2>&1 || :
}

# Restart ntpd with the private server, wait for its new step record, then
# compare the running clock with a bracketed timestamp from that server.
row_ntpd() {
    local first line logpid='' logfd stepped=''
    same "the daemon" "$(pgrep -fc '^ntpd -n$')" "1"
    has "the image's servers" "$(cat /etc/ntp.conf)" "server 0.pool.ntp.org"
    first=$(( $(wc -l < /var/log/services) + 1 ))
    trap '[ -z "${logpid:-}" ] || { kill "$logpid" 2>/dev/null || :; wait "$logpid" 2>/dev/null || :; }; rm -f "$WORK/ntp-log"' EXIT
    trap 'exit 143' TERM
    trap 'exit 130' INT
    trap 'exit 129' HUP
    mkfifo "$WORK/ntp-log" || { fail "the service log FIFO"; return; }
    tail -n +"$first" -f /var/log/services > "$WORK/ntp-log" &
    logpid=$!
    exec {logfd}< "$WORK/ntp-log"
    printf 'server %s\n' "${RACH2_NTP_SERVER:-}" > /etc/ntp.conf
    runs "killall" killall ntpd
    while IFS= read -r line <&"$logfd"; do
        case "$line" in
            *"ntpd: setting time to "*) stepped=$line; break ;;
        esac
    done
    kill "$logpid" 2>/dev/null || :
    wait "$logpid" 2>/dev/null || :
    exec {logfd}<&-
    trap - EXIT TERM INT HUP
    rm -f "$WORK/ntp-log"
    [ -n "$stepped" ] || fail "ntpd did not report setting the clock"
    runs "the server's clock reference" "$STAGE/clockmusl" "$RACH2_NTP_PORT"
    same "the daemon started again" "$(pgrep -fc '^ntpd -n$')" "1"
}

# Compile the same PI mutex probe against the GNU root's own libc.
row_pi_futex() {
    runs "compile PI futex probe" cc -pthread -DPI_NO_REPORT "$STAGE/pi-futex.c" -o "$WORK/pi-futex"
    output "PI futex probe" "$WORK/pi-futex"
    has "PI futex result" "$OUT" "PIFUTEXMUSL OK"
}

if ! declare -F "row_$ROW" > /dev/null; then
    echo "GNUROW FAIL $ROW: no such row"
    exit 2
fi
rm -rf "$WORK"
mkdir -p "$WORK"
cd "$WORK" || exit 2
"row_$ROW"
if [ -n "$FAILED" ]; then
    echo "GNUROW FAIL $ROW: $FAILED"
    exit 1
fi
echo "GNUROW OK $ROW"

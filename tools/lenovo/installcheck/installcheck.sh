#!/bin/sh
# shellcheck disable=SC2086 # the SSH options are words
# installcheck.sh: the check that a fresh install of the Lenovo kept what the
# owner signed in to and set up what the memory list asks, run from MAC or
# the testing host against the machine, over SSH, before the install and
# after it.
#
#   sh installcheck.sh before [-u OWNER] [-p PORT] [-k KEY] [-c PROGRAMS]
#       DIR HOST
#   sh installcheck.sh after [-u OWNER] [-p PORT] [-k KEY] [-c PROGRAMS]
#       [-r RDP] DIR HOST
#
# before writes to DIR, on the machine that runs this script, the list of
# every name under the home of OWNER, the account numbered 1000 unless given,
# under /var/lib/tailscale and under /var/lib/rdp, with its kind, mode,
# owner, size and time and the SHA-256 of each file, the starts and sizes of
# partitions 5 and 6 of the disk that holds /data, and the XDG_CONFIG_HOME
# that the remote desktop's launcher gives its programs (target.sh says how).
# It also lists the owner's programs as the owner's account sees them: each
# entry of the owner's menu, with the file its Exec command names in the
# owner's PATH; the packages of the owner's Nix profile, as `nix-env -q`
# names them; and where the owner's PATH finds each command of PROGRAMS,
# the file `programs` beside this script unless given.
# The list holds names and sums, never a file's contents; DIR must be outside
# the repository, or in a part of it that git ignores, such as build/. before
# refuses a DIR that holds a list already, so that a list taken after the
# install never stands for the one before it.
#
# after reads the same list and compares it with DIR's, reporting each
# difference by name. It leaves out the caches that tailscaled makes again at
# each start from what its control server sends, derpmap.cached.json,
# dns-cache and each profile's netmap-cache, and the time of the directory
# that holds one; its state file, the profiles' other data and every other
# name it compares. Then it checks the installed system against
# nix/memory/default.nix, from which it reads each expected value: swap on
# the partition labelled as the module names it, at its priority and
# encrypted, with AES-NI where the processor has it; zswap on with the
# module's compressor and pool; the module's vm settings; the oom_score_adj of
# journald, rdpd and tailscaled, as the module sets it, and of sshd's
# listener, -1000; tailscaled up, Running and active, and its node key kept,
# by its state file's sum against the list's; rdpd listening on TCP port RDP,
# 3389 unless given; the remote desktop's launcher giving its programs the
# XDG_CONFIG_HOME it gave them before, where their settings and sign-ins
# are; /data mounted read-write with no error in its superblock by dumpe2fs;
# and each of the owner's programs that the list had still there: an entry
# of the menu that was shown with its command found is shown, by its ID or
# its name, with its command found, or the entry that the file `replaced`
# beside this script names in its place is; a package of the profile is in
# it, by its name and version or its name alone; a command found is found,
# or the one that `replaced` names in its place. A program that was missing
# before is not one that the install lost, and a path that changed but still
# names an executable is a difference, not a failure. Each check is a line,
# PASS or FAIL with its figure; no line prints a sum. DIR keeps the lists,
# the facts read, the differences and the report.
#
# KEY is the key root takes on HOST, tools/flow/machine_key.sh's unless
# given, PORT its SSH port, 22 unless given. A fresh install may give the
# machine new host keys, so each command keeps HOST's key in a file of its
# own in DIR. The exit status is 0 when the list was written or every check
# held, 1 when not, 2 for a usage error.

set -u
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
MEM=$T/nix/memory/default.nix
SSH=ssh
[ -x /usr/bin/ssh ] && SSH=/usr/bin/ssh # Apple's ssh is spared Local Network privacy

usage()
{
    sed -n '/^#   sh installcheck.sh before/,/^#$/p' "$0" | sed '/^#$/d; s/^#   //' >&2
    exit 2
}
say() { echo "installcheck: $*"; }
fail()
{
    echo "installcheck: $*" >&2
    exit 1
}

[ $# -ge 1 ] || usage
cmd=$1
shift
case $cmd in before | after) ;; *) usage ;; esac
owner=1000 port=22 key='' rdp=3389 programs=$D/programs replaced=$D/replaced
while getopts u:p:k:r:c: o; do
    case $o in
        u) owner=$OPTARG ;;
        p) port=$OPTARG ;;
        k) key=$OPTARG ;;
        r) rdp=$OPTARG ;;
        c) programs=$OPTARG ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 2 ] || usage
DIR=$1 HOST=$2
case $port$rdp in *[!0-9]*) usage ;; esac
case $owner in *[!A-Za-z0-9._-]* | '') usage ;; esac
[ -r "$programs" ] || fail "cannot read $programs"
# The commands of PROGRAMS, the first word of each line that is not a
# comment, go to the machine on its command line.
commands=$(awk '!/^#/ && NF { print $1 }' "$programs" | tr '\n' ' ')
case $commands in *[!A-Za-z0-9._+\ -]*) fail "$programs: a command with a character other than a letter, a digit, ., _, + or -" ;; esac
[ -n "$key" ] || key=$(sh "$T/tools/flow/machine_key.sh") || exit 1

# The lists name the owner's files: never where git would take them. DIR
# need not exist yet, so its nearest directory that does is asked.
case $DIR in /*) ;; *) DIR=$PWD/$DIR ;; esac
p=$DIR
until [ -d "$p" ]; do p=$(dirname "$p"); done
DIR=$(cd "$p" && pwd -P)${DIR#"$p"}
top=$(git -C "$p" rev-parse --show-toplevel 2> /dev/null) &&
    ! git -C "$top" check-ignore -q "$DIR" &&
    fail "$DIR is in the work tree of $top, where git would take the lists; use build/ or a directory outside it"
umask 077
mkdir -p "$DIR" || exit 1

# t KNOWN-HOSTS ARGS...: run target.sh on HOST as root with ARGS.
t()
{
    kh=$1
    shift
    $SSH -i "$key" -p "$port" -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=8 -o LogLevel=ERROR \
        -o ControlMaster=no -o ControlPath=none -o StrictHostKeyChecking=accept-new \
        -o UserKnownHostsFile="$kh" "root@$HOST" "sh -s -- $*" < "$D/target.sh"
}

# summary LIST: a line for each area of LIST, with its names, files and bytes,
# one for the partitions, one for the remote desktop's settings, and one each
# for the owner's menu, profile and programs, which names the programs whose
# commands it did not find, by PROGRAMS.
summary()
{
    awk -v list="$1" '
    FILENAME != list {
        if (!/^#/ && NF) {
            cmd = $1
            sub(/^[^ ]* */, "")
            title[cmd] = $0
        }
        next
    }
    $1 == "entry" {
        split($0, F, "\t")
        if (F[3] == "shown") {
            shown++
            if (F[5] == "-")
                unfound++
        }
    }
    $1 == "menudir" { dirs++ }
    $1 == "profile" { split($0, F, "\t"); plink = F[2]; pgen = F[3]; pstate = F[4] }
    $1 == "package" { packages++ }
    $1 == "command" {
        split($0, F, "\t")
        commands++
        if (F[3] == "-")
            missing = missing ", " (F[2] in title ? title[F[2]] " (" F[2] ")" : F[2])
        else
            found++
    }
    $1 == "root" { root[$2] = substr($0, length($1 $2) + 3) }
    $1 == "missing" { miss[$2] = $3 }
    $1 == "odd" { odd[$2] = $3 }
    $1 == "stat" { n[$2]++; if (substr($3, 1, 1) == "-") { f[$2]++; b[$2] += $7 } }
    $1 == "data" { data = $2 }
    $1 == "part" { part = part ", p" $2 " " ($3 == "-" ? "missing" : $3 " at sector " $4 ", " $5 " sectors") }
    $1 == "remote" { launcher = $2; remote = substr($0, length($1 $2) + 3) }
    END {
        split("home tailscale rdp", areas, " ")
        for (i = 1; i <= 3; i++) {
            a = areas[i]
            if (a in miss) { printf "%s: missing: %s\n", a, miss[a]; continue }
            printf "%s: %d names, %d files, %.1f MiB, in %s%s\n", a, n[a], f[a], b[a] / 1048576, root[a],
                (a in odd) ? "; names with a newline left out: " odd[a] : ""
        }
        printf "partitions: /data on %s%s\n", data, part
        if (launcher == "-" || launcher == "")
            print "remote desktop settings: no launcher found"
        else
            printf "remote desktop settings: XDG_CONFIG_HOME %s, from %s\n", (remote == "-" ? "not set" : remote), launcher
        printf "menu: %d entries shown, from %d directories%s\n", shown, dirs,
            unfound ? ", " unfound " of them with a command that names nothing" : ""
        if (pstate == "none" || pstate == "")
            print "profile: none"
        else if (pstate == "nix-env" || pstate == "nix-profile")
            printf "profile: %d packages in %s, by %s\n", packages, pgen, pstate
        else
            printf "profile: %s, at %s, cannot be read: %s\n", plink, pgen,
                (pstate == "gone" ? "its generation is not in the store" : "it has no manifest")
        printf "programs: %d of %d commands found%s\n", found, commands,
            (missing != "" ? "; not found: " substr(missing, 3) : "")
    }' "$programs" "$1"
}

if [ "$cmd" = before ]; then
    [ ! -e "$DIR/before" ] || fail "$DIR/before exists: a list is taken once, before the install; remove it to take another"
    rm -f "$DIR/known_hosts.before"
    t "$DIR/known_hosts.before" list "$owner" "'$commands'" > "$DIR/before.new" ||
        fail "the machine did not answer or its list failed"
    mv "$DIR/before.new" "$DIR/before"
    summary "$DIR/before" | sed 's/^/installcheck: before: /'
    ! grep -q -e '^missing ' -e '^data -$' -e '^part [0-9]* - ' -e '^remote - ' "$DIR/before" || exit 1
    exit 0
fi

# ---------------------------------------------------------------- after ----

[ -f "$DIR/before" ] || fail "no $DIR/before: run before first, on the system the install replaces"
[ -f "$MEM" ] || fail "no $MEM"

# What nix/memory sets. Each value comes from the module, so that the check
# follows it; one that cannot be read stops the check.
label=$(sed -n 's|^ *device = "/dev/disk/by-label/\([^"]*\)";.*|\1|p' "$MEM" | head -n 1)
prio=$(sed -n 's/^ *priority = \(-*[0-9][0-9]*\);.*/\1/p' "$MEM" | head -n 1)
zon=$(awk '/boot\.zswap = \{/ { z = 1 } z && /enable = / { sub(/.*enable = /, ""); sub(/;.*/, ""); print; exit }' "$MEM")
zcomp=$(sed -n 's/^ *compressor = "\([^"]*\)";.*/\1/p' "$MEM" | head -n 1)
zpool=$(sed -n 's/^ *maxPoolPercent = \([0-9][0-9]*\);.*/\1/p' "$MEM" | head -n 1)
sysctls=$(sed -n 's/^ *"\(vm\.[a-z_-]*\)" = \(-*[0-9][0-9]*\);.*/\1=\2/p' "$MEM" | tr '\n' ' ')
never=$(sed -n 's/^ *never = \(-*[0-9][0-9]*\);.*/\1/p' "$MEM" | head -n 1)
spared=$(sed -n 's/^ *\([a-z-][a-z-]*\)[ .].*OOMScoreAdjust = never;.*/\1/p' "$MEM" | tr '\n' ' ')
for v in label prio zon zcomp zpool sysctls never spared; do
    eval "[ -n \"\${$v}\" ]" || fail "cannot read $v from $MEM"
done
# sshd sets -1000 on its listener itself, as the module's comment says, and
# its unit sets none.
units="$spared sshd"
oom=''
for u in $spared; do oom="$oom $u=$never"; done
oom="$oom sshd=-1000"
names=''
for s in $sysctls; do names="$names ${s%%=*}"; done

rm -f "$DIR/known_hosts.after"
t "$DIR/known_hosts.after" list "$owner" "'$commands'" > "$DIR/after.new" ||
    fail "the machine did not answer or its list failed"
mv "$DIR/after.new" "$DIR/after"
t "$DIR/known_hosts.after" facts "$label" "$rdp" "'$names'" "'$units'" > "$DIR/facts.new" ||
    fail "the machine did not answer or its facts failed"
mv "$DIR/facts.new" "$DIR/facts"

awk -v bfile="$DIR/before" -v afile="$DIR/after" -v dfile="$DIR/differences.new" -v pfile="$programs" \
    -v rfile="$replaced" \
    -v label="$label" -v prio="$prio" -v zon="$zon" -v zcomp="$zcomp" -v zpool="$zpool" \
    -v sysctls="$sysctls" -v oom="$oom" -v rdp="$rdp" '
# rest(S, N): S without its first N words, each ended by one space.
function rest(s, n,   i, p) {
    for (i = 0; i < n; i++) {
        p = index(s, " ")
        if (p == 0)
            return ""
        s = substr(s, p + 1)
    }
    return s
}
# rel(N): the name N that find printed, without its leading ./
function rel(n) {
    return n == "." ? "." : substr(n, 3)
}
# unesc(S): a name as GNU sha256sum escapes it, with \\ and \n and \r.
function unesc(s,   o, c, i) {
    o = ""
    for (i = 1; i <= length(s); i++) {
        c = substr(s, i, 1)
        if (c == "\\" && i < length(s)) {
            c = substr(s, ++i, 1)
            if (c == "n")
                c = "\n"
            else if (c == "r")
                c = "\r"
        }
        o = o c
    }
    return o
}
# cache(K): whether K is one of the caches that tailscaled makes again at
# each start from what its control server sends, which no install keeps.
function cache(k) {
    return k ~ /^tailscale\/(derpmap\.cached\.json|dns-cache(\/.*)?|profile-data\/[^\/]*\/netmap-cache(\/.*)?)$/
}
# parent(K): the key of the directory that holds K.
function parent(k,   p) {
    p = k
    sub(/\/[^\/]*$/, "", p)
    return p ~ /\// ? p : p "/."
}
function line(what, ok, figure) {
    print "installcheck: " what ": " (ok ? "PASS" : "FAIL") ": " figure
    if (!ok)
        failed++
}
function differ(area, k, what) {
    nd[area]++
    kinds[area, what]++
    print area ": " what ": " k > dfile
}
# pname(N): the name of the package N, its name and version, without the
# version, which begins at the first dash before a character other than a
# letter, as Nix splits them.
function pname(n) {
    return match(n, /-[^A-Za-z]/) ? substr(n, 1, RSTART - 1) : n
}
# sorted(A, N, SEP): the strings A[1] to A[N], in order, joined by SEP.
function sorted(a, n, sep,   i, j, x, s) {
    for (i = 2; i <= n; i++) {
        x = a[i]
        for (j = i - 1; j >= 1 && a[j] > x; j--)
            a[j + 1] = a[j]
        a[j + 1] = x
    }
    s = ""
    for (i = 1; i <= n; i++)
        s = s (i > 1 ? sep : "") a[i]
    return s
}
FNR == 1 { side = FILENAME == pfile ? "p" : FILENAME == bfile ? "b" : FILENAME == afile ? "a" : "f" }
side == "p" {
    if (!/^#/ && NF)
        title[$1] = rest($0, 1)
    next
}
side == "f" && $1 == "fact" {
    if ($2 == "label") flabel = $3
    else if ($2 == "swaps") { swaps[$3] = $4 " " $5 " " $6 }
    else if ($2 == "swapon") { swapon[$3] = rest($0, 4); onprio[$3] = $4 }
    else if ($2 == "swapkey") swapkey = 1
    else if ($2 == "crypt") crypt = rest($0, 2)
    else if ($2 == "cpuaes") cpuaes = $3
    else if ($2 == "cmdline") words = words " " $3
    else if ($2 == "zswap") zswap[$3] = $4
    else if ($2 == "sysctl") sysctl[$3] = $4
    else if ($2 == "oom") { oompid[$3] = $4; oomadj[$3] = $5 }
    else if ($2 == "tailscale") { tstate = $3; tactive = $4 }
    else if ($2 == "rdp") { rport = $3; rinode = $4; rwhose = $5; rpid = $6 }
    else if ($2 == "datamount") { ddev = $3; dopts = $4 }
    else if ($2 == "datastate") dstate = rest($0, 2)
    else if ($2 == "dataerrors") derrors = $3
    else if ($2 == "dataerror") derror = rest($0, 2)
    next
}
side == "f" { next }
$1 == "root" { root[side, $2] = rest($0, 2) }
$1 == "missing" { miss[side, $2] = rest($0, 2) }
$1 == "odd" { odd[side, $2] = $3 }
$1 == "stat" {
    k = $2 "/" rel(rest($0, 8))
    kind = substr($3, 1, 1)
    if (kind == "-")
        kind = "f"
    meta[side, k] = kind " " $4 " " $5 " " $6 " " (kind == "d" ? "-" : $7) " " $8
    seen[k] = $2
    if (cache(k))
        holds[parent(k)] = 1
    else if (side == "b") {
        nb[$2]++
        if (kind == "f") { files[$2]++; bytes[$2] += $7 }
    }
}
$1 == "sum" {
    s = rest($0, 2)
    esc = substr(s, 1, 1) == "\\"
    if (esc)
        s = substr(s, 2)
    n = substr(s, 67)
    sum[side, $2 "/" rel(esc ? unesc(n) : n)] = substr(s, 1, 64)
}
$1 == "link" { sum[side, $2 "/" rel(rest($0, 3))] = $3 }
$1 == "data" { data[side] = $2 }
$1 == "part" { part[side, $2] = $3 " " $4 " " $5 }
$1 == "remote" { launcher[side] = $2; remote[side] = rest($0, 2) }
$1 == "path" { apps[side] = 1 }
$1 == "entry" {
    split($0, F, "\t")
    est[side, F[2]] = F[3]
    ecmd[side, F[2]] = F[4]
    efound[side, F[2]] = F[5]
    ename[side, F[2]] = F[7]
    if (side == "b")
        entries[F[2]] = 1
    else if (F[3] == "shown" && F[5] != "-")
        byname[F[7]] = F[2]
}
$1 == "profile" {
    split($0, F, "\t")
    plink[side] = F[2]
    pgen[side] = F[3]
    pstate[side] = F[4]
}
$1 == "package" {
    split($0, F, "\t")
    pkg[side, F[2]] = 1
    if (side == "b")
        packages[F[2]] = 1
    else
        bypname[pname(F[2])] = F[2]
}
$1 == "command" {
    split($0, F, "\t")
    cfound[side, F[2]] = F[3]
    if (side == "b")
        commands[F[2]] = 1
}
END {
    # The lists, name by name.
    for (k in seen) {
        a = seen[k]
        if (cache(k)) {
            caches[a]++
            continue
        }
        inb = ("b", k) in meta
        ina = ("a", k) in meta
        if (!ina) {
            differ(a, k, "removed")
            continue
        }
        if (!inb) {
            differ(a, k, "added")
            continue
        }
        split(meta["b", k], B, " ")
        split(meta["a", k], A, " ")
        what = ""
        if (B[1] != A[1]) what = what ", kind " B[1] " to " A[1]
        if (B[2] != A[2]) what = what ", mode " B[2] " to " A[2]
        if (B[3] != A[3] || B[4] != A[4]) what = what ", owner " B[3] ":" B[4] " to " A[3] ":" A[4]
        if (B[5] != A[5]) what = what ", size " B[5] " to " A[5]
        # A directory that holds a cache takes the time of its last change.
        if (B[6] != A[6] && !(B[1] == "d" && A[1] == "d" && k in holds))
            what = what ", time " (A[6] - B[6] > 0 ? "+" : "") (A[6] - B[6]) " s"
        if (sum["b", k] != sum["a", k]) what = what ", contents"
        if (what != "") {
            nd[a]++
            kinds[a, "changed"]++
            print a ": changed: " k ": " substr(what, 3) > dfile
        }
    }
    split("home tailscale rdp", areas, " ")
    for (i = 1; i <= 3; i++) {
        a = areas[i]
        if (("a", a) in miss)
            line(a, 0, "missing now: " miss["a", a])
        else if (("b", a) in miss)
            line(a, 0, "missing before, " nd[a] + 0 " names now")
        else if (nd[a] > 0)
            line(a, 0, nd[a] " of " nb[a] " names differ: " kinds[a, "changed"] + 0 " changed, " \
                kinds[a, "removed"] + 0 " removed, " kinds[a, "added"] + 0 " added")
        else if (odd["b", a] != odd["a", a])
            line(a, 0, "names with a newline: " odd["b", a] + 0 " before, " odd["a", a] + 0 " now")
        else
            line(a, 1, nb[a] " names as before, " files[a] + 0 " files of " \
                sprintf("%.1f", bytes[a] / 1048576) " MiB, in " root["a", a] \
                (caches[a] ? ", " caches[a] " names of the caches of tailscaled left out" : ""))
    }

    # The partitions.
    fig = "/data on " data["a"]
    ok = data["a"] != "-" && data["a"] == data["b"]
    if (data["a"] != data["b"])
        fig = fig ", " data["b"] " before"
    for (n = 5; n <= 6; n++) {
        split(part["a", n], A, " ")
        split(part["b", n], B, " ")
        fig = fig "; p" n " " (A[1] == "-" ? "missing" : "at sector " A[2] ", " A[3] " sectors")
        if (part["a", n] != part["b", n] || A[1] == "-") {
            ok = 0
            fig = fig (B[1] == "-" ? ", missing before" : ", before at sector " B[2] ", " B[3] " sectors")
        }
    }
    line("partitions", ok, fig)

    # The node key, by the state file the list holds.
    k = "tailscale/tailscaled.state"
    if (!(("b", k) in meta))
        line("tailscale node key", 0, "no " k " before")
    else if (!(("a", k) in meta))
        line("tailscale node key", 0, "no " k " now")
    else
        line("tailscale node key", sum["b", k] == sum["a", k], "the state file\047s sum " \
            (sum["b", k] == sum["a", k] ? "as before" : "differs from the list\047s"))

    # Swap.
    if (flabel == "" || flabel ~ /^\/dev\/disk\/by-label\//) {
        line("swap", 0, "no partition labelled " label)
    } else if (!(flabel in swaps)) {
        line("swap", 0, flabel ", labelled " label ", is not on")
    } else {
        split(swaps[flabel], S, " ")
        line("swap", S[1] == "partition" && S[2] == prio, flabel ", labelled " label ", " S[1] \
            ", priority " S[2] (S[2] == prio ? "" : " where nix/memory sets " prio) ", " S[3] " KiB")
    }
    if (!(flabel in swapon)) {
        line("swap encryption", 0, "the kernel logged no swap: on: for " flabel \
            (words != "" ? "; the boot line has" words : ""))
    } else {
        enc = swapon[flabel] == "encrypted"
        ni = cpuaes != "yes" || index(crypt, "by AES-NI") > 0
        fig = swapon[flabel]
        if (crypt != "")
            fig = fig ", " crypt
        if (enc && !ni)
            fig = fig "; the processor has AES-NI"
        if (words != "")
            fig = fig "; the boot line has" words
        if (swapkey)
            fig = fig "; the key comes from boot timing"
        line("swap encryption", enc && ni, fig)
    }

    # zswap.
    want = zon == "true" ? "Y" : "N"
    ok = zswap["enabled"] == want && zswap["compressor"] == zcomp && zswap["max_pool_percent"] == zpool
    line("zswap", ok, "enabled " zswap["enabled"] ", " zswap["compressor"] ", " zswap["max_pool_percent"] \
        "% of memory" (ok ? "" : "; nix/memory sets " want ", " zcomp ", " zpool "%"))

    # The vm settings.
    n = split(sysctls, list, " ")
    for (i = 1; i <= n; i++) {
        split(list[i], kv, "=")
        line(kv[1], sysctl[kv[1]] == kv[2], sysctl[kv[1]] (sysctl[kv[1]] == kv[2] ? "" : ", where nix/memory sets " kv[2]))
    }

    # The services the OOM killer spares.
    n = split(oom, list, " ")
    for (i = 1; i <= n; i++) {
        split(list[i], kv, "=")
        u = kv[1]
        if (oompid[u] == "-" || oompid[u] == "")
            line("oom_score_adj of " u, 0, "no main process")
        else
            line("oom_score_adj of " u, oomadj[u] == kv[2], oomadj[u] " in pid " oompid[u] \
                (oomadj[u] == kv[2] ? "" : ", where it should be " kv[2]))
    }

    # Tailscale and the remote desktop.
    line("tailscaled", tstate == "Running" && tactive == "active", "backend " tstate ", unit " tactive)
    if (rinode == "-")
        line("remote desktop", 0, "nothing listens on TCP port " rdp)
    else if (rwhose != "rdpd")
        line("remote desktop", 0, "TCP port " rdp " listens, but not in rdpd" \
            (rpid == "-" ? ", which has no main process" : " (pid " rpid ")"))
    else
        line("remote desktop", 1, "rdpd, pid " rpid ", listens on TCP port " rdp)

    # Where the programs of the remote desktop keep their settings and sign-ins.
    if (launcher["a"] == "" || launcher["a"] == "-")
        line("remote desktop settings", 0, "no launcher of the remote desktop beside rdpd")
    else if (remote["a"] == "-")
        line("remote desktop settings", 0, launcher["a"] " sets no XDG_CONFIG_HOME")
    else if (launcher["b"] == "" || launcher["b"] == "-" || remote["b"] == "-")
        line("remote desktop settings", 0, "XDG_CONFIG_HOME " remote["a"] ", where the list before has none")
    else
        line("remote desktop settings", remote["a"] == remote["b"], "XDG_CONFIG_HOME " remote["a"] \
            (remote["a"] == remote["b"] ? ", as before" : ", before " remote["b"]))

    # /data. An ext2 volume mounted writable reads `not clean`, since the kernel
    # clears the valid bit while it writes, as Linux does; one left so by a
    # crash is checked at its mount and mounted read-only when the check stops.
    # One of ext3 or ext4 reads `clean`, since its journal has the mark. So
    # clean here is read-write with no error recorded.
    split(dopts, O, ",")
    ok = O[1] == "rw" && dstate != "-" && dstate != "" && dstate !~ /error/ && derrors + 0 == 0
    fig = ddev " " (O[1] == "" ? "not mounted" : O[1]) ", dumpe2fs: " (dstate == "" ? "nothing read" : dstate)
    if (dstate == "not clean")
        fig = fig ", as a volume mounted writable reads"
    if (derrors + 0 > 0)
        fig = fig ", " derrors " errors"
    else if (dstate != "" && dstate != "-")
        fig = fig ", no error recorded"
    if (derror != "")
        fig = fig ", the first in " derror
    line("/data", ok, fig)

    # The programs of the owner, each that the list before had and the machine
    # has no more. One missing before is not one the install lost.
    if (!apps["b"]) {
        fig = "the list before has no programs; take it with this version of the check"
        line("menu", 0, fig)
        line("profile", 0, fig)
        line("programs", 0, fig)
        exit 1
    }
    # The entries and commands that a release replaces on purpose: the old
    # one, the new one.
    while ((getline r < rfile) > 0)
        if (r !~ /^#/ && split(r, R, " ") == 2)
            instead[R[1]] = R[2]
    n = nl = nx = 0
    for (id in entries) {
        if (est["b", id] != "shown")
            continue
        if (efound["b", id] == "-") {
            broken[++nx] = ename["b", id]
            continue
        }
        n++
        why = ""
        if (!(("a", id) in est))
            why = "no entry"
        else if (est["a", id] == "hidden")
            why = "hidden"
        else if (est["a", id] == "nodisplay")
            why = "marked NoDisplay"
        else if (est["a", id] == "elsewhere")
            why = "not shown in Xfce"
        else if (est["a", id] == "tryexec")
            why = "its TryExec names nothing"
        else if (efound["a", id] == "-")
            why = "its command " ecmd["a", id] " names nothing"
        k = ename["b", id]
        r = (id in instead) ? instead[id] : ""
        if (why != "" && r != "" && est["a", r] == "shown" && efound["a", r] != "-")
            print "menu: changed: " id ": " k ", " why ", replaced by " r ", " ename["a", r] > dfile
        else if (why != "" && (k in byname))
            print "menu: changed: " id ": " k ", " why ", now the entry " byname[k] > dfile
        else if (why != "") {
            lost[++nl] = ename["b", id] " (" id "), " why
            print "menu: lost: " id ": " ename["b", id] ", " why > dfile
        } else if (efound["a", id] != efound["b", id] || ename["a", id] != ename["b", id])
            print "menu: changed: " id ": " ename["b", id] \
                (ename["a", id] != ename["b", id] ? ", now named " ename["a", id] : "") \
                (efound["a", id] != efound["b", id] ? ", " efound["b", id] " to " efound["a", id] : "") > dfile
    }
    if (nl > 0)
        line("menu", 0, nl " of " n " entries lost: " sorted(lost, nl, "; "))
    else
        line("menu", 1, n " entries shown as before, each with its command" \
            (nx ? "; left out, since its command named nothing before: " sorted(broken, nx, ", ") : ""))

    n = nl = 0
    for (p in packages) {
        n++
        if (("a", p) in pkg)
            continue
        k = pname(p)
        if (k in bypname) {
            print "profile: changed: " p ": now " bypname[k] > dfile
            continue
        }
        lostp[++nl] = p
        print "profile: lost: " p > dfile
    }
    g = pgen["a"]
    sub(/.*\//, "", g)
    if (pstate["a"] == "gone")
        now = "; the profile\047s generation, " g ", leads to a store path that is not there"
    else if (pstate["a"] == "unknown")
        now = "; the profile\047s generation, " g ", has no manifest"
    else if (pstate["a"] == "none")
        now = "; the owner has no profile now"
    else
        now = ""
    if (nl > 0)
        line("profile", 0, nl " of " n " packages lost: " sorted(lostp, nl, ", ") now)
    else if (pstate["b"] == "none")
        line("profile", 1, "no profile before" (pstate["a"] == "none" ? " or now" : ""))
    else if (pstate["b"] != "nix-env" && pstate["b"] != "nix-profile")
        line("profile", 1, "the profile could not be read before, " (pstate["b"] == "gone" ? "its generation gone" : "with no manifest"))
    else
        line("profile", 1, n " packages as before, in " g)

    n = nl = nm = 0
    for (c in commands) {
        t = (c in title) ? title[c] " (" c ")" : c
        if (cfound["b", c] == "-") {
            missing[++nm] = t
            continue
        }
        n++
        r = (c in instead) ? instead[c] : ""
        if ((!(("a", c) in cfound) || cfound["a", c] == "-") &&
            r != "" && (("a", r) in cfound) && cfound["a", r] != "-")
            print "programs: changed: " c ": replaced by " r ", " cfound["a", r] > dfile
        else if (!(("a", c) in cfound) || cfound["a", c] == "-") {
            lostc[++nl] = t
            print "programs: lost: " c ": " ((c in title) ? title[c] : c) > dfile
        } else if (cfound["a", c] != cfound["b", c])
            print "programs: changed: " c ": " cfound["b", c] " to " cfound["a", c] > dfile
    }
    if (nl > 0)
        line("programs", 0, nl " of " n " commands not found now: " sorted(lostc, nl, ", "))
    else
        line("programs", 1, n " commands found as before" \
            (nm ? "; left out, not found before: " sorted(missing, nm, ", ") : ""))
    exit (failed > 0)
}' "$programs" "$DIR/before" "$DIR/after" "$DIR/facts" > "$DIR/report"
rc=$?
sort "$DIR/differences.new" > "$DIR/differences" 2> /dev/null
rm -f "$DIR/differences.new"
n=$(wc -l < "$DIR/differences" | tr -d ' ')
head -n 100 "$DIR/differences" | sed 's/^/installcheck: /'
[ "$n" -le 100 ] || say "and $((n - 100)) more differences in $DIR/differences"
cat "$DIR/report"
exit $rc

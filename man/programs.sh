#!/usr/bin/env sh
#
# programs.sh: write man/programs.md, the list of the programs on each system
# and of the vendored projects, to standard output.
#
# Usage: programs.sh [APPLETS]
#
# Every fact comes from a file the build reads: the programs from the image
# manifests and utils/programs.mk, the BusyBox applets from APPLETS, the
# applet table of the BusyBox build (build/vendor/busybox/applet_tables-main.h
# unless named), the pages from man/, the GNU ports and the packages of the
# agents and apps layers from their recipes, the Debian layers' and the
# installed NixOS system's commands from their command lists, which must name
# every launcher of nix/apps and a page for each of the system's commands, and
# the versions from the build scripts, the GNU layer's
# source lists and the GRUB and keymap manifests. The licenses and the
# purposes of the five GNU programs that are not ports, which no file states
# in a form a script can read, are the tables LICENSES and GNU_TOOLS below,
# taken from the projects' Readmes.
# `make programs-md` runs this script into man/programs.md, and `tests/run
# style` fails when the committed file differs from its output. The C locale
# makes the order of the rows the same on every host.
#

set -eu
LC_ALL=C
export LC_ALL

cd "$(dirname "$0")/.." || exit 1
APPLETS=${1:-build/vendor/busybox/applet_tables-main.h}
if [ ! -r "$APPLETS" ]; then
    echo "programs: $APPLETS: cannot read the applet table; build BusyBox first" >&2
    exit 1
fi

# Each vendored project as NAME|README|LICENSE, in the order the table has.
LICENSES='musl|vendor/musl/Readme.md|MIT
BusyBox|vendor/busybox/Readme.md|GPL 2 only
Dropbear|vendor/dropbear/Readme.md|MIT-style
sox_ng|vendor/sox_ng/Readme.md|GPL 2 only
libFLAC|vendor/sox_ng/Readme.md|BSD 3-clause
hostap|vendor/hostap/Readme.md|BSD 3-clause
iw|vendor/iw/Readme.md|ISC
OpenSSL|vendor/openssl/Readme.md|Apache 2.0
libnl|vendor/libnl/Readme.md|LGPL 2.1
kbd|vendor/kbd/Readme.md|GPL-2.0-or-later
TinyCC|vendor/tcc/Readme.md|LGPL 2.1
pdpmake|vendor/pdpmake/Readme.md|public domain
e2fsprogs|vendor/e2fsprogs/Readme.md|GPL 2; its libraries LGPL 2, BSD-style and MIT-style
GRUB|vendor/grub/Readme.md|GPL 3 or later
Tailscale|vendor/tailscale/Readme.md|BSD 3-clause; its Go modules each their own
runc|vendor/runc/Readme.md|Apache 2.0; linked with libseccomp, LGPL 2.1, and libpathrs, MPL 2.0 or LGPL 3.0
FreeRDP|vendor/freerdp/Readme.md|Apache 2.0
OpenH264|vendor/freerdp/Readme.md|BSD 2-clause
libtsm|vendor/libtsm/Readme.md|MIT, with a key encoder from foot under its MIT notice
wcwidth|vendor/libtsm/Readme.md|MIT, with parts under Markus Kuhn'"'"'s permissive notice
xkeyboard-config|vendor/keymaps/Readme.md|MIT
doomgeneric|ports/doom/Readme.md|GPL 2 or later, with Nuked OPL3 under LGPL 2.1 or later
GNU ports|vendor/gnu/Readme.md|each port its own, which its tarball has
binutils, GCC, GDB|vendor/gnu/native/Readme.md|GPL 3 or later
SpiderMonkey|vendor/gnu/spidermonkey/Readme.md|MPL 2.0
chromium-headless-shell|vendor/gnu/chromium/Readme.md|BSD 3-clause
termbox2|krffs/Readme.md|MIT
Unifont|vendor/unifont/Readme.md|SIL OFL 1.1, or GPL 2 or later with the font embedding exception
Multiboot header|rach2/vendor/multiboot.h|MIT-style'

# The GNU programs besides the ports, as NAME|README|PURPOSE.
GNU_TOOLS='binutils|vendor/gnu/native/Readme.md|the assembler, the linker and the object file tools, run on Rach2
GCC|vendor/gnu/native/Readme.md|the C and C++ compiler, run on Rach2
GDB|vendor/gnu/native/Readme.md|the debugger, with gdbserver
SpiderMonkey|vendor/gnu/spidermonkey/Readme.md|js, the shell of Firefox'"'"'s JavaScript engine, with its JIT
chromium-headless-shell|vendor/gnu/chromium/Readme.md|Debian'"'"'s Chromium without a display, with D-Bus'"'"'s system bus'

# The functions every section shares: the pages and the projects.
# shellcheck disable=SC2016 # the dollars are awk's and the backticks Markdown's
LIB='
function loadpages(   n, a, i, line, f) {
    n = split(PAGES, a, " ")
    for (i = 1; i <= n; i++) {
        havepage[a[i]] = 1
    }
    while ((getline line < "man/aliases") > 0) {
        if (line ~ /^#/ || split(line, f, " ") != 3) {
            continue
        }
        alias[f[1], f[2]] = f[3]
    }
    close("man/aliases")
}
# The page a program or applet name reaches in section 1 or 8, as a link.
function page(name,   s, p) {
    for (s = 1; s <= 8; s += 7) {
        p = "man" s "/" name "." s
        if (p in havepage) {
            return "[" name "(" s ")](" p ")"
        }
        if ((name, s) in alias) {
            p = alias[name, s]
            return "[" p "(" s ")](man" s "/" p "." s ")"
        }
    }
    return "none"
}
# Print the command rows from the lists, once per path, with their local pages.
function commands(paths,   n, files, i, path, line, f, seen) {
    n = split(paths, files, " ")
    for (i = 1; i <= n; i++) {
        path = files[i]
        while ((getline line < path) > 0) {
            if (line ~ /^[ \t]*#/ || split(line, f, " ") == 0 || (f[3] in seen)) continue
            seen[f[3]] = 1
            printf "| `%s` | `%s` | `%s` | %s |\n", f[1], f[2], f[3], page(f[1])
        }
        close(path)
    }
}
function base(path,   b) {
    b = path
    sub(/.*\//, "", b)
    return b
}
function project(host) {
    if (host ~ /^build\/vendor\/busybox\//) return "BusyBox"
    if (host ~ /^build\/vendor\/kbd\//) return "kbd"
    if (host ~ /^build\/vendor\/dropbear\//) return "Dropbear"
    if (host == "build/vendor/sox_ng/sh") return "BusyBox"
    if (host ~ /^build\/vendor\/sox_ng\//) return "sox_ng"
    if (host ~ /^build\/vendor\/hostap\//) return "hostap"
    if (host ~ /^build\/vendor\/iw\//) return "iw"
    if (host ~ /^build\/vendor\/tcc\//) return "TinyCC"
    if (host ~ /^build\/vendor\/pdpmake\//) return "pdpmake"
    if (host ~ /^build\/vendor\/e2fsprogs\//) return "e2fsprogs"
    if (host ~ /^build\/vendor\/tailscale\//) return "Tailscale"
    if (host ~ /^build\/ports\/doom\//) return "Doom"
    if (host ~ /^build\/vendor\/gnu\/setid\//) {
        if (base(host) in setid) {
            return "[" setid[base(host)] "](../vendor/gnu/ports/" setid[base(host)] ".sh)"
        }
        return "a GNU port"
    }
    return "in-house"
}
# The project, and the file the build makes when it has another name.
function source(name, host) {
    if (base(host) == name) {
        return project(host)
    }
    return project(host) " (`" base(host) "`)"
}
function utilities(   line, n, f, i, on) {
    while ((getline line < "utils/programs.mk") > 0) {
        if (line ~ /^UTILITIES[ \t]*=/) {
            on = 1
            sub(/^[^=]*=/, "", line)
        }
        if (!on) {
            continue
        }
        n = split(line, f, " ")
        for (i = 1; i <= n; i++) {
            if (f[i] != "\\") {
                util[++nutil] = f[i]
            }
        }
        if (line !~ /\\$/) {
            on = 0
        }
    }
    close("utils/programs.mk")
}
function stage(img, guest, host, opt,   name) {
    name = base(guest)
    if (!((img, name) in hostof)) {
        names[img, ++count[img]] = name
    }
    hostof[img, name] = host
    pathof[img, name] = guest
    optional[img, name] = opt
}
# The programs a manifest stages in /bin, /sbin, /usr/bin and /usr/sbin; an
# exec-dir of build/utils is the utilities programs.mk builds there.
function manifest(img, path,   line, f, i) {
    while ((getline line < path) > 0) {
        if (line ~ /^#/ || split(line, f, " ") < 4) {
            continue
        }
        if (f[1] == "exec-dir") {
            if (f[4] != "build/utils") {
                print "programs: " path ": an exec-dir of " f[4] > "/dev/stderr"
                exit 1
            }
            for (i = 1; i <= nutil; i++) {
                stage(img, f[3] "/" util[i], "build/utils/" util[i], 0)
            }
        } else if ((f[1] == "file" || f[1] == "optional-file") &&
                   f[3] ~ /^\/(usr\/)?s?bin\/[^\/]+$/) {
            stage(img, f[3], f[4], f[1] == "optional-file")
        }
    }
    close(path)
}
function sortnames(img, out,   n, i, j, t) {
    n = count[img]
    for (i = 1; i <= n; i++) {
        out[i] = names[img, i]
        for (j = i; j > 1 && out[j - 1] > out[j]; j--) {
            t = out[j]; out[j] = out[j - 1]; out[j - 1] = t
        }
    }
    return n
}
function words(list, n,   i, s) {
    s = list[1]
    for (i = 2; i <= n; i++) {
        s = s (i == n ? " and " : ", ") list[i]
    }
    return s
}
# The setid programs of the GNU ports, by the recipe that moves each there.
function setids(   cmd, path, line, f, n, i, port, w) {
    cmd = "ls vendor/gnu/ports/*.sh"
    while ((cmd | getline path) > 0) {
        port = base(path)
        sub(/\.sh$/, "", port)
        while ((getline line < path) > 0) {
            if (line ~ /^[ \t]*for p in /) {
                w = line
                sub(/^[ \t]*for p in /, "", w)
                sub(/;.*/, "", w)
                n = split(w, f, " ")
                for (i = 1; i <= n; i++) {
                    candidate[f[i]] = port
                }
            }
            if (line ~ /mv "\$DEST\/usr\/bin\/[a-z]/) {
                w = line
                sub(/.*mv "\$DEST\/usr\/bin\//, "", w)
                sub(/".*/, "", w)
                candidate[w] = port
            }
            if (line ~ /"\$OUT\/setid\/\$p"/) {
                for (w in candidate) {
                    if (candidate[w] == port) setid[w] = port
                }
            } else if (line ~ /"\$OUT\/setid\/[a-z]/) {
                w = line
                sub(/.*"\$OUT\/setid\//, "", w)
                sub(/".*/, "", w)
                setid[w] = port
            }
        }
        close(path)
    }
    close(cmd)
}
'

PAGES=$(cd man && echo man1/*.1 man8/*.8)

cat <<'EOF'
# The programs of Rach2

Rach2 has three systems. The musl system is the static programs this repository builds. BusyBox, Dropbear, sox_ng, wpa_supplicant, iw, TinyCC, pdpmake, e2fsprogs and the in-house tools other than `ish` are linked against the ported musl libc; `ish`, the in-house shell, and Doom link no C library and have their own startup code and library routines. `make` builds it on every supported host, and every image stages it or a part of it. The GNU system is a dynamically linked root of glibc and the programs ported to it, installed over the musl system in an ext2 image; it builds on an x86-64 Linux host only. The installed NixOS system is NixOS without its Linux kernel, which an installed x86-64 machine boots from the data partition, with the GNU root as its fallback.

`man/programs.sh` writes this file from the image manifests, the recipes and the build scripts, and `tests/run style` fails when the two differ. `make programs-md` writes it again.

EOF

awk -v PAGES="$PAGES" "$LIB"'
BEGIN {
    loadpages()
    utilities()
    manifest("real", "krffs/manifests/os-real.manifest")
    manifest("simple", "krffs/manifests/os-simple.manifest")
    manifest("rec", "krffs/manifests/rach2-recovery.manifest")
    print "## The musl system"
    print ""
    print "### Programs"
    print ""
    print "The programs of os-real, as [its manifest](../krffs/manifests/os-real.manifest) stages them, with the page of each and the project it comes from. A program built under another name has that name beside its project. The os-simple and recovery columns say yes where [os-simple](../krffs/manifests/os-simple.manifest) or [the recovery image](../krffs/manifests/rach2-recovery.manifest) stages the same program, give the project where it stages another program under the name, and are empty where it stages none."
    print ""
    print "| Program | Page | Project | os-simple | Recovery |"
    print "| --- | --- | --- | --- | --- |"
    n = sortnames("real", r)
    nopt = 0
    for (i = 1; i <= n; i++) {
        name = r[i]
        printf "| `%s` | %s | %s | %s | %s |\n", name, page(name),
            source(name, hostof["real", name]), other("simple", name), other("rec", name)
        if (optional["real", name]) opt[++nopt] = "`" name "`"
    }
    print ""
    if (nopt > 0) {
        print "os-real stages " words(opt, nopt) " only when the build has made " (nopt == 1 ? "it" : "them") "."
        print ""
    }
    print "### Programs os-real does not have"
    print ""
    print "The programs os-simple or the recovery image stages that os-real does not, with the project each comes from."
    print ""
    print "| Program | Page | os-simple | Recovery |"
    print "| --- | --- | --- | --- |"
    for (img = 1; img <= 2; img++) {
        key = img == 1 ? "simple" : "rec"
        for (i = 1; i <= count[key]; i++) {
            name = names[key, i]
            if (!(("real", name) in hostof)) extra[name] = 1
        }
    }
    m = 0
    for (name in extra) {
        e[++m] = name
        for (j = m; j > 1 && e[j - 1] > e[j]; j--) {
            t = e[j]; e[j] = e[j - 1]; e[j - 1] = t
        }
    }
    for (i = 1; i <= m; i++) {
        printf "| `%s` | %s | %s | %s |\n", e[i], page(e[i]), cell("simple", e[i]), cell("rec", e[i])
    }
    print ""
}
function other(img, name) {
    if (!((img, name) in hostof)) return ""
    if (hostof[img, name] == hostof["real", name]) return "yes"
    return source(name, hostof[img, name])
}
function cell(img, name) {
    if (!((img, name) in hostof)) return ""
    return source(name, hostof[img, name])
}'

awk -v PAGES="$PAGES" -v APPLETS="$APPLETS" "$LIB"'
BEGIN {
    loadpages()
    utilities()
    manifest("real", "krffs/manifests/os-real.manifest")
    manifest("simple", "krffs/manifests/os-simple.manifest")
    manifest("rec", "krffs/manifests/rach2-recovery.manifest")
    manifest("gnu", "krffs/manifests/os-real-gnu.manifest")
    while ((getline line < APPLETS) > 0) {
        while (match(line, /"[^"]*"/)) {
            name = substr(line, RSTART + 1, RLENGTH - 2)
            line = substr(line, RSTART + RLENGTH)
            if (name != "" && name !~ /[^a-z0-9_.\[-]/) {
                p = page(name)
                if (!(p in members)) order[++npages] = p
                members[p] = (p in members) ? members[p] ", `" name "`" : "`" name "`"
                napplets++
            }
        }
    }
    close(APPLETS)
    nimg = 0
    if (has("real")) img[++nimg] = "os-real"
    if (has("simple")) img[++nimg] = "os-simple"
    if (has("rec")) img[++nimg] = "the recovery image"
    if (has("gnu")) img[++nimg] = "the GNU root"
    print "### BusyBox applets"
    print ""
    print "The `/bin/busybox` of " words(img, nimg) " has " napplets " applets. Its ash finds an applet before it searches `PATH`, so a KRFFS image, which has no symbolic links, needs no file for each applet ([BusyBox](../vendor/busybox/Readme.md)); on the GNU root, where `/bin/sh` is bash, each applet that no port provides is a link to `/bin/busybox`. Each row is a page and the applets it covers."
    print ""
    print "| Page | Applets |"
    print "| --- | --- |"
    for (i = 1; i <= npages; i++) {
        for (j = i; j > 1 && order[j - 1] > order[j]; j--) {
            t = order[j]; order[j] = order[j - 1]; order[j - 1] = t
        }
    }
    for (i = 1; i <= npages; i++) {
        printf "| %s | %s |\n", order[i], members[order[i]]
    }
    print ""
}
function has(key,   i) {
    for (i = 1; i <= count[key]; i++) {
        if (hostof[key, names[key, i]] == "build/vendor/busybox/busybox") return 1
    }
    return 0
}'

TOOLS="$GNU_TOOLS" awk -v PAGES="$PAGES" "$LIB"'
BEGIN {
    loadpages()
    setids()
    utilities()
    manifest("real", "krffs/manifests/os-real.manifest")
    manifest("gnu", "krffs/manifests/os-real-gnu.manifest")
    while ((getline line < "vendor/gnu/sources.txt") > 0) {
        split(line, f, " ")
        if (line !~ /^#/) version[f[1]] = f[2]
    }
    close("vendor/gnu/sources.txt")
    while ((getline line < "vendor/gnu/sources-extra.txt") > 0) {
        split(line, f, " ")
        if (line !~ /^#/) version[f[1]] = f[2]
    }
    close("vendor/gnu/sources-extra.txt")
    while ((getline line < "vendor/gnu/debian/fetch_debs.sh") > 0) {
        if (line ~ /^SNAPSHOT=/) {
            sub(/^SNAPSHOT=/, "", line)
            snapshot = line
        }
        if (line ~ /^SUITES="/) {
            split(substr(line, 9), f, ":")
            suite = f[2]
        }
    }
    close("vendor/gnu/debian/fetch_debs.sh")
    version["SpiderMonkey"] = version["firefox"]
    version["chromium-headless-shell"] = "Debian " suite " at " snapshot
    version["GCC"] = version["gcc"]
    version["GDB"] = version["gdb"]

    print "## The GNU system"
    print ""
    print "The [GNU layer](../vendor/gnu/Readme.md) builds a cross toolchain with glibc, the ports below, binutils, GCC and GDB to run on Rach2, the SpiderMonkey shell, and Debian'"'"'s desktop packages, and installs them over the musl system in the os-real-gnu root, an ext2 image. The path finds a port'"'"'s program before a program of the musl system of the same name, and the ports'"'"' pages are on the machine but not in this repository; [the layer'"'"'s Readme](../vendor/gnu/Readme.md#on-the-machine) has the details."
    print ""
    print "### The root over os-real"
    print ""
    print "Besides the ports, [the root'"'"'s manifest](../krffs/manifests/os-real-gnu.manifest) stages these programs that os-real does not."
    print ""
    print "| Program | Path | Page | Project |"
    print "| --- | --- | --- | --- |"
    n = sortnames("gnu", g)
    for (i = 1; i <= n; i++) {
        name = g[i]
        if (("real", name) in hostof) continue
        h = hostof["gnu", name]
        printf "| `%s` | `%s` | %s | %s |\n", name, pathof["gnu", name],
            h ~ /^build\/vendor\/gnu\// ? "on the machine" : page(name), source(name, h)
    }
    print ""
    nmiss = 0
    nsame = 0
    m = sortnames("real", r)
    for (i = 1; i <= m; i++) {
        name = r[i]
        if (!(("gnu", name) in hostof)) {
            miss[++nmiss] = "`" pathof["real", name] "`"
        } else if (hostof["gnu", name] != hostof["real", name]) {
            same[++nsame] = "`" pathof["gnu", name] "` is `" base(hostof["gnu", name]) "`, where os-real has `" base(hostof["real", name]) "`"
        }
    }
    if (nmiss > 0) {
        print "It does not stage " words(miss, nmiss) ", which os-real does" (nsame > 0 ? "; and " words(same, nsame) : "") "."
        print ""
    }

    print "### Desktop packages"
    print ""
    print "The pinned [Debian desktop layer](../vendor/gnu/debian/Readme.md) stages these commands on both architectures. Mesa also supplies architecture-qualified names beside its canonical commands. The original Debian pages are rendered on the machine; the project pages below retain their text or document the tool family."
    print ""
    print "| Program | Package | Path | Page |"
    print "| --- | --- | --- | --- |"
    commands("vendor/gnu/debian/commands")
    print ""
    print "### Desktop sessions"
    print ""
    print "The [desktops layer](../vendor/gnu/desktops/Readme.md) adds the commands below. The `desktopctl` program is part of the [session supervisor](../vendor/gnu/desktop/Readme.md)."
    print ""
    print "| Program | Package | Path | Page |"
    print "| --- | --- | --- | --- |"
    printf "| `desktopctl` | in-house | `/usr/bin/desktopctl` | %s |\n", page("desktopctl")
    commands("vendor/gnu/desktops/common.commands vendor/gnu/desktops/commands")
    print ""
    print "### Games packages"
    print ""
    print "The pinned [games layer](../vendor/gnu/games/Readme.md) stages these commands from its own Debian closure: innoextract on both architectures, and SuperTuxKart and 0 A.D. on x86-64 alone, where the i386 layer adds the i386 SuperTuxKart as `supertuxkart.i386-linux-gnu`. On x86-64 it also stages `/usr/bin/rach2-game` ([rach2-game(1)](man1/rach2-game.1)), which runs a Windows game through Proton with WoW64, WineD3D on OpenGL and fsync, directly or in the Steam Linux Runtime, and umu-launcher as `/usr/bin/umu-run` ([umu-run(1)](man1/umu-run.1)), with the runtime'"'"'s archive under `/opt/umu`."
    print ""
    print "| Program | Package | Path | Page |"
    print "| --- | --- | --- | --- |"
    commands("vendor/gnu/games/commands")
    print ""
    print "### Video packages"
    print ""
    print "The pinned [video layer](../vendor/gnu/debian/Readme.md#the-video-layer) stages these commands on both architectures, from its own Debian closure: libva, its DRM backend and Intel'"'"'s i965 VA driver, with vainfo."
    print ""
    print "| Program | Package | Path | Page |"
    print "| --- | --- | --- | --- |"
    commands("vendor/gnu/debian/va.commands")
    print ""
    print "### QEMU and the KVM tests"
    print ""
    print "The pinned [KVM layer](../vendor/gnu/kvm/Readme.md) stages these commands on x86-64, from its own Debian closure: Debian'"'"'s QEMU with its OpenGL modules, SeaBIOS, OVMF, iPXE'"'"'s network boot ROMs and virglrenderer'"'"'s test and render servers. Beside them, kvm-unit-tests is under `/opt/kvm-unit-tests` and Linux'"'"'s KVM selftests under `/opt/kvm-selftests`, built from the sources pinned in [kvm/sources.txt](../vendor/gnu/kvm/sources.txt)."
    print ""
    print "| Program | Package | Path | Page |"
    print "| --- | --- | --- | --- |"
    commands("vendor/gnu/kvm/commands")
    print ""
    print "GE-Proton is installed under `/opt/proton` on x86-64 ([proton(1)](man1/proton.1)); Khronos'"'"'s WebGL conformance sources are under `/usr/share/webgl`. Their exact pins are in [sources-extra.txt](../vendor/gnu/sources-extra.txt). IGT'"'"'s tests, built from Debian'"'"'s intel-gpu-tools source in the Debian builder guest, are under `/usr/libexec/igt-gpu-tools` on x86-64, with its runner `igt_runner` ([igt_runner(1)](man1/igt_runner.1)), `igt_resume` and `igt_results` ([igt_resume(1)](man1/igt_resume.1)) and `igt_comms_decoder` in `/usr/bin`; the source is pinned in [igt/sources.txt](../vendor/gnu/igt/sources.txt). VK-GL-CTS 1.4.1.1 and 1.4.7.1, built in the same guest, are under `/opt/vk-gl-cts-VERSION` on x86-64, with `deqp-vk` and `glcts` ([deqp-vk(1)](man1/deqp-vk.1)); their sources are pinned in [vk-gl-cts/sources.txt](../vendor/gnu/vk-gl-cts/sources.txt)."
    print ""
    print "### Compilers, debugger and browser"
    print ""
    print "| Program | Version | Purpose |"
    print "| --- | --- | --- |"
    nt = split(ENVIRON["TOOLS"], t, "\n")
    for (i = 1; i <= nt; i++) {
        split(t[i], f, "|")
        printf "| [%s](../%s) | %s | %s |\n", f[1], f[2], version[f[1]], f[3]
    }
    print ""
}'

awk '
FNR == 1 {
    if (port != "") row()
    port = FILENAME
    sub(/.*\//, "", port)
    sub(/\.sh$/, "", port)
    text = ""
    ver = ""
    head = 1
    next
}
head && /^#/ {
    line = $0
    sub(/^# ?/, "", line)
    text = text (text == "" ? "" : " ") line
    next
}
{ head = 0 }
/^VERSION=/ {
    ver = $0
    sub(/^VERSION=/, "", ver)
    gsub(/"/, "", ver)
}
END {
    row()
    print ""
}
function row(   i) {
    if (!printed) {
        print "### The ports"
        print ""
        print "Each port is a recipe of [`vendor/gnu/ports/`](../vendor/gnu/ports), with the version it builds and what it is: the first sentence of its comment, up to a semicolon."
        print ""
        print "| Port | Version | Purpose |"
        print "| --- | --- | --- |"
        printed = 1
    }
    i = index(text, ". ")
    if (i > 0) text = substr(text, 1, i)
    i = index(text, "; ")
    if (i > 0) text = substr(text, 1, i - 1) "."
    printf "| [%s](../vendor/gnu/ports/%s.sh) | %s | %s |\n", port, port, ver, text
}' vendor/gnu/ports/*.sh

# The packages and version pins of an optional layer.
# shellcheck disable=SC2016 # the dollars are awk's and the backticks Markdown's
recipes()
{
    layer=$1
    set -- vendor/gnu/"$layer"/packages/*.sh
    [ -f "$1" ] || return 0
    awk -v LAYER="$layer" -v PAGES="$PAGES" "$LIB"'
FNR == 1 {
    if (pkg != "") row()
    pkg = FILENAME
    sub(/.*\//, "", pkg)
    sub(/\.sh$/, "", pkg)
    text = ""
    ver = ""
    lic = ""
    head = 1
    next
}
head && /^#/ {
    line = $0
    sub(/^# ?/, "", line)
    text = text (text == "" ? "" : " ") line
    next
}
{ head = 0 }
/^VERSION=/ {
    ver = $0
    sub(/^VERSION=/, "", ver)
    gsub(/"/, "", ver)
}
/^LICENSE=/ {
    lic = $0
    sub(/^LICENSE=/, "", lic)
    gsub(/"/, "", lic)
}
END {
    row()
    print ""
    if (LAYER == "apps") {
        loadpages()
        print "The commands the selected apps and their Debian dependencies add to the desktops:"
        print ""
        print "| Program | Package | Path | Page |"
        print "| --- | --- | --- | --- |"
        commands("vendor/gnu/apps/commands")
        print ""
    }
}
function row(   i) {
    if (!printed) {
        print "### The " LAYER " layer"
        print ""
        if (LAYER == "apps") {
            print "The [apps layer](../vendor/gnu/apps/Readme.md) installs desktop applications in the x86-64 root when the build names them in `GNU_APPS`: a vendor'"'"'s own build, which its recipe fetches and stages, or Debian'"'"'s packages of a program, which its recipe names and the desktops closure installs. Each recipe gives the version and license."
        } else {
            print "The [agents layer](../vendor/gnu/agents/Readme.md) installs vendors'"'"' published builds in the x86-64 root when the build names them in `GNU_AGENTS`. Each package is a recipe of [`vendor/gnu/agents/packages/`](../vendor/gnu/agents/packages), with the version it pins, its vendor'"'"'s license and what it is: the first sentence of its comment, up to a semicolon."
        }
        print ""
        print "| Package | Version | License | Purpose |"
        print "| --- | --- | --- | --- |"
        printed = 1
    }
    i = index(text, ". ")
    if (i > 0) text = substr(text, 1, i)
    i = index(text, "; ")
    if (i > 0) text = substr(text, 1, i - 1) "."
    printf "| [%s](../vendor/gnu/%s/packages/%s.sh) | %s | %s | %s |\n", pkg, LAYER, pkg, ver, lic, text
}' "$@"
}

recipes agents
recipes apps

# The installed NixOS system: the commands its own modules add, and those of
# the modules of nix/apps, each with the page its module installs beside it.
# shellcheck disable=SC2016 # the dollars are awk's and the backticks Markdown's
awk -v PAGES="$PAGES" "$LIB"'
BEGIN {
    loadpages()
    need("nix/commands")
    need("nix/apps/commands")
    cmd = "ls nix/apps/*/*.nix"
    while ((cmd | getline path) > 0) {
        while ((getline line < path) > 0) {
            if (line ~ /^[ \t]*rach2\.apps\.[A-Za-z0-9_-]+ = /) {
                sub(/^[ \t]*rach2\.apps\./, "", line)
                sub(/ .*/, "", line)
                if (!((line) in listed)) {
                    print "programs: " path ": the launcher " line " is not in nix/apps/commands" > "/dev/stderr"
                    exit 1
                }
            }
        }
        close(path)
    }
    close(cmd)
    print "## The installed NixOS system"
    print ""
    print "The [installed system](../nix/Readme.md) is NixOS without its Linux kernel, from one pinned revision of nixpkgs, whose root image, store and homes are on the data partition. NixOS'"'"'s own programs come from nixpkgs with their pages, which are on the machine. Rach2'"'"'s modules add the commands below, each with its page from `man/`, which the module installs beside it."
    print ""
    print "### Every generation"
    print ""
    print "The modules that every generation imports add these commands, as [nix/commands](../nix/commands) lists them."
    print ""
    print "| Program | Module | Path | Page |"
    print "| --- | --- | --- | --- |"
    commands("nix/commands")
    print ""
    print "### Vendors'"'"' programs"
    print ""
    print "A configuration adds these commands by importing a module of [nix/apps/](../nix/apps), as [nix/apps/commands](../nix/apps/commands) lists them: each `rach2.apps` launcher, with its menu entry, and the commands a module adds beside one. The module `nix/apps/steam` enables nixpkgs'"'"' Steam, whose pages are on the machine, behind a check of where it downloads ([its Readme](../nix/apps/steam/Readme.md))."
    print ""
    print "| Program | Module | Path | Page |"
    print "| --- | --- | --- | --- |"
    commands("nix/apps/commands")
    print ""
}
# Read a command list, and refuse a command that has no page.
function need(path,   line, f) {
    while ((getline line < path) > 0) {
        if (line ~ /^[ \t]*#/ || split(line, f, " ") == 0) continue
        if (page(f[1]) == "none") {
            print "programs: " path ": " f[1] " has no page in man/" > "/dev/stderr"
            exit 1
        }
        listed[f[1]] = 1
    }
    close(path)
}'

LICENSES="$LICENSES" awk '
BEGIN {
    version["musl"] = var("vendor/musl/build_libc.sh", "MUSL_VERSION")
    version["BusyBox"] = var("vendor/busybox/build_busybox.sh", "VERSION")
    version["kbd"] = var("vendor/kbd/build_kbd.sh", "VERSION")
    version["Dropbear"] = var("vendor/dropbear/build_dropbear.sh", "VERSION")
    version["sox_ng"] = var("vendor/sox_ng/build_sox_ng.sh", "VERSION")
    version["libFLAC"] = var("vendor/sox_ng/build_sox_ng.sh", "FLAC_VERSION")
    version["hostap"] = var("vendor/hostap/build_hostap.sh", "VERSION")
    version["iw"] = var("vendor/iw/build_iw.sh", "VERSION")
    version["OpenSSL"] = var("vendor/openssl/build_openssl.sh", "VERSION")
    version["libnl"] = var("vendor/libnl/build_libnl.sh", "VERSION")
    version["TinyCC"] = var("vendor/tcc/build_tcc.sh", "VERSION")
    version["pdpmake"] = var("vendor/pdpmake/build_pdpmake.sh", "VERSION")
    version["e2fsprogs"] = var("vendor/e2fsprogs/build_e2fsprogs.sh", "VERSION")
    version["GRUB"] = grab("vendor/grub/manifest.txt", "^tool grub-mkimage \\(GRUB\\) ", "")
    version["Tailscale"] = var("vendor/tailscale/build_tailscale.sh", "VERSION")
    version["runc"] = var("vendor/runc/build_runc.sh", "VERSION")
    version["FreeRDP"] = var("vendor/freerdp/build_freerdp.sh", "FREERDP_VERSION")
    version["OpenH264"] = var("vendor/freerdp/build_freerdp.sh", "OPENH264_VERSION")
    version["libtsm"] = var("vendor/libtsm/build_libtsm.sh", "VERSION")
    version["wcwidth"] = "libtsm " version["libtsm"] "'"'"'s copy"
    version["xkeyboard-config"] = "Ubuntu " grab("vendor/keymaps/manifest.txt", "^package xkb-data ", " deb-sha256.*")
    version["doomgeneric"] = "commit " grab("ports/doom/Readme.md", ".* at commit `", "`.*")
    version["GNU ports"] = "[each its own](#the-ports)"
    version["binutils, GCC, GDB"] = grab("vendor/gnu/sources.txt", "^binutils ", " .*") ", " \
        grab("vendor/gnu/sources.txt", "^gcc ", " .*") ", " grab("vendor/gnu/sources.txt", "^gdb ", " .*")
    version["SpiderMonkey"] = grab("vendor/gnu/sources-extra.txt", "^firefox ", " .*")
    version["chromium-headless-shell"] = "Debian " grab("vendor/gnu/debian/fetch_debs.sh", "^SUITES=\"[a-z-]*:", ":.*") \
        " at " grab("vendor/gnu/debian/fetch_debs.sh", "^SNAPSHOT=", "")
    version["termbox2"] = grab("krffs/vendor/termbox2.h", "^#define TB_VERSION_STR \"", "\".*")
    version["Unifont"] = grab("mk/unifont.mk", "^UNIFONT_HEX *= *vendor/unifont/unifont_all-", "\\.hex\\.gz$")
    version["Multiboot header"] = "none given"
    print "## The vendored projects"
    print ""
    print "The third-party code of the repository, each with the version the build pins, its upstream license and the document that describes it. Rach2'"'"'s own code is under the GNU General Public License, version 2 only ([COPYING](../COPYING))."
    print ""
    print "| Project | Version | License | Readme |"
    print "| --- | --- | --- | --- |"
    n = split(ENVIRON["LICENSES"], row, "\n")
    for (i = 1; i <= n; i++) {
        split(row[i], f, "|")
        if (version[f[1]] == "" || version[f[1]] ~ /^(commit |Debian |Ubuntu )?$/) {
            print "programs: no version for " f[1] > "/dev/stderr"
            exit 1
        }
        printf "| %s | %s | %s | [%s](../%s) |\n", f[1], version[f[1]], f[3], f[2], f[2]
    }
}
# The value of NAME= in a script, without its quotes.
function var(path, name,   line) {
    while ((getline line < path) > 0) {
        if (index(line, name "=") == 1) {
            close(path)
            sub(/^[^=]*=/, "", line)
            gsub(/"/, "", line)
            return line
        }
    }
    close(path)
    return ""
}
# The first line of a file that matches HEAD, with HEAD and TAIL removed.
function grab(path, headre, tailre,   line) {
    while ((getline line < path) > 0) {
        if (line ~ headre) {
            close(path)
            sub(headre, "", line)
            if (tailre != "") sub(tailre, "", line)
            return line
        }
    }
    close(path)
    return ""
}'

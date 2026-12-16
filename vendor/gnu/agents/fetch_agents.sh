#!/usr/bin/env sh

#
# fetch_agents.sh: fetch the packages of the agents layer, or of another layer
# of vendors' builds such as the apps layer, check each against the digest its
# vendor publishes, and stage it as the x86-64 GNU root has it.
#
# Usage: fetch_agents.sh [-l LAYER] NAME...
#        fetch_agents.sh [-l LAYER] -f NAME FILE
#
# The second form fetches and checks the one download FILE of the package
# NAME, prints its path and stages nothing, for a host that needs the file
# without the stage, such as a test's check of the pinned program.
#
# LAYER is the directory of vendor/gnu that holds the layer's recipes,
# `agents` unless -l gives `apps`.
#
# A package is a recipe, LAYER/packages/NAME.sh, a shell fragment that sets
#
#   VERSION  the version the vendor published
#   LICENSE  the license the vendor gives it, as a short name
#   FILES    one line for each file the package downloads: the name it is
#            kept under, its URL, and its digest as the vendor publishes it,
#            `sha256:HEX` or `sha512:HEX`
#   NOTICES  the package's license and notice files, as paths in the stage
#
# and defines package_stage DIR, which lays the package out under DIR as the
# root has it and takes each download through `fetched NAME`. A recipe may
# also define package_verify, which checks the vendor's signatures on the
# downloads, and package_check DIR, which runs the staged program on the
# build host. Both may write in SCRATCH, an empty directory of the package's
# own that is removed when it is staged.
#
# A recipe of a program that Debian packages sets instead
#
#   DEBIAN   the Debian packages that are the program, which LAYER/NAME.list
#            must pin at VERSION, so that the recipe and the list name one
#            release
#
# and may leave FILES, NOTICES and package_stage out: the desktops closure
# installs the packages of the list, their copyright files with them, and the
# stage holds only what package_stage lays out, nothing when it is left out.
#
# A download is kept in vendor/gnu/downloads/LAYER/NAME/ once and checked
# against its digest each time `fetched` names it; a file with another digest
# is removed and refused. It is downloaded to FILE.PID.part and renamed, so
# that two processes that fetch it at once each rename a whole file. The stage
# is LAYER/NAME of the layer's build tree for x86-64 (vendor/gnu/arch.sh), made
# again from nothing, and fails when one of NOTICES is not in it.
#

set -e

DIR="$(cd "$(dirname "$0")" && pwd)"
GNU="$(cd "$DIR/.." && pwd)"
REPO="$(cd "$GNU/../.." && pwd)"
. "$GNU/arch.sh"
SHA="$REPO/build/tools/verify/sha256"

usage()
{
    echo "usage: fetch_agents.sh [-l LAYER] NAME..." >&2
    echo "       fetch_agents.sh [-l LAYER] -f NAME FILE" >&2
    exit 2
}

LAYER=agents
if [ "${1:-}" = -l ]; then
    [ $# -ge 2 ] || usage
    LAYER=$2
    shift 2
fi
case $LAYER in
    agents | apps) ;;
    *) echo "gnu: agents: no layer $LAYER of vendors' builds; the layers are agents and apps" >&2; exit 2 ;;
esac
if [ $# -eq 0 ] || { [ "$1" = -f ] && [ $# -ne 3 ]; }; then
    usage
fi
if [ "$1" != -f ] && [ "$RACH2_ARCH" != x86_64 ]; then
    echo "gnu: $LAYER: the packages are built for x86-64 only; run with RACH2_ARCH=x86_64" >&2
    exit 1
fi

# digest_of ALGORITHM FILE: print FILE's digest in hex, or fail when the
# digest program cannot be built or cannot read FILE.
digest_of()
{
    case $1 in
        sha256)
            make -s -C "$REPO" build/tools/verify/sha256 || return 1
            sum=$("$SHA" "$2") || return 1
            ;;
        sha512)
            if command -v sha512sum > /dev/null 2>&1; then
                sum=$(sha512sum "$2") || return 1
            else
                sum=$(shasum -a 512 "$2") || return 1
            fi
            ;;
        *)
            echo "gnu: $LAYER: $NAME: no digest $1; the recipe may give sha256 or sha512" >&2
            return 1
            ;;
    esac
    echo "${sum%% *}"
}

download()
{
    if command -v curl > /dev/null 2>&1; then
        curl -sSfL --retry 3 -o "$2" "$1"
    else
        wget -q -O "$2" "$1"
    fi
}

# fetched FILE: print the checked path of the download FILE of the recipe's
# FILES, downloading it when it is missing.
fetched()
{
    line=$(printf '%s\n' "$FILES" | awk -v f="$1" '$1 == f { print; exit }')
    if [ -z "$line" ]; then
        echo "gnu: $LAYER: $NAME: no $1 in the recipe's FILES" >&2
        return 1
    fi
    set -f
    # shellcheck disable=SC2086 # three words; set -f keeps a URL's ? as it is
    set -- $line
    set +f
    file="$DL/$1"
    algorithm=${3%%:*}
    want=${3#*:}
    mkdir -p "$DL"
    if [ ! -f "$file" ]; then
        echo "gnu: $LAYER: $NAME $VERSION: downloading $1" >&2
        download "$2" "$file.$$.part" || {
            rm -f "$file.$$.part"
            echo "gnu: $LAYER: $NAME: download failed: $2" >&2
            return 1
        }
        mv "$file.$$.part" "$file"
    fi
    if ! got=$(digest_of "$algorithm" "$file"); then
        echo "gnu: $LAYER: $NAME: unchecked: $1: the digest program failed" >&2
        return 1
    fi
    if [ "$got" != "$want" ]; then
        rm -f "$file"
        echo "gnu: $LAYER: $NAME: refused: $1: $algorithm $got, pinned $want" >&2
        return 1
    fi
    echo "$file"
}

# load NAME: read the recipe of the package NAME and set NAME and DL.
load()
{
    NAME=$1
    recipe="$GNU/$LAYER/packages/$NAME.sh"
    if [ ! -f "$recipe" ]; then
        echo "gnu: $LAYER: no package $NAME: there is no $recipe" >&2
        exit 1
    fi
    VERSION=
    # shellcheck disable=SC2034 # the check below reads it through eval
    LICENSE=
    FILES=
    NOTICES=
    DEBIAN=
    # shellcheck disable=SC1090 # the recipe is chosen at run time
    . "$recipe"
    required="VERSION LICENSE FILES NOTICES"
    [ -z "$DEBIAN" ] || required="VERSION LICENSE"
    for var in $required; do
        if eval "[ -z \"\$$var\" ]"; then
            echo "gnu: $LAYER: $NAME: the recipe sets no $var" >&2
            exit 1
        fi
    done
    DL="$GNU/downloads/$LAYER/$NAME"
}

# debian_pinned: check that the Debian list of the package pins each of
# DEBIAN at VERSION, as `PACKAGE=VERSION ARCH`.
debian_pinned()
{
    list="$GNU/$LAYER/$NAME.list"
    if [ ! -f "$list" ]; then
        echo "gnu: $LAYER: $NAME: the recipe names Debian's $DEBIAN, but there is no $list" >&2
        return 1
    fi
    for p in $DEBIAN; do
        if ! awk -v want="$p=$VERSION" '$1 == want { found = 1 } END { exit !found }' "$list"; then
            echo "gnu: $LAYER: $NAME: $list does not pin $p at $VERSION" >&2
            return 1
        fi
    done
}

# emulated_libraries: where the build host is not x86 and QEMU's user-mode
# emulator runs the staged programs, add GCC's runtime libraries to their
# search path. tooling_job.sh gives the emulator the toolchain's sysroot as
# QEMU_LD_PREFIX, which has the loader and glibc; libstdc++, libgcc_s and
# libatomic, which ninja and node need and an x86-64 host has in its own
# /usr/lib, are in cross/TARGET/lib beside it. The host's own programs pass
# over that directory's libraries, which are built for another machine.
emulated_libraries()
{
    [ -n "${QEMU_LD_PREFIX:-}" ] || return 0
    case "$(uname -m)" in
        x86_64 | i?86) return 0 ;;
    esac
    libs="${QEMU_LD_PREFIX%/*}/cross/$GNU_TARGET/lib"
    [ -d "$libs" ] || return 0
    LD_LIBRARY_PATH="$libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export LD_LIBRARY_PATH
}

# stage NAME: fetch, check and stage the package NAME, in a shell of its own
# so that one recipe's variables and functions do not reach the next.
stage()
(
    load "$1"
    for f in $(printf '%s\n' "$FILES" | awk 'NF { print $1 }'); do
        fetched "$f" > /dev/null
    done
    SCRATCH=
    trap '[ -z "$SCRATCH" ] || rm -rf "$SCRATCH"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    SCRATCH=$(mktemp -d "${TMPDIR:-/tmp}/rach2-$LAYER.XXXXXX")
    if command -v package_verify > /dev/null 2>&1; then
        package_verify
    fi
    if [ -n "$DEBIAN" ]; then
        debian_pinned
    fi

    STAGE="$GNU_OUT/$LAYER/$NAME"
    rm -rf "$STAGE"
    mkdir -p "$STAGE"
    if command -v package_stage > /dev/null 2>&1; then
        package_stage "$STAGE"
    elif [ -z "$DEBIAN" ]; then
        echo "gnu: $LAYER: $NAME: the recipe defines no package_stage" >&2
        exit 1
    fi
    for n in $NOTICES; do
        if [ ! -f "$STAGE/$n" ]; then
            echo "gnu: $LAYER: $NAME: the stage has no $n" >&2
            exit 1
        fi
    done
    if command -v package_check > /dev/null 2>&1; then
        emulated_libraries
        package_check "$STAGE"
    fi
    echo "gnu: $LAYER: $NAME $VERSION: $(cd "$STAGE" && find . ! -type d | wc -l | tr -d ' ') files staged"
)

if [ "$1" = -f ]; then
    load "$2"
    trap 'rm -f "$DL/$3.$$.part"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    trap 'exit 129' HUP
    fetched "$3"
    exit
fi
for name in "$@"; do
    stage "$name"
done

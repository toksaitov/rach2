#!/usr/bin/env sh
#
# gen_compile_commands.sh: generate compile_commands.json, the LSP compilation
# database clangd reads for per-file flags. Run it directly.
#
# GCC has no clang-style -MJ, so the databases are generated from the build's
# own commands: each unit is dry-run (`make -Bn`, or a build script's print
# mode), wrapped recipe lines are joined back into one command each, and every
# joined command whose first word is the unit's compiler becomes one entry per
# C source operand (directory + file + the complete command). There is one
# database per unit under build/compile_commands/: the four i686 kernel
# variants (rach2, rach2-recovery, rach2-metal, rach2-harness) and the x86-64
# kernel (rach2-x86_64), the guest programs (tests, tests-x86_64, nix-init,
# ish, utils, musl-programs, doom, native-collection), the host programs
# (krffs, tools, collection-tools, host-tests), and the GNU product
# controllers and routed host fixtures. The union is compile_commands.json at
# the root.
# tools/verify/dbcheck.sh requires every in-house C source to be in one of
# them. The vendored musl, busybox, dropbear and doomgeneric trees are
# excluded: their flags do not belong in a portable database.
#
# The finished database is validated before it is published: the generator
# emits a known JSON subset, so a raw control character or a malformed entry
# is decidable line by line and fails the run instead of leaving an invalid
# file that reports success. `--selftest` runs the join, selection, escaping,
# and validation stages on fixtures, including a wrapped Homebrew recipe whose
# continuation line, taken for a command through its libgcc path, would put a
# raw tab in the database.
#
# The output (compile_commands.json at the repo root) is git-ignored and
# regenerable; rerun this after adding/removing a source or changing flags.
#
# Usage: gen_compile_commands.sh [--selftest]
#
set -u
# The units are i686's but rach2-x86_64, tests-x86_64 and nix-init, which name
# their architecture; an architecture taken from the environment, or from the
# flags of a make run with ARCH=x86_64, which its makes inherit, would make
# every unit x86-64's.
unset ARCH RACH2_ARCH MAKEFLAGS MFLAGS

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$REPO/compile_commands.json"

# Escape one string for a JSON double-quoted value. The escapes cover
# everything a build command line can have: backslash, double quote, tab,
# carriage return and newline. The validator rejects anything else.
json_escape() {
    printf '%s' "$1" | LC_ALL=C awk '
        NR > 1 { printf "\\n" }
        {
            gsub(/\\/, "\\\\")
            gsub(/"/, "\\\"")
            gsub(/\t/, "\\t")
            gsub(/\r/, "\\r")
            printf "%s", $0
        }'
}

# Join backslash-continued recipe lines from `make -Bn` into one logical
# command per output line. A continuation's leading blanks collapse to one
# space, so the joined line is the command the shell would have run. Without
# this join a continuation fragment can be selected as if it were a complete
# command.
join_continuations() {
    LC_ALL=C awk '
        {
            line = $0
            while (line ~ /\\$/ && (getline nxt) > 0) {
                sub(/\\$/, "", line)
                sub(/^[[:space:]]*/, "", nxt)
                line = line " " nxt
            }
            print line
        }'
}

# Read joined commands from $1 and print one database entry per C source
# operand of each compile command, with $2 as the escaped directory and $3
# the compiler the unit uses: `cross` selects either architecture's elf GCC,
# i686's or x86-64's, `host` the host compiler, and `gnu` the GNU helper's
# compiler and freestanding fixtures. `collection` combines host and cross.
# Selection keys on the first word of the command: Homebrew installs libgcc
# under a path containing `i686-elf-gcc`, so matching the whole line would
# select linker lines and continuation fragments through that path.
emit_entries() {
    dump_file=$1
    dir_json=$2
    which=${3:-cross}
    while IFS= read -r line; do
        case $line in 'host prepare: '*) line=${line#'host prepare: '} ;; esac
        set -f
        # shellcheck disable=SC2086 # word-splitting the command is the point
        set -- $line
        set +f
        # The root recipes give muslgcc its scratch directory and select its
        # architecture with these assignments.
        case ${1-} in TMPDIR=*) shift ;; esac
        case ${1-} in RACH2_ARCH=i686|RACH2_ARCH=x86_64) shift ;; esac
        case ${1-} in
            *i686-elf-*gcc|*x86_64-elf-*gcc|vendor/musl/muslgcc) selected=cross ;;
            *x86_64-rach2-linux-gnu-gcc|*i686-linux-gnu-gcc) selected=gnu ;;
            cc|gcc|clang|*/cc|*/gcc|*/clang|"${CC:-cc}") selected=host ;;
            *) continue ;;
        esac
        case "$which:$selected" in
            cross:cross|host:host|gnu:gnu|gnu:cross|collection:host|collection:cross) ;;
            *) continue ;;
        esac
        cmd_json=$(json_escape "$line")
        for word do
            case "$word" in
                *.c)
                    file_json=$(json_escape "$word")
                    printf '{"directory": "%s", "file": "%s", "command": "%s"}\n' \
                        "$dir_json" "$file_json" "$cmd_json"
                    ;;
            esac
        done
    done <"$dump_file"
}

# Validate the finished database in $1. The generator writes one JSON array
# of one-line objects whose strings contain no raw control character and only
# the escapes json_escape produces, so validity is a line-by-line check.
# A failure here is a generator defect and the database is not published.
validate_db() {
    LC_ALL=C awk '
        BEGIN {
            s = "(\\\\[\\\\\"trn]|[^\"\\\\[:cntrl:]])*"
            entry = "^\\{\"directory\": \"" s "\", \"file\": \"" s \
                    "\", \"command\": \"" s "\"\\}"
        }
        { line[NR] = $0 }
        $0 ~ /[[:cntrl:]]/ {
            printf "compile_commands: raw control character on line %d\n", NR
            bad = 1
        }
        END {
            if (bad)
                exit 1
            if (NR < 2 || line[1] != "[" || line[NR] != "]") {
                print "compile_commands: not one JSON array"
                exit 1
            }
            for (i = 2; i < NR; i++) {
                want = entry ((i < NR - 1) ? ",$" : "$")
                if (line[i] !~ want) {
                    printf "compile_commands: malformed entry on line %d\n", i
                    exit 1
                }
            }
        }' "$1" >&2
}

# Wrap entry lines from $1 into one JSON array on stdout (comma after all but
# the last; [] if empty).
build_array() {
    echo '['
    awk 'NR > 1 { print prev "," } { prev = $0 } END { if (NR > 0) print prev }' "$1"
    echo ']'
}

# Run the join, selection, escaping and validation stages on fixtures, and
# exit 0 when every case passes and 1 otherwise. The cases:
#
#   1. A wrapped Homebrew recipe: the first command line ends in a backslash,
#      and its continuation begins with a tab and has the libgcc path under
#      .../i686-elf-gcc/.... Each C source gives one entry, and the
#      continuation is not taken for a command of its own.
#   2. The array built from those entries validates.
#   3. A raw tab inside a string value is rejected.
#   4. A malformed entry, a string split by an unescaped quote, is rejected.
#   5. json_escape escapes a tab, a double quote and a backslash, and nothing
#      else.
#   6. Collection recipes retain architecture assignments and sanitizer flags;
#      GNU compiler commands are selected without selecting linker operands.
selftest() {
    st_dir=
    trap 'rm -rf ${st_dir:+"$st_dir"}' EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    st_dir=$(mktemp -d "${TMPDIR:-/tmp}/rach2-compile-selftest.XXXXXX") || exit 1
    st_fail=0

    # Case 1: the wrapped Homebrew recipe.
    cat >"$st_dir/dump" <<'EOF'
mkdir -p ../build/tests/
/opt/homebrew/bin/i686-elf-gcc -m32 -static -o ../build/tests/dnstest \
	    crt1.o dnstest.c ../utils/resolv.c /opt/homebrew/Cellar/i686-elf-gcc/16.2.0/lib/gcc/i686-elf/16.2.0/libgcc.a -Wl,-z,noexecstack
/opt/homebrew/bin/i686-elf-gcc -m32 -o ../build/tests/auxvprobe auxvprobe.c
EOF
    join_continuations <"$st_dir/dump" >"$st_dir/joined"
    emit_entries "$st_dir/joined" "/fixture" >"$st_dir/entries"
    n=$(wc -l <"$st_dir/entries" | tr -d ' ')
    if [ "$n" != 3 ]; then
        echo "compile_commands: selftest: expected 3 entries, got $n" >&2
        st_fail=1
    fi
    for want in '"file": "dnstest.c"' '"file": "../utils/resolv.c"' \
                '"file": "auxvprobe.c"'; do
        grep -qF "$want" "$st_dir/entries" || {
            echo "compile_commands: selftest: missing entry $want" >&2
            st_fail=1
        }
    done
    if grep -v '"command": "/opt/homebrew/bin/i686-elf-gcc ' \
            "$st_dir/entries" | grep -q .; then
        echo "compile_commands: selftest: an entry's command does not start" \
             "with the compiler (continuation selected as a command?)" >&2
        st_fail=1
    fi
    if [ "$(grep -cF 'noexecstack' "$st_dir/entries")" != 2 ]; then
        echo "compile_commands: selftest: the joined command lost its tail" >&2
        st_fail=1
    fi

    # Case 2: the array built from those entries validates.
    build_array "$st_dir/entries" >"$st_dir/db"
    if ! validate_db "$st_dir/db" 2>>"$st_dir/log"; then
        echo "compile_commands: selftest: a good database failed validation" >&2
        st_fail=1
    fi

    # Case 3: a raw tab inside a string value is rejected.
    printf '[\n{"directory": "/a", "file": "b.c", "command": "x\ty"}\n]\n' \
        >"$st_dir/bad_tab"
    if validate_db "$st_dir/bad_tab" 2>/dev/null; then
        echo "compile_commands: selftest: a raw tab passed validation" >&2
        st_fail=1
    fi

    # Case 4: a malformed entry is rejected.
    cat >"$st_dir/bad_quote" <<'EOF'
[
{"directory": "/a", "file": "b.c", "command": "x"y"}
]
EOF
    if validate_db "$st_dir/bad_quote" 2>/dev/null; then
        echo "compile_commands: selftest: an unescaped quote passed validation" >&2
        st_fail=1
    fi

    # Case 5: json_escape maps the four characters and nothing else.
    got=$(json_escape "$(printf 'a\tb"c\\d')")
    if [ "$got" != 'a\tb\"c\\d' ]; then
        echo "compile_commands: selftest: json_escape produced '$got'" >&2
        st_fail=1
    fi

    # Case 6: actual collection command forms, not guessed source lists.
    cat >"$st_dir/collection" <<'EOF'
RACH2_ARCH=i686 vendor/musl/muslgcc -std=c99 fixture.c -o fixture
/build/cross/bin/x86_64-rach2-linux-gnu-gcc --sysroot=/build/root -fsanitize=address,undefined controller.c -o controller
host prepare: /usr/bin/cc -std=c99 -fsanitize=address,undefined native.c -o native
ld -o linked /lib/x86_64-rach2-linux-gnu-gcc/libgcc.a ignored.c
EOF
    emit_entries "$st_dir/collection" /fixture collection >"$st_dir/native_entries"
    emit_entries "$st_dir/collection" /fixture gnu >"$st_dir/gnu_entries"
    if [ "$(wc -l <"$st_dir/native_entries" | tr -d ' ')" != 2 ] ||
        [ "$(wc -l <"$st_dir/gnu_entries" | tr -d ' ')" != 2 ] ||
        ! grep -qF 'RACH2_ARCH=i686 vendor/musl/muslgcc ' "$st_dir/native_entries" ||
        ! grep -qF -- '-fsanitize=address,undefined controller.c' "$st_dir/gnu_entries" ||
        grep -qF 'ignored.c' "$st_dir/native_entries" "$st_dir/gnu_entries"; then
        echo 'compile_commands: selftest: collection compiler selection failed' >&2
        st_fail=1
    fi

    if [ "$st_fail" != 0 ]; then
        echo "compile_commands: selftest: FAIL" >&2
        exit 1
    fi
    echo "compile_commands: selftest: OK (6 cases)"
    exit 0
}

case "${1-}" in
    --selftest) selftest ;;
    '') ;;
    *)
        echo "usage: gen_compile_commands.sh [--selftest]" >&2
        exit 2
        ;;
esac

entries=
dump_raw=
dump=
out_tmp=
unit_tmp=
rawlist=
expected=
missing=
trap 'rm -f ${entries:+"$entries"} ${dump_raw:+"$dump_raw"} ${dump:+"$dump"} ${out_tmp:+"$out_tmp"} ${unit_tmp:+"$unit_tmp"} ${rawlist:+"$rawlist"} ${expected:+"$expected"} ${missing:+"$missing"}' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
entries=$(mktemp)
dump_raw=$(mktemp)
dump=$(mktemp)
out_tmp=$(mktemp)
unit_tmp=$(mktemp)
rawlist=$(mktemp)
expected=$(mktemp)
missing=$(mktemp)
DBDIR="$REPO/build/compile_commands"
mkdir -p "$DBDIR"

# One unit: its name, the directory its commands run in, the compiler kind,
# and the command that prints its build. The unit's database is validated
# before it is published, and its entries join the union. The script exits 1
# when the command fails, prints no compile command, or gives a database that
# does not validate.
unit() {
    name=$1; dir=$2; kind=$3; shift 3
    if ! ( cd "$dir" && "$@" ) >"$dump_raw" 2>/dev/null; then
        echo "compile_commands: $name: '$*' failed in $dir: cannot generate the database" >&2
        echo "       (is the i686-elf cross toolchain installed? try 'sh tools/setup/doctor.sh')" >&2
        exit 1
    fi
    join_continuations <"$dump_raw" >"$dump"
    : >"$unit_tmp"
    emit_entries "$dump" "$(json_escape "$dir")" "$kind" >"$unit_tmp"
    if [ ! -s "$unit_tmp" ]; then
        echo "compile_commands: $name: no compile command was found" >&2
        exit 1
    fi
    build_array "$unit_tmp" >"$DBDIR/$name.json.new"
    if ! validate_db "$DBDIR/$name.json.new"; then
        echo "compile_commands: $name: validation failed; the database was not published" >&2
        exit 1
    fi
    mv "$DBDIR/$name.json.new" "$DBDIR/$name.json"
    cat "$unit_tmp" >>"$entries"
}

# The tests, the utilities and krffs list files of the i686 musl as
# prerequisites: the installed library and start files, and the crypt source
# mkhash compiles. A tree that has built only x86-64 has none of them, and a
# dry run reads no file, so make takes each as an existing file it need not
# make (-o), and prints the commands of a tree that has them.
musl=../vendor/musl
MUSL_FILES="-o $musl/install/lib/crt1.o -o $musl/install/lib/crti.o -o $musl/install/lib/crtn.o"
MUSL_FILES="$MUSL_FILES -o $musl/install/lib/libc.a -o $musl/musl-1.2.5/src/crypt/crypt_sha512.c"

unit rach2 "$REPO/rach2" cross make -Bn
unit rach2-recovery "$REPO/rach2" cross make -Bn COMPONENT=rach2-recovery KEXTRA=-DRACH2_RECOVERY
unit rach2-metal "$REPO/rach2" cross make -Bn COMPONENT=rach2-metal KEXTRA=-DRACH2_DISK_READONLY
unit rach2-harness "$REPO/rach2" cross make -Bn COMPONENT=rach2-harness HARNESS=1
unit rach2-x86_64 "$REPO/rach2" cross make -Bn ARCH=x86_64
# shellcheck disable=SC2086 # MUSL_FILES is a list of options
unit tests "$REPO/tests" cross make -Bn $MUSL_FILES
# The x86-64 programs of the tests, wow64probe and pure64probe among them,
# which i686's build leaves out.
musl64_files=$(printf '%s\n' "$MUSL_FILES" | sed 's#\.\./vendor/musl#../build/x86_64/vendor-work/musl#g')
# shellcheck disable=SC2086 # musl64_files is a list of options
unit tests-x86_64 "$REPO/tests" cross make -Bn ARCH=x86_64 $musl64_files
# nix-init, the first program of a NixOS root, which builds for x86-64 alone
# (utils/nix-init/Readme.md) and so in no unit of i686's.
nixinit_musl_files=$(printf '%s\n' "$MUSL_FILES" | sed 's#\.\./vendor/musl#../../build/x86_64/vendor-work/musl#g')
# shellcheck disable=SC2086 # nixinit_musl_files is a list of options
unit nix-init "$REPO/utils/nix-init" cross make -Bn ARCH=x86_64 $nixinit_musl_files
unit ish "$REPO/ish" cross make -Bn
# shellcheck disable=SC2086 # MUSL_FILES is a list of options
unit utils "$REPO/utils" cross make -Bn $MUSL_FILES
unit doom "$REPO/ports/doom" cross make -Bn
unit musl-programs "$REPO/tests/musl" cross env MUSL_PRINT_COMMANDS=1 sh build.sh
# shellcheck disable=SC2086 # MUSL_FILES is a list of options
unit krffs "$REPO/krffs" host make -Bn $MUSL_FILES all mount
host_tools=$(make -s -C "$REPO" print-host-tools)
# shellcheck disable=SC2086
unit tools "$REPO" host make -Bn $host_tools
collection_tools=$(make -s -C "$REPO" print-collection-tools) || exit 1
[ -n "$collection_tools" ] || { echo 'compile_commands: no collection targets' >&2; exit 1; }
# These prerequisites are generated by preparation, not by database creation.
# shellcheck disable=SC2086
unit collection-tools "$REPO" collection make -Bn -o vendor/musl/.stamp \
    -o build/vendor/host-openssl/ready $collection_tools
native_musl_files=$(printf '%s\n' "$MUSL_FILES" | sed 's#\.\./vendor/#../../vendor/#g')
# shellcheck disable=SC2086 # native_musl_files is a list of make options
unit native-collection "$REPO/tests/native" cross make -Bn \
    $native_musl_files

# Print the same recipes preparation uses, including tools and GNU-routed
# fixtures. Print mode never compiles a check or publishes an inventory.
host_commands() {
    route=$1
    shift
    for group in "$@"; do
        # shellcheck disable=SC2086 # route supplies zero or one fixed option
        "$REPO/build/tools/etude/etude" prepare -H --print-commands ${route:+--gnu} "$group" \
            "$DBDIR/host-inputs/$group.inventory.json" || return
    done
}
native_host_commands() {
    host_commands '' tests etude boots checkers fuzz scripts
}
gnu_host_commands() (
    RACH2_ARCH=x86_64
    . "$REPO/vendor/gnu/arch.sh"
    CC="$GNU_OUT/cross/bin/$GNU_TARGET-gcc --sysroot=$GNU_OUT/root -B$GNU_OUT/sanitizers/compiler/ -L$GNU_OUT/sanitizers/root/usr/lib"
    export CC
    HOST_TEST_PLATFORM=posix host_commands gnu tests etude checkers fuzz
)
gnu_product_commands() (
    RACH2_ARCH=x86_64
    . "$REPO/vendor/gnu/arch.sh"
    compiler="$GNU_OUT/cross/bin/$GNU_TARGET-gcc --sysroot=$GNU_OUT/root"
    make -Bn -f tests/cases/host/products.mk CC="$compiler" \
        SANITIZER_CC="$compiler -B$GNU_OUT/sanitizers/compiler/ -L$GNU_OUT/sanitizers/root/usr/lib" \
        PREFIX="$GNU_OUT/host-products" all &&
    make -Bn -f tests/cases/host/products.mk CC="$compiler" \
        PREFIX="$GNU_OUT/host-checks" "$GNU_OUT/host-checks/driver" &&
    make -Bn -f tests/cases/host/products.mk CC="$compiler" \
        PREFIX="$DBDIR/gnu-root" "$DBDIR/gnu-root/etude-wsclient"
)
unit host-tests "$REPO" host native_host_commands
unit gnu-host-tests "$REPO" gnu gnu_host_commands
unit gnu-products "$REPO" gnu gnu_product_commands

build_array "$entries" >"$out_tmp"
if ! validate_db "$out_tmp"; then
    echo "compile_commands: validation failed; the database was not published" >&2
    exit 1
fi
if ! make --no-print-directory -C "$REPO/rach2" print-c-src >"$rawlist" 2>/dev/null; then
    echo "compile_commands: 'make -C rach2 print-c-src' failed: cannot verify kernel coverage" >&2
    exit 1
fi
tr ' ' '\n' <"$rawlist" | sed '/^[[:space:]]*$/d' | sort -u >"$expected"
if [ ! -s "$expected" ]; then
    echo "compile_commands: kernel source list (C_SRC) is empty; is rach2's print-c-src intact?" >&2
    exit 1
fi
while IFS= read -r src; do
    grep -qF "\"file\": \"$src\"" "$out_tmp" || echo "$src" >>"$missing"
done <"$expected"
if [ -s "$missing" ]; then
    echo "compile_commands: kernel sources missing from compile_commands.json (generator bug):" >&2
    sed 's/^/  /' "$missing" >&2
    exit 1
fi
if ! mv "$out_tmp" "$OUT"; then
    echo "compile_commands: failed to write $OUT" >&2
    exit 1
fi
n=$(grep -c '"file"' "$OUT" 2>/dev/null || echo 0)
echo "compile_commands.json: $n entries -> $OUT, $(find "$DBDIR" -name '*.json' | wc -l | tr -d ' ') unit databases under build/compile_commands"

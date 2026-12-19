#!/bin/sh
# Debug a C++ program with CLion's bundled GDB as the IDE drives it, inside
# CLion's sandbox, and read its locals through CLion's own commands.
#
# Usage: prove-debugger.sh
#
# It builds the program with CMake's Debug type, as a new CLion project is
# built, loads CLion's pretty printers and its GDB/MI commands into the
# bundled GDB, stops at a breakpoint and asks for the frame's variables and
# their values with -cidr-stack-list-frame-variables and -cidr-var-create,
# which fill the IDE's Variables view. It needs no activation and no display.
# The exit status is 0 when the three locals read right; otherwise GDB's
# transcript goes to stderr.
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

launcher=$(command -v clion) || { echo "clion-debugger: no clion in PATH" >&2; exit 1; }
sandbox=$(readlink -f "$launcher")
ide=$(nix-store -qR "$sandbox" 2>/dev/null | grep -- '-clion-.*-upstream$' | head -n 1) || ide=
[ -n "$ide" ] || ide=$(ls -d /nix/store/*-clion-*-upstream | head -n 1)
gdb=$ide/bin/gdb/linux/x64/bin/gdb
ninja=$ide/bin/ninja/linux/x64/ninja
renderers=$ide/plugins/nativeDebug-plugin/bin/gdb/renderers
[ -x "$gdb" ] && [ -d "$renderers" ] || { echo "clion-debugger: no bundled GDB in $ide" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-clion-debugger.XXXXXX")
cat > "$work/main.cpp" <<'EOF'
#include <iostream>
#include <string>
#include <vector>

int main() {
    int value = 6 * 7;
    std::string name = "Rach2";
    std::vector<int> numbers = {1, 2, 3};
    std::cout << value << name << numbers.size() << std::endl;
    return 0;
}
EOF
cat > "$work/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(proof CXX)
add_executable(proof main.cpp)
EOF

# The sandbox's script with its first program replaced by one that runs the
# command given, in the environment that CLion's own first program sets.
printf '#!/bin/sh\n. /etc/profile\nexec "$@"\n' > "$work/init"
chmod 755 "$work/init"
sed "s|--symlink /nix/store/[a-z0-9]*-clion-init /init|--symlink $work/init /init|" \
    "$sandbox" > "$work/sandbox"
grep -q -- "--symlink $work/init /init" "$work/sandbox" ||
    { echo "clion-debugger: $sandbox has no first program to replace" >&2; exit 1; }

cd "$work"
bash "$work/sandbox" sh -c "cmake -S . -B cmake-build-debug -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug -DCMAKE_MAKE_PROGRAM=$ninja && \
    cmake --build cmake-build-debug" > "$work/build.log" 2>&1 ||
    { cat "$work/build.log" >&2; echo "clion-debugger: the build failed" >&2; exit 1; }

# GDB's synchronous mode runs each command after the one before has ended,
# so the commands after -exec-run see the stop.
cat > "$work/commands" <<EOF
-interpreter-exec console "python import sys; sys.dont_write_bytecode = True; sys.path.insert(0, '$renderers'); from default.printers import register_default_printers; register_default_printers(None); from libstdcxx.v6.printers import register_libstdcxx_printers; register_libstdcxx_printers(None); from default.libstdcxx_printers import patch_libstdcxx_printers_module; patch_libstdcxx_printers_module();"
-interpreter-exec console "python from default.commands import register_commands; register_commands();"
-enable-pretty-printing
-file-exec-and-symbols $work/cmake-build-debug/proof
-break-insert main.cpp:9
-exec-run
-cidr-stack-list-frame-variables 1 0
-cidr-var-create value
-cidr-var-create name
-cidr-var-create numbers
-exec-continue
-gdb-exit
EOF
bash "$work/sandbox" "$gdb" -nx --interpreter=mi2 < "$work/commands" > "$work/gdb.log" 2>&1 || true

if grep -q '^\^done,variables=\[{name="value"},{name="name"},{name="numbers"}\]' "$work/gdb.log" &&
    grep -q '^\^done,cidr-id="0",.*exp="value",value="42"' "$work/gdb.log" &&
    grep -q '^\^done,cidr-id="1",.*exp="name",.*value="\\"Rach2\\""' "$work/gdb.log" &&
    grep -q '^\^done,cidr-id="2",.*exp="numbers",.*value="{length 3' "$work/gdb.log"; then
    printf 'clion-debugger: %s read value, name and numbers\n' "$("$gdb" --version | head -n 1)"
    exit 0
fi
cat "$work/gdb.log" >&2
echo "clion-debugger: the locals did not read right" >&2
exit 1

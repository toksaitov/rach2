#!/bin/sh
# host.sh BASE [JOBS]: run the kernel's host tests that reach a file changed
# since the commit BASE, each once, and print one line for each. A test
# reaches a file by its own source, a host-deps: line or an included .c file.
# Run it at the top of a worktree whose etude is built. Each test is compiled
# by the command that etude's preparation prints, and its log and program stay
# under build/tmp/chosen-host when it fails.
set -u
base=${1:?usage: host.sh BASE [JOBS]} jobs=${2:-16}
dir=build/tmp/chosen-host
etude=build/tools/etude/etude
[ -x "$etude" ] || { echo "chosen-host: refused: no $etude" >&2; exit 2; }
rm -rf build/tmp/chosen-host
mkdir -p "$dir" || exit 2
git diff --name-only "$base" HEAD > "$dir/changed" || exit 2
"$etude" prepare -H --print-commands tests "$dir/inventory.json" > "$dir/printed" 2> "$dir/prepare.log" ||
    { echo "chosen-host: refused: no commands; see $dir/prepare.log" >&2; exit 2; }
for t in tests/host/*_hosttest.c; do
    { echo "$t"
      sed -n 's/.*host-deps: *//p' "$t" | tr ' ' '\n'
      sed -n 's/^#include "\([^"]*\.c\)".*/\1/p' "$t"; } |
        sed -e 's,^\(\.*/\)*,,' -e '/\.[ch]$/!d' |
        awk -v t="$t" 'NR == FNR { changed[$0] = 1; next }
            { for (c in changed) {
                  n = length(c) - length($0)
                  if (n == 0 && c == $0 || n > 0 && substr(c, n) == "/" $0) { print t; exit }
              } }' "$dir/changed" -
done > "$dir/tests"
one=$dir/one.sh
cat > "$one" <<'ONE'
t=$1 dir=$2
n=$(basename "$t" _hosttest.c)
cmd=$(grep -F " $t" "$dir/printed" | head -n 1)
[ -n "$cmd" ] || { echo "chosen-host: $n: skipped: no command, a test of one architecture"; exit 0; }
mkdir -p "$dir/$n"
cmd=$(echo "$cmd" | sed "s,-o [^ ]*,-o $dir/$n/test,")
if sh -c "$cmd" > "$dir/$n/log" 2>&1 && TMPDIR=$PWD/$dir/$n "$dir/$n/test" >> "$dir/$n/log" 2>&1; then
    echo "chosen-host: $n: pass"
    rm -f "$dir/$n/test"
else
    echo "chosen-host: $n: FAIL: $dir/$n/log"
fi
ONE
xargs -P "$jobs" -I{} sh "$one" {} "$dir" < "$dir/tests" | tee "$dir/results"
total=$(wc -l < "$dir/tests") got=$(wc -l < "$dir/results")
bad=$(grep -c ': FAIL: ' "$dir/results")
echo "chosen-host: result: $((total)) tests, $((bad)) failed"
[ "$bad" = 0 ] && [ "$((got))" = "$((total))" ] && [ "$((total))" -gt 0 ]

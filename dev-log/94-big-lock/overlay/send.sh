#!/bin/sh
# send.sh KERNEL...: build the working tree as it is on the testing host
set -e
T=$(dirname "$0")
cp "$(git rev-parse --git-path index)" "$T/idx"
export GIT_INDEX_FILE="$PWD/$T/idx"
git add -A rach2 tests
c=$(git commit-tree "$(git write-tree)" -p HEAD -m wip)
unset GIT_INDEX_FILE
git update-ref refs/wip/ovl "$c"
rm -f "$T/ovl.bundle"
git bundle create -q "$T/ovl.bundle" refs/wip/ovl origin/later/eleventh origin/later/twelfth ^origin/later/ninth
git rev-parse origin/later/ninth > "$T/ovl.base"
sh "$T/put.sh" /tmp/6921 ovl.bundle ovl.base kb.sh
echo "ERRS=${ERRS:-40} /tmp/6921/kb.sh $*" > "$T/r.sh"
sh "$T/on.sh" "$T/r.sh"

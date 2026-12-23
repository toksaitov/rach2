#!/bin/bash
# kb.sh [KERNEL...]: the kernels of the tree in ovl.bundle, built in /tmp/6921/ovl
set -u
D=/tmp/6921
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'
cd $D || exit 1
B=$(cat ovl.base)
git -C git cat-file -e "$B^{commit}" 2>/dev/null ||
    git -C git fetch -q https://github.com/toksaitov/rach2 later/ninth:refs/heads/ninth-base || exit 1
git -C git fetch -q $D/ovl.bundle +refs/wip/ovl:refs/heads/ovl-wip +refs/remotes/origin/later/eleventh:refs/heads/eleventh +refs/remotes/origin/later/twelfth:refs/heads/twelfth || exit 1
if [ -d ovl ]; then
    git -C ovl checkout -q -f --detach ovl-wip || exit 1
else
    git -C git worktree add -q --detach $D/ovl ovl-wip || exit 1
fi
cd ovl || exit 1
for k in "$@"; do
    case $k in
    x64) a=x86_64; t=rach2 ;;
    i686) a=i686; t=rach2 ;;
    dep) a=x86_64; t=rach2-lockdep ;;
    esac
    s=$(date +%s)
    make -j12 ARCH=$a $t > $D/ovl-$k.log 2>&1
    echo "$k: status $? in $(($(date +%s) - s)) s"
    grep -n "error:\|warning:\|undefined reference\|multiple definition\|\*\*\* " $D/ovl-$k.log | cut -c1-260 | head -${ERRS:-40}
done

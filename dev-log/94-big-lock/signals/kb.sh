#!/bin/bash
# kb.sh KERNEL...: the kernels x64, i686, dep and dep32 of /tmp/6922/src
set -u
D=/tmp/6922
cd ${KDIR:-$D/src} || exit 1
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'
one() {
    case $1 in
    x64) a=x86_64; t=rach2 ;;
    i686) a=i686; t=rach2 ;;
    dep) a=x86_64; t=rach2-lockdep ;;
    dep32) a=i686; t=rach2-lockdep ;;
    esac
    s=$(date +%s)
    make -j${J:-10} ARCH=$a $t > $D/${LOGP:-b}-$1.log 2>&1
    echo "$1: status $? in $(($(date +%s) - s)) s"
    grep -n "error:\|warning:\|undefined reference\|multiple definition\|\*\*\* " $D/${LOGP:-b}-$1.log | cut -c1-260 | head -${ERRS:-40}
}
for k in "$@"; do one $k & done
wait

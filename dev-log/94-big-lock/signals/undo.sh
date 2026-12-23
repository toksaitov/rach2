#!/bin/bash
# undo.sh WHAT...: the x64 kernels of undo.py, each in /tmp/6922/u/WHAT
cd /tmp/6922 || exit 1
for w in "$@"; do
    rm -rf u/$w; mkdir -p u/$w; cp -a src/. u/$w/
    python3 g/undo.py u/$w/rach2 $w && KDIR=/tmp/6922/u/$w LOGP=u-$w J=8 bash kb.sh x64 | grep -v jobserver
done

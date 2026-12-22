#!/bin/sh
# manifest.sh: run in task 6778's guest as root: print each file under
# /home/owner with its type, mode, owner, size, times of writing and change,
# inode, link and contents' digest, one a line, in order.
PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
cd /home/owner && find . -printf '%P %y %m %u %s %T@ %C@ %i %n %l\n' | LC_ALL=C sort
find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum

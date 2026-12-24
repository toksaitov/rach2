#!/bin/sh
# put.sh DIR FILE...: put the files FILE of the directory here into DIR there
d=$1; shift
COPYFILE_DISABLE=1 tar -C "$(dirname "$0")" -cf - "$@" | ssh -o BatchMode=yes testing "MSYS_NO_PATHCONV=1 wsl.exe -u root -- tar -C $d -xf -" 2>&1 | tr -d '\000\r'

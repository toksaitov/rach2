#!/bin/sh
# on.sh SCRIPT: run SCRIPT as root in the testing host's Linux
exec ssh -o BatchMode=yes testing "MSYS_NO_PATHCONV=1 wsl.exe -u root -- bash -s" < "$1" 2>&1 | tr -d '\000\r'

#!/usr/bin/env bash
# What the guest scripts of check.py share; check.py puts it before each. A
# script makes its units under /run, which the next boot forgets, and expects
# a machine that has run no other.
# shellcheck disable=SC2034 # the scripts use B and C

B=/run/current-system/sw/bin
U=/run/systemd/system
C=/sys/fs/cgroup/system.slice
mkdir -p "$U"

# is NAME WANT GOT: one check, which passes when the two are the same.
is() {
    if [ "$2" = "$3" ]; then echo "ok: $1"; else echo "bad: $1: want '$2', got '$3'"; fi
}

# unit NAME: write a unit from standard input.
unit() {
    cat > "$U/$1"
}

# show UNIT PROPERTY: what systemd holds for the property.
show() {
    systemctl show "$1" -P "$2"
}

# until_ok COMMAND: run it until it succeeds, at most 200 times, 50 ms apart.
until_ok() {
    for _ in $(seq 200); do
        if eval "$1" > /dev/null 2>&1; then return 0; fi
        sleep 0.05
    done
    return 1
}

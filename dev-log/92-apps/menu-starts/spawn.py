# spawn.py: run a menu entry's command with the environment of the session's
# panel, in the home, as the panel's menu starts it. Task 6696's.
#
#   python3 spawn.py ENVFILE LOG COMMAND
#
# ENVFILE is a copy of the panel's /proc/PID/environ. The command runs under
# /bin/sh -c, which splits it as the menu's launcher splits an Exec line
# without quotes, with its output and errors appended to LOG.

import os
import sys


def main():
    if len(sys.argv) != 4:
        sys.exit("usage: spawn.py ENVFILE LOG COMMAND")
    env = {}
    with open(sys.argv[1], "rb") as f:
        for item in f.read().split(b"\0"):
            if b"=" in item:
                key, value = item.split(b"=", 1)
                env[os.fsdecode(key)] = os.fsdecode(value)
    log = os.open(sys.argv[2], os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o644)
    os.dup2(log, 1)
    os.dup2(log, 2)
    os.close(log)
    os.chdir(env.get("HOME", "/"))
    os.execve("/bin/sh", ["sh", "-c", sys.argv[3]], env)


if __name__ == "__main__":
    main()

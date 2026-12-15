# The login service: checks the name and the password that the login window
# sends, through PAM, and starts that account's desktop session.
"""rach2-login: log an account in for the login window.

systemd runs one instance for each connection to /run/rach2-login/control,
as root, with the connected socket as standard input. It speaks the GNU
root's protocol, which the window's loginwindow module uses: the window
sends `login NAME`, the service answers `accepted 1`, the window sends the
password, and the service answers `ok` or, after a wait, `denied`. Only the
greeter account and root may ask. Root, a system account, an account with a
locked or empty password and a wrong password are refused alike. On `ok` it
starts desktop-session@NAME.service, which stops the greeter.
"""

import os
import pwd
import re
import socket
import struct
import subprocess
import sys
import time

import pam

# An account's name, as the window checks it.
NAME = re.compile(r"^[a-z_][a-z0-9_-]{0,31}$")
# The PAM service whose stack checks the password and the account.
SERVICE = "desktop-login"
# The first uid of an ordinary account, NixOS's and Debian's.
FIRST_UID = 1000


def log(text):
    """Say what happened, in the journal of the service."""
    print("rach2-login: " + text, file=sys.stderr, flush=True)


def peer_uid(sock):
    """Return the uid of the process at the other end of `sock`."""
    creds = sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
    return struct.unpack("3i", creds)[1]


def permitted(name, password):
    """Return whether `name` is an ordinary account and `password` its own."""
    try:
        account = pwd.getpwnam(name)
    except KeyError:
        return False
    if account.pw_uid < FIRST_UID or name == os.environ.get("RACH2_GREETER"):
        return False
    return pam.authenticate(name, password, service=SERVICE)


def main():
    """Answer one request of the window and return the exit status."""
    sock = socket.socket(fileno=0)
    sock.settimeout(60)
    uid = peer_uid(sock)
    greeter = os.environ.get("RACH2_GREETER", "")
    try:
        allowed = uid == 0 or uid == pwd.getpwnam(greeter).pw_uid
    except KeyError:
        allowed = uid == 0
    f = sock.makefile("rw", encoding="utf-8", newline="\n")
    words = f.readline().split()
    if not allowed or len(words) != 2 or words[0] != "login" or not NAME.match(words[1]):
        log("refused: uid %d asked %r" % (uid, " ".join(words[:1])))
        f.write("refused\n")
        f.flush()
        return 1
    name = words[1]
    f.write("accepted 1\n")
    f.flush()
    password = f.readline().rstrip("\n")
    if not permitted(name, password):
        time.sleep(2)
        log("denied: %s" % name)
        f.write("denied\n")
        f.flush()
        return 1
    log("login: %s" % name)
    f.write("ok\n")
    f.flush()
    return subprocess.run(["systemctl", "start", "--no-block",
                           "desktop-session@%s.service" % name], check=False).returncode


if __name__ == "__main__":
    sys.exit(main())

# The login service: checks the name and the password that the login window
# sends, through PAM, and starts that account's desktop session.
"""rach2-login: log an account in for the login window.

systemd runs one instance for each connection to /run/rach2-login/control,
as root, with the connected socket as standard input. It speaks the GNU
root's protocol, which the window's loginwindow module uses: the window
sends `login NAME`, the service answers `accepted 1`, and the window sends
the password. The service answers `denied` after a wait for a bad password.
It answers `authenticated` for a good one, and the window confirms with
`start` after saving the name. The service then starts or activates the
session and answers `ok` or `failed`. Starting the session stops the window,
so it may already have gone when the reply is sent.

Only the greeter account and root may ask. Root, a system account, an account
with a locked or empty password and a wrong password are refused alike.
Before starting the session the service tries to unlock the login keyring
with the password, creating it at the first login.
"""

import os
import pwd
import re
import select
import signal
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
# The PAM service whose stack gives the password to the account's keyring.
KEYRING = "desktop-keyring"
# The PAM service whose session holds the account while its keyring is set up.
HOLD = "desktop-keyring-session"
# The session bus's own object, and the keyring daemon's name and objects.
BUS = ("call", "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus")
SECRETS = "org.freedesktop.secrets"
LOGIN_KEYRING = "/org/freedesktop/secrets/collection/login"
COLLECTION = "org.freedesktop.Secret.Collection"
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


def bus_call(account, *call):
    """Call the session bus of `account` and return what busctl printed, or
    None for an error.

    A process of the account's own asks, since `busctl --machine` would open a
    PAM login session to reach the bus.
    """
    asked = subprocess.run(
        ["busctl", "--user", *call], user=account.pw_uid, group=account.pw_gid, extra_groups=[],
        cwd="/", env={"PATH": os.environ.get("PATH", ""),
                      "XDG_RUNTIME_DIR": "/run/user/%d" % account.pw_uid},
        stdout=subprocess.PIPE, text=True, check=False)
    return asked.stdout if asked.returncode == 0 else None


def daemon_pid(account):
    """Have the account's bus start gnome-keyring-daemon, as an application's
    first request for a secret would, and return its pid, or None."""
    if bus_call(account, *BUS, "StartServiceByName", "su", SECRETS, "0") is None:
        return None
    said = bus_call(account, *BUS, "GetConnectionUnixProcessID", "s", SECRETS)
    return int(said.split()[1]) if said else None


def stop_keyring(daemon):
    """Signal the keyring as its account and wait for its pidfd to report exit."""
    try:
        signal.pidfd_send_signal(daemon, signal.SIGTERM)
    except ProcessLookupError:
        return 0
    return 0 if select.select([daemon], [], [], 2)[0] else 1


def hold_account(name, password):
    """Open a logind session of class background for `name` and return its
    PAM handle, or None.

    logind starts user@UID.service for such a session, answers once that
    manager has started, and keeps the account until the session ends; its
    stop delay, UserStopDelaySec, then keeps the manager for the desktop
    session that follows. The manager's own session, of class manager, keeps
    an account only when logind tracks the account anew for it. An account
    that logind still tracks in its stop delay, as for 10 s after `loginctl
    terminate-user`, would be dropped with that session when the delay ends,
    and logind would never answer the manager's PAM start, which then holds
    user@UID.service until its start times out.
    """
    held = pam.PamAuthenticator()
    if not held.authenticate(name, password, service=HOLD, call_end=False,
                             env={"XDG_SESSION_CLASS": "background",
                                  "XDG_SESSION_TYPE": "unspecified"}):
        held.end()
        return None
    if held.open_session() != pam.PAM_SUCCESS:
        held.end()
        return None
    return held


def unlock_keyring(name, password):
    """Unlock the login keyring of `name` with `password`, or create it.

    Hold the account in a session of its own while its service manager and
    keyring daemon start; pam_gnome_keyring in KEYRING's stack then finds the
    daemon through XDG_RUNTIME_DIR and gives it the password. Without this, an
    application's first request for a secret makes the daemon ask for a new
    keyring's password in a window of its own, which Chromium's programs wait
    for with their window blank. A failure is logged and the login goes on.
    """
    held = hold_account(name, password)
    if held is None:
        log("keyring: %s: no session" % name)
        return
    try:
        unlock_held(name, password)
    finally:
        held.close_session()
        held.end()


def unlock_held(name, password):
    """Start the keyring daemon of `name`, whose account is held, and give it
    `password`.

    The daemon puts on the bus only the keyrings it finds as it starts, and
    an application cannot store a secret in one that it has created since, so
    at an account's first login it is started again.
    """
    account = pwd.getpwnam(name)
    started = subprocess.run(["systemctl", "start", "user@%d.service" % account.pw_uid],
                             check=False)
    if started.returncode != 0:
        log("keyring: %s: no service manager" % name)
        return
    for last in (False, True):
        pid = daemon_pid(account)
        if pid is None:
            log("keyring: %s: no keyring daemon" % name)
            return
        daemon = os.pidfd_open(pid)
        try:
            if not pam.authenticate(name, password, service=KEYRING,
                                    env={"XDG_RUNTIME_DIR": "/run/user/%d" % account.pw_uid}):
                log("keyring: %s: not unlocked" % name)
                return
            if bus_call(account, "get-property", SECRETS, LOGIN_KEYRING, COLLECTION, "Locked"):
                return
            if last:
                log("keyring: %s: not on the bus" % name)
                return
            if daemon_pid(account) == pid:
                result = subprocess.run(
                    [sys.executable, __file__, "--stop-keyring", str(daemon)],
                    user=account.pw_uid, group=account.pw_gid, extra_groups=[],
                    pass_fds=(daemon,), check=False)
                if result.returncode:
                    log("keyring: %s: daemon did not stop" % name)
                    return
        finally:
            os.close(daemon)


def prepare_keyring(name, password):
    """Give keyring setup eight seconds, including its PAM and bus calls."""
    child = subprocess.Popen([sys.executable, __file__, "--keyring", name],
                             stdin=subprocess.PIPE, encoding="utf-8", start_new_session=True)
    try:
        child.communicate(password, timeout=8)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        child.wait()
        log("keyring: %s: setup timed out" % name)


def running_session(name, deadline):
    """Return logind's id of the desktop session that `name` has, or None."""
    def ask(*args):
        return subprocess.run(["loginctl", *args, "--value"], stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, text=True, check=False,
                              timeout=max(0, deadline - time.monotonic())).stdout.split()

    for session in ask("show-user", name, "-p", "Sessions"):
        if ask("show-session", session, "-p", "Service") == ["desktop-session"] and \
                ask("show-session", session, "-p", "State") != ["closing"]:
            return session
    return None


def start_session(name):
    """Return systemctl's status or that of an activation that failed."""
    deadline = time.monotonic() + 15
    session = running_session(name, deadline)
    if session:
        result = subprocess.run(["loginctl", "activate", session], check=False,
                                timeout=max(0, deadline - time.monotonic()))
        if result.returncode != 0:
            return result.returncode
    return subprocess.run(["systemctl", "start", "desktop-session@%s.service" % name],
                          check=False, timeout=max(0, deadline - time.monotonic())).returncode


def main():
    """Answer one request of the window and return the exit status.

    Return 0 once the request is answered, and systemctl's status when the
    session it asks for does not start.
    """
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
        return 0
    name = words[1]
    f.write("accepted 1\n")
    f.flush()
    password = f.readline().rstrip("\n")
    if not permitted(name, password):
        time.sleep(2)
        log("denied: %s" % name)
        f.write("denied\n")
        f.flush()
        return 0
    log("login: %s" % name)
    try:
        prepare_keyring(name, password)
    except OSError as error:
        log("keyring: %s: %s" % (name, error))
    f.write("authenticated\n")
    f.flush()
    if f.readline().strip() != "start":
        return 0
    try:
        status = start_session(name)
    except (OSError, subprocess.TimeoutExpired) as error:
        log("session: %s: %s" % (name, error))
        status = 1
    if status:
        log("session: %s: start failed" % name)
    try:
        sock.sendall(b"failed\n" if status else b"ok\n")
    except (BrokenPipeError, ConnectionResetError):
        pass
    return status


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--stop-keyring":
        sys.exit(stop_keyring(int(sys.argv[2])))
    if len(sys.argv) == 3 and sys.argv[1] == "--keyring":
        try:
            unlock_keyring(sys.argv[2], sys.stdin.buffer.read().decode("utf-8"))
        except (OSError, ValueError, IndexError) as error:
            log("keyring: %s: %s" % (sys.argv[2], error))
        sys.exit(0)
    sys.exit(main())

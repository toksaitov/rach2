"""keyring.py: the login keyring of a remote desktop on the installed system in
QEMU, the case `keyring` of check.py.

rdp-login opens the account's login keyring with the password the client
delegated when it is the account's own, as the login window does. Each account
here is given its RDP password as its own. The checks store and read secrets
with secret-tool, through libsecret, as Chromium's programs and Electron's do:
a keyring that is missing or shut would hold it on a prompt, which a timeout
turns into a failure.
"""

import shlex

from sessions import Desk, log_out

FIRST, SECOND = "rdptest", "rdptest2"
# A request that waits on a prompt fails after this many seconds.
PATIENCE = 30
# The Secret Service on the bus, before anything asked it for a secret, and its
# login keyring open.
OPEN = f"""
    dbus-send --session --print-reply=literal --dest=org.freedesktop.DBus / \\
        org.freedesktop.DBus.NameHasOwner string:org.freedesktop.secrets | grep -qw true
    test "$(busctl --user get-property org.freedesktop.secrets \\
        /org/freedesktop/secrets/collection/login org.freedesktop.Secret.Collection Locked)" \\
        = 'b false'
"""


def quote(text):
    """Quote text for the guest's shell."""
    return shlex.quote(text)


def passed(what):
    """Say that a group of checks passed."""
    print(f"rdp-installed: keyring: {what}")


def store(name, value):
    """A script that stores `value` under the attribute rach2=`name`."""
    return (f"printf %s {quote(value)} | timeout {PATIENCE} "
            f"secret-tool store --label=rach2 rach2 {quote(name)}\n")


def read(name, value):
    """A script that requires `value` under the attribute rach2=`name`."""
    return (f"test \"$(timeout {PATIENCE} secret-tool lookup rach2 {quote(name)})\" = "
            f"{quote(value)}\n")


def at_machine(guest, user, script):
    """Run a script as `user` on the bus of its desktop at the machine."""
    return guest.command(
        f"uid=$(id -u {user}) gid=$(id -g {user}) && "
        "XDG_RUNTIME_DIR=/run/user/$uid DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$uid/bus "
        f"setpriv --reuid $uid --regid $gid --init-groups sh -ec {quote(script)}")


def log_in(guest, desk):
    """Log `desk`'s account in at the login window and return its session."""
    guest.command("until systemctl is-active -q desktop-greeter; do sleep 0.5; done")
    guest.driver("login", desk.user, desk.password)
    return guest.command("loginctl show-seat seat0 -P ActiveSession")


def log_off(guest, desk, session):
    """End the account's desktop at the machine, and with it the keyring's
    daemon of its bus."""
    uid = guest.command(f"id -u {desk.user}")
    guest.command(f"loginctl terminate-session {session}; "
                  f"while test -e /run/user/{uid}; do sleep 0.5; done")


def leave(guest, desk):
    """Log out of the remote desktop beside one at the machine, as log_out()
    does, and require that its session and directory are gone."""
    d, number = desk.runtime(), desk.session()
    desk.hold("frame")
    desk.run("""until dbus-send --session --print-reply --dest=org.xfce.SessionManager \\
            /org/xfce/SessionManager org.xfce.Session.Manager.GetState | grep -q 'uint32 1$'
        do sleep 0.5; done""")
    desk.run("setsid -f xfce4-session-logout --logout --fast > /dev/null 2>&1")
    desk.release(ended=True)
    guest.command(f"while loginctl show-session {number} > /dev/null 2>&1; do sleep 0.5; done; "
                  f"test ! -e {d}")


def opened(guest, desk):
    """Require the journal to say once more that rdp-login gave the daemon the
    password."""
    line = f"rdp-login: keyring: {desk.user}: the daemon has the password"
    desk.opened = getattr(desk, "opened", 0) + 1
    if guest.log(line).count(line) != desk.opened:
        raise RuntimeError(f"rdp-login did not open the keyring of {desk.user} again")


def made_remotely(guest, one):
    """An account with no keyring: the remote desktop makes it, and the login
    window opens it."""
    one.client("frame")
    opened(guest, one)
    one.run(OPEN + store("remote", "made over RDP") + read("remote", "made over RDP") +
            "test -s ~/.local/share/keyrings/login.keyring")
    log_out(guest, one)
    passed("a remote desktop made the keyring and stored a secret without a prompt")
    session = log_in(guest, one)
    at_machine(guest, one.user, OPEN + read("remote", "made over RDP") +
               store("machine", "stored at the machine"))
    passed("the login window opened that keyring and read its secret")
    return session


def beside_machine(guest, one, session):
    """With the desktop at the machine open, a remote desktop opens the same
    keyring and reads what the machine's stored."""
    one.client("frame")
    opened(guest, one)
    one.run(OPEN + read("machine", "stored at the machine") + read("remote", "made over RDP"))
    leave(guest, one)
    log_off(guest, one, session)
    passed("a remote desktop beside the machine's read the machine's secret")


def made_at_machine(guest, two):
    """The keyring the login window made, then a logout, then a remote login."""
    session = log_in(guest, two)
    at_machine(guest, two.user, OPEN + store("machine", "made at the machine"))
    log_off(guest, two, session)
    two.client("frame")
    opened(guest, two)
    two.run(OPEN + read("machine", "made at the machine") + store("remote", "stored over RDP") +
            read("remote", "stored over RDP"))
    log_out(guest, two)
    passed("a remote desktop opened the keyring the login window made, without a prompt")


def other_password(guest, one):
    """An RDP password that is not the account's opens nothing and makes no
    keyring of its own."""
    keyring = f"~{one.user}/.local/share/keyrings/login.keyring"
    before = guest.command(f"sha256sum {keyring}")
    guest.command(f"printf '%s:%s\\n' {one.user} {quote('other-' + one.password)} | chpasswd")
    one.client("frame")
    guest.log(f"rdp-login: keyring: {one.user}: not opened: the password is not the account's")
    one.run("""! dbus-send --session --print-reply=literal --dest=org.freedesktop.DBus / \\
            org.freedesktop.DBus.NameHasOwner string:org.freedesktop.secrets | grep -qw true""")
    log_out(guest, one)
    if guest.command(f"sha256sum {keyring}") != before:
        raise RuntimeError("a remote login with another password changed the keyring")
    passed("an RDP password that is not the account's leaves the keyring alone")


def both(guest):
    """Run every group of checks on the guest, which has started."""
    one = Desk(guest, FIRST, guest.password)
    two = Desk(guest, SECOND, guest.command("cat /run/rdp-fixture/password2"))
    guest.command(f"printf '%s:%s\\n%s:%s\\n' {one.user} {quote(one.password)} "
                  f"{two.user} {quote(two.password)} | chpasswd")
    session = made_remotely(guest, one)
    beside_machine(guest, one, session)
    made_at_machine(guest, two)
    other_password(guest, one)

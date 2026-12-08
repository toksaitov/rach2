#!/usr/bin/python3
# The offered desktop sessions, the saved choice and the session file's
# Exec, shared by rach2-desktop, rach2-session and desktopctl.
#
#   desktops.py list             each offered session: NAME, ENTRY, Name=
#   desktops.py chosen           the session the next start runs
#   desktops.py session NAME     NAME's desktop names and Exec, NUL-separated
#
# `session` prints XDG_CURRENT_DESKTOP, XDG_SESSION_DESKTOP, the entry's
# path and then each argument of its Exec, each ended by a NUL, and exits 1
# with a diagnostic when NAME is not offered or its entry is invalid.
"""The desktop contract of desktop(7): offered sessions and their entries."""

import os
import sys

# One file per offered session, named for it and holding the session
# entry's name, written by install_root.sh from vendor/gnu/desktops/.
OFFERED = "/usr/share/rach2/desktops"
# The session entries, as display managers read them.
SESSIONS = "/usr/share/wayland-sessions"
# The image's default session and whether a boot starts it, 0 or 1.
DEFAULT = "/usr/share/rach2/desktop-default"
AUTOSTART_DEFAULT = "/usr/share/rach2/desktop-autostart"
# The saved choice and boot setting, which only the supervisor writes.
STATE = "/var/lib/rach2-desktop"
CHOICE = STATE + "/session"
AUTOSTART = STATE + "/autostart"

# The field codes that expand to nothing for a session, which is given no
# files: the file and URL codes and the deprecated ones.
EMPTY_CODES = "fFuUdDnNvm"


class Invalid(Exception):
    """A session that is not offered or whose entry breaks the specification."""


def first_line(path):
    """Return the first line of the file at `path`, stripped, or None."""
    try:
        with open(path, encoding="utf-8") as f:
            return f.readline().strip()
    except OSError:
        return None


def offered():
    """Return the offered sessions' names, sorted."""
    try:
        names = os.listdir(OFFERED)
    except OSError:
        return []
    return sorted(n for n in names if not n.startswith(".") and os.path.isfile(os.path.join(OFFERED, n)))


def entry_path(name):
    """Return the path of the session entry that offered session `name` names.

    The file under OFFERED names the entry with or without its `.desktop`.
    Raises Invalid when `name` is not offered or names no entry.
    """
    if name not in offered():
        raise Invalid("%s is not an offered session" % name)
    entry = first_line(os.path.join(OFFERED, name))
    if not entry or "/" in entry:
        raise Invalid("%s names no session entry" % name)
    if entry.endswith(".desktop"):
        entry = entry[: -len(".desktop")]
    return os.path.join(SESSIONS, entry + ".desktop")


def read_entry(path):
    """Return the keys of the `[Desktop Entry]` group of the file at `path`.

    Localized keys (`Name[de]`) are left out. Values are raw: the string
    escapes are undone by the caller that needs them.
    """
    keys = {}
    group = None
    try:
        with open(path, encoding="utf-8") as f:
            lines = f.read().splitlines()
    except (OSError, UnicodeDecodeError) as e:
        raise Invalid("%s: %s" % (path, e))
    for line in lines:
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("["):
            group = line
            continue
        if group != "[Desktop Entry]" or "=" not in line:
            continue
        key, value = line.split("=", 1)
        key = key.strip()
        if "[" not in key and key not in keys:
            keys[key] = value.strip()
    if group is None and not keys:
        raise Invalid("%s: no [Desktop Entry] group" % path)
    return keys


def unescape(value):
    r"""Undo a string value's escapes, \s \n \t \r and \\, as the
    specification applies them before Exec's quoting rules."""
    out = []
    i = 0
    while i < len(value):
        c = value[i]
        if c == "\\" and i + 1 < len(value):
            n = value[i + 1]
            out.append({"s": " ", "n": "\n", "t": "\t", "r": "\r", "\\": "\\"}.get(n, "\\" + n))
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def split_exec(value):
    """Split an Exec value into words by the specification's quoting rules.

    Returns a list of (word, quoted) pairs. Inside double quotes a backslash
    escapes `"`, `` ` ``, `$` and `\\`; a quote that opens or closes inside a
    word, a backslash outside quotes and an unclosed quote are invalid.
    """
    words = []
    i = 0
    n = len(value)
    while i < n:
        if value[i] in " \t\n":
            i += 1
            continue
        if value[i] == '"':
            i += 1
            word = []
            while True:
                if i >= n:
                    raise Invalid("Exec has an unclosed quote")
                c = value[i]
                if c == "\\":
                    if i + 1 < n and value[i + 1] in '"`$\\':
                        word.append(value[i + 1])
                        i += 2
                        continue
                    raise Invalid("Exec has a backslash before %r in quotes" % value[i + 1 : i + 2])
                if c == '"':
                    i += 1
                    break
                word.append(c)
                i += 1
            if i < n and value[i] not in " \t\n":
                raise Invalid("Exec has a quoted argument joined to another")
            words.append(("".join(word), True))
            continue
        start = i
        while i < n and value[i] not in " \t\n":
            if value[i] in '"\\':
                raise Invalid("Exec has %r outside quotes" % value[i])
            i += 1
        words.append((value[start:i], False))
    return words


def expand(words, keys, path):
    """Expand the field codes of Exec's `words` as for a session.

    `%%` gives `%`; the file, URL and deprecated codes give nothing; a word
    that is `%i` alone gives `--icon` and the Icon value when there is one;
    `%c` gives the Name and `%k` the entry's path. Any other code, or a code
    other than `%%` in a quoted argument, makes the entry invalid.
    """
    argv = []
    for word, quoted in words:
        if quoted:
            if "%" in word.replace("%%", ""):
                raise Invalid("Exec has a field code in a quoted argument")
            argv.append(word.replace("%%", "%"))
            continue
        if word == "%i":
            if keys.get("Icon"):
                argv.extend(["--icon", unescape(keys["Icon"])])
            continue
        if len(word) == 2 and word[0] == "%" and word[1] in EMPTY_CODES:
            continue
        out = []
        i = 0
        while i < len(word):
            if word[i] != "%":
                out.append(word[i])
                i += 1
                continue
            code = word[i + 1 : i + 2]
            if code == "%":
                out.append("%")
            elif code == "c":
                out.append(unescape(keys.get("Name", "")))
            elif code == "k":
                out.append(path)
            elif code and code in EMPTY_CODES:
                pass
            else:
                raise Invalid("Exec has the field code %%%s" % code)
            i += 2
        argv.append("".join(out))
    return argv


def found(program):
    """Return whether `program`, a path or a name on PATH, is executable."""
    if "/" in program:
        return os.access(program, os.X_OK) and not os.path.isdir(program)
    for d in os.environ.get("PATH", "/usr/local/bin:/usr/bin:/bin").split(":"):
        p = os.path.join(d or ".", program)
        if os.access(p, os.X_OK) and not os.path.isdir(p):
            return True
    return False


def session(name):
    """Return (current, desktop, path, argv) for offered session `name`.

    `current` is XDG_CURRENT_DESKTOP, DesktopNames with `;` turned to `:`;
    `desktop` is XDG_SESSION_DESKTOP, its first entry; with no DesktopNames
    both are `name`. Raises Invalid for an entry a session cannot run.
    """
    path = entry_path(name)
    keys = read_entry(path)
    if keys.get("Type", "Application") != "Application":
        raise Invalid("%s: Type is not Application" % path)
    if keys.get("Hidden") == "true":
        raise Invalid("%s: Hidden" % path)
    if "Exec" not in keys:
        raise Invalid("%s: no Exec" % path)
    tryexec = keys.get("TryExec")
    if tryexec and not found(unescape(tryexec)):
        raise Invalid("%s: TryExec %s is not installed" % (path, unescape(tryexec)))
    argv = expand(split_exec(unescape(keys["Exec"])), keys, path)
    if not argv or not argv[0]:
        raise Invalid("%s: Exec names no program" % path)
    names = [d for d in unescape(keys.get("DesktopNames", "")).split(";") if d]
    if names:
        return ":".join(names), names[0], path, argv
    return name, name, path, argv


def display_name(name):
    """Return the Name= of offered session `name`'s entry, or `name`."""
    try:
        return unescape(read_entry(entry_path(name)).get("Name", name))
    except Invalid:
        return name


def chosen():
    """Return the session the next start runs, or None when none is offered.

    The saved choice when it is offered, else the image's default when it
    is, else the first offered session in sorted order.
    """
    names = offered()
    for path in (CHOICE, DEFAULT):
        name = first_line(path)
        if name and name in names:
            return name
    return names[0] if names else None


def autostart():
    """Return whether a boot starts the chosen session."""
    value = first_line(AUTOSTART)
    if value is None:
        value = first_line(AUTOSTART_DEFAULT)
    return value == "1"


def main(argv):
    """Serve the command line in the file's header comment."""
    if argv[1:] == ["list"]:
        for name in offered():
            try:
                entry = os.path.basename(entry_path(name))[: -len(".desktop")]
            except Invalid:
                entry = "-"
            print("%s\t%s\t%s" % (name, entry, display_name(name)))
        return 0
    if argv[1:] == ["chosen"]:
        name = chosen()
        if name is None:
            print("desktops: no session is offered", file=sys.stderr)
            return 1
        print(name)
        return 0
    if len(argv) == 3 and argv[1] == "session":
        try:
            current, desktop, path, args = session(argv[2])
        except Invalid as e:
            print("desktops: %s" % e, file=sys.stderr)
            return 1
        out = sys.stdout.buffer
        for field in [current, desktop, path] + args:
            out.write(field.encode("utf-8") + b"\0")
        out.flush()
        return 0
    print("usage: desktops.py list | chosen | session NAME", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

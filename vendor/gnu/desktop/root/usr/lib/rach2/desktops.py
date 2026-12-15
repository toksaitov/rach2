#!/usr/bin/python3
# The offered desktop sessions, the saved choice, the session file's Exec
# and the kiosk's program, shared by rach2-desktop, rach2-session and
# desktopctl.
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
import re
import subprocess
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
# The account a start logs in with no password asked, which root sets with
# desktopctl autologin, and the image's own, which a test image names; an
# empty or missing file names none, and then the login window asks.
AUTOLOGIN = STATE + "/autologin"
AUTOLOGIN_DEFAULT = "/usr/share/rach2/desktop-autologin"

# The kiosk's configuration, whose [autolaunch] section's path is its
# program, and the places a program's desktop entry is looked for.
KIOSK_CONFIG = "/etc/rach2/weston-kiosk.ini"
APPLICATIONS = ("/usr/local/share/applications", "/usr/share/applications")
# The kiosk's launcher of Firefox, which desktopctl kiosk set makes the
# program in place of Firefox, and the file names that are Firefox.
KIOSK_FIREFOX = "/usr/libexec/rach2-kiosk-firefox"
FIREFOX = ("firefox", "firefox-esr")
# The environment block's key that names the kiosk's program for the boot
# menu, which shows the kiosk's entry only while it is there, and the most
# bytes bootctl takes in it.
KIOSK_KEY = "rach2_kiosk"
KIOSK_NAME_MAX = 64
BOOTCTL = "/bin/bootctl"
# The boot partition, which a machine booted from a disk with a menu has.
BOOTPART = "/dev/bootpart"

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


def kiosk_value(section, key):
    """Return the first `key=` line's value in the first [`section`] of
    KIOSK_CONFIG, trimmed as Weston trims it, or "" when there is none."""
    try:
        with open(KIOSK_CONFIG, encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    except OSError:
        return ""
    on = False
    head = "[%s]" % section
    for line in lines:
        if line.startswith("["):
            if on:
                break
            on = line == head
            continue
        if on and line.startswith(key + "="):
            return line[len(key) + 1:].strip(" \t\r")
    return ""


def kiosk_program():
    """Return the kiosk's program, as rach2-weston reads it, or "".

    It is the first `path=` line of the first [autolaunch] section of
    KIOSK_CONFIG, its value trimmed, which is what Weston runs.
    """
    return kiosk_value("autolaunch", "path")


def kiosk_page():
    """Return the page the kiosk's Firefox opens on, as KIOSK_FIREFOX reads
    it, or "" for Firefox's home page."""
    return kiosk_value("firefox", "page")


def resolve(program):
    """Return the path of `program`, a path or a name on PATH, or None."""
    if "/" in program:
        return program if found(program) else None
    for d in os.environ.get("PATH", "/usr/local/bin:/usr/bin:/bin").split(":"):
        p = os.path.join(d or ".", program)
        if os.access(p, os.X_OK) and not os.path.isdir(p):
            return p
    return None


def menu_safe(text):
    """Return whether `text` is a value bootctl writes in KIOSK_KEY."""
    return 0 < len(text) <= KIOSK_NAME_MAX and all(" " <= c <= "~" and c != "\\" for c in text)


def exec_target(path):
    """Return the program that the script at `path` runs last, or None.

    A script of at most 4 KiB that begins `#!` and whose last `exec` line
    names a program by a word with no quote or `$`, as Debian's
    /usr/bin/firefox ends with `exec firefox-esr "$@"`, runs that program;
    the word is resolved as `resolve` does.
    """
    try:
        with open(path, "rb") as f:
            data = f.read(4097)
    except OSError:
        return None
    if len(data) > 4096 or not data.startswith(b"#!"):
        return None
    word = None
    for line in data.decode("utf-8", "replace").splitlines():
        m = re.match(r"\s*exec\s+([^\s\"'$;&|]+)(\s|$)", line)
        if m:
            word = m.group(1)
    return resolve(word) if word else None


def exec_chain(program):
    """Return the real paths of `program` and of the programs it runs by
    exec_target, followed three deep."""
    reals = {os.path.realpath(program)}
    step = program
    for _ in range(3):
        step = exec_target(step)
        if step is None:
            break
        reals.add(os.path.realpath(step))
    return reals


def runs_firefox(program):
    """Return whether `program` is Firefox, or runs it by exec_target, as
    Debian's /usr/bin/firefox and KIOSK_FIREFOX do."""
    return any(os.path.basename(p) in FIREFOX for p in exec_chain(program))


def page_safe(page):
    """Return whether `page` can stand as a `page=` value of KIOSK_CONFIG
    and a string of Firefox's user.js: no control character, and no blank
    at either end, which Weston's parser would trim."""
    return (page == page.strip(" \t") and
            not any(ord(c) < 0x20 or ord(c) == 0x7f for c in page))


def kiosk_name(program):
    """Return the name the boot menu gives the kiosk's `program`.

    It is the Name= of the first desktop entry under APPLICATIONS, an
    Application not Hidden, whose Exec runs the same file, after links, as
    `program` or as a program that `program` runs by exec_target, followed
    three deep; else, or when that name is not printable ASCII of at most
    KIOSK_NAME_MAX bytes, the program's file name, its other characters
    made `_`.
    """
    reals = exec_chain(program)
    for d in APPLICATIONS:
        try:
            files = sorted(f for f in os.listdir(d) if f.endswith(".desktop"))
        except OSError:
            continue
        for f in files:
            path = os.path.join(d, f)
            try:
                keys = read_entry(path)
                words = split_exec(unescape(keys.get("Exec", "")))
            except Invalid:
                continue
            if (not words or keys.get("Type", "Application") != "Application" or
                    keys.get("Hidden") == "true"):
                continue
            target = resolve(words[0][0])
            if target is None or os.path.realpath(target) not in reals:
                continue
            name = unescape(keys.get("Name", "")).strip()
            if menu_safe(name):
                return name
    base = os.path.basename(program.rstrip("/")) or "program"
    base = "".join(c if " " <= c <= "~" and c != "\\" else "_" for c in base)
    return base[:KIOSK_NAME_MAX]


def set_kiosk_program(program, page=""):
    """Make `program` the kiosk's program, or clear it when it is "", and
    `page` the page of its Firefox, or clear it when it is "".

    Every `path=` line of KIOSK_CONFIG's [autolaunch] sections and every
    `page=` line of its [firefox] sections is taken off, a section left with
    nothing but blank lines goes too, and a new line opens the first section
    of its name, or a section added at the end; the other lines stay. The
    file is replaced by a rename.
    """
    try:
        with open(KIOSK_CONFIG, encoding="utf-8") as f:
            lines = f.read().splitlines()
    except FileNotFoundError:
        lines = []
    sections = []
    for line in lines:
        if line.startswith("[") or not sections:
            sections.append([line] if line.startswith("[") else [None, line])
        else:
            sections[-1].append(line)
    want = [("[autolaunch]", "path=", program), ("[firefox]", "page=", page)]
    placed = set(head for head, _, value in want if not value)
    out = []
    for sec in sections:
        head, body = sec[0], sec[1:]
        for name, key, value in want:
            if head != name:
                continue
            body = [l for l in body if not l.startswith(key)]
            if name not in placed:
                body.insert(0, key + value)
                placed.add(name)
            elif not any(l.strip() for l in body):
                head = False
        if head is not False:
            out.extend(([head] if head is not None else []) + body)
    for name, key, value in want:
        if name not in placed:
            if out and out[-1].strip():
                out.append("")
            out.extend([name, key + value])
    tmp = "%s.%d.tmp" % (KIOSK_CONFIG, os.getpid())
    with open(tmp, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    os.chmod(tmp, 0o644)
    os.replace(tmp, KIOSK_CONFIG)


def kiosk_menu():
    """Bring the boot menu's kiosk entry in line with KIOSK_CONFIG.

    The entry is there while the environment block's KIOSK_KEY names the
    kiosk's program, so this writes there the program's kiosk_name, or takes
    the key off when the kiosk is not offered or has no program, through
    `bootctl env`, and only when the block holds something else. Returns a
    line that says what it did, or None when it wrote nothing; a machine
    with no boot partition or no bootctl has no menu to write. Raises
    OSError when bootctl fails, its diagnostic in the message.
    """
    if not os.path.exists(BOOTPART) or not os.access(BOOTCTL, os.X_OK):
        return None
    program = kiosk_program() if "kiosk" in offered() else ""
    want = kiosk_name(program) if program else ""
    got = subprocess.run([BOOTCTL, "env", KIOSK_KEY], stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, universal_newlines=True)
    if got.returncode != 0:
        raise OSError(got.stderr.strip() or "bootctl env %s failed" % KIOSK_KEY)
    line = got.stdout.strip()
    have = ""
    prefix = "bootctl: %s: " % KIOSK_KEY
    if line.startswith(prefix) and line not in (prefix + "absent", prefix + "empty"):
        have = line[len(prefix):]
    if have == want:
        return None
    put = subprocess.run([BOOTCTL, "env", KIOSK_KEY, want], stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, universal_newlines=True)
    if put.returncode != 0:
        raise OSError(put.stderr.strip() or "bootctl env %s failed" % KIOSK_KEY)
    if want:
        return "the boot menu offers \"Rach2 showing only %s\"" % want
    return "the boot menu offers no kiosk"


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


def autologin():
    """Return the account of the automatic login, or None when the login
    window asks: root's saved setting, an empty one among them, else the
    image's."""
    for path in (AUTOLOGIN, AUTOLOGIN_DEFAULT):
        value = first_line(path)
        if value is not None:
            return value or None
    return None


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

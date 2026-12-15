# The user's power settings, which rach2-power(1) saves and rach2-idle
# reads: minutes without a key or the pointer before the screen turns off
# and before the machine powers off, and whether the screen locks with it.
"""The file of the power settings."""

import os

# Minutes, 0 for never; and whether the screen locks when it turns off.
DEFAULTS = {"screen": 15, "lock": 1, "off": 120}


def path():
    """Return the settings file of the account."""
    base = os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config")
    return os.path.join(base, "rach2", "power")


def pidfile():
    """Return where rach2-idle writes its pid."""
    return os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "rach2-idle.pid")


def load():
    """Return the settings, a missing or bad line at its default."""
    conf = dict(DEFAULTS)
    try:
        with open(path(), encoding="utf-8") as f:
            for line in f:
                words = line.split()
                if len(words) == 2 and words[0] in conf and words[1].isdigit():
                    conf[words[0]] = min(int(words[1]), 24 * 60)
    except OSError:
        pass
    return conf


def save(conf):
    """Write the settings and have rach2-idle take them."""
    os.makedirs(os.path.dirname(path()), exist_ok=True)
    with open(path() + ".new", "w", encoding="utf-8") as f:
        for name in sorted(DEFAULTS):
            f.write("%s %d\n" % (name, conf[name]))
    os.replace(path() + ".new", path())
    try:
        with open(pidfile(), encoding="utf-8") as f:
            os.kill(int(f.readline()), 1)
    except (OSError, ValueError):
        pass

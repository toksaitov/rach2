# The Unity Hub launcher's default, run before the Hub: the editor on Vulkan.
"""unityhub: give each project the Hub knows -force-vulkan among the
command-line arguments with which the Hub starts its editor.

Under the Universal Render Pipeline on OpenGL, Unity's editor draws the Scene
view's red in bands on Mesa's Intel drivers, the HD 4400's among them, and on
Vulkan it draws right (dev-log/92-apps/upstream.md). The Hub starts the editor
with the words that a project's "Add command line arguments" gives it, which
Hub 4 keeps in projectsInfo.json of its configuration directory, as
{"PATH": {"cliArgs": "WORDS"}}, and reads each time it opens a project. This
script adds -force-vulkan to the words of each project in the Hub's registry,
hub.db, whose words choose no graphics API, so that a project given
-force-glcore in the Hub stays on OpenGL. It changes nothing when the desktop
is drawn by Pixman, as a remote desktop without a render node is, since
Vulkan cannot present to it there, and it leaves a file it cannot read, or one
that holds a key twice, as it is.
"""

import json
import os
import re
import sqlite3
import sys
import urllib.request

ARGUMENT = "-force-vulkan"
# A word that chooses the editor's graphics API: -force-vulkan, -force-glcore
# and its versions, -force-gles, -force-opengl, -force-d3d11 and the rest.
API = re.compile(r"-force-(vulkan|gl|opengl|d3d|metal)", re.I)


def log(text):
    """Say what was done or why nothing was, in the program's journal."""
    print("unityhub: vulkan: " + text, file=sys.stderr, flush=True)


def registered(path):
    """Return the paths of the projects in the Hub's registry at `path`, or
    an empty list when there is none or it cannot be read."""
    if not os.path.exists(path):
        return []
    uri = "file:" + urllib.request.pathname2url(path) + "?mode=ro"
    try:
        db = sqlite3.connect(uri, uri=True, timeout=5)
        try:
            return [row[0] for row in db.execute("SELECT path FROM projects")]
        finally:
            db.close()
    except sqlite3.Error as e:
        log("%s: cannot read the projects: %s" % (path, e))
        return []


def pairs(items):
    """Make a JSON object of `items`, or raise ValueError when a key repeats,
    which the Hub's own store will not rewrite either."""
    keys = [key for key, _ in items]
    if len(set(keys)) != len(keys):
        raise ValueError("a key repeats")
    return dict(items)


def load(path):
    """Return the JSON object in `path`, an empty one when there is no file,
    or None when the file cannot be read as an object."""
    try:
        with open(path, encoding="utf-8") as f:
            info = json.load(f, object_pairs_hook=pairs)
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as e:
        log("%s: cannot read it: %s" % (path, e))
        return None
    if not isinstance(info, dict):
        log("%s: holds no JSON object" % path)
        return None
    return info


def main(args):
    """Give the registered projects -force-vulkan, as the opening text of
    this file says. Return the exit status: 2 for any argument, 0
    otherwise."""
    if args:
        print("usage: vulkan.py", file=sys.stderr)
        return 2
    if os.environ.get("WLR_RENDERER") == "pixman":
        return 0
    config = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    hub = os.path.join(config, "unityhub")
    projects = registered(os.path.join(hub, "hub.db"))
    if not projects:
        return 0
    path = os.path.join(hub, "projectsInfo.json")
    info = load(path)
    if info is None:
        return 0
    given = []
    for project in projects:
        entry = info.get(project, {})
        if not isinstance(entry, dict):
            continue
        words = entry.get("cliArgs", "")
        if not isinstance(words, str) or any(API.match(w) for w in words.split()):
            continue
        entry["cliArgs"] = (words.strip() + " " + ARGUMENT).strip()
        info[project] = entry
        given.append(project)
    if not given:
        return 0
    temporary = path + ".rach2"
    try:
        with open(temporary, "w", encoding="utf-8") as f:
            json.dump(info, f, ensure_ascii=False, indent=2)
            f.write("\n")
        if os.path.exists(path):
            os.chmod(temporary, os.stat(path).st_mode & 0o7777)
        os.replace(temporary, path)
    except OSError as e:
        log("%s: cannot write it: %s" % (path, e))
        try:
            os.unlink(temporary)
        except OSError:
            pass
        return 0
    log("gave %s: %s" % (ARGUMENT, ", ".join(given)))
    return 0


sys.exit(main(sys.argv[1:]))

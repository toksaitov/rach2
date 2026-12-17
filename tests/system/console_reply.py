"""Read a command's reply from a console shared with system messages."""

import base64
import shlex


def read_reply(machine, line):
    """Run a short shell command in a subshell and return its text and status.

    Use the machine's console reader and its existing wait rules. Encode the
    output in one marked line so multiline replies can be read as a whole.
    """
    machine.type(
        "(reply=$(eval " + shlex.quote(line) + " 2>&1); status=$?; "
        "encoded=$(printf '%s' \"$reply\" | base64 -w 0) || status=$?; "
        "printf '\\nRACH2_RE''PLY %s %s\\n' \"$status\" \"$encoded\")"
    )
    reply = machine.expect(r"(?m)^RACH2_REPLY ([0-9]+) ([A-Za-z0-9+/=]*)\n")
    return base64.b64decode(reply[2]).decode(errors="replace").strip("\n"), int(reply[1])

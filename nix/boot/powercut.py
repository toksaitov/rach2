"""powercut.py: what a power cut before each write of rach2-generation may leave.

The order of the writes is the promise of ../activation/rach2-generation.sh, and
the plans here are that order, written down apart from the script. A plan is a
list of steps, each the words of a command that reaches the disk, and the
records and pins that are on the disk once it has ended. check.py beside this
file and tests/system/generations/check.py stop a machine before each step of a
plan in turn, take its power away, and have `judge` compare what the next boot
finds with what the plan allows there.

A state is a dict of names to generations, None for what is not there: the
records `running`, `candidate`, `fallback` and `previous`, the pin of each as
`pin running` and so on, and `next`, the record that GRUB's block has the next
boot take, None for the image's own.
"""

import re

RECORDS = ("running", "candidate", "fallback", "previous")

# Typed at a shell, prints the record this boot took, and each record with its
# pin.
LOOK = (
    "echo \"booted:$(tr ' ' '\\n' < /proc/cmdline | sed -n 's/^rach2.generation=//p'):\";"
    " for n in running candidate fallback previous; do f=/etc/rach2/generation.$n;"
    " [ $n != running ] || f=/etc/rach2/generation;"
    " echo \"$n:$(cat $f 2> /dev/null):$(readlink /nix/var/nix/gcroots/rach2/$n)\"; done"
)

PINS_STEP = "sync /nix/var/nix/gcroots/rach2"
RECORDS_STEP = "sync /etc/rach2"
NEW_STEP = "sync /etc/rach2/.new"


def put(name, generation):
    """The steps that pin `generation` and then make it the record `name`."""
    return [(PINS_STEP, {"pin " + name: generation}), (NEW_STEP, {}),
            (RECORDS_STEP, {name: generation})]


def publish(generation):
    """The plan of publishing `generation`, with nothing armed before it."""
    return [("bootctl generation none", {}), ("sync -f /nix/store", {}),
            *put("candidate", generation),
            ("bootctl generation candidate", {"next": "candidate"})]


def rollback():
    """The plan of having the next boot try the fallback."""
    return [("bootctl generation fallback", {"next": "fallback"})]


def healthy(generation, before, taken):
    """The plan of recording that `generation` passed, which ran from the
    record `taken`, when `before` is the running generation's record. The
    health record is written before the candidate goes."""
    return [("bootctl generation", {}),
            *put("previous", before), *put("running", generation), *put("fallback", before),
            (NEW_STEP, {}), (RECORDS_STEP, {}),
            *([(RECORDS_STEP, {"candidate": None})] if taken == "candidate" else []),
            ("bootctl booted", {}), (RECORDS_STEP, {"previous": None})]


def look(said, names):
    """Read what LOOK printed, `said`, with `names` the generation of each store
    path; returns the record the boot took, None for the image's own, and the
    state. An unknown path stands for itself, so that no plan allows it."""
    found = dict((n, (a, b)) for n, a, b in re.findall(r"(?m)^([a-z]+):(.*):(.*)$", said))
    state = {"next": None}
    for name in RECORDS:
        record, pin = (names.get(path, path) or None for path in found[name])
        state[name], state["pin " + name] = record, pin
    return found["booted"][0] or None, state


def allowed(before, plan, step):
    """Return the set of values each name of a state may have when the power
    goes before step `step` of `plan`, counted from 1, or after the last one, in
    a machine whose state was `before`, all on the disk. What a sync has written
    is there, and what the next one would write may be. What bootctl would write
    is not, since it has not been run. A pin goes after its record, and no step
    waits for that."""
    may = {name: {value} for name, value in before.items()}
    for _, change in plan[:step - 1]:
        for name, value in change.items():
            may[name] = {value}
            if value is None:
                may["pin " + name].add(None)
    for words, change in plan[step - 1:step]:
        if words.startswith("sync"):
            for name, value in change.items():
                may[name] = may[name] | {value}
    return may


def judge(before, plan, step, name, taken, found):
    """Say what is wrong with the first boot after a cut, or return None: `name`
    started from the record `taken`, None for the image's own, and found the
    state `found` before anything judged it."""
    may = allowed(before, plan, step)
    (armed,) = may.pop("next")
    for key, values in may.items():
        if found[key] not in values:
            return "%s is %s and may be %s" % (key, found[key], " or ".join(map(str, values)))
    if taken != armed:
        return "the boot took the record %s and not %s" % (taken or "running", armed or "running")
    if name != found[armed or "running"]:
        return "%s started, and the record %s is %s" % (name, armed or "running",
                                                        found[armed or "running"])
    return None


def settled(before, name, found):
    """Say what is wrong with the state `found` once the boot of `name` after a
    cut has passed, or return None: `name` runs, the generation that ran when
    the command began is the fallback unless it is the one that runs, nothing
    else is recorded, each record has its pin, and no other pin is left."""
    want = {"running": name, "candidate": None, "previous": None,
            "fallback": before["fallback"] if name == before["running"] else before["running"]}
    for key, value in want.items():
        if found[key] != value:
            return "%s is %s after the checks and not %s" % (key, found[key], value)
        if found["pin " + key] != value:
            return "the pin of %s is %s and not %s" % (key, found["pin " + key], value)
    return None

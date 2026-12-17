"""events.py: read the events file that server.py writes for the browser
runners.

Usage:
  python3 -I events.py wait EVENTS FROM PID SILENCE [FD]
  python3 -I events.py pages EVENTS FROM TO STATE
  python3 -I events.py list EVENTS [FROM TO]
  python3 -I events.py renderer EVENTS
  python3 -I events.py failures EVENTS
  python3 -I events.py plays EVENTS FROM TO

`wait` reads EVENTS from line FROM until a `done` event, until the process
PID has ended, or until SILENCE seconds pass with no new line, and prints
`done`, `ended` or `silent` with the number of lines read in all. A page
posts a line as each page starts and ends, and a `tick` with its count of
subtests at the first subtest after 10 s, while the suite's harness ends a
page after 20 s with no subtest, so SILENCE ends only a browser that has
stopped. While a page of the WebGL suite runs, `wait` prints on stderr
`webgl: page INDEX URL: no result after N s, M subtests, the last event S s
ago` at N of 60 s and at each doubling of it, so that a run stopped from
outside names the page it was on and whether its subtests still advanced.
With FD, it writes `webgl: done: N pages` to that descriptor as each page's
result comes, N counting the results of the whole file, every browser's.

`pages` prints, for lines FROM to TO, one line a page of the WebGL suite,
`INDEX STATUS PASSED FAILED SKIPPED TIMEOUTS URL`; a page that started and
has no result is `crash` when STATE is `ended` and `hung` when `silent`.
`list` prints the length and SHA-256 of the first suite list in EVENTS, or
in its lines FROM to TO, `0 none` when there is none; `renderer` the record's
renderer lines; `failures` one line a failed or timed-out subtest that a
page's result names, `INDEX RUN MESSAGE`, RUN counting the page's results
from 1 and each run of white space in MESSAGE made one space; `plays` one
line a play of video.html, `REP WARM TOTAL DROPPED CORRUPTED SECONDS
WIDTHxHEIGHT ERROR`.
"""
import json
import os
import sys
import time


def read(path, start=0, stop=None):
    with open(path, encoding="utf-8") as f:
        lines = f.read().split("\n")
    complete = lines[:-1]  # the last part has no newline yet
    out = []
    for line in complete[start:stop]:
        try:
            out.append(json.loads(line))
        except ValueError:
            out.append({"kind": "garbled"})
    return out, len(complete)


def ended(pid):
    try:
        with open("/proc/%d/stat" % pid, encoding="ascii") as f:
            state = f.read().rsplit(")", 1)[1].split()[0]
    except (OSError, IndexError):
        return True
    return state in ("Z", "X")


# The first notice of a page with no result, in seconds; each later one
# comes at twice the time of the one before.
NOTICE = 60.0


def wait(path, start, pid, silence, fd=None):
    seen = start
    last = time.monotonic()
    run = {"page": None, "done": sum(1 for e in read(path, 0, start)[0] if e.get("kind") == "result")}

    def take(events, now):
        """Follow the page that runs through EVENTS, and count and write
        each result."""
        for e in events:
            kind = e.get("kind")
            if kind == "start":
                run["page"] = {"index": e.get("index"), "url": e.get("url"), "since": now,
                                 "subtests": 0, "notice": NOTICE}
            elif kind == "result":
                run["page"] = None
                run["done"] += 1
                if fd is not None:
                    os.write(fd, b"webgl: done: %d pages\n" % run["done"])
            elif kind == "tick" and run["page"] is not None:
                run["page"]["subtests"] = e.get("subtests", run["page"]["subtests"])

    while True:
        new, total = read(path, seen)
        now = time.monotonic()
        if total > seen:
            seen = total
            last = now
            take(new, now)
            if any(e.get("kind") == "done" for e in new):
                return "done", seen
        page = run["page"]
        if page is not None and now - page["since"] >= page["notice"]:
            print("webgl: page %s %s: no result after %d s, %s subtests, the last event %d s ago" % (
                page["index"], page["url"], now - page["since"], page["subtests"], now - last),
                file=sys.stderr, flush=True)
            page["notice"] *= 2
        if ended(pid):
            new, seen = read(path, seen)
            take(new, now)
            return "ended", seen
        if time.monotonic() - last >= silence:
            return "silent", seen
        time.sleep(0.5)


def pages(path, start, stop, state):
    events, _ = read(path, start, stop)
    running = None
    for e in events:
        kind = e.get("kind")
        if kind == "start":
            running = e
        elif kind == "result":
            print(e["index"], e["status"], e["passed"], e["failed"], e["skipped"], e["timeouts"],
                  e["url"])
            running = None
    if running is not None and state in ("ended", "silent"):
        print(running["index"], "crash" if state == "ended" else "hung", 0, 0, 0, 0,
              running["url"])


def failures(path):
    events, _ = read(path)
    runs = {}
    for e in events:
        if e.get("kind") != "result":
            continue
        runs[e["index"]] = runs.get(e["index"], 0) + 1
        for message in e.get("failures", []):
            print(e["index"], runs[e["index"]], " ".join(str(message).split()) or "-")


def first(path, kind, start=0, stop=None):
    events, _ = read(path, start, stop)
    for e in events:
        if e.get("kind") == kind:
            return e
    return None


def main():
    cmd, path = sys.argv[1], sys.argv[2]
    if cmd == "wait":
        fd = int(sys.argv[6]) if len(sys.argv) > 6 else None
        state, seen = wait(path, int(sys.argv[3]), int(sys.argv[4]), float(sys.argv[5]), fd)
        print(state, seen)
    elif cmd == "pages":
        pages(path, int(sys.argv[3]), int(sys.argv[4]), sys.argv[5])
    elif cmd == "list":
        e = first(path, "list", *[int(a) for a in sys.argv[3:5]])
        print("%d %s" % (e["count"], e["sha256"]) if e else "0 none")
    elif cmd == "renderer":
        e = first(path, "renderer")
        for c in (e or {}).get("contexts", []):
            print("renderer %s %s; %s; unmasked %s; vendor %s" % (
                c.get("context"), c.get("renderer"), c.get("version"), c.get("unmasked"),
                c.get("vendor")))
    elif cmd == "failures":
        failures(path)
    elif cmd == "plays":
        events, _ = read(path, int(sys.argv[3]), int(sys.argv[4]))
        for e in events:
            if e.get("kind") == "play":
                count = [("-" if e.get(k) is None else e[k]) for k in ("total", "dropped", "corrupted")]
                print(e["rep"], 1 if e["warm"] else 0, *count, "%.2f" % (e.get("currentTime") or 0),
                      "%sx%s" % (e.get("width"), e.get("height")),
                      (e.get("error") or "none").replace(" ", "_"))
    else:
        sys.exit("events: no command %s" % cmd)


if __name__ == "__main__":
    os.environ.setdefault("LC_ALL", "C")
    main()

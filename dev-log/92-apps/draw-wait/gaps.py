#!/usr/bin/env python3
"""gaps.py: the gaps between the remote desktop's pictures beside a load, in a
guest (task 6804).

Usage: python3 -I dev-log/92-apps/draw-wait/gaps.py DIR PROBE BIN PORT KEY \\
           SECONDS ROUNDS

DIR is a new directory for the records and PROBE rdp-probe, as for proof.py,
both whole paths, as KEY, root's key for the guest at PORT of this host. BIN
holds static pattern, gemforce, memload and sampler. Each of ROUNDS rounds shows
pattern's window for SECONDS beside gemforce, with 4 GiB or a quarter of memory
in a tmpfs, and keeps the client's log with the time of every picture, the
guest's kernel log and the sampler's lines; clock.txt has what to take from the
client's times to have the kernel's. No picture is compared: proof.py does that.
waits.py reads the records. The exit status is 0, or proof.py's for a step that
failed.
"""

import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import proof  # noqa: E402

NAMES = "labwc rdp-session rdp-connection pattern gemforce"


class Gaps(proof.Proof):
    """proof.py's desktop, with the pictures counted and not compared."""

    def compare(self, path, name):
        self.pictures += 1

    def clock(self):
        """Keep the difference of this host's clock and the guest's."""
        before = time.monotonic()
        up = float(self.command("cut -d' ' -f1 /proc/uptime"))
        middle = (before + time.monotonic()) / 2
        (self.state / "clock.txt").write_text("%.3f\n" % (middle - up))

    def round(self, i, seconds):
        """One round beside the load, and what the guest logged of it."""
        self.command("dmesg -C")
        out = self.field("pswpout", "/proc/vmstat")
        load = self.begin(f"{proof.PUBLIC}/gemforce {seconds} 2048", f"load-{i}.out")
        sampler = self.begin(f"{proof.PUBLIC}/sampler {seconds} 20 {NAMES}", f"sampler-{i}.out")
        gaps = self.look(seconds, f"round-{i}", False)
        load.wait()
        sampler.wait()
        (self.state / f"dmesg-{i}.txt").write_text(self.command("dmesg"))
        self.say("round %d: %d pictures, longest gap %.2f s, over 1, 2, 5 s: %s; swapped out %d pages" % (
            i, len(gaps), max(gaps or [0]), ", ".join(str(sum(g > k for g in gaps)) for k in (1, 2, 5)),
            self.field("pswpout", "/proc/vmstat") - out))


def main(args):
    if len(args) != 7:
        print(__doc__, file=sys.stderr)
        return 2
    state = Path(args[0])
    state.mkdir(parents=True)
    proof.PROGRAMS = proof.PROGRAMS + ("sampler",)
    g = Gaps(Path(args[1]), state, ["-i", args[4], "-p", args[3], "root@127.0.0.1"], "")
    g.bin = Path(args[2]).resolve()
    seconds, rounds = int(args[5]), int(args[6])
    try:
        g.open()
        g.idle()
        try:
            g.enrol()
            g.look(20, "open", False)
            g.begin(f"exec /run/as {proof.USER} env FIXED=1 {proof.PUBLIC}/pattern 3000", "pattern.out")
            time.sleep(3)
            gaps = g.look(8, "quiet", False)
            g.say("quiet: %d pictures, longest gap %.2f s" % (len(gaps), max(gaps or [0])))
            mib = min(4096, g.field("MemTotal") >> 12)
            g.command(f"mkdir {proof.PLACE}/fill && mount -t tmpfs -o size={mib + 64}m tmpfs {proof.PLACE}/fill "
                      f"&& {proof.PUBLIC}/memload fill {proof.PLACE}/fill/file {mib} 6793")
            g.clock()
            for i in range(rounds):
                g.round(i, seconds)
        finally:
            g.leave()
    finally:
        g.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

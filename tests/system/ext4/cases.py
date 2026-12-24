"""cases.py: what the cases of the ext4 suite ask of a cut beyond the rules
every cut must hold (cuts.py), and whether a run forced what its case is there
to force."""

import re

import volume


class Check:
    """What a case asks of a cut: nothing more, unless a class below says so.
    `cut` is the entry of the log before which the power went, and `want` the
    place in the run's history of the last transaction on the disk."""

    reads = volume.Reader

    def __init__(self, run):
        self.run = run
        self.linux = re.search(r"\bcut\.linux\b", run.words) is not None
        # Linux's ext4 chooses a new file's blocks when it writes them back,
        # and marks them unwritten until they are, unless both are turned off.
        self.late = (self.linux and "cut.fs=ext4" in run.words and
                     "nodelalloc,dioread_lock" not in run.words)

    def reader(self, img):
        """A reader of the replayed volume `img`."""
        return self.reads(img, volume.Volume(img), self.run.group, linux=self.linux,
                          late=self.late)

    def void(self):
        """Why the log of the run does not hold what the case is there to
        force, or None."""
        return None

    def void_after(self, cuts):
        """The same of the run's cuts, each (number, (C, F, kept))."""
        return None

    def before(self, reader, cut, want, orphans):
        """The faults of a volume once it was replayed, which `reader` reads,
        with `orphans` on its lists."""
        return []

    def after(self, reader, found, cut, want):
        """The faults of the volume once its orphans were ended, whose files
        are `found`."""
        return []


def find(run):
    """The check of the case that made `run`."""
    return Check(run)

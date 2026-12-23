# lists.py: give each line of the lists its file in the system being built.
#
#   python3 lists.py PATHS OUT LIST...
#
# PATHS names the store paths of the programs, one a line. A line of a LIST is
# a file's size in bytes, the runs of its pages, and its name: a path of the
# GNU root, which is kept as it is, or a file of the store without the digest
# of its store path. OUT/NAME, for each LIST named NAME, gets the lines whose
# file is there with that size, by its whole path, which holds the file for
# the reader. The others name another build's files, whose pages are not known;
# they are counted on stderr. A list with no file left is not written.

import os
import sys


def main():
    """Write the lists."""
    paths = {}
    with open(sys.argv[1]) as f:
        for path in f.read().split():
            paths.setdefault(os.path.basename(path)[33:], []).append(path)
    for source in sys.argv[3:]:
        out, gone = [], 0
        with open(source) as f:
            for line in f:
                size, runs, name = line.rstrip("\n").split(" ", 2)
                if name.startswith("/run/rach2-gnu/"):
                    out.append(line)
                    continue
                top, slash, rest = name.partition("/")
                found = [path + slash + rest for path in paths.get(top, [])]
                found = [path for path in found
                         if os.path.isfile(path) and os.path.getsize(path) == int(size)]
                out.extend("%s %s %s\n" % (size, runs, path) for path in found[:1])
                gone += not found
        name = os.path.basename(source)
        print("read-ahead: %s: %d files, %d left out" % (name, len(out), gone), file=sys.stderr)
        if out:
            with open(os.path.join(sys.argv[2], name), "w") as f:
                f.writelines(out)


if __name__ == "__main__":
    main()

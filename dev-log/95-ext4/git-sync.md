# Git after a loss of power

`git` can miss what it has just written after a loss of power, but only on a volume without a journal, and only under a name that is new there. With `core.fsync` set to `committed` no cut finds the fault any more. The price is a sync for each object that Git writes on its own, which `git add` of many files feels. The release of this milestone, whose installed volumes were ext2, had the setting in `/etc/gitconfig` of the GNU root and of the installed system; #7285 took it out with the change of the two root images to ext4, which does not have the fault, and [the GNU root's Readme](../../vendor/gnu/Readme.md#git-and-a-loss-of-power) says who still needs it. Taken on 2026-12-26 on the testing PC for task #7185, in QEMU with KVM, with Git 2.55.0 of the GNU root and Ubuntu's.

## What the fault is

Git writes an object, then the branch or the tag that names it, and syncs neither. What the disk holds of the two is up to the volume.

* **A branch moved over its older self, on ext2:** safe. The name takes the place of one that the disk has, and `ext2_dir_replace` first writes every older change when nobody has synced the renamed file.
* **A new name, on ext2:** the fault. A tag has none before it, and a branch has none after `git gc` or `git pack-refs` has put it in `packed-refs`. Such a name waits in memory with all else and goes out in no order, so a cut in the half minute behind it, inside a write-back, a `sync` or another program's, can leave the name and not the object.
* **Any name, on ext3 and ext4:** safe. The names are in the order of the journal, and a commit has the bytes of the new files first. A cut takes whole commits off the end.

| Volume and its writer | What Git did | With Git's defaults | With `committed` |
|---|---|---|---|
| ext2, Rach2 x86-64 | twelve commits, the branch packed before each and a tag on each | a name without its object at 22 or more of 3,365 cuts | none at 7,646 cuts |
| ext2, Rach2 i686 | the same | 24 or more of 3,366 | none at 7,640 |
| ext2, Rach2 x86-64 | twelve commits over an older branch | none at 2,608 | none at 5,886 |
| ext4, Rach2 | the first load | none at 1,000 | not run |
| ext3, Rach2 | the first load | none at 1,000 | not run |
| ext4 and ext3, Rach2 and Linux 6.12.107 | eleven tags, a sync behind each | none at 1,000 on each | none at 1,000 on each |

The judge stops soon after the first cut that fails, so the counts of failures are lower bounds. The first two rows are the case `tags` of `tests/run ext2cut`, which has the configuration that we ship; the defaults are `check.py --words cut.tags commits`.

## What the setting costs

The disk of the guest is in memory, with each request made 0.675 ms late, since the LENOVO takes 1.35 ms for a write and its flush. Milliseconds, the median of three rounds.

| Volume | `core.fsync` | `git add` of 1,000 files | The commit of them | A commit of 4 files | A rebase of 20 commits |
|---|---|---:|---:|---:|---:|
| ext4, Rach2 | Git's default | 91 | 14 | 15 | 105 |
| | `reference` | 60 | 1,061 | 30 | 774 |
| | `committed` | 5,843 | 188 | 72 | 905 |
| | `added` | 5,686 | 185 | 72 | 1,343 |
| | `committed`, `core.fsyncMethod=batch` | 5,547 | 170 | 81 | 940 |
| ext4, Linux 6.12.107 | Git's default | 113 | 24 | 14 | 95 |
| | `committed` | 5,790 | 176 | 63 | 564 |
| | `committed`, `core.fsyncMethod=batch` | 1,255 | 61 | 37 | 510 |
| ext2, Rach2 | Git's default | 87 | 118 | 138 | 3,337 |
| | `reference` | 93 | 126 | 146 | 3,970 |
| | `committed` | 13,795 | 404 | 166 | 4,290 |
| | `added` | 13,600 | 380 | 155 | 4,776 |
| | `committed`, `core.fsyncMethod=batch` | 23,697 | 622 | 264 | 4,485 |

* A clone and a fetch of 100 objects or more write one pack, which Git syncs by default, so they cost what they did.
* `reference` alone would not do. It syncs the branch and leaves the object to the volume, which on ext2 is the case that the driver's Readme leaves open: a program that syncs the renamed file and not the others it names. None of 6,789 cuts found it with Git. Why was not traced, since `committed` does not depend on it.
* `added` syncs the index as well, which a later `git add` makes again.
* `batch` has the objects wait for one flush together. It saves four fifths of `git add` on Linux and saved nothing on Rach2 when the table was taken, since `sync_file_range` was an `fdatasync` of the whole file, with the journal's commit and the disk's flush. Since `57453e8d17` it writes the file's data alone, as on Linux, and 1,000 files of 4 KiB with it and one `fsync` at the end take 200 ms on ext4 in place of 800, in a guest whose disk answers at once. Git was not timed again. The load `batch` of the power cuts, 250 cuts on each of ext3 and ext4, lost no file. `batch` also leaves the order of the names to a journal, so it is no way for ext2.

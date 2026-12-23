# Reading ahead of programs' files

The first start of a large program after a restart waits for the disk. `rach2-read-ahead` has the kernel read the parts of files that Firefox, Chromium, Visual Studio Code, IntelliJ IDEA, Steam and Blender read as they start, once an account has logged in, at the machine or over the remote desktop, and while nobody else uses the disk, so that the first start finds them in the page cache.

## Use

`nix/system/lenovo.nix` imports the module and sets `rach2.desktop.readAhead`. To turn it off, write `rach2.desktop.readAhead = false;` in `/etc/nixos/configuration.nix` and switch. [rach2-read-ahead(8)](../../man/man8/rach2-read-ahead.8) says when the program reads, when it gives way and what it writes to the journal.

## Results

In the desktop guest, whose disk gives 250 MiB a second, the first start after a restart had the disk read 4 to 22 MiB until the window of Firefox, Chromium, Visual Studio Code or Blender came, in place of 147 to 368, and Firefox, Chromium and Blender opened in some half of the time. IDEA gained about a tenth, less than its times scatter, and Steam nothing, since its window waits for its own client in the home directory. A start beside the reading had the disk read no more than a start alone. The six lists take 14 s after the login on a quiet host and fill 1.8 GiB of memory. [The study](../../dev-log/92-apps/read-ahead.md) has the figures and what was not measured.

On the Lenovo the lists take 11 s when nothing else uses the disk, and Chromium started one second after the reader came no later than without it, after 2.9 and 3.0 s, one start each; [the page on the rule](../../dev-log/92-apps/read-ahead-rule.md#on-the-lenovo) has them. [The start measurement](../../dev-log/92-apps/start-profile.md#the-reading-ahead) has what each program gains there.

## Interfaces

| File | What it gives |
|---|---|
| `default.nix` | `rach2.desktop.readAhead`, the lists of the programs the system has, the service `rach2-read-ahead` of each account's manager, and the entry in `/etc/xdg/autostart` by which each session of Xfce starts it |
| `read-ahead.c` | the program |
| `lists/` | for each program, the pages of the system's files that a cold start reads, in the order of the files' first reads |
| `lists.py` | gives each line of a list its file in the store of the system being built |

## Design

A list is made once, in a guest, and is part of the sources: neither the build nor the machine records anything. It names a file by its store path without the digest and with its size, so that a build of the same version finds it again under another digest. `lists.py` looks each up in the closure of the system's programs as the system is built, and leaves out a file of another size or one with several distinct matches. The GNU root, where Chromium is, is no part of the store, so the program compares the sizes of its files as it opens them. Each file's open is confined to its respective root, and cannot follow a link out of it.

The pages are those that Rach2 reads, and the order is that of Linux, whose tracepoint of the page cache names each page as it comes in; Rach2 has no such trace. Linux itself reads more for the same start, since its readahead around a fault in a program's text is larger. Pages that the desktop has in memory after a login are in no list.

Rach2's disk queue keeps an I/O priority and does not order by it, so a priority alone would not keep the program out of another's way. It asks for 128 KiB at a time, looks at `/proc/diskstats` until the disks have no request in progress, and compares what they read meanwhile with what it asked for. What it asked for includes the blocks that map the file, 4 KiB each, and 128 KiB for the one that follows the block read last, where the kernel's cache of the disk's blocks reads a run. In each half second the reader allows 32 KiB of reads beyond that and 128 KiB of writes; a small write can also read the file's metadata. It rests while either amount is exceeded. Each half-second rest ends when both allowances hold, no request is in progress and the rest ended on time.

It asks with `POSIX_FADV_WILLNEED` and reads no page itself, since a read brings more than it asks for. `POSIX_FADV_RANDOM` keeps the kernel from reading ahead of a page that memory lacks, and not of a page in memory that carries the mark of an earlier reading ahead, as a program leaves one in each file that it read from the start and closed. A read that meets the mark starts the next 128 KiB and marks their first page, so each further read starts another 128 KiB, on Rach2 as on Linux. A reader that takes those for its own takes for its own, too, the reads of a program that makes one every few milliseconds, and reads its whole list beside it. `POSIX_FADV_WILLNEED` starts the reads of the pages that memory lacks, follows no mark and leaves none, so that what the disks read beyond the request is another program's. Two things still hide such reads: the pages asked for that memory had, for as much as they hold, and the open of a file, whose reads count for nobody. The [guest measurements](../../dev-log/92-apps/read-ahead-rule.md) give the counts which led to these rules.

A request ends 20 ms late when others keep the disk busy, and a rest of its own when they keep the processors busy, and both make it rest. In the idle class it runs only when a processor is free, and the kernel does not take a processor from a thread inside a system call, so on a busy machine a request could hold the file system's lock while it waits for one. The service has the idle classes of the processor and of the disk besides; the second counts on the reference, Linux. The accounts share a lock in `/run`, so one service runs at a time. The program ends two minutes after its start, whatever it has read by then, and systemd allows five seconds for its stop.

It samples free memory before each file and after each MiB asked for, and stops when less than a quarter is free. An allocation between samples may cause reclaim. A page read ahead joins the ordinary file cache, whose reclaim order also depends on its other pages' use.

## Updating

A list goes out of date with the version of its program. `lists.py` counts the files it left out on stderr and in the list, and the reader reports the count again when it runs. A build with the same name and size may still contain different pages. To make the lists anew, after nixpkgs' lock or the GNU root has moved, use [`lists.sh`](../../dev-log/92-apps/read-ahead/lists.sh) of the study that made them, whose head says what each step needs:

```sh
sh lists.sh record GUEST firefox chromium code idea steam blender
sh lists.sh desk GUEST
sh lists.sh cold GUEST firefox chromium code idea steam blender
sh lists.sh join SYSTEM firefox chromium code idea steam blender
```

A program is added by its list, made in the same way under the name of its menu entry, and a line in `programs` of `default.nix`.

## Limits

* IDEA's list ends at the window of JetBrains' User Agreement, which the study's account had not accepted. What IDEA reads to open a project is in no list.
* Steam's own client, which it downloads into the home directory, is in no list: the lists name no file of an account.
* The lists were made with software drawing. A program that starts on a GPU reads that GPU's driver besides.
* A program that keeps the disk moving, such as a download, holds the reading off. Beside one that wrote 2 MiB each half second the two minutes were enough for some 500 MiB, the list of Firefox and most of that of Chromium. What is left unread the first start reads itself, as it does without the reading.
* The reading does not begin at the login window, since a machine where nobody logs in has no use for it.

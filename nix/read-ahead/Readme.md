# Reading ahead of programs' files

The first start of a large program after a restart waits for the disk. `rach2-read-ahead` reads the parts of files that Firefox, Chromium, Visual Studio Code, IntelliJ IDEA, Steam and Blender read as they start, once an account has logged in, at the machine or over the remote desktop, and while nobody else uses the disk, so that the first start finds them in the page cache.

## Use

`nix/system/lenovo.nix` imports the module and sets `rach2.desktop.readAhead`. To turn it off, write `rach2.desktop.readAhead = false;` in `/etc/nixos/configuration.nix` and switch. [rach2-read-ahead(8)](../../man/man8/rach2-read-ahead.8) says when the program reads, when it gives way and what it writes to the journal.

## Interfaces

| File | What it gives |
|---|---|
| `default.nix` | `rach2.desktop.readAhead`, the lists of the programs the system has, the service `rach2-read-ahead` of each account's manager, and the entry in `/etc/xdg/autostart` by which each session of Xfce starts it |
| `read-ahead.c` | the program |
| `lists/` | for each program, the pages of the system's files that a cold start reads, in the order of the files' first reads |
| `lists.py` | gives each line of a list its file in the store of the system being built |

## Design

A list is made once, in a guest, and is part of the sources. It names a file by its store path without the digest and with its size, so that a build of the same version finds it again under another digest. `lists.py` looks each up in the closure of the system's programs as the system is built, and leaves out a file of another size, whose pages are not known. The GNU root, where Chromium is, is no part of the store, so the program compares the sizes of its files as it opens them.

The pages are those that Rach2 reads, and the order is that of Linux, whose tracepoint of the page cache names each page as it comes in; Rach2 has no such trace. Linux itself reads more for the same start, since its readahead around a fault in a program's text is larger. Pages that the desktop has in memory after a login are in no list.

Rach2's disk queue keeps an I/O priority and does not order by it, so a priority alone would not keep the program out of another's way. It reads 128 KiB at a time, waits for each read, and compares what the disks read since its last look, in `/proc/diskstats`, with what it asked for. More than that is another program's, and it then rests until the disks have. The service has the idle classes of the processor and of the disk besides; the second counts on the reference, Linux.

It reads into free memory alone. A page read ahead and never used is a page of the cache like any other, the first to go when memory is wanted, but one that pushed out another page would have cost something; so it stops at a quarter of the memory free.

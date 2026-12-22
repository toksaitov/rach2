# Case 1 on a view of the home directory

[Issue #6778](https://github.com/toksaitov/rach2/issues/6778): case 1 of the memory list's acceptance starts its four programs in an account that is in use. It now runs them on a throwaway view of the home directory, with the loopback for a network, and compares the real one with its state at the start on every way out. [`tools/lenovo/memaccept/Readme.md`](../../tools/lenovo/memaccept/Readme.md) says how; this page has the proof, which ran on 22 December 2026 in QEMU alone. Nothing of it ran on the LENOVO.

## The proof

[case1-view/prove.sh](case1-view/prove.sh) boots the NixOS system of `nix/system` with the desktop and the memory settings in a guest of 4 GiB with a swap disk of 4 GiB, and makes up a home directory of some 2,050 files, all dated 2026-12-01 ([home.sh](case1-view/home.sh)). Its four programs are stand-ins ([standin.py](case1-view/standin.py)) that write in the home in every way a program does: new files, a write at a file's end, a rename over a file, a removal, a mode, a time, a write through a shared mapping, and a daemon in a session of its own that writes on after its parent ended. Each also tries what the view must refuse, and prints `ok` or `BAD`: the real home by its other path, `/data`, the network, a name's lookup, the system's bus and the session's.

Beside the case's own comparison, [manifest.sh](case1-view/manifest.sh) lists the real home before and after: each name with its type, mode, owner, size, times of writing and change, inode, links and target, and each file's SHA-256. Case 1 ran for 90 s with a tmpfs of 512 MiB and a cycler of 3500 MiB. A run that is stopped passes only when all four stand-ins are running at that moment, each with its window. The kernel was the one put together for the trial on the LENOVO: `8618f9db1` with the repairs of the swap cache and of the socket diagnosis.

| Run | The case's comparison | The manifest | Left behind | Verdict |
|---|---|---|---|---|
| to the end | 0 of 2059 files | the same, 4089 lines | nothing | the case passes: four programs alive, swap used, no kill |
| SIGTERM at 45 s | 0 of 2059 | the same | nothing | pass |
| SIGKILL at 45 s, so that `clean` ends the view | 0 of 2059 | the same | nothing | pass |
| the owner logs in at 45 s | 0 of 2059 | the same | nothing | pass, `accept.sh` ends with 3 |
| a program outside the view writes one file of the real home | 1 of 2059 | differs in 1 line | nothing of its own | the case fails by that file, as it must |

The real client of Steam, installed in the made-up home, then took its stand-in's place in one more run to the end. All four programs were alive after the 90 s with the loopback alone, 0 of 39,573 files were written, and the manifest of 72,923 lines was the same. A longer look at the client alone, 300 s with the loopback alone, had it check its own files and start no web helper, so what the client does after its sign-in window is not in the case's load. Both ran on a kernel that also takes buffers back for its heap.

The case's line is:

    memaccept: case 1: view: written: 0 of the real home's 2059 files are newer than the start

and, when a file was written:

    memaccept: case 1 workload: FAIL: view: written: 1 of the real home's 2059 files are newer than the start; ...

Case 6 started the real client of Steam on an empty home directory with the guest's network. It downloaded and installed itself, and its sign-in window came at 500 s. The 32-bit program that downloads it held at most 3 connections. The client itself, which is 64-bit, held 9, 8, 2, 1, 1 and 1 in the six readings that followed. The programs' writes took 3.3 GB, and the real home was as before.

## What differs in the load

* Indexing: a fault, an open and a name's lookup in the home directory pass the overlay's locks beside ext2's, and the first write to a file there copies the whole of it to the scratch and syncs it. A program that rewrites its index at each start meets that each time, since the scratch begins empty.
* Memory: a file so copied is in the page cache twice for a time, and the view's `/tmp`, `/var/tmp` and scratch are on `/data`.
* With no network, whatever the programs fetch at their start is left out.
* The projects, the 1800 s, the tmpfs and the cycler are as they were. Case 6 runs after case 1 and before case 2, outside the timed load.

## Faults met

* `/proc/net/tcp` and the socket diagnosis listed no connection in a network namespace other than the first, so that Steam's client there refused its own web helper, which it looks up by that list. The tables now go by their reader's namespace and a dump by its socket's, as in Linux; `machine.procfiles.applets` checks both tables and both dumps from both sides, on i686 and x86-64.
* The editor's runner left its scratch in `/run` when a FUSE mount of the desktop's outlived its daemon. It now unmounts what is left there first.
* A case that was killed left its programs holding the SSH connection, and `accept.sh` waited for it without end. The case's watcher now ends the view then.
* On a guest of 4 GiB the kernel heap's region, 508 MiB, filled while Steam's client installed itself, with 1.2 GiB of memory free: the buffer cache held 254 MiB of it and gave nothing back, and the heap refused socket buffers, connections and the readers of the kernel's log for seconds at a time. `memload kmsg`, which one such refusal had ended, now waits and reads again. The kernel's side of it is a change of its own.

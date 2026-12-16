# Four waits of the user test

The user test in QEMU (#6208) met four waits that small files and their flushes explained in part. This is each of them measured again on two kernels, what is left, and what it waits for (#6334).

## How

The disk is the user test's installed disk at a40b8d6c4, prepared by `prepare.sh` and shut down. Each start had an overlay of its own on it, 4 processors, 8 GiB and KVM on the testing host, and did the four things once, by keys and pointer, in the order of [the plan](user-test.md): the first login, Writer opened and saved, Calc opened and a key typed into a cell, Impress opened and its one slide saved, and the container as `test`. The starts alternated between the kernels, five each. The end of a wait is read from the screen: the panel drawn, the title with the file's name, the digit in the cell. The container is timed by the guest's clock. QEMU counted the flushes and the writes.

* Before: the kernel of a40b8d6c4.
* After: the same with `task/6321` at eca75fddf merged in, which brings #6317 and #6323 too.
* Free flushes: the kernel after, with QEMU's `cache.no-flush=on`, so that a flush is answered at once. What is left is the processor's.

QEMU started the kernels itself, not through GRUB. The host ran other work at a load of 9 to 58, and a flush took 10 to 20 ms, so the counts say more than the seconds.

## Results

The middle of five, with the least and the most, then the flushes.

| Wait | User test | Before | After | Free flushes |
|---|---|---|---|---|
| A new presentation saved, Save As | 4.6 s, 224 | 3.3 s (3.1 to 4.4), 196 | 1.3 s (1.1 to 1.5), 22 | |
| First login, Enter to the panel | 12 to 16 s | 3.7 s (3.4 to 4.9), 222 | 4.2 s (3.5 to 7.4), 172 | 2.7 s (2.2 to 3.2) |
| `docker run --rm busybox:1.37 true` | 7 to 12 s, 730 | 4.5 s (3.8 to 7.1), 266 | 5.4 s (4.0 to 5.8), 266 | 1.5 s (1.1 to 2.7) |
| The first key in a cell of Calc | 0.4 to 0.8 s, 43 | 0.84 s (0.72 to 1.08), 45 | 0.05 s (0.04 to 0.07), 0 | |

The repairs cure the save and the key. They change neither the login nor the container by more than the host's noise.

## What the rest waits for

A copy of each kernel logged the stack of every request that flushes the disk; its count matched QEMU's to within one.

* The save needs Writer and Calc open before it to be slow: LibreOffice then draws its icons again, each through a temporary file. With Impress alone it sent 21 to 36 flushes on either kernel.
* The container: 258 flushes, 173 of them containerd's and 83 dockerd's. Some 230 are in their own `fsync` and `fdatasync` calls: 81 end a call, 78 go before a block that has to follow another, and 56 come between two passes of one sync, so that a sync takes nearly three. 18 are in renames. #6321 has the trace.
* The login: without flushes it takes 2.7 s, the processor's, for the compositor, the panel and its plugins. The flushes add some 1.5 s. Of 172, the compositor's shader cache sent 54, one for each file that Mesa writes beside its place and renames into it, xfce4-notifyd 36 for its new database, the journal 26, gnome-keyring 23 and dconf 22. On the kernel before, xfdesktop sent 83 where it now sends 2.
* The 12 to 16 s of the login came back once, 15.0 s in a trial start with the kernel after, and 4.2 s of it were flushes. 9 s passed before the login window closed, and in that start the login window's session used 5.4 s of processor where it used 1.6 to 2.2 s in quick ones: the busy host, and not the keyring, which took 1.5 s at most.
* The user test's 730 flushes of a container did not come back, neither in a fresh machine nor after the steps of U9 before it, 264.

## What was repaired here

* `nix/desktop/` has Mesa keep its shader cache in a database, which renames nothing. Five pairs of first logins, in turn: the panel after 4.8 s without and 4.2 s with it, sooner in each pair by 0.3 to 0.9 s, with 44 to 62 fewer flushes.
* `nix/compat/` gives every vendor's program GTK's settings schemas. LibreOffice, started by the user's systemd and not from the panel, ended at Save As, on either kernel, since GTK found none.

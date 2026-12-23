# Fix-up 2026-12-23-leftovers

The owner ordered this fix-up of the release 5abdd7f231 on the evening of 22 December: the sound that stops at each press of a volume key, and as many of the faults left over from the release as the night allowed. On the morning of 23 December the owner added the slow starts of programs, which a second install of the same fix-up is to bring. This file records the first install. Times are UTC+6.

## Commits and digests

* BASE is `c3f9fc4215`, master after the release 5abdd7f231.
* `58310f9c65` is the commit that was tested and is installed on the LENOVO since 07:30 on 23 December.
* Its x86-64 kernel: `698c5e7fb443f987af568cf8ba17c5dc9b52565eec49bc9e64b4ca242e276413`, in the candidate and the fallback slot.
* Its system: `32cf2zjg85yyd3ihvlnp87a7agbb6hpg`. The way back is `jvx87vp0`, the release's.

## Changes

* Four ways in which a store to memory could be lost: a flush that reclaim had yet to make when munmap, madvise, mprotect, mremap or fork changed the page (`8e610f44da`); a page of zeros that reclaim took while another thread read it (`de3741f024`, `341e049fef`); fork's and mremap's plain write over an entry that the processor was marking dirty (`5954a61730`, `58310f9c65`); and a copied page that could be stored to before every processor had dropped the old one (`bd073c4071`).
* labwc starts its programs with vfork, so that a volume key no longer copies the map of its memory while the sound waits (`49a99166ed`).
* Reclaim leaves the remote desktop's i915 buffers to its last pass (`edf4534bb9`, `b2522b4511`).
* Blender's Python modules are compiled when its package is built (`0394d474a6`), and Steam's container sees the system's locales (`09f96d49af`).
* A page of a mapped file that cannot be read ends in SIGBUS (`34ea674176`).
* The write of the i915 driver's watermarks before the panel fitter was tried and taken back, since it changed nothing in 40 runs of 40 (`83c14ce62e`).

## Checked

* Both kernels link, the hooks passed on each commit, and `58310f9c65` starts in QEMU by UEFI, the plain restart back included.
* 55 named cases of the memory manager on each architecture, and its lists for swap, zap and mremap, on the plain kernels and on the lock checker's.
* Each lost store was forced on the old kernel and is gone on the new one, on both architectures. The readers of the last two repairs were two others than their writer.
* The price of the copied page's second write: 1336 ns before and 1341 ns after for one thread on x86-64.
* On the LENOVO, memory cases 2 to 5 at `58310f9c65` or the kernel before it, without `rach2.noncq`: a stall ended by the rule after 20.0 s, three runaways ended alone, 1,299,200 pages read back three times with none bad.
* On the LENOVO, case 1 at `58310f9c65` with `rach2.noncq`, from 06:49 to 07:24: four programs computed to the end, swap in use was at most 7.7 GiB, and 963 logins had medians of 0.71 s before the filler and 1.17 s with it, 2 of them over 2 s and the longest 2.20 s. The case printed FAIL. The testing host had no internet from 06:56:00 to 06:56:37, and one login of 36.03 s, one remote desktop connection and one ping gap of 34.52 s fell into that time. The LENOVO's log has the login accepted after 0.4 s, and a second machine's ping of it, four a second, has no gap over 0.3 s there.
* Logins on the two kernels in guests, turn about, 600 a side with memory short: medians 0.206 s on 5abdd7f231 and 0.204 s on `58310f9c65`, the longest 1.05 and 1.44 s.
* On the LENOVO, a tone of 20 presses of the volume key missed 16 and 18 periods before the change and none after it.
* On the LENOVO, one start of each right after a restart, before and after: Blender 4.82 and 2.43 s, Steam to its sign-in window 22.2 and 17.98 s.
* The install, its undo and a power cut before each of its writes in a UEFI guest, 77 walks.
* After the install: the health checks, no failed unit, `e2fsck -fn` of partitions 3 and 6 with status 0, and the boot line read back.

## The word rach2.noncq

The LENOVO's boot line keeps `rach2.noncq`, on purpose, so the disk serves one command at a time. Case 1 failed twice without the word, by one login each: 3.06 s of 959 logins, and 3.25 s in a run that two machines timed at once. The limit is 3 s. In both the processors were full, and in the second the disk was idle. Without the word reclaim wrote half as much again to swap. Whether the word or chance made the two logins slow is not shown. The disk itself did well without it: 2,048 blocks read back right twice, after 1.56 million commands that overlapped. The second install is to take the word off once the logins allow it.

On 22 December the release was meant to drop the word. `tools/flow/bootwords.sh` carried it along, and nobody read the line.

## Not checked, owed to the next end

* The suites, the host tests as a whole, `tests/run style` and the review by Codex of `c3f9fc4215..58310f9c65`.
* The i686 system as a whole. Its kernel ran the named cases only.
* The volume keys with a game's sound, which waits for the owner.
* One gap of 3.90 s in the LENOVO's network at 03:47, in a run of case 3 on an earlier kernel of this fix-up. It did not come back in four later runs of the case, and its cause is not known.

## Found and not repaired here

* Two renames at the same moment, of a directory and of one inside it, on a volume with a mount, lock each other out until a restart. The release has the fault too. The first repair could stop the kernel and was taken back.
* A page with a second reference that another call replaces, `later/page-private`.
* Root's 0 in khugepaged's `scan_sleep_millisecs` hangs the machine, `10e6121f8`.
* A power off from the kernel's debug shell can hang, `later/held-block`. An installed system does not use that way.

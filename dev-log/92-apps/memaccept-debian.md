# The memory list's acceptance on the Lenovo's Debian

Task 6630 runs the memory list's acceptance, [`tools/lenovo/memaccept`](../../tools/lenovo/memaccept/Readme.md), against Debian 13 on the Lenovo's entry 5, so that each figure the list's trial (task 6628) reports on Rach2 has Linux's beside it, from the same machine and the same loads. The owner kept Debian on entry 5 at 18:23 on 19 December to compare performance. Debian keeps its own settings: swappiness 60, page-cluster 3, watermark_scale_factor 10, zswap off and no killer in user space, as its image has them. The steps are on task 6630's issue.

## What the machine allows

Read from the Lenovo on 20 December, with `debugfs` and `dumpe2fs` from the installed system, which changed nothing:

* Entry 5 is a 32 GiB ext4 with 4.2 GiB free, 2.9 GiB of it outside the blocks kept for root. A 16 GiB swap file does not fit there, so Debian swaps on entry 7, the 16 GiB partition labelled `swap` that task 6590's step carves from entry 3 in a Debian boot. The reference runs in that boot, after the carve, or in a later Debian boot once entry 7 exists. `swapon` and `swapoff` write no header, and the step checks the label after.
* The run's directory is under `/var/tmp` on entry 5, so case 2's files take what its free space allows, about 6% of the stall's memory where Rach2's `/data/trial` gives 50%. `accept.sh -s` gives Rach2's run the same share for the comparison.
* Debian has no Tailscale, and its root takes one key, written on 8 November, which is none of the team's; 88-9c's session worked it through `mac.sh` on 9 December. The step runs from the Mac over the LAN, as every Debian session has, checks before the reboot that Debian's root takes the key `tools/flow/machine_key.sh` names, and runs its probes from the Mac. Rach2's figures to set beside these come from a run from the Mac too.
* The owner's programs are not on Debian, so case 1 runs its loads alone, `-u -`.
* The installed system is NixOS on Rach2's kernel, whose Rach2 `bootctl` is `rach2-bootctl` and which has no `loopctl`. `debian-ref/bootpart.sh` uses `rach2-bootctl` and `losetup` there, and `mac.sh` takes the lock for the step's own card, `CARD`.

## Checks in QEMU

* Every case ran against `debian.sh`'s Debian 13 guest, the Lenovo's kernel 6.12.115 with 4 GiB of memory and a 4 GiB swap disk, with `-u - -d /var/tmp -w 120`; the memaccept Readme's Results has the table. A second run logged in to the guest as a user during case 1, which stopped the run with exit 3 and removed its directory. A third ran cases 2, 3 and 5 with `-s 20`.
* Cases 2 to 5 and the next boot ran against `guest.sh`'s os-real guest on task 6626's kernel, to see the changed scripts on Rach2: setup named the kernel `rach2`, and every verdict carried the kernel's counts. Case 2 had no stall kill, with PSI full 104.9 s of 212 s, and case 5 found no `mem_lock`; case 4 passed in 9.5 minutes with the guest's disk on the testing host's loaded disk, and the next boot and `e2fsck -fn` passed. That kernel was not compared with the milestone head's.
* In that case 2, a read of `/dev/kmsg` into memload's buffer failed with EFAULT, with 1.9 GiB of swap free, and ended the copier of the kernel's log, which a case reads its kills from. The copier now locks its pages and counts such a read as lost records; case 3 then passed in the same guest with memload built by the guest's `cc`.

## Results

On 20 December, from the Mac, in the Debian boot of task 6590 right after its carve of entry 7, with `accept.sh run -x rdp -u - -d /var/tmp -w 900`. Setup read `kernel: linux`, Debian 13's 6.12.115+deb13.1, `/dev/sda5` at `/`, 16272964 kB of memory and entry 7 as the one swap area, 16777212 kB at priority -2, with Debian's settings as above and no killer in user space. The run took 24 minutes and exited 1, as expected: cases 2 and 5 fail on Linux by design. Case 1's loads passed; its verdict reads FAIL only because the remote desktop probe was left out, Debian having none. Every case's ping and SSH probes were answered: no ping lost and no SSH probe failed. Case 4's last part, `e2fsck -fn` on entry 5 from the installed system after the boot back, exited 0. The run's directory is `build/runs/memaccept-debian-6630` of the main checkout.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | allocstall | pgsteal kswapd, direct | Ping, longest gap | SSH, longest | OOM kills |
|---|---|---|---|---|---|---|---|---|---|
| 1 workload | loads PASS | 906 s | 0.0 s, 0.0 s | 0, 0 | 0 | 0, 0 | 0.21 s | 0.19 s | none |
| 2 stall | FAIL by design | 201 s | 54.7 s, 52.1 s | 1750403, 5017434 | 2670 | 4136288, 1312080 | 0.21 s | 2.11 s | none |
| 3 exhaust | PASS | 182 s | 71.4 s, 70.3 s | 766, 12558383 | 14136 | 6633161, 5975740 | 0.21 s | 1.53 s | 3 |
| 4 data | PASS | 91 s | 19.2 s, 18.9 s | 379201, 2934887 | 3819 | 1626283, 1314280 | 0.21 s | 1.12 s | none |
| 5 lock | FAIL by design | - | - | - | - | - | 0.21 s | 0.19 s | - |

* Case 1: the cycler swept its 4 GiB 58879 times and the 2 GiB in tmpfs read back with no bad page; nothing went to swap, and MemAvailable stayed at 9535592 kB or more.
* Case 2: 23836 MiB in 4 workers, 6% of it files, ran 60 s and wrote 19863 MiB, its slowest worker touching 2627 pages in 5 s; Linux killed nothing, as it has no stall rule, and 12280144 kB of swap was still free at the end.
* Case 3: in each of three rounds the kernel's OOM killer chose the runaway alone, `memload` holding 31744 MiB with 15.9 GB resident, 60.5 s, 60.2 s and 58.3 s after the round began. sshd and journald lived through it.
* Case 4: 4965 MiB in five kinds read back with no bad page after two rounds out to swap and after `swapoff`, which left 47184 kB to bring in.
* Case 5: Debian's kernel has no `mem_lock` and no big lock in `/proc/stat`. Its counts since the boot, over 1497 s: PSI some 145.3 s, full 141.4 s, pswpin 2130571, pswpout 20510704.

Rach2's figures, to set beside these, are task 6628's run of the same cases on the Lenovo; it has not run yet. Its case 2 has 50% files where this one had 6%, as above.

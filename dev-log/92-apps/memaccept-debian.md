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

None yet: the step waits for task 6628 and the manager's go.

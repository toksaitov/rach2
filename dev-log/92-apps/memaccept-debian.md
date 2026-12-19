# The memory list's acceptance on the Lenovo's Debian

Task 6630 runs the memory list's acceptance, [`tools/lenovo/memaccept`](../../tools/lenovo/memaccept/Readme.md), against Debian 13 on the Lenovo's entry 5, so that each figure the list's trial (task 6628) reports on Rach2 has Linux's beside it, from the same machine and the same loads. The owner kept Debian on entry 5 at 18:23 on 19 December to compare performance. Debian keeps its own settings: swappiness 60, page-cluster 3, watermark_scale_factor 10, zswap off and no killer in user space, as its image has them. The steps are on task 6630's issue.

## What the machine allows

Read from the Lenovo on 20 December, with `debugfs` and `dumpe2fs` from the installed system, which changed nothing:

* Entry 5 is a 32 GiB ext4 with 4.2 GiB free, 2.9 GiB of it outside the blocks kept for root. A 16 GiB swap file does not fit there, so Debian swaps on entry 7, the 16 GiB partition labelled `swap` that task 6590's step carves from entry 3 in a Debian boot. The reference runs in that boot, after the carve, or in a later Debian boot once entry 7 exists. `swapon` and `swapoff` write no header, and the step checks the label after.
* The run's directory is under `/var/tmp` on entry 5, so case 2's files take what its free space allows, about 6% of the stall's memory where Rach2's `/data/trial` gives 50%. `accept.sh -s` gives Rach2's run the same share for the comparison.
* Debian has no Tailscale, and its root takes one key, written on 8 November, which is none of the team's; 88-9c's session worked it through `mac.sh` on 9 December. The step runs from the Mac over the LAN, as every Debian session has, checks before the reboot that Debian's root takes the key `tools/flow/machine_key.sh` names, and runs its probes from the Mac. Rach2's figures to set beside these come from a run from the Mac too.
* The owner's programs are not on Debian, so case 1 runs its loads alone, `-u -`.
* The installed system is NixOS on Rach2's kernel, whose Rach2 `bootctl` is `rach2-bootctl` and which has no `loopctl`. `debian-ref/bootpart.sh` uses `rach2-bootctl` and `losetup` there, and `mac.sh` takes the lock for the step's own card, `CARD`.

## Results

None yet: the step waits for task 6628 and the manager's go.

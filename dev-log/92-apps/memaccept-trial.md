# The memory list's trial on the Lenovo

Task 6628 boots the milestone head's kernel once on the Lenovo, from the candidate slot, on the installed root, gives that boot the memory list's settings, and runs the list's acceptance, all five cases of [`tools/lenovo/memaccept`](../../tools/lenovo/memaccept/Readme.md), from the testing host over Tailscale. The owner approved the list on 19 December with the Lenovo trial of the whole list against its acceptance, before the fresh install. The steps are [`memaccept-trial/trial.sh`](memaccept-trial/trial.sh), run from the task's worktree.

## The boot's settings

The installed root, af6bf17e5, predates `nix/memory` (task 6590), and its kernel refuses a swap file. [`memaccept-trial/settings.sh`](memaccept-trial/settings.sh) gives the trial boot what the module gives an installed system, as far as a running system takes it, and the boot back to the release has none of it:

| Setting | On the trial boot |
|---|---|
| swap at priority 10 | a 16 GiB file of zeros at `/data/trial/6628/swapfile`, which `stage` writes on the release and `settings` makes a swap area; the partition labelled `swap` in its place once task 6590's step has made one. p3 is not shrunk |
| zswap, LZ4, at most 20% | written to `/sys/module/zswap/parameters`, which hold these values from boot |
| `vm.swappiness` 100, `vm.page-cluster` 0, `vm.watermark_scale_factor` 125, `vm.overcommit_memory` 0 | written to `/proc/sys/vm` |
| systemd-oomd, earlyoom off | stopped for the boot, if they run |
| journald and tailscaled at -1000, logind and the system bus at -500 | written to each service's process |
| rdpd at -1000 | only where the remote session's launcher sets its programs back, `/etc/xdg/rach2-xfce/oom-score-adj`; af6bf17e5 has none, so every program of the owner's remote desktop would inherit -1000, and rdpd stays as it is. The run's own listener, which serves the probe's account alone, runs at -1000 |
| a session's compositor, Xwayland and session manager at -500 | not given: af6bf17e5's labwc and xfce4-session do not set their programs back to 0. Case 1's desktops are started at 0 by the runner |

On 20 December `settings.sh` ran on the Linux reference with `nix/memory/reference.nix`, once with its partition labelled `swap` and once with a 256 MiB file of zeros on an ext2 volume at `/data/trial/6628`: each area came on at priority 10, every value read back, and it exited 0.

## The writeback thread's holds

Case 5 judges the big lock's holds in reclaim and swap, the rows of `mem_lock`. The card also asks for the longest hold of the writeback thread, which task 6626 bounds: `trial.sh run` drains `bkl/long`, the last 32 holds of 16 ms or more with their thread, every second through the run, keeps the records as `bkl-long.log` beside the run's, and adds the writeback thread's longest hold and the longest of any thread to the table.

## Results

None yet: the trial waits for the list's last tasks and the manager's go.

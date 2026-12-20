# The memory list's cases 1, 3 and 4 on i686 in QEMU

[Issue #6654](https://github.com/toksaitov/rach2/issues/6654) ran cases 1, 3 and 4 of the memory list's acceptance, [`tools/lenovo/memaccept`](../../tools/lenovo/memaccept/Readme.md), on i686 in QEMU at the milestone head, as task 6634's dry run did on x86-64 ([memaccept-trial.md](memaccept-trial.md)). Case 2 on i686 is task 6649's ([stall-i686.md](stall-i686.md)). Each case passed by its own rule: case 1 killed nothing, case 3 killed the runaway alone in each round, and case 4 read every page back and passed on the next boot. The kernel's log had no kheap line and no EFAULT in any run.

## The guest

On the testing host on 20 December, under KVM: os-real's image on i686 from memaccept's `guest.sh`, with 3583 MiB, which the kernel managed as 3,607,832 kB, four processors, the disk on IDE with a 1 GiB ext2 volume at `/data` and a 4 GiB swap partition. [`prep.sh`](stall-i686/prep.sh) gave each boot the list's settings: swap at priority 10, zswap LZ4 at 20%, swappiness 100, page-cluster 0, watermark_scale_factor 125 and overcommit 0. Every run was `accept.sh run -x ping,rdp`, with SSH probes from the host and no remote desktop.

* Case 1 ran on the kernel of the head a98409a8a, with the runner of 206dd73d4.
* Cases 3 and 4 ran first on the same kernel, and again on 8c7c5f438, the head 748de035d with this task's runner, whose kernel adds 22aeae5bf's faster exit of a process with many file mappings. The table gives the second run.

## The runner on i686

* A 32-bit process maps about 2976 MiB, so memload's cycler, holder and runaway now take their memory in parts, processes of 1 GiB each under one controller, when the load is larger than that. The memaccept Readme's Design gives the rule. On x86-64 each load is one process, as before.
* Case 1's loads are 2 GiB in a tmpfs and a 4 GiB cycler, made for the Lenovo's 16 GiB. `accept.sh -l TMPFS,CYCLER` sizes them to a guest; this run gave `-l 448,896`.
* When the kernel killed a part, the controller sent itself the part's signal with `raise`. In the first run of case 3 that SIGKILL was lost in each of three rounds: the controller ran on and exited 1, and case 3 failed by the runaway's status. The controller now exits with 128 and the part's signal, the status a shell gives a command that ended so. The signal was not lost: a child's write after a fork had reached the controller's page through the swap cache, and the controller sent its SIGKILL to that child's tid ([swapin-shared-frame.md](swapin-shared-frame.md), [#6659](https://github.com/toksaitov/rach2/issues/6659)).

## Results

The x86-64 figures are loop s's, from #6650's runs on task 6646's 037bf86cd in a guest with the Lenovo's 16 GiB and a 16 GiB swap partition. The Lenovo's are its first run ([memaccept-trial.md](memaccept-trial.md)), and Debian's are from the Lenovo's Debian 13 ([memaccept-debian.md](memaccept-debian.md)).

| Case | i686 in QEMU | x86-64 in QEMU (loop s's) | The Lenovo's first run | Debian on the Lenovo |
|---|---|---|---|---|
| 1 workload | PASS on the machine, 1802 s, loads scaled: no kill, swap at most 128,844 kB, least MemAvailable 8016 kB, PSI some 1.3 s, full 0.2 s, the tmpfs 0 bad; SSH 897 probes, none failed, the longest 0.38 s | PASS on the machine, 1800 s: no kill, swap at most 264 MB, PSI full 0.8 s, the tmpfs whole; SSH 900, none failed, 0.37 s | FAIL, 2302 s, by its programs and probes; the loads passed, no kill; PSI some 19.5 s, full 4.7 s; SSH 1143, none failed, 3.97 s | loads PASS, 906 s; PSI 0.0 s; SSH 0.19 s |
| 3 exhaust | PASS: the runaway alone killed each round at 7424 MiB, reason no progress, 51.3, 43.4 and 43.7 s in; PSI full 123.8 s of 139 s; SSH 70, none failed, 2.15 s | PASS on the machine: the runaway alone killed each round at 31,744 MiB, 208.8, 121.5 and 121.6 s in; FAIL from outside by 42 of 63 SSH probes | FAIL: the runaway alone killed each round, by stall 50.0 and 51.9 s in and by no progress 2522.9 s in, but one bad-access kill (#6653); SSH 206 of 213 failed | PASS, 182 s: the runaway alone killed at 31744 MiB, 58.3 to 60.5 s in; SSH 1.53 s |
| 4 data | PASS, 78 s: 281,600 pages checked three times, none bad; swapoff left no area, no zswap page and SwapTotal 0; PSI full 28.2 s; SSH 40, none failed, 0.29 s | PASS: 1,308,160 pages checked three times, none bad; swapoff clean | no verdict: the run stopped in its first minutes | PASS, 91 s |
| 4, the next boot | PASS: valid at the mount; `e2fsck -fn` after it found nothing | PASS | PASS | `e2fsck -fn` 0 |

* Case 1's loads beside the runner's took the place of the owner's programs: a cold tmpfs of 1024 MiB (`memload fill`), a busy load of four 256 MiB workers with a third of each in a file on `/data` (`memload load`), which none died of and whose slowest worker touched 12,979 pages in 5 s, and from 400 s on a reader that checked a 512 MiB file on `/data` 309 times with no bad page. With the cycler's 896 MiB and the tmpfs's 448 MiB they asked some 3.8 GiB of the guest's 3.4 GiB.
* In case 1 file pages were read back some 23,000 a second (workingset_refault_file 32,870,668) and pgpgin ran at 93 MB/s, while kswapd's scans and steals stood still, the free count sat at the high mark, about 1.4 GB of tmpfs pages stayed in memory and Active(anon) read 0. Linux at swappiness 100 turns its reclaim to anonymous and tmpfs pages when file pages come back so often; the difference goes to the list for later.
* The first run of case 3, on a98409a8a's kernel, killed the runaway alone in each round, 39.2, 37.6 and 37.4 s in, at 7424 MiB, and failed only by the runaway's status above. Its case 4 passed with the same figures as the second, and the next boot passed.
* In case 3 the kernel logged 200 pages refused at the reserve: to the runaway's parts, to init, to `prep.sh`'s sampler and to three processes that had ended by the run's end. Nothing died but the parts.

## Use

From a worktree after `make ARCH=i686 os-real-image`:

```
ARCH=i686 sh tools/lenovo/memaccept/guest.sh up build/tmp/guest 3583 4096 2654 4
ssh -i krffs/rach2_demo_ed25519 -p 2654 root@127.0.0.1 'sh -s' < dev-log/92-apps/stall-i686/prep.sh
sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -l 448,896 -c 1,3,4 -k krffs/rach2_demo_ed25519 -p 2654 127.0.0.1
ARCH=i686 sh tools/lenovo/memaccept/guest.sh reboot build/tmp/guest
sh tools/lenovo/memaccept/accept.sh after -p 2654 -k krffs/rach2_demo_ed25519 RUN 127.0.0.1
ARCH=i686 sh tools/lenovo/memaccept/guest.sh down build/tmp/guest
```

RUN is the directory `run` named. Case 1's stand-ins are started by hand on the guest before the run, as above.

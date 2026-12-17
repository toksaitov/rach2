# Direct3D Wine deaths in the 2026-12-17 full run

The full run at `524fbbc73e` reported Proton's `d3d9:device` on lavapipe ending with 245 after 54 records and Proton's `dxgi:dxgi` on Venus ending with 253 after seven. The kept `direct3d` and `direct3d.err` files of `build/worktrees/prepare/build/runs/full-1217-1709` do not carry the units' raw logs or crash diagnostics. The D3D9 console records a bad read at `0x2f0`. Neither old result proves a match by itself.

## Comparison

In [m3's comparison at 00:15 on December 18](https://github.com/toksaitov/rach2/issues/6511#issuecomment-7816036293), Rach2 used the full run's kernel and disk, and Debian ran beside it. Each guest had eight processors. The recorded host load ranged from 25 to 70.

| Unit | Rach2 | Debian |
| --- | --- | --- |
| Proton `d3d9:device`, lavapipe | 13 of 20 ended with 245, all after 54 records | 10 of 13 ended with 245, eight after 54 records |
| Proton `dxgi:dxgi`, Venus | One of 45 ended with 253 after `double free or corruption (!prev)`. The other 44 ended with 5 | One of 15 ended with 245 after `tcache_thread_shutdown(): unaligned tcache chunk detected`. The other 14 ended with 5 |

The D3D9 deaths printed DXVK's `Timeout occured, GPU likely hung.` on both systems. The 54th record is the check at `device.c:3238`. The saved Debian logs also show two timeouts after 141 records, at `device.c:6590`. The existing stop at `device.c:6759` still applies when the unit gets there. See [the earlier DXVK finding](../84-locks/upstream.md#dxvk-frees-a-command-list-that-lavapipe-is-still-executing-after-its-submission-timeout).

Debian's DXGI allocator abort followed 17 records, through `dxgi.c:1575`. The saved Rach2 allocator abort ended before its first test record and printed a different diagnostic. It still fails. DXVK diagnostics sometimes split the source location or the body of a test record, even across several lines.

## Replay

The judge read the saved `unit.log` and `unit.log.exit.json` files under `build/worktrees/m3-6511/build/tmp/d3d/x` on the testing host. It matched all 20 Rach2 D3D9 runs (`r9a`, `r9p`) and all 10 Debian D3D9 runs kept there (`d9b`). Of those 10 Debian logs, seven have the 54-record timeout, two have the 141-record timeout, and one reaches the stop. The comparison above includes three other Debian runs.

All 58 DXGI logs that ended with 5 have 60 test records after joining the split records. The judge matched those logs, and it matched the one Debian allocator abort (`dxga`, run 8). It rejected the earlier Rach2 abort (`rxgp`, run 11). Using the full run's saved failure lines and exit statuses also left both rows failing because their crash diagnostics were absent.

Fabricated logs with the wrong exit, wrong diagnostic, wrong unit, a diagnostic before the checkpoint, too few records, or a missing checkpoint all failed. The replay ran on files alone.

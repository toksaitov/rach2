# The OBS recording's steps on a loaded host

The release's full run at 30c72f4509 failed `machine.obs.sway` on its `steps` row: 431 frames read, 213 distinct steps from 360 to 978, where 272 and 270 are wanted, at a host load of 30 to 40 (the manager's figures, issue 6749). The host starved the case's machine: the compositor and OBS slowed together, and OBS repeated pictures for its lagged ticks, as Debian's guest does on a loaded host. Rach2 changes nothing. The release's full run now runs the `obs` suite one case at a time after the other KVM suites, with `tools/ci/gpu-suites`, and its cases claim their processors as `bound` guests (tests/graphics/Readme.md, Admission). Times are UTC+6.

## Measured

On the testing PC on 21 December, in toksaitov-m's clone at 6b863c1fe, the case alone under KVM, `ARCH=x86_64 RACH2_QEMU_ACCEL=kvm RACH2_CASES=machine.obs.sway tests/run obs`:

* 23:44 to 23:47, at a host load of 5.0 at its start and 11.7 just after its end: every row held.
* 23:49 to 23:56, with QEMU and twelve busy loops held to CPUs 16 to 31 by `taskset`, about the release's load for each processor, and the steps bar raised in the copy so that the case kept its evidence; the host's load read 41.8 during the case and 32.6 just after its end. The recording held 329 frames, 209 distinct steps from 379 to 959, with no step going back; `tracks`, `marks` and `tone` held.

The loaded run's figures:

| What | Figure |
|---|---|
| The probe's `record` row, from OBS's GetStats before the stop | 327 frames rendered, 66 lagged; 0 of 323 skipped for encoding lag |
| OBS's log at the stop | 329 frames output, 276 drawn of 353 attempted, 77 lagged for rendering (21.8%) |
| OBS's graphics thread's tick, over the session from the canvas's setup | median 21.1 ms, 99th percentile 95.5 ms, longest 163.2 ms; 69.6% under 33.3 ms |
| `stage_output_texture`, the frame's readback, over the same | median 16.3 ms, 99th percentile 71.9 ms, longest 93.7 ms |
| Steps drawn by the pattern, frames 1 to 140 | 396, 135 distinct in the recording |
| Steps drawn by the pattern, frames 141 to 329 | 178, 74 distinct in the recording |
| Longest run of one picture | 12 frames, step 873, then 881 |

The pattern's step counts the frames the compositor asked it to draw. In the recording's first 140 frames it advanced three to four steps a frame and almost every frame showed a new one; in the last 189 it advanced 0.94 steps a frame, so the compositor itself drew fewer pictures than OBS sampled, and OBS's ticks then held one picture for up to 12 frames. Counting at each run of one picture no more new pictures than the pattern drew before the next, the recording could have shown 290 distinct steps; it showed 209, and OBS counted 77 of its ticks as lagged.

OBS's tick spends its time in the readback of each frame through virgl, which the host's llvmpipe serves: 16.3 ms at the median here, against 10.6 to 12.3 ms in the first sessions of Debian's fresh boots and 69 ms in Debian's session on a host at load 13.9, whose OBS lagged 240 frames and whose recording held 89 distinct steps ([91-obs/6014.md](../91-obs/6014.md)). The release's run had the same shape: the pattern drew 618 steps while OBS took 431 frames, of which 213 showed a new picture.

## Why the judge stays

The judge cannot take the guest's own counters in place of the frame rate without lowering its bar. OBS counts its lagged ticks, but it counts them whatever holds its graphics thread, a fault of Rach2's among them, so a judge that excused them would pass a recording that a slow kernel spoiled. The case measures performance, as the video and browser cases do, so it claims its processors as they do and runs a case at a time as they do, with none of the run's other guests beside it.

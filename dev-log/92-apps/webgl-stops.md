# Why a Chromium WebGL case was stopped at its bound and a Firefox page timed out

The full run at 524fbbc73e on 2026-12-17 failed two WebGL cases on x86_64. `machine.webgl.chromium-webgl2-04` was stopped at 22:19 UTC+6 by its gap bound of 2,400 s with no result, and `machine.webgl.firefox-webgl1-02` lost `conformance/state/gl-object-get-calls.html`, `timeout` with 2 of its 130 subtests passed, where Debian's reference passes all 130. The chunk is longer than its bound on a host this busy, and the page's loop is longer than the harness's 20 s on Debian as on Rach2. What kept the full run's first Chromium silent for 120 s is not in its evidence and did not happen again in three runs of the chunk by hand.

## The evidence of the stopped case

* The `run` step holds the whole chunk, the first browser and the reruns, and the case's one witness was the end of a step, so its gap bound of 2,400 s bounded the chunk. The chunk passed in 24 minutes in the release of 10 December with the graphics cases one at a time (the manager's measure).
* The runner's stderr began `webgl: browser: silent after 125 pages`: the first browser posted no event for 120 s, so `events.py` ended it and the page it was on counted as `hung`, most likely page 1124, `deqp/functional/gles3/shaderoperator/common_functions_05.html`, since the harness runs the pages in order. Those first 125 pages hold 329 of the chunk's 378 million subtests in Debian's reference.
* A second browser took the 124 pages left. How far it got is not in the evidence: the events, the pages done and the browser's log were in the guest's `/tmp`, a tmpfs, and the runner's stopped output was cut after its record at byte 5,940.
* The console has no kernel line after the boot but the console's blank at 600 s.

## The runs by hand

The full run's kernel, `gnu-test.disk` and `graphics.ext2`, each guest on a qcow2 overlay of its own, under KVM with the case's processor, 4 processors and 8 GiB, at nice 19 on the host's processors 26 to 31, beside the full run and the other loops at a host load of 42 to 58. The runners were the data disk's, with the browser's silence raised from 120 s to 900 s so that a silent browser would stay alive, a watcher that printed every thread's state, wchan and system call after 60 s without an event, and the events kept.

### Chromium, chunk 4 of WebGL 2.0.1, three guests at once

| Guest | Pages at 2,440 s | Silences | Chunk | Time |
|---|---|---|---|---|
| c1 | 152 | none | 250 pages pass | 3,072 s |
| c2 | 155 | none | 250 pages pass | 3,052 s |
| c3 | 157 | none | 250 pages pass | 3,040 s |

All three passed pages 1124 and 1125 with results and no silence, and each was past 2,400 s, the gap bound that stopped the case, with some 95 pages to go, and each ran the whole chunk in one browser, 378,070,156 subtests passed and none failed, in 27% more time than the bound. With one witness for the whole chunk, the case is stopped on this host whether or not a browser is silent. The host did stall every guest on those processors at once for about a minute during these runs (below), and `events.py` reads a stall of 120 s as a silent browser by the same rule, since the guest's clock runs on while the host does not run the guest; whether such a stall ended the full run's first browser is not known.

The new notice ran in these guests: each printed one, for `shadermatrix/mul_uniform_lowp.html` or `mul_uniform_mediump.html`, pages of half a million to a million subtests that ran past 60 s with their results still coming. One said `the last event 55 s ago`, the stall below.

### Firefox's gl-object-get-calls.html of WebGL 1.0.4

`gl-object-get-calls.js` passes its first two subtests, then runs `getBufferParameter` with each of 65,536 names and `getError` after each, with no result in between, yielding to the event loop every 6,554. The harness ends a page 20 s after its last result, so the page is `timeout` with 2 passed whenever that loop takes more than 20 s.

* Rach2's guest, beside the three Chromium guests: the page alone ten times, `webgl.sh -b firefox -v 1.0.4 -k 1 684`. All 20 runs, the first runs and the reruns, `timeout` with 2 passed.
* Debian's reference guest, `build/cache/debian-ref/prepared.qcow2` with Linux 6.12.115 and Firefox 153.6.0esr as on Rach2, booted by `debian-ref.sh run` on the same processors at the same time with the same runners and the suite from the GNU root's store: all 20 runs `timeout` with 2 passed. The stored reference, which passes all 130, was taken at a host load of 8.
* The loop itself, timed by a page that runs it in rounds of 6,554 pairs, in microseconds a pair:

| | Rounds | Median | 90th percentile | Most |
|---|---|---|---|---|
| Rach2 | 160 | 1,060 | 1,301 | 9,233 |
| Debian | 60 | 978 | 1,383 | 1,774 |

At about 1 ms a pair the page's 65,536 pairs take over a minute on both systems. Four of Rach2's rounds took over 2 ms a pair, the longest 60 s for one round. That round fell in a stall that every guest on those processors met at once: each Chromium guest's watcher, which prints every 60 s, printed nothing from 22:59:05 to 23:01:14 UTC+6, and Debian's guest waited 55 s between a page's fetch and its start, where it waits 2 to 3 s otherwise.

## The repair

The runner's side, on the task's branch:

* `events.py wait` prints `webgl: page INDEX URL: no result after N s, M subtests, the last event S s ago` on stderr at 60 s and at each doubling while a page runs, the subtests counted from the page's ticks, which now carry them, so that a case stopped on its bound names its page.
* With `webgl.sh -p`, as the `webgl` and `virgl` families' WebGL cases now run it, the runner prints `webgl: done: N pages` as each page's result comes, and the case reports each as its witness `page`, limit 750, so that the gap bound times a page and not the chunk.

Nothing under `rach2/` changed.

## The second full run, December 21

The full run at `30c72f4509` failed `machine.webgl.firefox-webgl1-02` on x86_64 again. In `full-1221-1819/kept/tests.i686-x86_64.20261221T142727Z.1244604.machine.webgl.firefox-webgl1-02.x86_64.r0/evidence`, `runner.err` records page 684 after 60 s, with six subtests and its last event 26 s before the notice. The first browser finished 250 pages, the second six. `out.tar.gz` contains the final row `684 timeout 6 0 0 0 timeout conformance/state/gl-object-get-calls.html`: both attempts timed out. The failures file has no failed subtest for page 684. The browser log has the GDK seat and accessibility warnings of both browser starts; the console records unmounts during the run and no fault, hang or lost frame. `host-record` gives the host's load as 27.15, 27.87, 29.57 and five other WebGL cases in the admission ledger.

Between the two full runs, the release's `repeat-alone-1218-0608/log` at `47fe4cbf10` records the same Firefox chunk with 245 passes, five failures, no timeout, 21,527 subtests passed and `as-debian pass`. The second full run had 244 passes, five failures and 21,403 subtests passed. The difference is the 124 subtests missing from page 684. The December 17 comparison above reproduced the timeout on Debian as well when the host was loaded.

The runner already retries a timeout with the other failed pages. A timeout on that retry now gets one further run, with that page alone in a fresh browser. The record names the page index, and the last result replaces the second in the pages file. The judge still requires the reference's pass; a persistent timeout remains a failure. The harness's limit remains 20 s, and the existing witness limit allows three results per page. The release's rerun of the chunk is the proof of this change.

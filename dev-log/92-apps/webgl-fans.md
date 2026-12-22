# Why Firefox's triangle fans with a restart index come and go on virgl

The graphics run of the release failed `machine.virgl.webgl-firefox-webgl2-04` on x86_64 on 2026-12-22 at 11:06 UTC+6, with one page worse than Debian's: `deqp/functional/gles3/primitiverestart/07.html` passed 940 of its 946 subtests. The fault is in the host's Mesa, 26.0.8, which draws a triangle fan with a restart index with a count that takes in indices it never wrote. A program that draws the page's fans on the host with no guest gets the stray triangles every time, in the place it chose for them. Debian's guest fails the same six cases, as Rach2 does. The case's judge left those six out until the pinned Mesa gained the fix.

## The failed case

Pages 03, 05, 06 and 07 of the group failed at the first try, and 07 at the second too. Each time the same six cases failed: `triangle_fan` with `unsigned_byte` and `unsigned_short` indices, each by `draw_elements`, `draw_elements_instanced` and `draw_range_elements`. The `unsigned_int` fans passed, as did every other primitive.

Since the references of 11 and 15 November the host had a new NVIDIA driver, 621.47 of 4 December in place of 621.24, and a new revision of QEMU 10.2.1, 1ubuntu3.4 of 8 December. virglrenderer 1.2.0 and the pinned Mesa 26.0.8 were the same.

## The fault

Direct3D 12 has no triangle fans, so Mesa's D3D12 driver gives such a draw to `util_primconvert_draw_vbo`, which writes the fan's triangles to a new index buffer and draws those. For a draw with a restart index, `primconvert_init_draw` (`src/gallium/auxiliary/indices/u_primconvert.c`) splits the indices into a draw for each fan, drops those of fewer than three vertices, and writes 3(n - 2) indices for each fan of n. It then sets the count of the whole draw from the N indices left together, 3(N - 2). With k fans the draw reads 6(k - 1) indices past those written.

The page draws 16 fans of 1 to 16 vertices in one call. The 14 of three vertices or more hold 133 indices, so Mesa writes 315 and draws 393: 78 indices, 26 triangles, are whatever the buffer held.

What it held decides the picture. The buffer comes from a cache that keeps a freed one for about a second (`pb_cache_manager_create` with 0xfffff us in `d3d12_screen.cpp`). A buffer taken from it holds an earlier draw's data; one made new is zeros, since the driver does not ask for memory that is not cleared, and triangles of index 0 alone cover nothing. So the same draw passes or fails by what ran before it and how long ago.

Mesa fixed the count on 2026-11-24 in 9e08235c91f2, "util/primconvert: Fix converted index count for primitive restart draws". The first releases with it are 26.2.8 and 26.3.2.

## The proof on the host alone

[`fanrestart.c`](webgl-fans/fanrestart.c) draws the page's fans on a surfaceless EGL context and compares the picture with the same fans drawn one by one, as the page does. Before each round it fills Mesa's upload buffers to their ends with the indices of one large triangle, the marker, or with zeros. Rounds wrong of 10, on the pinned Mesa and the RTX 4080 SUPER:

| Buffers filled with | byte fans | short fans | int fans |
|---|---|---|---|
| nothing | 0 | 0 | 0 |
| the marker, short indices | 10 | 10 | 0 |
| the marker, int indices | 10 | 10 | 10 |
| zeros, short or int | 0 | 0 | 0 |

Every wrong picture differs only inside the marker. Byte fans are drawn with short indices, so they fail with the short ones; a pair of the marker's short indices read as one int names no vertex, so int fans fail only after ints. On llvmpipe, which draws fans itself, every row is 0.

On Debian's build of Mesa 26.3.2, 26.3.2-2, which has the fix, every row is 0 too, on the same GPU and Windows driver. That version differs from 26.0.8 in more than the fix. The proof of the fix on 26.0.8 follows below.

The program's first form filled the buffers with large draws, which leave a buffer's end unwritten, and the small fans went there. It gave byte and short fans wrong in 10 rounds of 10 from its first row after int fans on, outside the marker and in the rows of zeros too. The table is of the corrected form.

## The pages in both guests

Pages 00 to 07 alone in a new Firefox each round, five rounds a leg, the legs of the two guests in turn. Each guest held the host's `host-gpu` lock, so that nothing else drew on the GPU beside it.

| Leg | Pages that failed at the first try, of 40 |
|---|---|
| Debian, first | 0 |
| Rach2, first | 2: 06 and 07 in round 5 |
| Debian, second | 1: 03 in round 2 |
| Rach2, second | 3: 06 and 07 in round 2, 03 in round 3 |

Debian failed 1 page of 80, in 1 round of 10, and Rach2 5 of 80, in 3 rounds of 10. Each of the six pages failed the same six cases as the release's run and nothing else, and passed when the runner tried it again. These counts are too small to say that one guest fails more often than the other, and nothing here explains a difference if there is one.

`fanrestart` ran after the last round of each guest's second leg, three rounds a row. Its output is the same in both, line for line, and has the host's pattern: every round of byte and short fans wrong after the marker, and of int fans after the marker's ints, only inside the marker, and none wrong with the buffers new or full of zeros.

In a Rach2 guest with no GPU, on the guest's own llvmpipe, every row of the program is 0, one round a row, and the rows with the buffers new are 0 of 10 too.

## The repair

`tests/graphics/runners/webgl-virgl.flakes` named the six cases, by an expression that no other subtest of the pages matches. The cases that read the file ask for the host's D3D12 renderer already. Judged again with the line, the failed case's kept output passes with nothing worse than Debian's; with one of the six lines changed to an int fan, or to a triangle strip, the page is worse again.

The case ran once more with the line, on da9c860e6, and passed in 1671 s: `as-debian` found no page worse. A passing case keeps no output, so whether a fan failed in that run is not known.

On 2026-12-23, task #6824 built `mesa-libgallium` alone from Ubuntu's 26.0.8-1ubuntu0.3 with 26.2's copy of the commit, 2b62e93e250e, which applies to the C file as it is. [`host-mesa-build.sh`](../../tests/graphics/host-mesa-build.sh) pins the source and the patch by SHA-256 and builds the Gallium library with Ubuntu's amd64 driver list and LLVM 21.1.8, under the tree's `build/`. Its exported symbols, needed shared libraries and SONAME match those of the original library. The built library's SHA-256 is `89ca74ab64761a2a04276bd1b3de23a0ae58eadaf5ca807d238c3561333bf73b`.

`fanrestart` ran on the testing PC against the original library and then against that build, with no guest drawing beside it. The original library gave precisely the earlier table, 50 wrong rounds in 150. The fixed library gave 0 wrong rounds in 150 and GL error 0 in both runs. The complete reports are [`native-26.0.8-rerun.txt`](webgl-fans/native-26.0.8-rerun.txt) and [`native-26.0.8-fixed.txt`](webgl-fans/native-26.0.8-fixed.txt). The checked build is in the host's shared download cache; each tree's `host-mesa.sh` replaces the library before exchanging the unpacked root with the existing one, so it never removes a root while another process may open a library in it.

The flakes line is removed. On 7d22046224 the x86-64 `machine.virgl.webgl-firefox-webgl2-04` case ran alone under KVM on the testing PC with the checked library in its cache root, and passed in 1679 s. Its runner reported 250 pages, 172 passed and 78 failed, with no timeout, crash, hang or skipped page. The 78 failed pages ran again; the `as-debian` assertion passed, so no page was worse than its reference under the case's judge. The renderer was virgl over D3D12 on the RTX 4080 SUPER. The records the patch touches are those that draw such fans on virgl: dEQP-GLES3's 72 `primitive_restart` cases of `triangle_fan`, and these pages in Chromium's and Firefox's chunk 4. The 72 dEQP cases and Chromium's chunk have not run on the patched library.

## Evidence

[`webgl-fans/`](webgl-fans): `fanrestart.c`, built with `cc -std=gnu99 -O1 -o fanrestart fanrestart.c -ldl -lm`; its output on the host as `native-*.txt`, and in the guests as `debian-guest.txt`, `rach2-guest.txt` and, with no GPU, `rach2-guest-llvmpipe.txt`; `pages.txt` and `failures.txt`, each leg's and round's pages and failed subtests; and `diagnosis.diff`, the uncommitted change that gave `webgl.sh` rounds (`-R`) and a list of pages (`-P`). The Debian legs ran `debian.sh webgl -p virgl -c 8 OUT -R 5 -P 1045,1046,1047,1048,1049,1050,1051,1052 -k 1 -g -b firefox -v 2.0.1 -n 100 -x /tmp/runners/webgl-virgl.omit 1045`, and Rach2's the case with the same line.

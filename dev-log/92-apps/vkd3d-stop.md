# Why a Direct3D test stopped for good on Venus

The full run at 524fbbc73e on 2026-12-17 killed `machine.d3dvenus.vkd3d-4` on x86_64: vkd3d-proton's `test_discard_resource` began at 50.035 s and stood still until the case's handler killed it at 1016.081 s, while the other 81 units of the part ran and passed beside it until 114.9 s. QEMU's stderr held one line, `Blocked re-entrant IO on MemoryRegion: vga-lowmem at addr: 0x1EC20`. That line is a write of the guest's processor to its own text screen, which QEMU dropped, and it cannot stop a test ([upstream.md](upstream.md#qemu-drops-a-guests-vga-write-that-it-replays-in-virtio-gpus-command-handler)). The stop came again once under load on the run's own kernel, with the full run's picture: the test's main thread polls Venus's ring for a sequence number that the host's renderer never reaches.

## The address

0xBEC20 is not an address Rach2's driver gives the device. `vga-lowmem` begins at 0xA0000, so the line's 0x1EC20 is 0xBEC20, inside the VGA text memory at 0xB8000 to 0xBFFFF, and it is cell 13,840, column 0 of a row. The console terminal writes every byte to COM1 and to that memory (`tty.c` console_sink, `klog.c` console_putc_raw), init gives it to the login session, and etude-guest's lines go there for the whole run; a hardware scroll writes the new bottom row's 80 blanks from column 0 (`vga_text_scroll_hardware`).

None of the driver's addresses has that shape. The command page is page-aligned with its response at +0x800, backing entries and payload pages are whole pages, and indirect tables lie at multiples of 256 bytes within a page; the frame allocator never hands out 0xA0000 to 0xFFFFF, which the memory map does not offer.

QEMU 10.2.1 drops such a write as follows. KVM queues writes to vga-lowmem, which is coalesced MMIO, and QEMU replays them at its next flush. `MAP_BLOB` and `UNMAP_BLOB` change the memory map inside virtio-gpu's control handler, the change's transaction flushes the queue, and the handler runs under the re-entrancy guard of the PCI proxy that also owns vga-lowmem, so the guard refuses the replayed write and the flush goes on without it. QEMU warns once per start.

| Experiment, each its own boot of the run's disk under an overlay | QEMU's warning |
|---|---|
| a shell writing lines to `/dev/console` beside the dEQP case A of [venus-timeouts.md](venus-timeouts.md) on Venus | at 10.2 s, 0x1DF00, column 0 |
| the same writer alone, 90 s | none |
| case A alone, 10 times | none |
| `test_discard_resource` 8 at once, 30 rounds | at 21.6 s, 0x19720, column 0 |
| four Direct3D tests 2 at once each, 20 rounds, 4 GB | at 15.4 s, 0x1A080, column 0 |

A lost write leaves one character cell of the text screen as it was. Nothing must run again for it.

## The doorbell

A doorbell cannot meet that guard. virtio-vga has no `ioeventfd` property, so its doorbell is a trapped write that the processor's thread handles (`accel/kvm/kvm-all.c`, KVM_EXIT_MMIO). That thread takes QEMU's big lock before the guard's check (`system/physmem.c` prepare_mmio_access, then `system/memory.c:545`), and the control handler holds the same lock for its whole run and clears the guard before it returns (`util/async.c:160-176`). The only accesses the guard refuses there are those the handler's own thread makes: the replay of queued VGA writes.

## The wait

In the one stop reproduced, on the run's kernel, the stopped process's main thread was in syscall 230 with clock 1 and flags 0, as in the full run, sleeping 10.24 ms at a time after 21,892 sleeps, and its second thread waited in syscall 202 on a futex at the same page offset as the full run's, `0x...ead0` with `0x189`. Its frames, named with Debian's debug symbols of the pinned Mesa 26.1.6-1~bpo13+1 (build ID fa9f8f6c8928384734976402092ded7db1d96c6b), were:

```
os_time_sleep                            src/util/os_time.c:87
vn_ring_wait_seqno                       src/virtio/vulkan/vn_ring.c:204
vn_ring_submit_command                   src/virtio/vulkan/vn_ring.c:734
vn_call_vkGetImageMemoryRequirements2    vn_protocol_driver_image.h:2778
vn_image_init                            src/virtio/vulkan/vn_image.c:344
vn_image_create                          src/virtio/vulkan/vn_image.c:509
vn_CreateImage                           src/virtio/vulkan/vn_image.c:695
```

called from vkd3d-proton's committed resource creation at the test's start. The renderer had not taken the ring's commands up to the call's sequence number. [d3dvenus-stop-facts.md](d3dvenus-stop-facts.md) lists the causes that give that picture and what the ring and the host show for each. On Debian, loop s forced the same wait nine times and read each ring at the stop: status 0x5 with the tail ahead of the head, the host's ring thread asleep, the race of [upstream.md](upstream.md#venus-leaves-a-ring-asleep-with-commands-in-it-under-kvm-too). The full run kept no stack, no ring state and nothing of the host, so its stop fits that race and is not shown to be it.

Since then `run.py` starts a unit of `vkd3d-4` on Venus once more when its main-ring wait reaches Mesa's eighth `stuck in ring seqno wait` line, at step 32,768, some 224 s into the wait, and fails a second such stop ([tests/graphics/Readme.md](../../tests/graphics/Readme.md#direct3d-on-venus)). No passing run here had a ring wait that reached even the first line, at some 3.5 s.

## The counts

Every row is `test_discard_resource` on Venus under KVM with 8 processors, the run's disk under an overlay on Rach2 and the reference guest on Debian, on the testing host beside the other loops' runs.

| Load | Rach2 | Debian |
|---|---|---|
| alone, 20 times | 0 stops in 20 | |
| 8 at once, 30 rounds | 0 in 240 | 0 in 240 |
| the part, 4 jobs, 3 times | 0 in 3 | 0 in 3 |
| beside `test_bindless_srv_dxil`, `test_bindless_uav_dxil` and `test_sampler_border_color`, 2 of each at once, 20 rounds, 4 GB | 0 in 40 | 0 in 40 |
| 8 at once, one clock read in about 300 made 0.8 ms late | 1 in 720 | 0 in 240 |
| the same with one read in 50 | 0 in 240 | 0 in 240 |
| the same with every clock read of the notify decision made 0.8 ms late | 0 in 240 | 0 in 240 |
| only the start, `vkstart 8`: an instance, a device and 8 images with their memory requirements, 8 at once, 4 processors, 5 GiB | 0 in 13,628 starts | 0 in 4,050 starts of loop s's program, with 24 images, 4 GB |

The unforced runs of the test ran the task branch's kernel at 562f7c57d; the forced rows and the start ran the full run's kernel, rebuilt at 524fbbc73e, whose symbols match the run's `kernel.nm`. `vkstart.c`, the delaying library `slowclock.c` and the start's loop `startloop.sh` are on task 6515's card.

The forcing is a library preloaded under the test, which spins 0.8 ms before a clock read; `LD_DEBUG=bindings` shows the Venus driver's `clock_gettime` and `clock_nanosleep` bound to it on both systems. Mesa reads the clock for its notify decision in `vn_ring_submit_locked`, which calls `os_time_get_nano` at offset 0x99e80 of the pinned driver; the last row delayed only that read, 29,710 times on Rach2 and 30,108 on Debian, and no run stopped. A late notify time is therefore not enough on its own: the race also needs the host's ring thread to take the late submission by itself and go idle inside the late millisecond, and the next submission to land in it.

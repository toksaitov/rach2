# Graphics and the cameras without the big lock

Task #6941, step 94-9.11 of [the plan](plan.md). The code is on `later/lock-out`, 65e71d3397, and not installed. It was written over the eighteenth system from 5877dfae50. The base of the figures here is 1772d1a360, and nobody else has read the code. Linux's lines are 6.18.67's.

* **A program that draws no longer takes the big lock.** In 5 s of a desktop with a terminal that draws, the calls on the graphics card took it 3,098 times and had it for 50 ms. Now they take it once, for 1 us.
* **The graphics card's own threads do not take it at all.** The virtio GPU's thread and the two that finish the flips took it 3,622 times in the same 5 s, had it for 67 ms and waited 59 ms for it.
* **A camera's calls do not take it.** Each `ioctl` and each `poll` of a stream was one hold, and now none is.
* **Fourteen locks were each switched off**, on x86-64 and on i686, and each time something went wrong. With them nothing does, on x86-64, i686 and the lock checker's kernels of both.
* **A fault of the heap was found on the way.** Each end of a child of a process with a `chroot` damaged the kernel's heap. The installed system and `master` still have it.

## What it saves

[session](graphics/session) starts labwc on a virtio GPU with virgl and a foot window in which [draw](graphics/draw) prints text without a pause. [session.c](graphics/session.c) reads `bkl/calls` over 5 s. The base and the new kernel ran side by side, twice, in guests of four processors.

| 5 s | Base: calls | holds | had it, ms | waited, ms | Now: calls | holds |
|---|---:|---:|---:|---:|---:|---:|
| `ioctl`, first pair | 6,912 | 3,098 | 50.4 | 5.9 | 6,947 | 1 |
| `ioctl`, second pair | 6,833 | 3,063 | 54.0 | 5.0 | 6,899 | 1 |
| the thread `virtio_gpu` | | 1,476, 1,499 | 8.3, 10.6 | 43.0, 31.2 | | 0 |
| the two threads `kdrm_flip` | | 2,146, 2,124 | 58.6, 51.1 | 16.4, 33.5 | | 0 |

The one hold left is an `ioctl` of a terminal (0x5413, its size). By call, the first pair on the base:

| Call | Calls | Holds | had it, ms |
|---|---:|---:|---:|
| `EXECBUFFER` | 905 | 1,810 | 31.4 |
| `ATOMIC` | 429 | 429 | 14.9 |
| `CREATEPROPBLOB` | 429 | 429 | 3.9 |
| `DESTROYPROPBLOB` | 429 | 429 | 0.2 |

**The pictures did not come faster**: 429 and 424 before, 431 and 428 now. What changes is what others wait: each of these holds stopped every other processor that wanted the lock.

[camera.c](graphics/camera.c) streams from the test camera while other threads poll it, ask it for its format and controls, and open and close it. Its row `frames`, x86-64:

| 4 s | Base: calls | holds | had it, ms | Now: calls | holds |
|---|---:|---:|---:|---:|---:|
| `ioctl` | 257,249 | 257,249 | 64.8 | 256,969 | 0 |
| `poll` | 36,715 | 36,715 | 4.5 | 36,675 | 0 |
| `close` | 60,356 | 36,716 | 16.4 | 60,332 | 1 |

An `open` of a node still is one hold, for the name in `/dev` (#6944).

## What stands in its place

| What | Linux | Ours |
|---|---|---|
| the master role | `master_mutex` (drm_device.h:200, drm_auth.c:250) | the same |
| the open files of a card | `filelist_mutex` (drm_device.h:211) | the same |
| a file's PRIME calls | `prime.lock` (drm_prime.c:303, 438) | the same, `prime_lock` |
| the leases | `mode_config.idr_mutex` (drm_lease.c:141) | the mode lock, and `lease_mutex` for the making of one |
| the display's state and its commits | `mode_config.mutex` (drm_mode_config.h:371) and a `ww_mutex` for each CRTC, plane and connector (drm_modeset_lock.h:85) | one mutex for a card, `mode_lock` |
| the console's client | `clientlist_mutex` (drm_client_event.c:39) and `modeset_mutex` (drm_client.h:123) | `drm_client_lock`, since there is one console |
| the firmware's frame buffers | `apertures_lock` (aperture.c:142) | the same |
| the keyboard's mode | `kbd_event_lock` (keyboard.c:1838) | `kd_mode_lock`, from the look at the master to the change |
| the cards' numbers | `drm_minors_xa` (drm_drv.c:64) | `drm_devices_lock`, a spinlock |
| the mappings of a buffer | the file's `i_mmap` and its lock | a list of address spaces in each buffer |
| a text of debugfs | the `seq_file`'s lock (seq_file.c:182) | `debugfs_text`, one for each open file |
| the software timelines | `sync_timeline_list_lock` (sync_debug.c:14) and one of each (sw_sync.c:215) | the same two, as mutexes |
| the order of a virtio GPU's fences | `ctrlq.qlock` (virtgpu_vq.c:435) | `virtio_gpu_emit`, from the fence's number to its place on the queue |
| a virtio GPU's context | `context_lock` (virtgpu_ioctl.c:67) | the same |
| the buffers attached to contexts | no list: the host keeps it | `virtio_gpu_attach` |
| what a virtio GPU says of its displays | `display_info_lock` (virtgpu_vq.c:886) | `virtio_gpu_display` |
| the window of the host's memory | `host_visible_lock` (virtgpu_vram.c:14, 155) | the same |
| a buffer's pages | its reservation's lock (drm_gem_shmem_helper.c:197) | `virtio_gpu_pages`, one for each buffer |
| bochs's video memory | each buffer's reservation (drm_gem_vram_helper.c:280, ttm_bo_vm.c:137) | `bochs_vram_lock`, one for the card |
| a camera's calls | the queue's `mutex` (uvcvideo.h:336) | `v4l2_dev` |
| a camera's buffers | the queue's `irqlock` (uvcvideo.h:344) | `v4l2_lock`, as before, with the queue's owner under it |
| a USB camera's stream and its removal | the queue's mark under `irqlock` (uvc_queue.c:144, 304) and the USB core's own waits | `uvc_camera`, and a hold of the USB function for a call that waits |

[The table of the locks' order](../../rach2/sys/proc/Readme.md) has them in rows 1, 3, 5 and 11, and `drm.h` begins with the core's rules.

**Four places are wider than Linux's.**

* `mode_lock` is one for a card, and a blocking commit holds it through its fences and its frame. On Linux a master and its lessee, each with a display of the card, do not wait for each other. Here they do, as they did before this step. A queued commit, as a compositor makes, waits for its fences without it.
* `lease_mutex` lets one `CREATE_LEASE` run at a time. The call opens a file between its check and its end, and that open takes `master_mutex`, which comes before the mode lock.
* `bochs_vram_lock` is one for the card. It is held while a buffer is copied into video memory.
* `v4l2_lock` is one for all cameras. It is a spinlock, held for a few words.

**A lost GPU is stopped at once and unplugged later**, by a queued work. The thread that finds the loss may be the one that an unplug waits for.

**A pass of the USB thread calls a camera's driver without the big lock.** The driver keeps what a pass and a call share under `uvc_camera`. A call that waits for the camera lets that lock go, so a pass never waits for the camera to answer.

## The races

[off.patch](graphics/off.patch) gives the lock checker's kernel a switch, `norace=NAME`, that makes one lock do nothing, and a wait in its window. [core.c](graphics/core.c), [virtio.c](graphics/virtio.c) and [camera.c](graphics/camera.c) make the load. Each ran once with the lock switched off on each architecture.

| | Lock switched off | On x86-64 | On i686 |
|---:|---|---|---|
| 1 | `drm_master_mutex` | a page fault in the kernel | two masters at once, 15 times |
| 2 | `drm_filelist_mutex` | a page fault in the kernel | the guest hangs |
| 3 | `drm_lease_mutex` | a connector leased twice or one id for two, 608 of 3,150 | 59 of 1,864 |
| 4 | `drm_prime_lock` | two handles for one buffer, 76 of 3,088 imports | 28 of 2,297 |
| 5 | `drm_client_lock` | a master without the screen, 8 of 37 | 9 of 38 |
| 6 | `sw_timelines` | the guest hangs | the guest hangs |
| 7 | `sw_timeline` | the guest hangs | the guest hangs |
| 8 | `debugfs_text` | a text freed under its copy, 2,010 times | 770 times |
| 9 | `bochs_vram_lock` | a buffer with another's pixels, 12 of 2,055 | 26 of 2,432 |
| 10 | `virtio_gpu_emit` | fences queued out of order, 18 commands refused by the host | the same, 35 refused |
| 11 | `virtio_gpu_attach` | two contexts of one id, and a freed one walked | the same, then a page fault in the kernel |
| 12 | `virtio_gpu_display` | a connector without its EDID, 156 of 9,307 | 236 of 10,193 |
| 13 | `uvc_camera` | a stream that will not start, and a transfer taken for a stream that has stopped | the same |
| 14 | `vtest_plug_lock` | two test cameras plugged in as one | the same |

With the locks every row is 0 wrong, and the lock checker reports nothing. The largest counts on the lock checker's x86-64 kernel are 539,705 looks at the master role, 499,100 texts, 252,624 attachments and 194,592 submissions, with the GPU's reset under them. The USB camera of QEMU was pulled out eight times while it streamed.

**The base passes the same rows**, since there the big lock kept them apart. So the rows show that the new locks do what it did, and off.patch shows that the rows can tell.

## Faults met on the way

* **The heap, by a child of a process with a `chroot`.** `vfs_dirs_copy` copied the name of the root into a plain block. The free of that name expects a head before it and wrote 16 bytes into the neighbour. No race is needed: [chroot-exit.c](graphics/chroot-exit.c) makes 1,600 such children, and the kernel panics within 0.5 s on x86-64, i686 and the lock checker's kernel. With the repair, cd84e70f96, all three run to the end.
* Two readers of one open file of debugfs could free the text that the other copied out. The big lock did not prevent it, since a copy that sleeps lets it go.
* A `KDSKBMODE` beside a compositor's start could turn the console's keyboard on under it.
* An unplug could take a display down under a probe that slept.
* A PCI device's record could be freed twice by a put beside an unbind, once the big lock was gone.
* An open of a camera took its reference to the device after a step that may sleep.

**One fault is left, and it is older.** A USB camera that streams over a bulk endpoint stops at its start or after a few frames, on the base as well. A short packet in the middle of a transfer is reported at once, but its record stays in use until an event for the transfer's last block, which QEMU's controller does not send (`event_dispatch`, `rach2/sys/usb/xhci.c`). Two such records fill the endpoint, and the next transfer is refused. Linux retires the transfer at the short packet (`finish_td`). A camera with an isochronous endpoint does not meet it.

**A torn frame of the emulated camera is QEMU's.** Its USB redirection drops packets when its queue is full. One came on i686, and one of 659 on the base.

## What still takes the lock

| Place | Whose |
|---|---|
| an open of any node of `/dev`, the one inside `CREATE_LEASE` among them; the making and removal of a card's and a camera's nodes, their entries in `/sys` and their events | the device tree, #6944 |
| a USB keyboard or mouse that comes or goes, and the sync of their entries in `/sys` | #6944 |
| the console's blank timer when a master gives the screen back | #6944 |
| the start of a driver's thread, for the list of processes | #6944 |
| a virtio GPU's set-up, its stop and its unplug, for the transport and the nodes | #6944 |
| the call of `/dev/udmabuf`, and a read of a debugfs text whose maker needs it | #6944 |
| i915's list with the memory notifier (`i915_gem_userptr_release`) | #6942 |
| the maps of the shared-memory transport (`vs_map_pages`, `vs_map_free`) and its thread, but while it answers completions | KVM, #6942 |

## Not checked

* **No run on the LENOVO.** [lenovo.sh](graphics/lenovo.sh) is for a trial start there: it counts the holds of the screen's and the camera's calls and reads the log. In QEMU, with virgl and the test camera, it passed twice at 36965b4e9b. The Intel driver's part was read and linked, and its host tests were changed for it. No machine here has the chip, so none of its races was forced.
* The locks that no program here could load were read only: `virtio_gpu_pages`, `virtio_gpu_host_visible` and `vshm_attach`, whose device QEMU does not have; `virtio_gpu_join`; `drm_apertures_lock`, `kd_mode_lock` and `drm_devices_lock`, which a start or a probe takes.
* The locks were switched off on the lock checker's kernels alone, since the switch goes by the checker's names.
* The host tests link, and none was run. No suite was run.
* Linux was not measured beside it.

## Running it

`patch -p1 <off.patch` in a throwaway tree at 65e71d3397, then `make ARCH=x86_64 rach2 KEXTRA=-DRACH2_LOCKDEP`, or `ARCH=i686`, gives the kernel with the switches. [build.sh](graphics/build.sh) builds a program. [guest.sh](graphics/guest.sh) runs it on one kernel, and its opening comment has the devices each needs. [camera.sh](graphics/camera.sh) adds the USB camera and its pulls, [displays.sh](graphics/displays.sh) a display whose size changes, and [session.sh](graphics/session.sh) the desktop, from a disk that its comment describes.

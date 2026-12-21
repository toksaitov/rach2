# Big lock holds during case 1's indexing, task 6763

## Record

The trace in `/var/tmp/6628-v/cases21-20261222/bkl-long.log` on the testing host was decoded against `kernel.debug` beside the kernel in v's `t6762-trial` copy. The stripped kernel's SHA-256 was `57d48b8e1a6572fc1d630324110680026e73384ab07475c2582d96c71b338f5f`, matching the [trial record](../memaccept-trial.md). The run clears the ring every second. [holds.tsv](holds.tsv) gives all 1,734 distinct rows of the sampled holds, with the eight PCs replaced by their function names; `??` means no symbol. It includes the case 2 samples if any. The least recorded age is 16007 us. The ring samples at 16 ms or older, so the record cannot enumerate holds between 10 and 16 ms, holds whose interrupts stayed off throughout, or holds lost when the ring wrapped. A row's age is the hold's age at the sample, not its full duration.

| Entry or path | Rows | Longest sampled age (us) | Work at the sample |
| --- | ---: | ---: | --- |
| shmctl | 13 | 171873 | AssetImportWork, `shm_attaches`: count attachments from every address space's regions, repeatedly walking the process list to find its first thread |
| clone | 22 | 134199 | Unity main thread, `fork_copy_page`, `map_user_frame_on`, `rmap_add`, `mm_resident_add`, `vm_copy`, `paging_spaces_fork`: copy the parent's mappings and account the pages |
| shmdt | 16 | 104083 | AssetImportWork, `shm_attaches` from the reaper |
| openat, open, maps | 24 | 75887 | dotnet, `ap_maps_identity` and `vfs_mount_at`: find the backing file's device number by scanning the mount table per region |
| shmget | 7 | 67785 | AssetImportWork, `shm_attaches` from the reaper |
| getdents64 | 1637 | 46364 | DefaultDispatch, `synth_dev_dirent`, `vfs_named_mount`, devfs lookup and stat: scan mount slots and enumerate the virtual devices |
| page fault, other entry or take after switch | 5 | 27543 | `filemap_release`, `dshare_put`, `shmem_free`, `cut_pages`: return the disk mapping's cached frames |
| openat, read, mounts | 4 | 26783 | `procfs_gen_mounts`, `mount_next_made`: enumerate mounts in creation order |
| mount_setattr | 4 | 26263 | srt-bwrap, `fd_mount_readonly_begin`: check all descriptions under the description list's spinlock for writable opens |
| process_vm_readv | 1 | 22312 | dotnet, `pvm_move`, `pvm_copy`: copy pieces between address spaces |
| openat, smaps | 1 | 22069 | `maps_names_free`: release the saved mapping names and references |

The 171873 us sample, a take after a switch, has `shm_ctl` and `sys_shmctl` on its stack. The Rider backend's 60503 us sample has `vfs_mount_at`, `procfs_gen_maps`, `procfs_gen_text`, `procfs_open_text`, `synth_open`, `open_found` and `do_open` on its stack. Both have zero steal time and a tick gap of 4000 us. Neither sample shows a disk wait or a page-cache fill.

The attachment count now marks each address space once during a pass. The last pass must retain the big lock to prevent changes to the process list, and when a region lock is busy it waits for that lock and starts the pass again with a new mark. A segment with no file mappings needs no pass. Maps uses a recorded device number where available, and ends the slot search at the first match otherwise. The regions' lock and a user's count of the address space protect the map lines while the big lock is passed to waiting processors between them. The saved names and file references are private to the renderer, which can give way between releases. The virtual directory uses its parent mount's list of children and gives way between records with the description locked and its offset advanced. `process_vm_readv` and `process_vm_writev` give way between copied pieces, with the target address space held by a reference.

The clone walk retains the big lock: `fork_mm` constructs its copy's page tables before copying its regions and joining the objects' address-space lists. A concurrent reclaim walk of reverse mappings could find a half-built space if the lock were let go inside that sequence. Changing its publication and reclaim rules needs its own proof. `dshare_put` unlinks and frees a disk mapping's cached pages in contexts that cannot sleep; `fd_mount_readonly_begin` holds the description list's spinlock across the check and the reservation against new writable opens. The mount table renderer holds the big lock for its view of the namespace and mount records. These paths retain their locks.

## QEMU proof

On 22 December, on the testing host in WSL, boot the trial kernel and the changed kernel under QEMU KVM with `-cpu host,invtsc=on -m 4096 -smp 4`, the same musl os-real initrd, and `rach2.cycleaccount`. Build `load.c` with `RACH2_ARCH=x86_64 sh vendor/musl/muslgcc -O2 -pthread` and run it as root with debugfs mounted. It creates a tmpfs of scratch binds, 4096 binds of one directory, 2048 file mappings separated by holes, 48 child processes that inherit the mappings and the attachment, and 32 threads per child that share their address space. Four threads then read and stat a small file and, in separate phases, count shared-memory attachments (49), read maps, list /dev or copy 4 MiB through `process_vm_readv`. Each phase clears `bkl/long` and `bkl/calls` first, then reads them and the boot's longest hold. Both guests powered off after `BKL INDEX OK`.

The longest sample in each phase is below. Subtracting the reported steal time gives the age after the guest's recorded time off its processors. The last column for each kernel is the largest such difference over all the phase's samples, not necessarily the difference of its largest raw age.

| Phase | Trial sample age (us) | Trial age less steal (us) | Changed sample age (us) | Changed age less steal (us) |
| --- | ---: | ---: | ---: | ---: |
| shmctl | 38474 | 38474 | 67179 | 11665 |
| maps | 198421 | 65528 | 16546 | 3803 |
| getdents64 | no sample | no sample | 18771 | 8127 |
| process_vm_readv | 131915 | 48728 | no sample | no sample |

The changed kernel's longest shmctl sample includes 58898 us of reported steal. The maps sample was in `procfs_text_room`'s copy of the enlarged text, with 12743 us of steal; the directory phase's sample was the shell freeing its old address space during exec, with 10644 us of steal. There is no sample of the changed virtual directory walk or the changed `process_vm_readv` loop. Both kernels' longest holds since boot, 348103 and 580704 us, were already set in the setup before the first phase and do not measure those phases. The ring does not give a shorter hold's exact maximum. In an earlier, quieter run of the first three changes with the same native load, the old kernel's shmctl and maps samples reached 22258 and 53986 us and the changed kernel gave no samples of any phase.

| Entry | Calls before / after | Total time under big lock before / after (us) |
| --- | ---: | ---: |
| shmctl | 32 / 32 | 572465 / 728887 |
| open in maps phase | 66 / 66 | 2093694 / 173823 |
| getdents64 | 64 / 64 | 111240 / 10114 |
| process_vm_readv | 32 / 32 | 294753 / 160275 |

The held-time column includes host delays and excludes holds charged to the switch; for shmctl the quieter run gave 657605 / 117536 us for the 32 calls. The change is intended to shorten uninterrupted lock ownership, which the samples and the increased number of short holds show (open in the final maps phase, 99 / 1146 holds).

The changed kernel tested had SHA-256 `80c4a9bb542d9aae269a7aa5e9415d32a7902f95884a417caee8aeb73fa4fb07`. Both kernel links passed. The i686 kernel was compiled and linked, and the i386 compat load also ran through the first three changes on x86-64. No suites or host tests ran. No Lenovo boot was made for this task.

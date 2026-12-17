# Why cases of the Venus fraction ended in timeouts

The full run at 524fbbc73e on 2026-12-17 failed `machine.venus.fraction-1` on x86_64: `dEQP-VK.binding_model.mutable_descriptor.multiple_arrays_mixed.unbounded.noaliasing.update_copy.mutable_source.host_only_source.pool_expand_types.pre_update.index_constant.comp`, A below, was `Timeout` in both tries, and the Debian reference has `Pass`. Two ray tracing cases timed out beside it: `trace_rays_cmds_maintenance_1.indirect2_cpu.11_13_5`, B, a `Timeout` in the reference too, and `trace_rays_indirect2.indirect_cpu.partial_copy.submit_graphics.23x47x3`, C, which passed the second time. The cases were slow and not stuck, on Debian's Linux as on Rach2, and dEQP's fixed limit of 30 s without an iteration ended them.

## The times

Seconds from a case's start to its pass, with dEQP's watchdog off, on the testing host under KVM with 8 processors, the full run's kernel and root, the same QEMU 10.2.1 and host lavapipe, and a host load of 50 to 65:

| | Rach2 | Debian, Linux 6.12.115 | The host's lavapipe without a guest |
|---|---|---|---|
| A alone, each run | 9.0, 8.4, 8.4 | 9.4, 8.3 | 0.8, then 0.4 with its shaders cached |
| B alone | 34.7 | 21.5 | 2.7, 0.9 |
| C alone | 10.6 | 8.8 | 4.6, 3.1 |
| A, B and C at once | 28, 45, 18 | 32, 48, 21 | |
| A, four at once | 28, 32, 36, 39 | 29, 30, 35, 35 | |

Every run passed. The reference, taken on a quieter host, has three cases of A's group and B as timeouts that passed when run again, so which case fails depends on what runs beside it. 84-265m's runs of the part had met B's timeouts too ([84-265m](../84-locks/84-265m.md#runs)).

## Where the time goes

A is one iteration, and makes 477 buffers that the host maps into the guest. QEMU's trace of A alone on Rach2 spans 9.2 s. QEMU held its control queue for 5.0 s of them between the two steps of the 477 unmaps, 10.5 ms each in the mean and 33 ms at most ([upstream.md](upstream.md#qemu-stops-virtio-gpus-queue-while-it-unmaps-a-blob)). Every process of the guest sends its commands through that queue, so four such cases at once take four times as long. A second try runs the failed cases together and meets the same limit.

## The repair

`deqp.sh` turns dEQP's watchdog off and judges by the kernel's counts for the process, as [its section](../../tests/graphics/Readme.md#the-deqp-runner) says. On six slow cases of the part, A, B and C among them, the old runner gave two timeouts and the new one none in two runs.

A case that does hang must still end. Holding the host's render thread stopped QEMU and the whole guest with it, so the proof is a stand-in for `deqp-vk` on Rach2, with the limit on processor time cut from 600 s to 100 s. The two that end did so in both tries:

| The stand-in's case | Result | In 300 looks |
|---|---|---|
| waits as Venus does, 256 yields and then sleeps that double from 160 us | `Timeout`, stands still | no fault, 27 s and 15 s of processor time |
| spins | `Timeout`, runs on | 100 s of processor time, after some 100 s |
| works at a twentieth of a processor for 330 s | `Pass` | no fault, over 30 s |
| sleeps and takes a new page each 10 s for 330 s | `Pass` | some 30 faults, under 1 s |

A stall of the host is charged to the process that the guest's processor was running, which can only delay the end of a case that stands still.

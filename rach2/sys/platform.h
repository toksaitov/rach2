/*
 * platform.h: the machine's own devices around the processor, which the boot
 * brings up in an order the shared kernel decides (kernel.c).
 */
#ifndef _PLATFORM_H_
#define _PLATFORM_H_

#include "irq.h"

#include "arch/arch.h"
#include "lib/kint.h"

struct process;

/*
 * arch/x86/platform.c defines these for a PC, with the processors' start in
 * arch/x86/smpboot.c; a port to another machine defines these and the
 * devices behind them.
 */

/**
 * Make the processor ready to take interrupts and exceptions, and turn
 * interrupts on: on a PC the descriptor tables, the task state segment,
 * whose stack an entry from user mode switches to, with the boot stack
 * ending at `boot_stack_top`, and the interrupt table's handlers. On a PC it
 * first sets up the page attribute table, which gives the framebuffer's
 * mapping write-combining (arch/x86/pat.h), and the counters' freeze in SMM
 * (`platform_pmu_cpu_setup`).
 */
void platform_cpu_init(uintptr_t boot_stack_top);

struct frame_map;

/**
 * Take out of the boot's memory map `map`, before the frame allocator is
 * made from it, the memory the machine's devices use that the firmware's
 * map may not mark: on a PC the stolen memory of Intel's GPU, as Linux's
 * early quirks do. Configuration space is reached by mechanism #1 alone.
 */
void platform_memory_reserve(struct frame_map *map);

struct boot_info;

/**
 * Read the firmware's description of the machine, once paging is on and
 * before the interrupt controllers and the timer start: on a PC, ACPI's
 * tables, from the RSDP `boot` gives or from the BIOS area, SMBIOS's, the
 * counter the timer is measured against, PCI configuration through ECAM
 * where the tables give a window for it, and whether the pages the other
 * processors start in are free memory.
 */
void platform_firmware_init(const struct boot_info *boot);

/** Report what the firmware left in the machine's devices, before the
 * drivers change it: `rach2.diag`'s full report and the interrupt
 * controller's state. */
void platform_report(void);

/** Show `rach2.diag`'s report once more and wait for a key or a byte on the
 * serial line, before init takes the console. */
void platform_report_hold(void);

/**
 * Bring up the interrupt controllers and start the periodic tick, TICK_HZ
 * times a second, with `tick` its handler, and check that it arrives.
 * Interrupts are on when this returns.
 */
void platform_timer_start(isr_handler_t tick);

/** The ticks a second `platform_timer_start` set. */
uint32_t platform_timer_hz(void);

/** Probe the disk controllers only this platform has, after the shared
 * ones (on a PC, the ATA channels, after AHCI). */
void platform_disks_probe(void);

struct audio_driver;

/**
 * The sound device only this platform has, which the boot tries after HD
 * Audio and before the speaker (on a PC, the Sound Blaster 16), with its
 * name for the boot's status in `*name`; NULL when it has none.
 */
struct audio_driver *platform_audio_driver(const char **name);

/** Find the machine's power controller, for the power off. */
void platform_board_init(void);

/**
 * Bring up the firmware's interpreter, on a PC ACPICA (sys/acpi), once the
 * heap, PCI, the tick and the scheduler are up.
 */
void platform_firmware_start(void);

/**
 * Register the platform's devices of each processor, on a PC its
 * /dev/cpu/N/msr (arch/x86/msrdev.h) and cpufreq directory in /sys
 * (arch/x86/cpufreq.h), once every processor has started.
 */
void platform_cpus_started(void);

/**
 * Make the platform's kernel threads, on a PC ACPICA's, the wireless
 * worker's, the PS/2 mouse's and the TCO watchdog's, once the first program
 * has its pid, so that init is process 1. Every processor runs by then, and
 * a PC starts the counts debugfs's `exits` prints, with `rach2.exits`
 * (arch/x86/exits.h).
 */
void platform_threads_start(void);

/** Take keystrokes from the platform's own keyboard, which a USB keyboard
 * joins later; on a PC, none when the 8042's setup fails. */
void platform_keyboard_init(void);

/** Probe the platform's own mouse, unless `rach2.nomouse` says not to; on a
 * PC, none when the 8042's setup failed, and a mouse whose setup fails the
 * 8042's gives up the keyboard too. */
void platform_mouse_init(void);

/** Have the platform's mouse start its next packet afresh, when the queue is
 * emptied. */
void platform_mouse_resync(void);

/** The platform's disks' work at a tick, from the boot processor under the
 * big lock, while a transfer of theirs waits (`ata_idle_ticks`). */
void platform_tick(void);

/**
 * The processors the firmware lists that this kernel may start, the boot
 * processor first and counted, at most `limit`: on a PC, the MADT's enabled
 * processors whose APIC identities the xAPIC reaches, when the local APIC
 * gives each its tick, a reference counter (the HPET or the PM timer) lets
 * the others read the clock, and the start's pages are free; 1 otherwise.
 */
int platform_cpu_count(int limit);

/**
 * Start processor `cpu`, from 1 to one less than `platform_cpu_count`, on
 * the stack ending at `stack_top`. It takes the boot processor's page
 * attribute table and floating-point format, loads its own descriptor
 * tables, enables its local interrupt controller and starts its tick, then
 * calls `entry(cpu)` with interrupts off, which does not return. 0 once it
 * has reached `entry`; -1 when it did not answer in time, and is held reset.
 */
int platform_cpu_start(int cpu, uintptr_t stack_top, void (*entry)(int cpu));

/** Send processor `cpu` the interprocessor interrupt, whose handler is
 * `smp_ipi` (proc/smp.h). */
void platform_cpu_ipi(int cpu);

/** Send each processor of the set `cpus`, bit N for processor N, the
 * interprocessor interrupt, with as few messages as the controller allows:
 * one for each cluster of processors in x2APIC mode, one for each
 * processor otherwise. */
void platform_cpu_ipi_many(uint64_t cpus);

/** Send processor `cpu` a non-maskable interrupt, which reaches it with its
 * interrupts off: the watchdog's backtrace request (watchdog.c) and the
 * panic's stop of a processor that did not take the interprocessor
 * interrupt (`smp_stop_others`). */
void platform_cpu_nmi(int cpu);

/*
 * The lockup detectors' part of the machine (watchdog.c), which
 * arch/x86/pmu.c and nmiwd.c define for a PC: the hard-lockup detector's
 * source of NMIs, a performance counter of unhalted core cycles that raises
 * one each `watchdog_thresh` seconds, as Linux's perf event for the NMI
 * watchdog does, and what the reports read of the processor and its frames.
 */

/**
 * Find the counter, once, on the boot processor: an architectural
 * performance monitor of version 1 or later with the core-cycles event
 * (`cpuid` leaf 0xA), or AMD's core counters (leaf 0x80000001, ECX bit
 * 23), seen to count. 1 when there is one; 0 when there is none, as under
 * QEMU's emulator or a hypervisor that gives no PMU, and the detector falls
 * back to the buddy check. The result is logged.
 */
int platform_pmu_probe(void);

/**
 * Stop the running processor's performance counters while it is in SMM,
 * by IA32_DEBUGCTL's FREEZE_WHILE_SMM, on Intel's architectural monitor of
 * version 2 or later where IA32_PERF_CAPABILITIES offers the bit, as
 * Linux's perf does by default (arch/x86/events/intel/core.c:5153-5154 and
 * 5452-5463): without it a counter of user mode alone counts the work of
 * firmware that runs SMM at CPL 3. Linux tries the write on every version 2
 * monitor and ignores its #GP (arch/x86/lib/msr.c:39-62); here the
 * capability is asked first, since the i686 kernel has no recoverable
 * write, and no MSR it reads can fault. KVM carries the bit into a
 * guest's IA32_DEBUGCTL (kvm/vmx.c). Each processor runs it once as it
 * starts, with interrupts off.
 */
void platform_pmu_cpu_setup(void);

/**
 * Program this processor's counter to raise an NMI after each `cycles`
 * unhalted core cycles, its local APIC's counter entry an NMI; called on
 * the processor itself, with interrupts off. A period wider than the
 * counter's writable width is counted in parts (`platform_pmu_overflow`).
 */
void platform_pmu_enable(uint64_t cycles);

/** Count the kernel's cycles, or its instructions when `instr`, on this
 * processor with a second counter that raises an NMI every `period` of them;
 * stop it when `period` is 0. Interrupts are off. */
void platform_pmu_sample(int instr, uint32_t period);

/** Return 1 when that counter has run out, and load it again; else 0. Only
 * the NMI's handler calls it. */
int platform_pmu_sampled(void);

/** The count of this driver's writes to this processor's performance
 * monitoring registers since boot, NMIs' among them. KVM keeps the host's
 * global and fixed counter controls that it read (kvm/pmu.c) until the
 * count moves, as Linux's KVM takes them from perf's own record of them.
 * Any context. */
uint32_t platform_pmu_writes(void);

/** Stop this processor's counter and mask its APIC entry, as Linux's
 * `clear_local_APIC` masks APIC_LVTPC; nothing when it is not running.
 * Called with interrupts off, by the detector, at a panic and on each
 * processor a stop halts. */
void platform_pmu_disable(void);

/**
 * In the NMI handler: 1 when this processor's counter raised the NMI, which
 * it acknowledges and loads again; 0 otherwise, for an NMI of another
 * source or a late one. `*due` is set to 1 when the whole period passed, 0
 * when a part of a wide one did. The counter's APIC entry is unmasked on
 * every call while the counter runs, overflow or not, since a late NMI
 * masked it too.
 */
int platform_pmu_overflow(int *due);

/**
 * The unhalted core cycles this processor has run since its counter was
 * last armed, into `*cycles`, and the arming's number into `*epoch`; 1, or
 * 0 while no counter runs. A count is comparable only with one of the same
 * epoch. Under a hypervisor whose counters count the guest alone, as KVM's
 * do, the cycles stand still while the host runs something else, so that
 * a stretch of time with few cycles is one the processor did not run. A
 * load's cycles past its overflow, before the NMI loads it again, are lost.
 * Any context but the NMI; interrupts are off.
 */
int platform_pmu_cycles(uint64_t *cycles, uint32_t *epoch);

/** In the NMI handler, after the callback of an overflow that
 * `platform_pmu_overflow` took has run: on AMD, open the window for a late
 * NMI (`platform_pmu_late`) from now. */
void platform_pmu_handled(void);

/**
 * In the NMI handler, for an NMI no source claimed: 1 while this
 * processor's counter may still raise one late, for 100 ms of TSC after it
 * was stopped or armed again while it ran and, on AMD, after the handler
 * finished with an overflow (`platform_pmu_handled`), which the handler
 * then claims; 0 otherwise, and always without a counter.
 */
int platform_pmu_late(void);

/** The processor's clock in cycles a second, as Linux's `cpu_khz` gives it
 * times 1000: the TSC's measured rate, which on Intel's processors since
 * Nehalem is the nominal clock, measured by `platform_pmu_probe` with or
 * without a counter; 0 before it. */
uint64_t platform_cpu_hz(void);

/**
 * Log the registers of the frame `p` at level `level` under `subsystem`, in
 * Linux's `show_regs` layout, and the return addresses of its frames: the
 * kernel has no symbol table, so the call trace gives addresses, which
 * `addr2line -e` of the kernel's image names.
 */
void platform_show_regs(const char *subsystem, int level, const isr_params_t *p);

/** Whether the frame `p` interrupted a processor halted in its idle wait,
 * at the instruction after the halt, as Linux's `cpu_in_idle` asks of the
 * interrupted address. */
int platform_frame_idle(const isr_params_t *p);

/** Log the return addresses of the caller's frames, from its frame pointer
 * up its thread's kernel stack, as Linux's `dump_stack` does where no
 * interrupted frame is at hand. */
void platform_show_stack(const char *subsystem, int level);

/** The instruction and frame pointer at which the blocked thread `t` is
 * stopped in its switch away, from what the switch saved on its stack. */
void platform_blocked_frame(const struct process *t, uintptr_t *pc, uintptr_t *fp);

#endif /* _PLATFORM_H_ */

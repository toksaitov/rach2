/* The shared boot (`kernel_main`), the mount of the root, the kernel debug
 * shell, and the end of a process by a signal and of the machine. */

#include "sys/svctimer.h"
#include "sys/idle_timer.h"
#include "sys/arch/arch.h"
#include "kernel.h"

#include "sys/kio.h"
#include "sys/lib/kerrno.h"
#include "sys/fpu.h"
#include "sys/klog.h"
#include "sys/serial.h"
#include "sys/syscall.h"
#include "sys/display/fb.h"
#include "sys/module.h"
#include "sys/printk.h"
#include "sys/display/blank.h"
#include "sys/cmdline.h"
#include "sys/irq.h"
#include "sys/mm/heap.h"
#include "sys/mm/paging.h"
#include "sys/pci.h"
#include "sys/mm/mm.h"
#include "sys/proc/tgroup.h"
#include "sys/proc/ptrace.h"
#include "sys/proc/coredump.h"
#include "sys/mm/kheap.h"
#include "sys/mm/frame.h"
#include "sys/mm/pagecache.h"
#include "sys/mm/pressure.h"
#include "sys/mm/filecache.h"
#include "sys/mm/filemap.h"
#include "sys/mm/modlayout.h"
#include "sys/mm/thp.h"
#include "sys/block/mbr.h"
#include "sys/block/loop.h"
#include "sys/fs/crc32c.h"
#include "sys/fs/debugfs.h"
#include "sys/lib/lockdep.h"
#include "sys/fs/devfs.h"
#include "sys/fs/kmsg.h"
#include "sys/fs/devtree.h"
#include "sys/fs/procfs.h"
#include "sys/fs/vfs.h"
#include "sys/fs/walkseq.h"
#include "sys/fs/writeback.h"
#include "sys/fs/extsuper.h"
#include "sys/proc/process.h"
#include "sys/io/timerfd.h"
#include "sys/tty/tty.h"
#include "sys/tty/pty.h"
#include "sys/ipc/pipe.h"
#include "sys/proc/sched.h"
#include "sys/proc/sched_debug.h"
#include "sys/proc/smp.h"
#include "sys/proc/callstat.h"
#include "sys/proc/suspend.h"
#include "sys/proc/work.h"
#include "sys/power.h"
#include "sys/evdev.h"
#include "sys/proc/elf.h"
#include "sys/proc/uimage.h"
#include "sys/lib/kirq.h"
#include "sys/lib/krandom.h"
#include "sys/lib/rcu.h"
#include "sys/lib/ksignal.h"
#include "sys/rtc.h"
#include "sys/fs/krffs.h"
#include "sys/fs/krffsmount.h"
#include "sys/timer.h"
#include "sys/hrtimer.h"
#include "sys/platform.h"
#include "sys/pstore/pstore.h"
#include "sys/boot.h"
#include "sys/latency.h"
#include "sys/input.h"
#include "sys/usb/usb.h"
#include "sys/media/v4l2.h"
#include "sys/block/block.h"
#include "sys/block/ahci.h"
#include "sys/block/nvme.h"
#include "sys/block/virtio_blk.h"
#include "sys/block/usbdisk.h"
#include "sys/audio/audio.h"
#include "sys/audio/audio_debug.h"
#include "sys/audio/hda.h"
#include "sys/audio/hda_hdmi.h"
#include "sys/speaker.h"
#include "sys/udelay.h"
#include "sys/network/net.h"
#include "sys/network/conntrack/conntrack.h"
#include "sys/network/netconf.h"
#include "sys/block/diskcmd.h"
#include "sys/block/diskinfo.h"
#include "sys/block/disk.h"
#include "sys/block/recovery.h"
#include "sys/network/driver/netdev.h"
#include "sys/network/driver/rtl8168.h"
#include "sys/network/driver/tap.h"
#include "sys/network/driver/vhost_net.h"
#include "sys/network/driver/virtio_net.h"
#include "sys/network/netconsole.h"
#include "sys/network/ip/icmp.h"
#include "sys/network/ip/ip.h"
#include "sys/network/tcp/tcp.h"
#include "sys/network/ip6/ip6.h"
#include "sys/network/socket/netlink.h"
#include "sys/network/socket/socket.h"
#include "sys/network/wireless/wiphy.h"
#include "sys/network/driver/ath9k/ath9k.h"
#include "sys/lib/kint.h"
#include "sys/lib/kstd.h"
#include "sys/lib/kstring.h"
#include "sys/vdso.h"
#include "sys/watchdog.h"
#include "sys/drm/drm.h"
#include "sys/drm/drm_frame_trace.h"
#include "sys/virtio/virtio.h"
#include "sys/virtio/virtio_console.h"
#include "sys/virtio/virtio_input.h"
#include "sys/component.h"
#if defined(__x86_64__)
#include "sys/kvm/kvm_iface.h"
#include "sys/vfio/vfio.h"
#endif

/* The boot stack and the guard page below it, from the architecture's
 * loader.s. */
extern char stack[];
extern char stack_guard[];

/*
 * The debug shell's command line: the bytes typed, how many, and whether
 * Enter has ended the line. `kernel_shell_active` is set while the shell
 * reads the console and cleared when a program takes the console.
 */
#define CMD_BUFFER_SIZE 64
static char cmd_buffer[CMD_BUFFER_SIZE];
static volatile size_t cmd_pos = 0;
static volatile bool cmd_ready = false;
static volatile bool kernel_shell_active = false;

/* The monotonic clock's ticks since boot, which the timer pass moves on at
 * the NTP state's tick length (sys/clock.c's `rtc_tick_advance`). */
volatile uint64_t kernel_ticks = 0;

/*
 * Whole seconds of the monotonic clock since boot and its ticks into the
 * current second, counted beside the tick so that the clock divides no
 * 64-bit count, which the freestanding kernel has no `__udivdi3` for. The
 * seconds wrap after 136 years.
 */
volatile uint32_t kernel_uptime_seconds = 0;
volatile uint32_t kernel_second_ticks = 0;

/* PID of the init process, or 0 when none runs. */
volatile uint32_t init_pid = 0;

/* Whether the boot line has `rach2.rescue` or `init=rescue`, which make the
 * boot start no /sbin/init and run the kernel debug shell. */
static bool rescue_mode = false;

/* Whether the kernel debug shell supervises the programs: set on a rescue
 * boot, and on a boot whose root has no /sbin/init (the test image). It
 * decides what the end of an init process does: under the shell, the shell
 * runs again, which the test harness relies on; with /sbin/init as PID 1,
 * the end of init is a panic (`panic_init_died`). */
bool debug_shell_is_home = false;

/* The process parked in a read of the console, or NULL; while one is, the
 * debug shell does not read the keyboard (`shell_reads_input`). */
volatile process_t *stdin_waiting_proc = NULL;

static void check_timing(void);
static void check_strings(void);
/* sys/syscall_proc.c calls these three too, and declares them itself. */
void shell_loop(void);
void shell_reset_input(void);
void panic_init_died(void); /* never returns */
static void process_command(const char *cmd);
static void timer_handler(isr_params_t *params);
static bool str_equal(const char *a, const char *b);
static void boot_init_process(void);

/**
 * Unmap the page below the boot stack, its guard (loader.s), so that the
 * boot, process 0, the debug shell and the programs they start fault when
 * they run the stack past its base, as a thread does below a stack
 * `kstack_alloc` gives. The page is part of the kernel image, whose frames
 * no allocator gives, and the identity window's page tables are shared by
 * every directory, so it stays unmapped everywhere. A linker that did not
 * align it to a page would have put other data in that page, and the boot
 * stops there by name rather than unmap it.
 */
static void guard_boot_stack(void)
{
    if ((uintptr_t)stack_guard & (PAGE_SIZE - 1)) {
        k_panic("boot: the boot stack's guard is not a page of its own");
    }
    unmap_kernel_frame((uintptr_t)stack_guard);
}

/** The bytes of the pages that hold the module `mod`, 0 for an empty one,
 * and the first page's physical address in `*first`. */
static uintptr_t module_span(const module_info_t *mod, uintptr_t *first)
{
    *first = mod->phys & ~(uintptr_t)(PAGE_SIZE - 1);
    if (mod->size == 0) {
        return 0;
    }
    return ((mod->phys + mod->size + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1)) - *first;
}

/** Size the kernel's layout for this boot (`mmu_layout`): a region for the
 * modules' pages, and the page cache's window when the first is to be mounted
 * through it. No module of the few reaches 4 GiB (`modlayout_check`), and a
 * sum past a size_t is taken for the largest. */
static void size_layout(void)
{
    size_t bytes = 0;
    uintptr_t first, span;
    uint32_t m;

    for (m = 0; m < module_count; m++) {
        span = module_span(&module_table[m], &first);
        bytes = span > (size_t)-1 - bytes ? (size_t)-1 : bytes + span;
    }
    mmu_layout(bytes, module_count > 0 && kcmdline_has("rach2.fswindow"));
}

/**
 * Map every boot module into the module region of the kernel's layout,
 * page by page from wherever the loader put it, and point its record at
 * the mapping; the physical address stays in `phys`. The region is 64 MiB at
 * the most, a bound of this layout, and a set of modules that does not fit
 * stops the boot by name rather than reading a module in part.
 */
static void map_modules(void)
{
    uintptr_t next = KVA_MODULES;
    uint32_t m;

    for (m = 0; m < module_count; m++) {
        module_info_t *mod = &module_table[m];
        uintptr_t first, off, span = module_span(mod, &first);

        if (span == 0) {
            continue;
        }
        if (span > KVA_MODULES + KVA_MODULES_SIZE - next) {
            k_panic("modules: more than the 64 MiB module region holds");
        }
        for (off = 0; off < span; off += PAGE_SIZE) {
            map_kernel_frame(next + off, first + off, 1);
        }
        mod->start = next + (mod->phys - first);
        mod->end = mod->start + mod->size;
        next += span;
    }
}

/** Turn on the kernel's paging over the memory of `map`, in a layout sized for
 * this boot, with the boot modules mapped in it and a guard below the boot
 * stack. */
static void start_paging(struct frame_map *map)
{
    size_layout();
    init_paging(map);
    guard_boot_stack();
    map_modules();
}

/**
 * Write the memory-map entry of `len` bytes at `addr` into `buf` as text,
 * `START-END TYPE`, END being the first address past it, with 64-bit
 * hexadecimal addresses, since the kernel's formatter prints 32-bit words and
 * a map on a 4 GiB machine reaches past them. `type` is the firmware's, 1 to
 * 5 named and any other "other"; a part that does not fit `buflen` is left
 * out.
 */
static void memory_map_line(char *buf, uint32_t buflen, uint64_t addr, uint64_t len, uint32_t type)
{
    static const char digits[] = "0123456789ABCDEF";
    uint64_t v[2];
    uint32_t pos = 0, k;
    int shift;

    v[0] = addr;
    v[1] = addr + len;
    for (k = 0; k < 2 && pos + 20 < buflen; k++) {
        if (k == 1) {
            buf[pos++] = '-';
        }
        buf[pos++] = '0';
        buf[pos++] = 'x';
        for (shift = 60; shift >= 0; shift -= 4) {
            buf[pos++] = digits[(v[k] >> shift) & 0xF];
        }
    }
    if (pos + 12 < buflen) {
        const char *name = type == 1   ? " available"
                           : type == 2 ? " reserved"
                           : type == 3 ? " acpi"
                           : type == 4 ? " nvs"
                           : type == 5 ? " bad"
                                       : " other";

        for (k = 0; name[k] && pos + 1 < buflen; k++) {
            buf[pos++] = name[k];
        }
    }
    buf[pos] = '\0';
}

/** Hold `first` to `last` of memory for the host, so that no PCI BAR over
 * it is claimed (`frame_map_host_ranges`, `pci_host_reserve`). */
static void host_memory_hold(uint64_t first, uint64_t last)
{
    pci_host_reserve(first, last, 0);
}

static bool test_timer(uint32_t *waited_us);
static bool test_udelay(uint32_t *measured_ms);
static bool test_clock(uint32_t *measured_us, const char **why, uint32_t *walk_clock,
                       uint32_t *walk_tick);
static bool test_usermode(void);
static void test_switch(void);
static void test_preempt(void);
static void exec_program(int argc, char *argv[]);
static void enter_program(struct mm *mm, const char *name, uintptr_t entry, uintptr_t sp);

/* For each processor past the boot one, the tick count its last tick read and
 * how many of its ticks since read the same (`timer_pass_late`); and the
 * passes of the clock those processors' ticks made for a late boot processor,
 * under `clock_pass_lock`. */
static uint32_t timer_seen[NR_CPUS];
static uint32_t timer_unmoved[NR_CPUS];
static uint32_t timer_passes_late;

/* The clock's pass has one writer at a time, as Linux's `jiffies_lock`
 * (kernel/time/tick-sched.c:91); a tick that finds another processor in the
 * pass leaves the pass to it, since that one counts the ticks due from the
 * reference whoever's tick it is. Row 10 of the lock order. */
static struct spinlock clock_pass_lock = SPINLOCK_INIT_NAMED("clock_pass");

static void timer_clock_try(int late);

/**
 * Advance the clocks since boot by the raw ticks the clock says this
 * interrupt counts (`timer_tick_clock`), none for one delivered again and
 * more than one for one that came late, each the NTP state's tick length,
 * which moves the tick count and the uptime (`rtc_tick_advance`), and the
 * vDSO's coarse clocks to the tick's edge before the count shows
 * (`vclock_tick_edge`); give the
 * NTP state each second of real time that began (`rtc_seconds`), whose tick
 * length the next ticks take; carry the vDSO's clock on to the tick at that
 * rate (`vclock_tick`); and measure the gap since the last pass
 * (`latency_tick`). The caller holds `clock_pass_lock` with interrupts off, and
 * readers of the tick on other processors read it inside its sequence count
 * (`tick_count`, clock.c).
 */
static void timer_clock_pass(void)
{
    int64_t length = rtc_tick_length();
    uint32_t seconds;

    tick_write_begin();
    seconds = rtc_tick_advance(timer_tick_clock(), length);
    vclock_tick_edge(rtc_tick_coarse_ns());
    tick_write_end();
    if (seconds != 0) {
        rtc_seconds(seconds);
    }
    vclock_tick();
    latency_tick();
}

/* Each processor's timer for an interrupt that somebody wants there and that
 * the timer itself has no other work for: the watchdog of an idle processor and
 * the timers of a virtual machine's processor. `at` is the time it waits for, 0
 * for none. Only its processor starts it, with interrupts off, so it is in no
 * other tree. */
static struct timer_wake {
    struct hrtimer timer;
    int64_t at;
} timer_wakes[NR_CPUS];

/** The function of such a timer: what is due is found by whoever asked. */
static void timer_wake_event(struct hrtimer *timer)
{
    ((struct timer_wake *)(void *)timer)->at = 0;
}

void timer_wake_at(int64_t ns)
{
    uint32_t flags = kirq_save();
    struct timer_wake *w = &timer_wakes[arch_cpu_id()];

    if (w->at == 0 || ns < w->at) {
        w->at = ns;
        w->timer.fn = timer_wake_event;
        hrtimer_start(&w->timer, ns);
    }
    kirq_restore(flags);
}

/**
 * The clock's pass, which reads the reference counter three times, is made only
 * when a tick may have gone by (`rtc_pass_due`), since between two edges it
 * counts nothing. The timers' functions take only locks of their own, as those
 * of Linux's hrtimer_interrupt do (kernel/time/hrtimer.c:1849, 1860), and post
 * the signals of alarms and POSIX timers themselves. They may have woken a
 * thread that competes with the one this processor runs, whose slice then has
 * an end (`sched_slice_rearm`).
 */
void timer_queue_pass(void)
{
    if (timer_tick_shared() && rtc_pass_due()) {
        timer_clock_try(0);
    }
    if (hrtimer_run() != 0) {
        sched_slice_rearm();
    }
}

/**
 * Whether this processor, not the boot one, should make the clock's pass: the
 * tick count has not moved on over two of its ticks, so the boot processor's
 * is late, as when it runs with interrupts off; and a reference keeps the
 * clock, so that any processor may count the tick (`timer_tick_shared`), whose
 * count then comes from the reference and not from this processor's ticks.
 */
static int timer_pass_late(void)
{
    uint32_t c = arch_cpu_id();
    uint32_t now = (uint32_t)kernel_ticks;

    if (timer_seen[c] != now) {
        timer_seen[c] = now;
        timer_unmoved[c] = 0;
        return 0;
    }
    if (++timer_unmoved[c] < 2u || !timer_tick_shared()) {
        return 0;
    }
    timer_unmoved[c] = 0;
    return 1;
}

uint32_t timer_late_passes(void)
{
    return timer_passes_late;
}

/** Make the clock's pass unless another processor is making it, and wake the
 * sleepers of real time if it brought a leap second. `late` counts a pass
 * made for a late boot processor. */
static void timer_clock_try(int late)
{
    if (!spin_trylock(&clock_pass_lock)) {
        return;
    }
    if (late) {
        timer_passes_late++;
    }
    timer_clock_pass();
    spin_unlock(&clock_pass_lock);
    proc_clock_look();
}

/**
 * The boot processor's periodic work, each part under a lock of its own: the
 * lag device's answers under its lock, the block requests' deadlines under the
 * pool's lock, the ATA drives, while a transfer waits, which a lost interrupt
 * would leave waiting, under their channels' locks, and the look for what a
 * lost interrupt of a USB controller left under the controllers' locks.
 * Interrupts are off.
 */
static void timer_own_work(void)
{
    block_lag_tick();
    block_request_tick();
    if (ata_idle_ticks() <= 1u) {
        platform_tick();
    }
    usb_poll();
}

/** Sample the load averages, the function of the load's timer, which waits
 * for the next sample. It takes no lock. */
static void timer_load_event(struct hrtimer *timer)
{
    hrtimer_start_range(timer, timer_tick_at(tick_count() + sched_load_tick()), TICK_NS);
}

static struct hrtimer load_timer = HRTIMER_INIT(timer_load_event);

/** Write out the log records that were kept where they were made: every
 * processor's tick does, and an idle one's last step before its wait, so that a
 * record is a tick late at most whoever is stuck. While another processor
 * writes records, they are left to that one or to the next tick. Interrupts are
 * off. */
static void timer_log_work(void)
{
    if (klog_kept()) {
        klog_flush();
    }
}

/* When the boot processor next serves those services while its tick is
 * stopped: the tick count, and for a poll a millisecond away the time by
 * `timer_now_us`, 0 for none. That processor writes them when it reads the
 * services, another one when it finds an earlier need and kicks it
 * (`timer_idle_notify`), under `service_lock`, which is held over the boot
 * processor's reading too: whoever changes a service's state after that
 * reading then finds the time it gave. `service_kicked` is set until that
 * kick is served. */
static struct spinlock service_lock = SPINLOCK_INIT_NAMED("service_lock");
static uint32_t idle_boot_until;
static uint32_t idle_poll_us;
static volatile uint32_t service_kicked;

/* The boot processor's one timer for its services that have none of their
 * own: its function does what is due and asks each for its next time. Only
 * that processor starts it, with interrupts off, so it is in no other tree.
 * `service_timer_at` is the time it waits for, 0 for none, and
 * `service_timer_tick` the tick that time stands for, or 0. */
static void timer_service_event(struct hrtimer *timer);
static struct hrtimer service_timer = HRTIMER_INIT(timer_service_event);
static int64_t service_timer_at;
static uint64_t service_timer_tick;

/** Set the next service `wait` ticks from now, one tick as the poll in a
 * millisecond, whatever the scheduler's tick is. `service_lock` is held. */
static void timer_service_target(uint32_t wait)
{
    idle_boot_until = (uint32_t)kernel_ticks + wait;
    idle_poll_us = wait == 1u ? (timer_now_us() + 1000u) | 1u : 0;
}

/** What is left until the next service: microseconds to a poll, with `*poll`
 * set, and otherwise whole ticks; 0 or less once it is due. Interrupts are
 * off. */
static int32_t timer_service_left(int *poll)
{
    uint32_t us, until;

    spin_lock(&service_lock);
    us = idle_poll_us;
    until = idle_boot_until;
    spin_unlock(&service_lock);
    *poll = us != 0;
    return us != 0 ? (int32_t)(us - timer_now_us()) : (int32_t)(until - (uint32_t)kernel_ticks);
}

/** Start `service_timer` for the next service; other processors do nothing. A
 * service that is due gets an immediate event, and a whole tick still to come
 * keeps the time it was first converted to. Interrupts are off. */
static void timer_service_install(void)
{
    uint64_t tick = 0;
    int64_t at;
    int32_t left;
    int poll;

    if (arch_cpu_id() != 0) {
        return;
    }
    left = timer_service_left(&poll);
    if (left <= 0) {
        at = rtc_monotonic_ns() + 1;
    } else if (poll) {
        at = rtc_monotonic_ns() + (int64_t)left * 1000;
    } else {
        tick = tick_count() + (uint32_t)left;
        at = service_timer_at != 0 && service_timer_tick == tick ? service_timer_at
                                                                 : timer_tick_at(tick);
    }
    service_timer_tick = tick;
    if (at != service_timer_at) {
        service_timer_at = at;
        hrtimer_start(&service_timer, at);
    }
}

/* What each service with no timer of its own answers for the ticks until it
 * is next due, from 1 to TICK_HZ (sys/idle_timer.h). */
static uint32_t (*const service_queries[])(void) = {ata_idle_ticks, block_request_idle_ticks,
                                                    block_lag_idle_ticks, usb_idle_ticks};

/** The ticks until the first service is due, at least 1, a poll, and at most a
 * second, which extends the reference counter before it wraps and carries
 * timekeeping and NTP through each second. Interrupts are off. */
static uint32_t timer_service_ticks(void)
{
    uint32_t wait = klog_kept() ? 1u : TICK_HZ, next;
    unsigned int i;

    for (i = 0; i < sizeof(service_queries) / sizeof(service_queries[0]); i++) {
        next = service_queries[i]();
        wait = next < wait ? next : wait;
    }
    return wait != 0 ? wait : 1u;
}

/** Ask the services when they are next due and start the boot processor's
 * timer for then. That processor's, with interrupts off. */
static void timer_service_rearm(void)
{
    spin_lock(&service_lock);
    timer_service_target(timer_service_ticks());
    spin_unlock(&service_lock);
    timer_service_install();
}

/** As `timer_service_rearm`, from the boot processor's tick: while its ticks
 * come, and serve what is due at each, the timer is wanted only for a poll
 * between two, or once its time has passed. */
static void timer_service_tick(void)
{
    if ((int32_t)(idle_boot_until - (uint32_t)kernel_ticks) <= 0 || timer_service_ticks() <= 1u) {
        timer_service_rearm();
    }
}

/** Run the boot processor's due services, each under locks of its own: the
 * function of `service_timer`. Interrupts are off and no lock is held. */
static void timer_service_event(struct hrtimer *timer)
{
    int poll;

    (void)timer;
    service_timer_at = 0;
    if (timer_service_left(&poll) > 0) {
        timer_service_install();
        return;
    }
    timer_own_work();
    timer_log_work();
    timer_service_rearm();
}

/** Start the timer for the time another processor gave; unrelated kicks leave
 * it alone. Interrupts are off and no lock is held. */
void timer_service_ipi(void)
{
    if (arch_cpu_id() == 0 && service_kicked && arch_atomic_xchg(&service_kicked, 0u) != 0) {
        timer_service_install();
    }
}

/** Whether the idle task must return to selection, with interrupts off.
 * A wake leaves its flag set until the scheduler selects under its lock. */
static int timer_idle_woken(void)
{
    struct percpu *cpu = this_cpu();

    return cpu->current != NULL && cpu->current == cpu->idle && cpu->current->need_resched;
}

/** The records kept go out here (`timer_log_work`), and one this processor
 * logged wakes the log's readers, before the look for ready work. Then the boot
 * processor asks its services when they are next due, and another tells it of
 * an earlier need it finds. No lock but the services' and the log's own is
 * taken. */
int timer_idle_prepare(void)
{
    int64_t deadline;

    timer_log_work();
    kmsg_tick();
    if (timer_idle_woken()) {
        return 0;
    }
    deadline = watchdog_idle_deadline();
    if (deadline != 0) {
        timer_wake_at(deadline);
    }
    if (arch_cpu_id() != 0) {
        timer_idle_notify();
        return !timer_idle_woken();
    }
    timer_service_rearm();
    latency_idle_begin();
    return !timer_idle_woken();
}

/** The services are read before `service_lock` is taken, and the time they
 * give compared under it, since what this processor changed is in its
 * reading. */
void timer_idle_notify(void)
{
    uint32_t wait;
    int earlier;

    if (arch_cpu_id() == 0) {
        return;
    }
    wait = timer_service_ticks();
    spin_lock(&service_lock);
    earlier = (int32_t)((uint32_t)kernel_ticks + wait - idle_boot_until) < 0 ||
              (wait == 1u && idle_poll_us == 0);
    if (earlier) {
        timer_service_target(wait);
        service_kicked = 1;
    }
    spin_unlock(&service_lock);
    if (earlier) {
        smp_kick(0);
    }
}

/** The services are left to their own timer and to the tick, which starts
 * again when a thread is selected. */
void timer_idle_work(void)
{
    if (arch_cpu_id() == 0 && this_cpu()->tick_stopped) {
        timer_clock_try(0);
    }
}

/**
 * Service a processor's scheduler tick, account its elapsed kernel tick units,
 * and preempt its current process.
 *
 * Each step of the tick runs under a spinlock of its own, as Linux's do
 * (`tick_sched_handle`, kernel/time/tick-sched.c:253-278, and
 * `update_process_times`, kernel/time/timer.c:2514-2529). The
 * boot processor's tick makes the clock's pass, which advances the tick count
 * and carries the vDSO's clock on (`timer_clock_pass`), under
 * `clock_pass_lock`, one writer at a time; another processor's tick makes it
 * only when the boot processor's is late (`timer_pass_late`), and none makes it
 * while another is in it. Every tick then accounts itself as idle or busy
 * (`sched_account_tick`) and reads the watched TSC's span where it is the
 * processor's turn (`vclock_watch_cpu`), and one that came in user mode is a
 * quiescent state of its processor (`rcu_tick`). On the boot processor the
 * periodic work that has locks of its own follows (`timer_own_work`): the lag
 * device, the block requests' deadlines, the ATA drives and the look for a lost
 * interrupt of a USB controller. No tick walks a list of timers: every sleeper,
 * alarm and program's timer of a clock is in a processor's tree (hrtimer.h). A
 * signal the accounting finds due, SIGVTALRM, SIGPROF or that of a POSIX timer
 * of processor time, is posted there (`cpu_timer_tick`, `ptimer_cpu_tick`), and
 * the timer set again, as Linux's run_posix_cpu_timers does
 * (kernel/time/posix-cpu-timers.c).
 *
 * Then each processor writes out the log records that were kept where they
 * were made (`timer_log_work`), so that they appear though the processor that
 * made them, or the one that writes the log, is stuck for good, and wakes the
 * log's readers when the log has grown (`kmsg_tick`).
 *
 * The tick is accounted as idle or busy before a signal it posts can wake a
 * process: the accounting records what the processor was doing when this tick
 * arrived, not what it is about to do, and a busy tick is charged to the
 * process it interrupted, as user time when the interrupted code segment is
 * ring 3's and as system time otherwise; on the boot processor the clock's
 * pass comes first, so that the ticks it counts are charged by this tick. The
 * handler runs with interrupts off, and nothing it calls waits on hardware.
 *
 * Then the handler counts the tick against the current thread's slice
 * (`sched_tick`) and asks for a switch once the slice has run out or a thread
 * should run first; the interrupt's end takes it (`sched_irq_exit`): at once
 * when the current process is in user mode, and at the call's exit when it is
 * inside a system call, since a switch in the middle of one is unsafe; timer
 * IRQs stay enabled during a call to keep the clock and the timers going. A
 * kernel thread defers the switch to its next sleep or service point
 * (`no_tick_switch`), as Linux without CONFIG_PREEMPTION does. Process 0 and
 * the debug shell's test threads are switched at once, unless inside klog
 * (`klog_inside`), in a record, a console write or a console byte, as process 0
 * is while the debug shell prints a line; such a thread gives way at a later
 * tick.
 */
static void timer_handler(isr_params_t *params)
{
    int boot = arch_cpu_id() == 0;

    if (boot) {
        timer_clock_try(0);
    }
    sched_account_tick(FRAME_USER(params) != 0, timer_tick_due());
    rcu_tick(FRAME_USER(params) != 0);
    if (!boot && timer_pass_late()) {
        timer_clock_try(1);
    }
    vclock_watch_cpu();
    if (boot) {
        timer_own_work();
    }

    timer_log_work();
    if (boot) {
        timer_service_tick();
    } else if (cpu_table[0].tick_stopped) {
        timer_idle_notify();
    }
    kmsg_tick();
    sched_tick();
}

/**
 * The shell's `lockup KIND SECONDS`, the lockup detectors' test
 * (`watchdog_test`): `soft` holds this processor in the kernel with
 * interrupts on, `hard` with them off, and `hung` has a kernel thread sleep
 * uninterruptibly, each for SECONDS, and the shell waits for the end.
 */
static void shell_lockup(const char *args)
{
    char kind[8];
    unsigned long secs = 0;
    int n = 0;

    while (args[n] && args[n] != ' ' && n < (int)sizeof(kind) - 1) {
        kind[n] = args[n];
        n++;
    }
    kind[n] = '\0';
    if (args[n] != ' ' || k_strtoul(args + n + 1, k_strlen(args + n + 1), &secs) != 0 ||
        secs == 0 || secs > 3600) {
        console_puts("usage: lockup soft|hard|hung SECONDS (1 to 3600)");
        return;
    }
    console_printf("lockup: %s: %u s\n", kind, (unsigned int)secs);
    if (watchdog_test(kind, (unsigned int)secs) != 0) {
        console_puts("lockup: refused");
        return;
    }
    console_puts("lockup: done");
}

/**
 * Write the core file of the current process, which the signal `signo` ends,
 * and let the threads parked for it go (`core_release`). Returns the status the
 * process ends with: `signo` with WCOREFLAG, which WCOREDUMP reads, only when
 * the whole file was written and no SIGKILL came during the dump, and `signo`
 * otherwise. A SIGKILL to the process during the dump stops the file and makes
 * the process's status SIGKILL's (`sig_complete`), which WCOREFLAG then is not
 * added to, as Linux 6.12.115's `coredump_finish` leaves out 0x80
 * (fs/coredump.c:473-474). The look for that SIGKILL and the status are one
 * region of the signals' lock, as there. The caller has set `in_syscall` and
 * enabled interrupts, as a system call writing the file would: the timer does
 * not switch away in the middle of the file system's work, and a disk that
 * answers only by interrupt, as a USB stick does, can be waited for.
 */
static int32_t terminate_core(int32_t signo)
{
    uint32_t flags;
    int32_t rc;
    int dumped;

    rc = fs_core_file(signo, current_proc->rlim[RLIM_CORE].cur);
    flags = signal_state_lock();
    dumped = rc == 0 && !(current_proc->sig_pending & KSIG_BIT(SIGKILL));
    if (dumped) {
        current_proc->tg->exit_code = signo | WCOREFLAG;
    }
    current_proc->tg->core_dumping = 0;
    signal_state_unlock(flags);
    core_release();
    return dumped ? signo | WCOREFLAG : signo;
}

/**
 * Print the line the probe runner scores for init `pid`, which ended with
 * its process's wait status `status`: sys_exit's for an exit, terminate's
 * for a signal. The status is the process's, so a thread that exit_group's
 * SIGKILL ends last reports the group's exit.
 */
void init_end_line(uint32_t pid, int32_t status)
{
    if ((status & 0x7F) == 0) {
        klog(KLOG_INFO, "sys_exit",
             "init process %d exited with status %d, returning to kernel shell", pid,
             (status >> 8) & 0xFF);
    } else {
        klog(KLOG_INFO, "terminate",
             "init process %d killed by signal %d, returning to kernel shell", pid, status & 0x7F);
    }
}

/**
 * The whole process ends: its other threads are sent SIGKILL
 * (`proc_group_exit`), and whichever thread ends last publishes the death,
 * posts SIGCHLD and wakes a parent blocked in waitpid. The exit code is the
 * wait status of a death by a signal, the signal in its low seven bits.
 * The thread's exit event comes once its process's end has begun and its
 * core is written, and reports the status `do_group_exit` would give
 * Linux 6.12.115's `do_exit` (kernel/exit.c:897-898, 1075-1096): the
 * process's status before this thread parks for a core, or after writing
 * one itself, or 0 when another thread's execve ends this one. Only the
 * dumper's event includes WCOREFLAG (fs/coredump.c:472-476).
 *
 * A core file is written (`terminate_core`) only when no other thread has begun
 * to end the process, which `proc_group_exit` judges in the region that begins
 * the end: the group's `core_dumping` is set there before the others are sent
 * SIGKILL, each of them parks before it releases anything (`core_park`), the
 * file is written once all have parked (`core_notes` waits for them) and before
 * this thread releases anything, and the others go on to their end after it, as
 * Linux's `do_coredump` and `coredump_wait` have it.
 *
 * The teardown runs as a system call does, with `in_syscall` set and interrupts
 * on, also when the signal is acted on at an interrupt's return, which comes
 * here with them off: what it releases and writes may sleep on a disk that
 * answers only by interrupt, and the timer must not switch away in the middle.
 * Interrupts go off again once the process's end is published, before its
 * record can be freed or the processor given up.
 *
 * This thread releases the descriptor table and
 * its reference to the address space, switching off it before its page
 * directory can be freed. A thread that is not the last schedules away and
 * does not run again.
 *
 * The end of init under the debug shell takes the path `sys_exit` takes for
 * an init that exits: the line the probe runner reads is printed, the
 * process freed, and the shell's input reset while interrupts are still off,
 * and `shell_loop` runs again from the top of the boot stack. Any other
 * process stays a zombie for its parent's waitpid, and the next process is
 * scheduled.
 */
void terminate_current_process(int32_t signo)
{
    bool is_init;
    uint32_t pid;
    int core;
    int last;
    int32_t event_status;
    process_t *dead;

    if (!current_proc || current_proc->mm == NULL) {
        return;
    }

    pid = current_proc->tgid;
    is_init = (pid == init_pid && init_pid != 0);
    current_proc->in_syscall = 1;
    arch_irq_enable();
    core = (signo & WCOREFLAG) && current_proc->mm->dumpable &&
           current_proc->rlim[RLIM_CORE].cur >= PAGE_SIZE;
    signo &= 0x7F;
    core = proc_group_exit(signo, core) && core;
    event_status = current_proc->tg->exiting ? current_proc->tg->exit_code : 0;
    if (core) {
        (void)terminate_core(signo);
        event_status = current_proc->tg->exit_code;
    } else if (current_proc->tg->core_dumping) {
        core_park();
    }
    ptrace_event(PTRACE_EVENT_EXIT, (uint32_t)event_status);
    signal_exit_begin();
    last = proc_exit_cleanup(event_status);
    arch_irq_disable();

    if (!last) {
        proc_task_dead();
    }

    if (is_init) {
        if (!debug_shell_is_home) {
            panic_init_died(); /* never returns */
        }
        init_end_line(pid, current_proc->tg->exit_code);
        console_puts("Init process exited. Returning to kernel debug shell.");

        /* The idle task is current before the record is freed, since what
         * the free calls may read the current record. */
        dead = current_proc;
        init_pid = 0;
        sched_adopt(proc_idle);
        if (proc_ended(dead->tg->leader)) {
            proc_release(dead->tg->leader);
        }
        proc_ref_put(dead); /* the processor's, which no switch drops here */

        shell_reset_input();

        sched_disable();

        arch_run_on_stack((uintptr_t)stack + KERNEL_STACK_SIZE, shell_loop);
    }
    proc_task_dead();
}

/**
 * Deliver SIGINT for a keyboard's Ctrl+C to the console's foreground group.
 *
 * The target is the controlling terminal's foreground process group, the
 * same one the serial ^C reaches through the line discipline, not
 * current_proc: inside the keyboard's interrupt, or in the USB thread, the
 * running process may be unrelated. With no foreground group
 * yet, falls back to the running user process only when it belongs to the
 * console's session, so a lone program is still interruptible while a stray
 * ^C never signals an unrelated daemon that happened to be running.
 */
static void kill_foreground_process(void)
{
    console_puts("^C");
    if (console_tty.fg_pgid != 0) {
        tty_signal_group(console_tty.fg_pgid, console_tty.fg_serial, SIGINT);
    } else if (current_proc && current_proc->space_root != 0 &&
               (int)current_proc->sid == console_tty.sid) {
        signal_post(current_proc, SIGINT);
    }
}

/*
 * What the input layer needs from the debug shell (sys/input.h): whether the
 * shell is the one reading, a character for its buffer, and the out-of-band
 * interrupt it takes where there is no session to take it through the line
 * discipline.
 */
int shell_reads_input(void)
{
    return kernel_shell_active && stdin_waiting_proc == NULL;
}

void shell_interrupt(void)
{
    kill_foreground_process();
}

/**
 * Enter, LF or CR as on serial, ends the line and Backspace erases a
 * character, each echoed; a character past the buffer's room is dropped.
 * Before it takes a key, the shell returns a scrolled-back screen to the
 * live one.
 */
void shell_input_char(char c)
{
    if (!kernel_shell_active) {
        return;
    }
    if (c == '\n' || c == '\r') {
        if (k_scrollback_is_active()) {
            k_scrollback_end();
        }
        cmd_buffer[cmd_pos] = '\0';
        cmd_ready = true;
        console_putc('\n');
        return;
    }
    if (c == '\b') {
        if (k_scrollback_is_active()) {
            k_scrollback_end();
        }
        if (cmd_pos > 0) {
            --cmd_pos;
            console_putc('\b');
            console_putc(' ');
            console_putc('\b');
        }
        return;
    }
    if (cmd_pos < CMD_BUFFER_SIZE - 1) {
        if (k_scrollback_is_active()) {
            k_scrollback_end();
        }
        cmd_buffer[cmd_pos++] = c;
        console_putc(c);
    }
}

/** Whether `a` and `b` are the same string. */
static bool str_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b)
            return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

/** Whether `str` begins with `prefix`. */
static bool str_starts_with(const char *str, const char *prefix)
{
    while (*prefix) {
        if (*str != *prefix)
            return false;
        ++str;
        ++prefix;
    }
    return true;
}

/**
 * Whether the tick arrives within five of its periods, which the counter of
 * `k_udelay` measures; `*waited_us` is how long the wait was. The processor
 * does not halt in it: any other interrupt ends a halt, so that a number of
 * halts is no measure of time, and where no interrupt arrives none ends it.
 */
static bool test_timer(uint32_t *waited_us)
{
    uint32_t start_ticks = (uint32_t)kernel_ticks;
    uint32_t step;

    *waited_us = 0;
    while ((uint32_t)kernel_ticks == start_ticks && *waited_us < 5u * TICK_US) {
        step = k_udelay_measured(100);
        if (step == 0) {
            break; /* no counter runs */
        }
        *waited_us += step;
    }

    return (uint32_t)kernel_ticks != start_ticks;
}

/**
 * Check by the tick that `k_udelay` waits for as long as it is asked to.
 *
 * The delay measures itself against the 8254's counter, or the platform's
 * reference counter where the 8254 does not count, and the tick comes from
 * the timer that ticks, the local APIC's or the 8254's. The two arrive at a
 * duration by different arithmetic, so a disagreement is an error in one of
 * them, and the device bring-up sequences that ask for microseconds are only
 * as good as the delay. The wait is 200 ms, at least twenty ticks, so one
 * tick of quantization is five percent of the reading or less, well inside
 * the band below
 * and short enough not to lengthen the boot noticeably. `*measured_ms`
 * reports what was seen, since a wrong figure says more than a failed
 * comparison.
 *
 * The band is 150 to 350 ms, since a delay off by half or double is what a
 * bring-up sequence would notice. The reading is the shortest of up to five
 * waits, and one wait in the band ends the check, so an unloaded boot pays
 * for one. A host with more machines than processors stops this one part way
 * through a wait and delivers the ticks it missed afterwards, so a wait can
 * read long but not short; under such a host every wait can read long, which
 * is why `check_timing` prints the result as a warning.
 */
static bool test_udelay(uint32_t *measured_ms)
{
    uint32_t best = 0xFFFFFFFFu;
    int attempt;

    for (attempt = 0; attempt < 5; attempt++) {
        uint32_t start = (uint32_t)kernel_ticks;
        uint32_t elapsed;

        k_udelay(200000);
        elapsed = (uint32_t)kernel_ticks - start;
        if (elapsed < best) {
            best = elapsed;
        }
        if (best >= 150u * TICK_HZ / 1000u && best <= 350u * TICK_HZ / 1000u) {
            break;
        }
    }
    *measured_ms = best * (1000u / TICK_HZ);
    return best >= 150u * TICK_HZ / 1000u && best <= 350u * TICK_HZ / 1000u;
}

/**
 * Check the microsecond clock against `k_udelay`, which measures time another
 * way, and against the tick. Returns true when both agree; otherwise `*why`
 * says how the check failed.
 *
 * `timer_now_us` counts the reference counter's ticks, or without one the
 * periods of the ticking timer's counter, and reads where it is inside one;
 * `k_udelay` measures the 8254's counter by its drop.
 * A wait of 2 ms is taken eight times and the shortest of them is the
 * reading, `*measured_us`, which must be 1500 to 3500 us: an interrupt in the
 * middle of a wait can only add to it, and the machine writes whole lines to
 * a serial port at eighty-seven microseconds a byte.
 *
 * Then fifty milliseconds, fifty of the tick's periods at 1000 Hz, are walked
 * in single milliseconds with the clock read at every step. A reading that lost
 * which half of the period it was in, or that did not count a wrap, steps
 * backwards there. A clock that runs fast or slow fails too, because the tick
 * measures the same fifty milliseconds beside it, and a clock that counted a
 * sweep as a period, or counted a period twice, would put twice the time in
 * between; the two must agree within a quarter. `*walk_clock` and `*walk_tick`
 * are the two measures of the last walk that did not step backwards.
 *
 * The walk is taken up to three times and passes when one agrees with the
 * tick, and a backwards reading ends a walk and not the check. Under an
 * emulator whose host is busy, a tick can arrive late or not at all inside
 * one walk, which the comparison cannot tell from a slow clock, and an
 * interrupt taken between two reads of the counter has given one backwards
 * reading on real hardware and under a busy emulator; a clock that is wrong
 * is wrong on every walk.
 */
static bool test_clock(uint32_t *measured_us, const char **why, uint32_t *walk_clock,
                       uint32_t *walk_tick)
{
    uint32_t best = 0xFFFFFFFFu;
    uint32_t previous;
    int attempt;
    int i;

    *why = "";
    *walk_clock = 0;
    *walk_tick = 0;

    for (i = 0; i < 8; i++) {
        uint32_t start = timer_now_us();
        uint32_t seen;

        k_udelay(2000);
        seen = timer_now_us() - start;
        if (seen < best) {
            best = seen;
        }
    }
    *measured_us = best;
    if (best < 1500 || best > 3500) {
        *why = "the shortest of eight 2 ms waits is outside 1500 to 3500 us";
        return false;
    }

    for (attempt = 0; attempt < 3; attempt++) {
        uint32_t ticks_before = (uint32_t)kernel_ticks;
        uint32_t clock_before = timer_now_us();
        uint32_t by_clock, by_tick;
        int stepped_back = 0;

        previous = clock_before;
        for (i = 0; i < 50; i++) {
            uint32_t now = timer_now_us();

            if (now < previous) {
                stepped_back = 1;
                break;
            }
            previous = now;
            k_udelay(1000);
        }
        if (stepped_back) {
            *why = "three walks each saw the clock step backwards";
            continue;
        }
        by_clock = timer_now_us() - clock_before;
        by_tick = ((uint32_t)kernel_ticks - ticks_before) * TICK_US;
        *walk_clock = by_clock;
        *walk_tick = by_tick;
        if (by_tick != 0 && by_clock >= by_tick - by_tick / 4u &&
            by_clock <= by_tick + by_tick / 4u) {
            return true;
        }
        *why = "three walks each disagreed with the tick by more than a quarter";
    }
    return false;
}

/**
 * Prove ring 3 works: run the architecture's payload as a process of its
 * own, in an address space with two pages, the payload's at the lowest
 * user address, read-only and executable, and a stack page two pages above
 * it. The payload writes "Hello from ring 3!" through a system call and
 * exits, and the shell comes back as it does after `exec`
 * (`enter_program`). Returns, false, only when the process cannot be made.
 */
static bool test_usermode(void)
{
    uintptr_t code = USER_ADDR_MIN, stack_top = USER_ADDR_MIN + 3 * PAGE_SIZE;
    uintptr_t code_frame, stack_frame;
    struct mm *mm = mm_new();
    uint8_t *page;

    if (!mm) {
        console_puts("  Usermode test: no address space");
        return false;
    }
    code_frame = alloc_user_page(mm->dir, code);
    stack_frame = alloc_user_page(mm->dir, stack_top - PAGE_SIZE);
    if (code_frame == 0 || stack_frame == 0 || paging_zero_frame(code_frame) != 0 ||
        paging_zero_frame(stack_frame) != 0 ||
        vm_insert(&mm->vm, code, code + PAGE_SIZE, VM_PROT_READ | VM_PROT_EXEC, VM_CODE) != 0 ||
        vm_insert(&mm->vm, stack_top - PAGE_SIZE, stack_top, VM_PROT_READ | VM_PROT_WRITE,
                  VM_STACK) != 0) {
        mm_put(mm);
        console_puts("  Usermode test: the payload's pages could not be had");
        return false;
    }
    page = (uint8_t *)kmap_temp(code_frame);
    k_memcpy(page, arch_user_test_code, arch_user_test_size);
    kunmap_temp(page);
    paging_set_writable(mm->dir, code, false);
    console_printf("  Usermode test: payload at 0x%lx, stack below 0x%lx; entering ring 3...\n",
                   (unsigned long)code, (unsigned long)stack_top);
    enter_program(mm, "usermode", code, stack_top);
    return false;
}

/**
 * A kernel process for a test of the shell's, the shell's child, that begins
 * at `entry` on a kernel stack of its own, in the address space `dir`, or,
 * when `dir` is NULL, in whatever directory is loaded when it runs. It has
 * the shell's affinity before it is made ready, since `sched_make_ready`
 * queues it on a processor of that affinity and only that processor takes
 * it from its queue. Unlike a kernel thread, it takes the tick's switch
 * (`no_tick_switch` cleared), since the shell's tests of preemption, the
 * round-robin turns of machine.smp's preempt case among them, are of that
 * switch. NULL when no record or no stack can be had. `test_process_free`
 * gives back both.
 */
static process_t *test_process(page_dir_t *dir, void (*entry)(void))
{
    process_t *p = alloc_process();
    uintptr_t base;

    if (!p) {
        return NULL;
    }
    base = kstack_alloc();
    if (!base) {
        free_process(p);
        return NULL;
    }
    p->kernel_stack = base + KERNEL_STACK_SIZE;
    p->space_root = dir ? get_page_dir_phys(dir) : 0;
    p->page_dir = dir;
    proc_set_parent(p, current_proc->pid);
    p->affinity = current_proc->affinity;
    setup_process_stack(p, entry);
    p->no_tick_switch = 0;
    sched_make_ready(p);
    return p;
}

/** Give back a process of `test_process` that will not run again, and with
 * it its stack. A NULL `p` is ignored. */
static void test_process_free(process_t *p)
{
    free_process(p);
}

/* Context-switch test state, shared between the two cooperating processes. */
static process_t *switch_proc_a = NULL;
static process_t *switch_proc_b = NULL;
static volatile int switch_count = 0;

/** Process B of `switch`: print 'B' and switch back to A until the count is
 * reached. */
static void proc_b_entry(void)
{
    while (switch_count < 10) {
        console_putc('B');
        ++switch_count;
        switch_context(switch_proc_b, switch_proc_a);
    }

    switch_context(switch_proc_b, switch_proc_a);

    for (;;) {
        idle_wait_irq_on();
    }
}

/**
 * The `switch` command: the shell, as process A, and a kernel process B hand
 * the processor to each other with `switch_context`, each printing its letter,
 * until they have printed ten between them. It passes when the shell runs
 * again after the tenth.
 */
static void test_switch(void)
{
    console_puts("Testing context switch between two processes...");
    console_puts("Expected output: ABABABABAB done");
    console_printf("Result:          ");

    switch_proc_a = current_proc;

    switch_proc_b = test_process(NULL, proc_b_entry);
    if (!switch_proc_b) {
        console_puts("Failed to allocate process B");
        return;
    }

    console_printf("Process B created: pid=%d stack=0x%X\n", switch_proc_b->pid,
                   switch_proc_b->kernel_stack);

    switch_count = 0;

    while (switch_count < 10) {
        console_putc('A');
        ++switch_count;
        switch_context(switch_proc_a, switch_proc_b);
    }

    console_puts("");

    test_process_free(switch_proc_b);
    switch_proc_b = NULL;

    set_fore_color(light_green);
    console_puts("Context switch test passed!");
    set_fore_color(light_grey);
}

/* Preemptive-scheduling test state, shared between the two processes. */
static volatile int preempt_done = 0;
static volatile int preempt_count_a = 0;
static volatile int preempt_count_b = 0;

/** Process A of `preempt`: print 'A' in a busy loop until the pair has
 * printed 20. The busy delay must outlast a timer tick so the preemption is
 * observable. */
static void preempt_proc_a(void)
{
    /* The process starts mid-interrupt, with IRQs masked. */
    arch_irq_enable();

    while (!preempt_done) {
        console_putc('A');
        ++preempt_count_a;

        {
            volatile int i;
            for (i = 0; i < 5000000; i++) {
                arch_relax();
            }
        }

        if (preempt_count_a + preempt_count_b >= 20) {
            preempt_done = 1;
        }
    }

    for (;;) {
        idle_wait_irq_on();
    }
}

/** Process B of `preempt`, as `preempt_proc_a` with 'B'. */
static void preempt_proc_b(void)
{
    /* The process starts mid-interrupt, with IRQs masked. */
    arch_irq_enable();

    while (!preempt_done) {
        console_putc('B');
        ++preempt_count_b;

        {
            volatile int i;
            for (i = 0; i < 5000000; i++) {
                arch_relax();
            }
        }

        if (preempt_count_a + preempt_count_b >= 20) {
            preempt_done = 1;
        }
    }

    for (;;) {
        idle_wait_irq_on();
    }
}

/**
 * The `preempt` command: two kernel processes print A and B in busy loops,
 * switched by the timer alone, until they have printed twenty between them;
 * it passes when both ran.
 *
 * The test is one processor's: the shell and both threads are bound to the
 * processor the shell runs on until it ends. On two processors the threads
 * would take no turns, and the shell would free a thread still running on the
 * other.
 */
static void test_preempt(void)
{
    process_t *proc_a;
    process_t *proc_b;
    uint64_t shell_affinity = current_proc->affinity;
    uint64_t here = (uint64_t)1 << arch_cpu_id();
    uint32_t flags;

    console_puts("Testing preemptive round-robin scheduling...");
    console_puts("Two processes will print A and B, preempted by timer.");
    console_puts("Expected: interleaved As and Bs (e.g., AABBABAB...)");
    console_printf("Result:   ");

    preempt_done = 0;
    preempt_count_a = 0;
    preempt_count_b = 0;
    sched_set_affinity(current_proc, here);

    proc_a = test_process(NULL, preempt_proc_a);
    if (!proc_a) {
        sched_set_affinity(current_proc, shell_affinity);
        console_puts("Failed to allocate process A");
        return;
    }

    proc_b = test_process(NULL, preempt_proc_b);
    if (!proc_b) {
        test_process_free(proc_a);
        sched_set_affinity(current_proc, shell_affinity);
        console_puts("Failed to allocate process B");
        return;
    }

    sched_enable();

    flags = kirq_save();
    while (!preempt_done) {
        idle_wait_irq_off();
    }
    kirq_restore(flags);

    sched_disable();

    console_puts("");
    console_printf("Counts: A=%d B=%d\n", preempt_count_a, preempt_count_b);

    test_process_free(proc_a);
    test_process_free(proc_b);
    sched_set_affinity(current_proc, shell_affinity);

    if (preempt_count_a > 0 && preempt_count_b > 0) {
        set_fore_color(light_green);
        console_puts("Preemptive scheduling test passed!");
    } else {
        set_fore_color(light_red);
        console_puts("Preemptive scheduling test FAILED - one process didn't run!");
    }
    set_fore_color(light_grey);
}

/*
 * The state of the `isolate` command. The two processes write different
 * values to the same virtual address through different page directories;
 * isolation holds if each reads back its own value.
 *
 * The address is 0xD00000 (13 MiB), inside the 64 MiB the i686 kernel maps
 * by identity. A private mapping there still gives each process its own page
 * table: `mmu_user_table` copies a table the kernel directory shares before a
 * user page goes into it, so the two processes do not write through one.
 */
#define ISOLATION_TEST_ADDR 0xD00000
static volatile uint32_t isolation_result_a = 0;
static volatile uint32_t isolation_result_b = 0;
static process_t *isolation_proc_a = NULL;
static process_t *isolation_proc_b = NULL;
static process_t *isolation_proc_main = NULL;

/** Process A of `isolate`: write 0xAAAAAAAA, let B run, read the value back
 * for the shell to judge, and switch back to the shell. */
static void isolation_proc_a_entry(void)
{
    volatile uint32_t *ptr = (volatile uint32_t *)ISOLATION_TEST_ADDR;

    *ptr = 0xAAAAAAAA;

    switch_context(isolation_proc_a, isolation_proc_b);

    isolation_result_a = *ptr;

    switch_context(isolation_proc_a, isolation_proc_main);

    for (;;) {
        idle_wait_irq_on();
    }
}

/** Process B of `isolate`: write 0xBBBBBBBB to its own physical page, read
 * it back, and switch to A. */
static void isolation_proc_b_entry(void)
{
    volatile uint32_t *ptr = (volatile uint32_t *)ISOLATION_TEST_ADDR;

    *ptr = 0xBBBBBBBB;

    isolation_result_b = *ptr;

    switch_context(isolation_proc_b, isolation_proc_a);

    for (;;) {
        idle_wait_irq_on();
    }
}

/**
 * Give back an address space of `test_isolation` that no process uses any
 * more: its user pages, its tables and the directory. This processor loads
 * the kernel's directory first if it still translates through `dir`, which
 * the last switch away from process A leaves it doing, since the shell has
 * no directory of its own. A NULL `dir` is ignored.
 */
static void isolation_space_free(page_dir_t *dir)
{
    if (!dir) {
        return;
    }
    if (_curr_dir == dir) {
        switch_page_directory(_kernel_dir);
    }
    smp_space_release(dir);
    free_user_pages(dir);
    free_page_directory(dir);
}

/**
 * The `isolate` command: run processes A and B in two page directories, each
 * with a page of its own at `ISOLATION_TEST_ADDR` in a frame of its own, and
 * return whether each read back the value it wrote. Returns false too when a
 * directory, a page or a process cannot be had. The processes, their stacks,
 * the pages and the directories are given back on every path.
 */
static bool test_isolation(void)
{
    page_dir_t *dir_a = clone_page_directory();
    page_dir_t *dir_b = clone_page_directory();
    uintptr_t phys_a = 0, phys_b = 0;
    bool ok = false;

    isolation_result_a = 0;
    isolation_result_b = 0;
    isolation_proc_main = current_proc;
    isolation_proc_a = NULL;
    isolation_proc_b = NULL;

    if (dir_a && dir_b) {
        phys_a = alloc_user_page(dir_a, ISOLATION_TEST_ADDR);
        phys_b = alloc_user_page(dir_b, ISOLATION_TEST_ADDR);
    }
    if (phys_a && phys_b && phys_a != phys_b) {
        isolation_proc_a = test_process(dir_a, isolation_proc_a_entry);
        isolation_proc_b = test_process(dir_b, isolation_proc_b_entry);
    }
    if (isolation_proc_a && isolation_proc_b) {
        switch_context(isolation_proc_main, isolation_proc_a);
        ok = isolation_result_a == 0xAAAAAAAA && isolation_result_b == 0xBBBBBBBB;
    }

    test_process_free(isolation_proc_a);
    test_process_free(isolation_proc_b);
    isolation_proc_a = NULL;
    isolation_proc_b = NULL;
    isolation_space_free(dir_a);
    isolation_space_free(dir_b);
    return ok;
}

/* The file of the program the boot or the debug shell runs, or of its dynamic
 * linker, read through the root's mount: the node held from the resolution and
 * opened once for the load. One such exec runs at a time. */
static struct boot_exec_ctx {
    struct vfs_ref ref;
    void *handle;
} boot_ctx;

/** The segment loader's `elf_read_fn` through the root's mount: `ctx` is
 * `&boot_ctx`. Returns the bytes read, or -1 for an error. */
static int boot_vfs_read(void *ctx, void *dst, uint32_t count, uint32_t off)
{
    struct boot_exec_ctx *c = ctx;
    int32_t got = vfs_read(c->ref.mnt, c->handle, dst, count, off);

    return got < 0 ? -1 : (int)got;
}

/**
 * Make `*map` a private mapping of the program held in `boot_ctx`, as execve
 * maps its program (`exec_map_file`), so that its text and read-only data map
 * the file and are not copied into anonymous pages. 0, or -EIO or the
 * mapping's error.
 */
static int32_t boot_map_exe(struct vm_file **map)
{
    struct vfs_stat vst;

    *map = NULL;
    if (vfs_getattr(boot_ctx.ref.mnt, boot_ctx.ref.node, &vst) != 0) {
        return -EIO;
    }
    return exec_map_file(&boot_ctx.ref, &vst, map);
}

/* The image `exec_program` builds in a new address space. */
struct boot_image {
    elf_image_t prog;       /* the program, as loaded */
    elf_image_t linker;     /* its dynamic linker; `nsegs` 0 for none */
    uintptr_t base;         /* how far the linker was moved, AT_BASE, or 0 */
    uintptr_t vdso;         /* the vDSO's ELF header, AT_SYSINFO_EHDR, or 0 */
    uintptr_t mmap_base;    /* anonymous mappings go below it */
    uintptr_t stack_base;   /* the initial stack's top page */
    uintptr_t stack_bottom; /* the lowest page the strings and vectors took */
    uintptr_t entry;        /* where the image starts */
    uintptr_t sp;           /* and its stack pointer there */
};

/** Hold and open the file at `path` in `boot_ctx`, which holds none: 0, or the
 * negative errno of the walk or the open, with nothing held. */
static int boot_exec_open(const char *path)
{
    int rc = vfs_resolve(0, path, 0, &boot_ctx.ref, 0, 0);

    if (rc != 0) {
        boot_ctx.ref.mnt = 0;
        return rc;
    }
    rc = vfs_open_node(boot_ctx.ref.mnt, boot_ctx.ref.node, 0, &boot_ctx.handle);
    if (rc != 0) {
        vfs_ref_release(&boot_ctx.ref);
        boot_ctx.ref.mnt = 0;
    }
    return rc;
}

/** Close and release the node `exec_program` read through the root's mount,
 * if it opened one. */
static void boot_exec_done(void)
{
    if (boot_ctx.ref.mnt) {
        vfs_release(boot_ctx.ref.mnt, boot_ctx.handle);
        vfs_ref_release(&boot_ctx.ref);
        boot_ctx.ref.mnt = 0;
        boot_ctx.handle = 0;
    }
}

/**
 * Load the file held in `boot_ctx` into `mm` at `bias` above its own addresses,
 * as `*img` then says, and keep it with the address space as its program, or as
 * its interpreter when it has a program (`mm_exe_open`), closed to writers
 * (`mm_exe_reserve`). The caller puts `img->file` once the regions are made. 0,
 * or a negative errno, with `img->file` NULL.
 */
static int boot_load(struct mm *mm, uintptr_t bias, elf_image_t *img)
{
    struct vm_file *map;
    int rc = boot_map_exe(&map);

    if (rc == 0) {
        rc = elf_load_image_at(boot_vfs_read, &boot_ctx, mm->dir, bias, map, img);
    }
    if (rc == 0) {
        rc = mm_exe_open(mm, &boot_ctx.ref);
    }
    if (rc == 0) {
        rc = mm_exe_reserve(mm, &boot_ctx.ref);
    }
    if (rc != 0) {
        vm_file_put(map);
        img->file = NULL;
    }
    return rc;
}

/**
 * Load the dynamic linker at `path`, which the PT_INTERP of the program of `b`
 * names, into `mm`, as execve loads one (`exec_interp`): a position-independent
 * one just below `b->mmap_base`, and one with fixed addresses at those. 0 with
 * `b->linker` and `b->base` set, -ELIBBAD for a file that is no dynamic linker
 * or one of another class than the program's, -ENOMEM for one that would cover
 * the program, or another negative errno.
 */
static int boot_interp(struct mm *mm, const char *path, struct boot_image *b)
{
    static elf_layout_t layout;
    uintptr_t bias;
    int rc = boot_exec_open(path);

    if (rc != 0) {
        return rc;
    }
    rc = elf_read_layout(boot_vfs_read, &boot_ctx, 0, &layout);
    if (rc == -ENOEXEC || (rc == 0 && layout.cls != b->prog.cls)) {
        rc = -ELIBBAD;
    }
    if (rc == 0) {
        bias = layout.type == ET_DYN ? b->mmap_base - layout.hi : 0;
        rc = layout.lo + bias < b->prog.image_end && layout.hi + bias > b->prog.segs[0].start
                 ? -ENOMEM
                 : boot_load(mm, bias, &b->linker);
        b->base = bias;
    }
    boot_exec_done();
    return rc;
}

/**
 * Build the initial stack of the program `exec_program` starts, in `mm`:
 * its path, the environment `envp` and the `argc` strings of `argv`, laid
 * down as execve lays them (`proc/uimage.c`) under the default stack limit,
 * and keep in `mm` where the strings are and the auxiliary vector, for
 * /proc. The vector has the program, `base` and `vdso` of `b`.
 *
 * @return the entry stack pointer, with the lowest page the stack took in
 *         `b->stack_bottom`; 0 when the strings do not fit or the pages or
 *         their mappings could not be had.
 */
static uintptr_t boot_stack(struct mm *mm, int argc, char *argv[], char *envp[],
                            struct boot_image *b)
{
    struct uimage u;
    struct uimage_aux root = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t random16[16];
    uint32_t envc = 0;
    uintptr_t sp = 0;
    uintptr_t top = USER_STACK_BASE + PAGE_SIZE;
    int rc;
    int i;

    while (envp[envc] != 0) {
        envc++;
    }
    root.base = b->base;
    root.hwcap = arch_hwcap();
#if ELF_IA32
    if (mm->compat) {
        top = IA32_TASK_SIZE;
        root.sysinfo = b->vdso ? vdso32_vsyscall_at(b->vdso) : 0;
    }
#endif
    rc = uimage_start(&u, top, RLIM_STACK_DEFAULT, (uint32_t)argc, envc);
    u.platform = ARCH_NAME;
    if (mm->compat) {
        u.word = 4u;
        u.platform = "i686";
    }
    if (rc == 0) {
        rc = uimage_push(&u, argv[0]);
    }
    for (i = (int)envc - 1; i >= 0 && rc == 0; i--) {
        rc = uimage_push(&u, envp[i]);
    }
    for (i = argc - 1; i >= 0 && rc == 0; i--) {
        rc = uimage_push(&u, argv[i]);
    }
    if (rc == 0) {
        rc = uimage_place(&u, (uint32_t)argc, envc);
    }
    krandom_bytes(random16, 16);
    root.sysinfo_ehdr = b->vdso;
    if (rc == 0 && uimage_write(&u, (uint32_t)argc, envc, &b->prog, random16, &root) == 0 &&
        uimage_map(&u, mm->dir) == 0) {
        sp = u.sp;
        b->stack_bottom = uimage_bottom(&u);
        mm->arg_start = u.arg_start;
        mm->arg_end = u.env_start;
        mm->env_start = u.env_start;
        mm->env_end = u.env_end;
        k_memcpy(mm->auxv, u.auxv, sizeof(mm->auxv));
        mm->vdso = b->vdso;
    }
    uimage_release(&u);
    return sp;
}

/**
 * Run the address space `mm`, its regions made, as a new process named
 * `name`, the name /proc/<pid>/stat and ps show, entering ring 3 at `entry`
 * with the stack pointer `sp`. Does not return, except when no process record
 * can be had: `mm` is then put and the failure printed on the console.
 *
 * The process's kernel stack is the boot stack, which the shell runs on, and
 * it becomes current without a switch, so its floating-point registers and
 * its thread pointer are loaded here: the program before it may have left
 * its own in them, and `switch_context`, which loads them for every other
 * process, is not on this path. A new process's TLS base is 0. The first
 * program while no init runs becomes init, and the platform's kernel
 * threads are made then, so that they take pids after its.
 *
 * Every program but a real /sbin/init is made the console's foreground
 * group, the debug shell's `exec` included, for as long as it runs: a
 * job-control shell (BusyBox ash) compares tcgetpgrp() with its own group at
 * startup and stops itself with SIGTTIN when it is not the foreground, so a
 * shell started here must already have the terminal. `tty_set_session`
 * changes the session and the group in one update with interrupts off, so
 * the timer's serial drain never sees the session set while the group is
 * still 0, which would send a serial ^C or ^Z to group 0, where it is lost.
 * A real /sbin/init, the first program of a boot the debug shell does not
 * supervise, is left without the console, so that each login shell it starts
 * can `setsid` and take the console, which has no leader, as getty hands a
 * terminal to a login session.
 *
 * The scheduler is enabled, since fork and waitpid need it, and the debug
 * shell stops reading the console. Interrupts are off just before the entry,
 * whose return to user mode turns them on.
 */
static void enter_program(struct mm *mm, const char *name, uintptr_t entry, uintptr_t sp)
{
    process_t *user_proc;
    int init_is_starting;

    user_proc = alloc_process();
    if (!user_proc) {
        mm_put(mm);
        console_puts("exec: Failed to allocate process");
        return;
    }

    user_proc->state = PROC_RUNNING;
    user_proc->mm = mm;
    user_proc->space_root = mm->space_root;
    user_proc->page_dir = mm->dir;
    user_proc->kernel_stack = (uintptr_t)stack + KERNEL_STACK_SIZE;
    proc_set_parent(user_proc, current_proc ? current_proc->tgid : 0);
    proc_set_comm(user_proc, name);
    if (current_proc) {
        sched_disown(current_proc);
    }
    user_proc->on_cpu = 1;
    current_proc = user_proc;
    fpu_restore(user_proc->fpu);

    init_is_starting = (init_pid == 0 && !debug_shell_is_home);

    if (init_pid == 0) {
        init_pid = user_proc->pid;
        user_proc->tg->unkillable = !debug_shell_is_home;
        work_threads_start();
        platform_threads_start();
        hda_thread_start();
        usb_thread_start();
        rtl8168_thread_start();
        tty_console_thread_start();
        virtio_console_thread_start();
        evdev_sysfs_start();
        v4l2_start();
    }

    if (!init_is_starting) {
        mutex_lock(&tty_mutex);
        tty_set_session(&console_tty, (int)user_proc->sid, (int)user_proc->pgid,
                        user_proc->pgrp_serial);
        mutex_unlock(&tty_mutex);
    }

    switch_page_directory(mm->dir);

    sched_enable();

    kernel_shell_active = false;

    arch_tls_set(user_proc->tls_base);

    arch_irq_disable();
    arch_enter_user(entry, sp);

    console_puts("exec: returned from user mode");
}

/**
 * Make the regions of `mm`, in which the images and the initial stack of `b`
 * are: the segments of the program and of its dynamic linker, the heap after
 * the program's, and the stack's region as execve makes it
 * (`exec_stack_span`), in a window of the default RLIMIT_STACK, which init has
 * on Linux, and reaching 128 KiB below the strings, with anonymous mappings
 * placed below `b->mmap_base`. 0, or -1 for no memory.
 */
static int boot_regions(struct mm *mm, const struct boot_image *b)
{
    uintptr_t region;
    uintptr_t window = exec_stack_span(b->stack_base + PAGE_SIZE, b->mmap_base, b->stack_bottom,
                                       RLIM_STACK_DEFAULT, &region);

    if (elf_setup_vmas(&mm->vm, &b->prog, b->prog.image_end, b->stack_base, window, b->mmap_base) !=
            0 ||
        (b->linker.nsegs != 0 && elf_add_vmas(&mm->vm, &b->linker) != 0)) {
        return -1;
    }
    return region < b->stack_base && !vm_grow_stack(&mm->vm, region, RLIM_INFINITY) ? -1 : 0;
}

/**
 * Load the program held in `boot_ctx`, whose path is `argv[0]`, into the new
 * address space `mm`, with the dynamic linker it names, the `argc` strings of
 * `argv` and the environment `envp`, as execve builds an image (`exec_build`
 * in sys/syscall_proc.c) but at the addresses it takes without randomization:
 * a position-independent program linked below the architecture's base for one
 * goes there. `b`, all zeros before, says what was built, also after a
 * failure, and the caller puts the files of its two images. The program's file
 * in `boot_ctx` is let go once it is loaded. NULL, or what failed.
 */
static const char *boot_build(struct mm *mm, int argc, char *argv[], char *envp[],
                              struct boot_image *b)
{
    static elf_layout_t layout;
    uintptr_t vdso_at, bias;
    uintptr_t dyn_base = ELF_ET_DYN_BASE;
    int abi = VDSO_NATIVE;

    if (elf_read_layout(boot_vfs_read, &boot_ctx, 1, &layout) != 0) {
        return "Failed to load ELF segments";
    }
    mm->compat = layout.cls != ELF_CLASS;
    b->mmap_base = USER_MMAP_BASE;
    b->stack_base = USER_STACK_BASE;
#if ELF_IA32
    if (mm->compat) {
        b->stack_base = IA32_TASK_SIZE - PAGE_SIZE;
        b->mmap_base = IA32_MMAP_BASE;
        dyn_base = IA32_ET_DYN_BASE;
        abi = VDSO_IA32;
    }
#endif
    vdso_at = b->mmap_base + PAGE_SIZE;
    b->vdso = vdso_span(abi) ? vdso_at + VDSO_VVAR_PAGES * PAGE_SIZE : 0;
    b->stack_bottom = b->stack_base;
    bias = layout.type == ET_DYN && layout.lo < dyn_base ? dyn_base - layout.lo : 0;
    if (boot_load(mm, bias, &b->prog) != 0) {
        return "Failed to load ELF segments";
    }
    boot_exec_done();
    b->entry = b->prog.entry;
    if (layout.interp[0] != '\0') {
        int rc = boot_interp(mm, layout.interp, b);

        if (rc != 0) {
            console_printf("exec: %s: error %d\n", layout.interp, -rc);
            return "Failed to load the dynamic linker";
        }
        b->entry = b->linker.entry;
        mm_set_interp(mm, layout.interp);
    }
    b->sp = boot_stack(mm, argc, argv, envp, b);
    if (b->sp == 0) {
        return "the initial stack could not be built";
    }
    if (boot_regions(mm, b) != 0 || vdso_map(&mm->vm, vdso_at, abi) < 0) {
        return "no memory for the program's regions";
    }
    return NULL;
}

/**
 * Load the ELF program `argv[0]` and run it in ring 3, with the `argc`
 * strings of `argv` as its arguments and a default environment (PATH, HOME
 * and TERM).
 *
 * The program is read through the root's mount, the node held and open until
 * the segments are in. A segment whose file offset and address agree modulo the
 * page maps the file, as execve maps it (`boot_map_exe`), and another is read
 * from the file straight into a new address space, so no buffer bounds the
 * program's size; the file is kept with the address space (`mm_exe_open`), as
 * an execve's image keeps its file. A program that needs shared libraries
 * starts in the dynamic linker its PT_INTERP names, loaded the same way
 * (`boot_interp`), which finds the libraries itself. The initial stack is the
 * one execve builds (`boot_stack`), with the auxiliary vector and its 16 random
 * bytes, and its region the one execve gives it (`boot_regions`). The regions
 * made after the segments let the fault handler serve the heap, the stack, the
 * vDSO a free page above the mmap range, as execve places it, and later
 * mappings.
 *
 * Enters user mode through `enter_program` and does not return. A setup
 * failure prints a diagnostic and returns to the caller.
 */
static void exec_program(int argc, char *argv[])
{
    const char *path;
    const char *failed;
    static struct boot_image image;
    struct mm *mm;
    static char env_path[] = "PATH=/bin:/usr/bin:/";
    static char env_home[] = "HOME=/";
    static char env_term[] = "TERM=rach2";
    static char *default_envp[] = {env_path, env_home, env_term, 0};
    int rc;

    if (argc < 1 || !argv || !argv[0]) {
        console_puts("exec: No program specified");
        return;
    }

    path = argv[0];

    if (!vfs_root_mounted()) {
        console_puts("exec: No file system mounted");
        return;
    }

    rc = boot_exec_open(path);
    if (rc != 0) {
        console_printf("exec: File %s: %s\n", rc == -ENOENT ? "not found" : "did not open", path);
        return;
    }

    mm = mm_new();
    if (!mm) {
        boot_exec_done();
        console_puts("exec: Failed to clone page directory");
        return;
    }

    k_memset(&image, 0, sizeof(image));
    failed = boot_build(mm, argc, argv, default_envp, &image);
    boot_exec_done();
    vm_file_put(image.prog.file);
    vm_file_put(image.linker.file);
    if (failed) {
        mm_put(mm);
        mm_reap();
        console_printf("exec: %s\n", failed);
        return;
    }
    mm_set_exe(mm, path);
    enter_program(mm, path, image.entry, image.sp);
}

/**
 * Stop the machine because the boot cannot go on. Never returns.
 *
 * The other processors stop first: they take their ticks in their idle
 * loops, and a refusal that stopped only this one would leave them so.
 */
static void boot_stop(void)
{
    arch_irq_disable();
    smp_stop_others();
    for (;;) {
        arch_stop();
    }
}

/**
 * Halt a boot that mounted no root at all, rather than open the debug shell.
 * Returns only when a root is mounted.
 *
 * The kernel runs the debug shell when it cannot start /sbin/init, and that
 * shell authenticates nobody. That is right for one image, the test image,
 * whose mounted root has no init and which the harness drives. Every other
 * way to the shell is a root that did not mount: a disk root on a machine
 * whose disk is absent, damaged or skipped, or a module that did not mount.
 * Those halt here with a line saying so. `rach2.rescue` asks for the shell on
 * purpose, and this runs only when it was not given.
 */
static void refuse_unmounted_root(void)
{
    if (vfs_root_mounted()) {
        return;
    }

    klog_quiet_end("no root");
    set_fore_color(light_red);
    klog(KLOG_WARN, "boot", "refused: no file system mounted");
    set_fore_color(light_grey);
    klog(KLOG_WARN, "boot",
         "nothing mounted, so /sbin/init cannot be reached and this machine "
         "would fall to a shell that authenticates nobody");
    klog(KLOG_WARN, "boot",
         "check the root this boot line asks for, or add rach2.rescue to ask "
         "for that shell deliberately");
    klog(KLOG_WARN, "boot",
         "refused: no file system mounted and no rach2.rescue: "
         "the debug shell authenticates nobody\n");
    boot_stop();
}

static int root_spec_named(void);
static int root_image_named(void);

/**
 * Halt a boot whose command line asks for two things that cannot both hold.
 * Returns only when the boot may go on.
 *
 * `rach2.nodisk` skips the disk probe. It is a diagnostic, and a token that a
 * person can edit at the boot prompt is no security boundary, but it must not
 * become a way past the login. On a boot line whose root is on the disk, the
 * skip leaves nothing to mount, /sbin/init cannot be reached, and the kernel
 * would run the debug shell, which authenticates nobody. That combination
 * halts here, unless the line also asks for the debug shell on purpose
 * (`rach2.rescue` or `init=rescue`): a person who skips a suspected disk
 * probe on the way to the shell is using these tokens as they are meant.
 */
static void refuse_contradictory_boot_line(void)
{
    int skipping_disk = kcmdline_has("rach2.nodisk");
    int root_on_disk = kcmdline_has("rach2.fsdisk") || kcmdline_has("rach2.root=disk") ||
                       kcmdline_has("rach2.root=ext2") || root_spec_named() || root_image_named();
    int wants_rescue = kcmdline_has("rach2.rescue") || kcmdline_has("init=rescue");

    if (!skipping_disk || !root_on_disk || wants_rescue) {
        return;
    }

    set_fore_color(light_red);
    klog(KLOG_WARN, "boot", "refused: rach2.nodisk with a root on the disk");
    set_fore_color(light_grey);
    klog(KLOG_WARN, "boot",
         "rach2.nodisk skips the disk this boot line asks to mount, so nothing "
         "would mount and the machine would fall to a shell that "
         "authenticates nobody");
    klog(KLOG_WARN, "boot",
         "drop one of the two, or add rach2.rescue to ask for that shell "
         "deliberately");
    klog(KLOG_WARN, "boot",
         "refused: rach2.nodisk with rach2.fsdisk or "
         "rach2.root=disk and no rach2.rescue: nothing would mount "
         "and the debug shell authenticates nobody\n");
    for (;;) {
        arch_stop();
    }
}

/**
 * Panic because init has ended, as Linux does. Never returns.
 *
 * On a normal boot /sbin/init is PID 1 and runs for as long as the machine
 * does; once it exits or is killed, nothing reaps orphans and no login is
 * left, so the kernel stops here rather than run the debug shell, which
 * authenticates nobody. `rach2.rescue` asks for that shell on purpose. The
 * panic restarts the machine after `panic_timeout` seconds, by which a trial
 * of a system whose init cannot run gives way to the fallback. Called on
 * every path that ends init (`terminate_current_process` here, and
 * sys/syscall_proc.c) when the debug shell is not the supervisor.
 */
void panic_init_died(void)
{
    k_panic("init (pid 1) exited");
}

/**
 * Start /sbin/init as PID 1, through `exec_program`, which does not return
 * when the program runs. Returns only when no root is mounted or the root
 * has no /sbin/init (the test image), so the caller can run the debug shell.
 *
 * /sbin/init is the only program the kernel starts as a real init. A real
 * init owns no controlling terminal and gives the console to the login
 * sessions it starts, as getty does; a bare shell started here would neither
 * take the console nor survive its own exit, which would be a panic.
 *
 * A lookup that fails for any other reason, an I/O error or a loop of
 * symbolic links, halts the machine, and an init that is there and does not
 * load (a bad ELF, or no memory) panics it, as on Linux. The machine has a
 * root and an init on it, and the shell the caller would reach authenticates
 * nobody, so a damaged disk must not be a way to a root prompt.
 *
 * The screen changes hands before init starts. What follows on it is the
 * login prompt and what the person at it runs, so the kernel's records go to
 * the ring, the serial port and netconsole, which lose nothing, and to the
 * screen only at `KLOG_CRIT`, so that a panic still reaches the person in
 * front of the machine. Three boots keep their messages on the screen: one
 * whose boot line named a level; a recovery boot checking file systems
 * (`rach2.fsck`), which has minutes of work to show and would otherwise look
 * like a machine that had stopped; and one whose root is mounted read-only,
 * whose owner needs to know before working on it, and which so ends a quiet
 * boot (`klog_quiet_end`). The screen is not cleared, so the login prompt
 * appears under the boot log a person has just read. A quiet boot's screen
 * goes on showing the progress bar alone, init's output kept in the
 * console's history.
 *
 * Process numbering restarts at 1 (`proc_reclaim_boot_pids`) only once this
 * boot is certainly starting init, so that the rescue and init-less boots
 * keep the numbering the probes and the harness expect.
 */
static void boot_init_process(void)
{
    static char init_path[] = "/sbin/init";
    char *init_argv[2];

    if (!vfs_root_mounted()) {
        klog(KLOG_WARN, "boot", "no root; falling back to the debug shell");
        return;
    }

    {
        struct vfs_ref ref;
        int rc = vfs_resolve(0, init_path, 0, &ref, 0, 0);

        if (rc == -ENOENT) {
            klog_quiet_end("no /sbin/init");
            klog(KLOG_WARN, "boot", "no /sbin/init in the root; falling back to the debug shell");
            return;
        }
        if (rc != 0) {
            klog_quiet_end("/sbin/init cannot be read");
            set_fore_color(light_red);
            klog(KLOG_ERR, "boot", "refused: /sbin/init cannot be read (%d)", rc);
            set_fore_color(light_grey);
            klog(KLOG_ERR, "boot",
                 "the root is mounted and this is not a rach2.rescue boot, so the "
                 "debug shell, which authenticates nobody, is not the answer to a "
                 "disk that cannot be read\n");
            boot_stop();
        }
        vfs_ref_release(&ref);
    }

    {
        struct vfs_mount *root = vfs_root_mount();
        int root_read_only = root != NULL && (root->flags & VFS_MS_RDONLY) != 0;

        klog_boot_progress_end();
        if (root_read_only) {
            klog_quiet_end("the root is read-only");
        }
        if (!klog_screen_level_was_asked_for() && !kcmdline_has("rach2.fsck") && !root_read_only) {
            klog_set_screen_level(KLOG_CRIT);
        }
    }
    klog(KLOG_INFO, "boot", "starting /sbin/init");

    proc_reclaim_boot_pids();

    init_argv[0] = init_path;
    init_argv[1] = NULL;
    exec_program(1, init_argv);

    k_panic("/sbin/init is present but failed to load");
}

/* The page cache's backing over the RAM-disk module, for `rach2.fswindow`:
   KRFFS mounted on the window reads and writes the module image through these
   callbacks, a page at a time, so the whole cache path runs without a disk. */
static uint8_t *_krffs_stub_base;
static uint32_t _krffs_stub_size;

/** Fill `page` from the module's bytes at `off`, with zeros past its end.
 * Returns 0. */
static int krffs_stub_read(uint32_t off, void *page)
{
    uint32_t i;
    for (i = 0; i < PAGE_SIZE; ++i) {
        ((uint8_t *)page)[i] = (off + i < _krffs_stub_size) ? _krffs_stub_base[off + i] : 0;
    }
    return 0;
}

/** Write the `count` pages at `pages` into the module at `off`, the bytes
 * past its end dropped. Returns 0. */
static int krffs_stub_write(uint32_t off, const void *pages, uint32_t count)
{
    uint32_t i;
    for (i = 0; i < count * PAGE_SIZE; ++i) {
        if (off + i < _krffs_stub_size) {
            _krffs_stub_base[off + i] = ((const uint8_t *)pages)[i];
        }
    }
    return 0;
}

/**
 * Mount KRFFS on the demand-paged window, backed by the RAM-disk module of
 * `disk_size` bytes at `disk_base`. Returns 0 mounted, -1 otherwise.
 *
 * The page cache is pointed at the module through the stub, and KRFFS is
 * mounted at PCWIN_BASE: `init_krffs`'s first read of the root node is the
 * window's first fault, which the cache serves. KRFFS walks the window by
 * pointer as it walks a module mapped in place. A module larger than the
 * window is not mounted, and a mount that fails takes the backing away again,
 * so that a later fault cannot read the module for a file system that is not
 * mounted.
 */
static int init_krffs_window(uint8_t *disk_base, uint32_t disk_size)
{
    if (disk_size > pc_window_size()) {
        klog(KLOG_WARN, "krffs", "disk size %d exceeds window %d", disk_size, pc_window_size());
        return -1;
    }
    _krffs_stub_base = disk_base;
    _krffs_stub_size = disk_size;
    pc_set_backing(krffs_stub_read, krffs_stub_write, 0, disk_size);
    if (init_krffs((void *)PCWIN_BASE, disk_size) != 0) {
        pc_set_backing(0, 0, 0, 0);
        _krffs_stub_base = 0;
        _krffs_stub_size = 0;
        return -1;
    }
    return 0;
}

/* The KRFFS partition on the real disk, sliced out of the whole-disk device. */
static block_partition_t _krffs_disk_part;

/* Set once KRFFS is mounted from a real disk, so the dirty-mount flag is
 * managed only on the persistent path (the RAM paths have no on-disk dirty
 * state). */
static int _krffs_on_disk;

/* How long a shutdown waits for the writers inside the root before it
   leaves the volume unclean, in milliseconds: a write that a slow disk
   holds up ends well within it, and a dead disk's never does. */
#define SHUTDOWN_WRITERS_MS 10000

/** Flush the cache of a root nobody changes any more and wait for the writes
 * the flusher or reclaim has in flight, as `pc_sync_wait` does, but for
 * SHUTDOWN_WRITERS_MS at most: the driver ends a write that its disk does not
 * answer, after 30 s, and the flusher then tries the page again. Where
 * scheduling is off, as in the debug shell, they are passed over, since the
 * thread that made one may never run again. 0, or what `pc_sync` answers. */
static int root_flush(void)
{
    uint64_t end = tick_count() + MS_TO_TICKS(SHUTDOWN_WRITERS_MS);
    int rc, failed = 0;
    uint32_t seen;

    do {
        seen = pc_releases();
        rc = pc_sync();
        failed |= rc & PC_SYNC_FAILED;
    } while ((rc & PC_SYNC_BUSY) && sched_is_enabled() && pc_wait_release_until(seen, end) == 0);
    return failed | rc;
}

/**
 * Flush the cache and then clear the dirty-mount flag, for a clean shutdown.
 * Returns 0 when the clear reached the medium and -1 otherwise. Returns
 * -1 at once unless KRFFS is mounted from a disk.
 *
 * The kernel sets the root node's dirty bit on a disk mount, writing it
 * through, and only this clears it. The cache is flushed before the clear
 * and again after it. A single flush after the clear could write the cleared
 * root page while a later frame's write-back failed: `pc_sync` walks the
 * slots by index and fails whole, having written the ones that succeeded, so
 * the disk would read clean with data missing while the caller reported a
 * failure. With a flush first, the flag depends on the data: when that flush
 * fails the bit is not touched, the disk keeps the bit the mount wrote
 * through, and the next boot asks for `fsck.krffs`. If the second sync
 * fails, the flag's state on the medium is unknown. The cache page can be
 * clean if the write succeeded and the flush failed.
 *
 * No page of the root may change from the first flush on, or the disk could
 * read clean without the change. So the root's namespace lock is taken first
 * and never given back (`krffs_root_keep`), with scheduling still on, since
 * the holder must run to let it go. It stops, on every processor:
 *
 * - a write, a truncation, a change of attributes and every change of a name,
 *   which take it before they touch a page; the write-back of a shared
 *   mapping is such a write;
 * - the last put of a file without a name, which takes it to free the node. One
 *   that waits has left its node in the count of those without a name, and the
 *   flag then stays set.
 *
 * The flusher, reclaim and an eviction do not take it. They write only pages
 * that are dirty already, and each page they write is pinned until its write
 * has ended, so a flush that waits for the pins (`root_flush`) leaves no page
 * dirty and none in flight, and with the lock kept none becomes dirty after.
 *
 * A change still under way after SHUTDOWN_WRITERS_MS keeps the flag set: its
 * writes stop where a power cut would stop them, and only the next mount's
 * repair finishes them. The debug shell, with scheduling off, waits for none.
 *
 * A check owed or a node this mount left without a name keeps the flag
 * set; both are asked of memory, once the lock is had, before anything reads
 * the root, so that a disk that no longer reads cannot panic the shutdown
 * there, and the cache is flushed for what it can still write.
 *
 * The root's mode is read through the page cache (`pc_copy_out`) before
 * either flush, so that a page that cannot be read or given a frame is an
 * error that keeps the flag set, and not the panic a fault in the
 * demand-paged window would be. The cleared mode is copied back the same
 * way (`pc_copy_in`), which needs no disk I/O, since `pc_sync` protects
 * frames again but evicts none, and an answer that it failed keeps the flag
 * set too.
 */
static int krffs_disk_mark_clean(void)
{
    uint16_t mode;

    if (!_krffs_on_disk) {
        return -1;
    }
    if (!krffs_root_keep(tick_count() +
                         (sched_is_enabled() ? MS_TO_TICKS(SHUTDOWN_WRITERS_MS) : 0))) {
        klog(KLOG_WARN, "krffs", "a change is under way; image stays dirty");
        (void)pc_sync();
        return -1;
    }
    if (krffs_root_check_owed() || krffs_root_has_orphans()) {
        klog(KLOG_WARN, "krffs", "%s; image stays dirty",
             krffs_root_check_owed() ? "check owed" : "nodes without a name");
        (void)root_flush();
        return -1;
    }
    if (pc_copy_out(KRFFS_FIELD_MODE, &mode, sizeof(mode)) != 0) {
        klog(KLOG_WARN, "krffs", "the root's page cannot be read; image stays dirty");
        (void)root_flush();
        return -1;
    }

    if (root_flush() != 0) {
        klog(KLOG_WARN, "krffs", "flush failed before the clear; image stays dirty");
        return -1;
    }
    mode = (uint16_t)(mode & ~KRFFS_MODE_DIRTY);
    if (pc_copy_in_checked(KRFFS_FIELD_MODE, &mode, sizeof(mode), krffs_root_halted) != 0) {
        klog(KLOG_WARN, "krffs", "the root's page cannot be written; image stays dirty");
        return -1;
    }
    if (root_flush() != 0) {
        klog(KLOG_WARN, "krffs",
             "sync failed after the clear (dirty-mount flag on disk is unknown)");
        return -1;
    }

    return 0;
}

/* `rach2.rootimage=SPEC:/PATH`, read whole, and whether a boot that asked
 * for it failed to bring it up, which `fall_back_from_image` answers with a
 * restart. `image_host` is the number (`seq`) of the mount of the volume the
 * image is on, once the image is the root, and 0 before: a shutdown writes that
 * volume out after the root. It is no pointer, since the mount may end, as when
 * systemd leaves the image for a root in memory and unmounts both, and another
 * mount may then have the address of its record; no other has its number. */
static char root_image[96];
static int root_image_failed;
static uint32_t image_host;

/* Where the volume that holds a root image is entered from that root. */
#define ROOT_IMAGE_PLACE "/data"

/**
 * Write out the file system of mount `m` and mark it unmounted cleanly, for
 * a power off: its type's `shutdown`, which waits SHUTDOWN_WRITERS_MS at
 * most for the writers inside, or else its namespace lock, taken and never
 * given back, and `prepare_unmount`. May sleep. @return 1 when it was marked
 * clean.
 */
static int shutdown_mount(struct vfs_mount *m)
{
    const struct vfs_ops *ops = m->type->ops;

    if (ops->shutdown) {
        return ops->shutdown(m, tick_count() + MS_TO_TICKS(SHUTDOWN_WRITERS_MS)) == 0;
    }
    vfs_ns_keep(m);
    return !ops->prepare_unmount || ops->prepare_unmount(m) == 0;
}

/**
 * The newest mount of a disk made before the mount numbered `below`, or NULL;
 * a bind shows another's file system and is no such mount. Its number goes to
 * `*seq`. When it is being unmounted, `*ending` is set and its record may go
 * at any moment. Otherwise it is entered as sync(2) enters it, a visit the
 * shutdown never ends, so that no unmount that begins later ends the mount
 * under it. The boot's root has the number 0 and so comes last, also once a
 * pivot_root has made another mount the machine's root and left it mounted.
 */
static struct vfs_mount *shutdown_pick(uint32_t below, uint32_t *seq, int *ending)
{
    struct vfs_ending end;
    struct vfs_mount *m, *pick;
    int i, state, again;

    do {
        pick = 0;
        rcu_read_lock();
        for (i = 0; i < vfs_mount_slots(); i++) {
            m = vfs_mount_at(i);
            if (!m || !m->dev || m->bind_of || m->seq >= below || (pick && m->seq < *seq)) {
                continue;
            }
            state = *(volatile int *)&m->state;
            if (state == VFS_ACTIVE || state == VFS_UNMOUNTING) {
                *ending = state == VFS_UNMOUNTING;
                *seq = m->seq;
                pick = m;
            }
        }
        again = pick && !*ending && vfs_enter_sync(pick, &end) != 0;
        rcu_read_unlock();
    } while (again);
    return pick;
}

/**
 * The machine's root, entered as `shutdown_pick` enters a mount, so that it
 * stays when a pivot_root that comes later makes another mount the root; or
 * NULL when none is mounted.
 */
static struct vfs_mount *shutdown_root(void)
{
    struct vfs_ending end;
    struct vfs_mount *root;
    int again;

    do {
        rcu_read_lock();
        root = vfs_root_mounted() ? vfs_root_mount() : 0;
        again = root && vfs_enter_sync(root, &end) != 0;
        rcu_read_unlock();
    } while (again);
    return root;
}

/**
 * Write out each writable file system on a disk, newest mount first, as
 * `shutdown_mount` does, so that a volume mounted from a file of another,
 * through a loop device, goes before the volume that holds the file. A bind
 * mount shows its base's file system, and a mount whose disk has gone has
 * nothing to write to; both are passed over. Each is logged as `shutdown:
 * SOURCE: unmounted`, or as failed, after which its next mount checks it. One
 * that is being unmounted is waited for until the tick `deadline`, and written
 * if it stays; past the deadline it is left to its unmount. May sleep.
 *
 * `root` is the mount whose file system the machine's root shows, or NULL. It
 * is written in its turn, whatever its flags, and what `shutdown_mount` said of
 * it goes to `*unmounted` for the caller to log; when the search does not meet
 * it, as a root on no disk, `*unmounted` stays.
 *
 * @return the volume that holds the image of the boot's root, which is not
 * written here but by the caller, after that root, and is entered as the others
 * are, so that it stays until then; or NULL when it is mounted no more.
 */
static struct vfs_mount *shutdown_volumes(uint64_t deadline, const struct vfs_mount *root,
                                          int *unmounted)
{
    uint32_t below = 0xffffffffu, seq = 0;
    struct vfs_mount *pick, *host = 0;
    int ending = 0;

    while ((pick = shutdown_pick(below, &seq, &ending)) != 0) {
        if (ending && vfs_unmounts_wait(deadline)) {
            continue;
        }
        below = seq;
        if (ending) {
            continue;
        }
        if (seq == image_host) {
            host = pick;
            continue;
        }
        if (pick == root) {
            *unmounted = shutdown_mount(pick);
            continue;
        }
        if ((pick->flags & VFS_MS_RDONLY) || vfs_mount_gone(pick)) {
            continue;
        }
        if (shutdown_mount(pick)) {
            klog(KLOG_INFO, "shutdown", "%s: unmounted", pick->source);
        } else {
            klog(KLOG_WARN, "shutdown", "%s: the unmount failed; the next mount checks it",
                 pick->source);
        }
    }
    return host;
}

/**
 * The one way out of a running Rach2, from the debug shell or from
 * reboot(2).
 *
 * `power_prepare` runs first, while the caller may still sleep: a power off
 * runs the firmware's `\_PTS(5)` there, whose methods may wait on the
 * embedded controller.
 *
 * The first caller goes on, and a second one sleeps for good, as a suspend is
 * refused from here on (`suspend_shut`).
 *
 * An unmount under way is waited for, for SHUTDOWN_WRITERS_MS at most
 * (`vfs_unmounts_wait`), since the machine would otherwise stop in the middle
 * of its writes, or pass over a mount that it leaves in place. The dirty pages
 * of the files that shared mappings map are then written back
 * (`filemap_writeback_all`), as sync(2) writes them, since the file systems'
 * shutdown below writes only what they hold and marks them clean. Each
 * writable file system on a disk is then written out and marked clean, newest
 * mount first (`shutdown_volumes`), as Linux's inits unmount every file system
 * before they call reboot(2): a volume left marked in use would be checked at
 * its next mount. The boot's root, the oldest, is the last of them, whether it
 * is the machine's root still or a pivot_root has left it mounted elsewhere,
 * and a root of a type other than KRFFS on no disk goes after them. The volume
 * that holds the image file of the boot's root, when that root is one
 * (`rach2.rootimage=`) and the volume is still mounted, goes after both, since
 * the last writes of that root go there.
 * Each is done as `shutdown_mount` says. An ext2 file system closes
 * itself to new writers and waits for those inside (`shutdown` of `vfs_ops`),
 * since its writers take node locks and not the mount's; a writer stuck in a
 * disk wait that SIGKILL cannot end would otherwise change the volume after its
 * valid bit was written, and lose those changes at the power off. The wait ends
 * after SHUTDOWN_WRITERS_MS, holding no lock, so that a disk that never answers
 * cannot keep the machine up; the valid bit then stays clear and the next mount
 * checks the volume. A type without that operation has its namespace lock taken
 * and never given back, which keeps its writers out, and is prepared as
 * mount(2) prepares an unmount. Either is done with scheduling still on, since
 * another process may hold a lock or a buffer the unmount needs, or be a writer
 * it waits for, and only that process can let it go: a shutdown that waited for
 * it with scheduling off would wait for ever on an idle machine. The caller has
 * it on: reboot(2) does, and the debug shell turns it on (`shell_shutdown`).
 *
 * A KRFFS root on a disk is then flushed and its dirty-mount flag cleared
 * (`krffs_disk_mark_clean`), with scheduling on for the same reason and its
 * namespace lock kept from there on, so that no write lands between the flush
 * and the clear, nor after. The clean-unmount line is printed only when the
 * flag was cleared: a failure has already said why, and a line printed either
 * way would be one no test could trust. On any other machine the page cache is
 * flushed at the end. A failed flush does not keep the machine from stopping,
 * since an unwritable disk would otherwise make a machine that cannot be
 * stopped; it leaves the flag's state on the medium unknown, since a write that
 * failed on a later sector, or a flush that failed after the write, may still
 * have put the cleared flag on the medium, so the next boot may or may not ask
 * for `fsck.krffs`.
 *
 * The cache of every disk is flushed after the file systems (`disks_flush`),
 * for what was written to a disk's node and never synced; a boot that falls
 * back before its first process has written none, and is in no call that could
 * wait for a stick.
 *
 * Scheduling is disabled then, so that nothing else runs on this processor:
 * the timer does not switch away from a system call (`in_syscall`), and
 * `sched_disable` covers the debug shell and the kernel threads, where it
 * would. Between the unmount and `sched_disable` only three waits sleep: for
 * the USB thread's pass to end (`usb_thread_park`), after which nothing serves
 * a stick, and for a bind, a removal or the work of a virtio disk or a virtio
 * console under way (`virtio_blk_park`, `virtio_console_park`), after which
 * none begins, so that the last steps find their devices as they are. Without a
 * root on a disk to unmount, the page cache is flushed before them as well, so
 * that what a stick is still owed reaches it. What the last steps touch, the
 * page cache, the USB stack, netconsole, the cards and the virtio devices, has
 * locks of its own.
 *
 * The goodbye line is a log record and not a console line, so that it reaches
 * the serial port, the ring and netconsole, and the screen too on a boot that
 * did not give the screen to init: a machine read over netconsole has no
 * screen, and this is the last line it sends. `netconsole_shutdown` then sends
 * it with what a sender still held for its link's start, which no later
 * record would send (`netconsole_flush`). The USB controller and then
 * every network card are stopped after it, so that no device writes into its
 * rings while the machine stops; a card sends what it was given before it is
 * silenced, so the goodbye line is sent and not only queued, and the records
 * `power_stop` raises after it reach the port and the ring only. Stopping the
 * cards inside `power_stop` would put knowledge of the subsystems in the one
 * file that has none. The virtio disks are stopped last, with the file
 * systems unmounted and nothing left to write: `virtio_blk_shutdown`
 * finishes what each device still has and resets it, as Linux's virtio bus
 * resets its devices at shutdown, so that a warm restart finds no device
 * still reading the rings of the kernel that stopped. The virtio console
 * goes after them, so that their records leave through its ports first
 * (`virtio_console_shutdown`); the records after it reach COM1 and the
 * ring only.
 */
void kernel_shutdown(int how)
{
    struct vfs_mount *root, *host;
    const struct vfs_mount *base;
    uint64_t deadline;
    int unmounted = -1, over;

    suspend_shut();
    power_prepare(how);
    deadline = tick_count() + MS_TO_TICKS(SHUTDOWN_WRITERS_MS);
    do {
        over = vfs_unmounts_wait(deadline);
    } while (filemap_writeback_all() && over);
    root = shutdown_root();
    if (root && root->type == &vfs_krffs_type) {
        root = 0;
    }
    base = root ? vfs_mount_base(root) : 0;
    host = shutdown_volumes(deadline, base, &unmounted);
    if (root && unmounted < 0) {
        unmounted = shutdown_mount(root);
    }
    if (host && host != base && !vfs_mount_gone(host) && !(host->flags & VFS_MS_RDONLY)) {
        if (shutdown_mount(host)) {
            klog(KLOG_INFO, "shutdown", "%s: unmounted", host->source);
        } else {
            klog(KLOG_WARN, "shutdown", "%s: the unmount failed; the next mount checks it",
                 host->source);
        }
    }
    if (_krffs_on_disk && krffs_disk_mark_clean() == 0) {
        klog(KLOG_INFO, "shutdown", "clean unmount: dirty-mount flag cleared");
    }
    if (!_krffs_on_disk && !root) {
        (void)pc_sync();
    }
    if (proc_in_syscall()) {
        disks_flush();
    }
    usb_thread_park();
    virtio_blk_park();
    virtio_console_park();
    sched_disable();

    if (root && !unmounted) {
        klog(KLOG_WARN, "shutdown", "root: the unmount failed; the next mount checks it");
    } else if (root) {
        klog(KLOG_INFO, "shutdown", "root: unmounted");
    } else if (!_krffs_on_disk && pc_sync() != 0) {
        klog(KLOG_WARN, "shutdown", "page cache flush failed");
    } else if (!_krffs_on_disk) {
        klog(KLOG_INFO, "shutdown", "root: not on a disk; nothing to unmount");
    }
    klog(KLOG_INFO, "shutdown", "Stopping the system. Goodbye!");
    netconsole_shutdown();
    usb_stop();
    {
        int i;

        for (i = 0; i < netdev_count(); i++) {
            netdev_stop(netdev_at(i));
        }
    }
    virtio_blk_shutdown();
    virtio_console_shutdown();
    power_stop(how);
}

/** The disk root's backend: copy `size` bytes at `offset` of the root into
 * `buffer` through the page cache (`pc_copy_out`), so that a read the disk
 * fails is -1 to the walk that asked and not a fault's panic. `ctx` is the
 * window's base, where the backing's offset 0 is mapped. */
static int krffs_window_read(void *ctx, uint64_t offset, void *buffer, uint32_t size)
{
    (void)ctx;
    if (offset > 0xFFFFFFFFu) {
        return -1;
    }
    return pc_copy_out((uint32_t)offset, buffer, size) == 0 ? 0 : -1;
}

/** Copy `size` bytes of `buffer` to `offset` of the disk root through the
 * page cache. Return -1 if a fetch fails or the root halts during it. */
static int krffs_window_write(void *ctx, uint64_t offset, const void *buffer, uint32_t size)
{
    (void)ctx;
    if (offset > 0xFFFFFFFFu) {
        return -1;
    }
    return pc_copy_in_checked((uint32_t)offset, buffer, size, krffs_root_halted);
}

/** Nothing: the root's barrier is its flush (`pc_sync_wait`), which the
 * mount names apart from the backend. 0. */
static int krffs_window_sync(void *ctx)
{
    (void)ctx;
    return 0;
}

/* A store inside one page is whole or not at all (`pc_copy_in`). */
static const krffs_backend_t krffs_window_backend = {krffs_window_read, krffs_window_write,
                                                     krffs_window_sync, PAGE_SIZE};

/** The page cache's backing on the disk: read the page at byte `off` of the
 * KRFFS partition. Returns 0, or the device's error. */
static int krffs_disk_read(uint32_t off, void *page)
{
    return _krffs_disk_part.device.read(&_krffs_disk_part.device, off / BLOCK_SECTOR_SIZE,
                                        PAGE_SIZE / BLOCK_SECTOR_SIZE, page);
}

/**
 * Write the `count` pages at `pages` to byte `off` of the KRFFS partition,
 * in as few writes of the device as its limit allows, without the flush of
 * the disk's cache where the device can leave it out (`write_cached`): the
 * page cache flushes at most once per sync pass (`krffs_disk_flush`),
 * however many runs it wrote. Returns 0, or the device's error, after
 * which the pages are in no known state.
 *
 * A halted root (`krffs_root_halted`) takes no write, from the flusher, an
 * eviction or a sync alike: -EIO, and the pages stay dirty in the cache, as
 * Linux's ext4_writepages answers -EIO after a shutdown. What the cache
 * holds then is a state only the next mount's repair may put on the disk.
 */
static int krffs_disk_write(uint32_t off, const void *pages, uint32_t count)
{
    block_device_t *dev = &_krffs_disk_part.device;
    const uint8_t *from = (const uint8_t *)pages;
    uint32_t most = block_max_sectors(dev) / (PAGE_SIZE / BLOCK_SECTOR_SIZE);
    uint32_t chunk;
    int (*write)(block_device_t *, uint64_t, uint32_t, const void *) =
        dev->write_cached ? dev->write_cached : dev->write;
    int rc;

    if (most == 0) {
        most = 1;
    }
    while (count > 0) {
        if (krffs_root_halted()) {
            return -EIO;
        }
        chunk = count < most ? count : most;
        rc = write(dev, off / BLOCK_SECTOR_SIZE, chunk * (PAGE_SIZE / BLOCK_SECTOR_SIZE), from);
        if (rc != 0) {
            if (!_krffs_on_disk || krffs_root_reaping()) {
                krffs_root_halt();
            }
            return rc;
        }
        off += chunk * PAGE_SIZE;
        from += chunk * PAGE_SIZE;
        count -= chunk;
    }
    return 0;
}

/**
 * The page cache's flush of the KRFFS partition: put the writes
 * `krffs_disk_write` left in the disk's cache on the medium, in the call,
 * from any context the write is called from. Returns 0, at once for a
 * device whose writes each reach the medium, or the device's error, which
 * halts the root where a failed write would. A halted root still flushes:
 * the flush adds nothing to what the disk was given before the halt.
 */
static int krffs_disk_flush(void)
{
    block_device_t *dev = &_krffs_disk_part.device;
    int rc;

    if (!dev->flush_now) {
        return 0;
    }
    rc = dev->flush_now(dev);
    if (rc != 0 && (!_krffs_on_disk || krffs_root_reaping())) {
        krffs_root_halt();
    }
    return rc;
}

/*
 * The partition table as discovery read it, and whether it is usable. The disk
 * mount reads no second copy: two reads of one sector can disagree, and then
 * the published device would address one table while the mounted root came
 * from another.
 */
static struct mbr_part disc_parts[MBR_PART_COUNT];
static int disc_table_ok;

/* The disk the boot windows are on: the one `rach2.boot=` names, else the
   one the root named by identity is on, else disk 0. */
static block_device_t *boot_disk_device;

/* A partition an identity resolved to: the disk and the table slot. */
struct root_match {
    struct disk *disk;
    int slot;
};

/* The identity `rach2.root=` names, when it names one: not `ram`, `disk`
   or `ext2`, which choose by kind and place. `root_source` is the node the
   KRFFS root came from, for `/proc/mounts`. */
static char root_spec[80];
static char root_source[24];

static int root_resolve(const char *spec, struct root_match *m);
static void part_node_path(char out[24], const struct disk *d, int slot);

/**
 * Choose the disk the boot windows are on.
 *
 * `rach2.boot=` names the boot partition by identity, as `rach2.root=`
 * names the root; the named partition must be the first entry of an MBR
 * or a GUID table, since the boot layout is judged from that table. Without
 * it, the root's disk when the root is named by identity, and disk 0
 * otherwise. Returns NULL, logged, when `rach2.boot=` names no one partition
 * or names one that is not a first entry.
 */
static block_device_t *choose_boot_disk(void)
{
    char spec[80];
    struct root_match m;

    if (kcmdline_value("rach2.boot", spec, sizeof(spec))) {
        if (root_resolve(spec, &m) != 1) {
            klog(KLOG_WARN, "block", "rach2.boot=%s names no one partition; no boot devices", spec);
            return 0;
        }
        if ((m.disk->table.kind != PART_MBR && m.disk->table.kind != PART_GPT) ||
            m.disk->table.parts[m.slot].number != 1) {
            klog(KLOG_WARN, "block",
                 "rach2.boot=%s is not the first entry of an MBR or GUID table; no boot devices",
                 spec);
            return 0;
        }
        return m.disk->dev;
    }
    if (root_spec_named() && root_resolve(root_spec, &m) == 1) {
        return m.disk->dev;
    }
    return block0;
}

/**
 * Publish the boot partition and the boot loader's gap, before any root is
 * chosen.
 *
 * These two devices are the part of the disk that every image may write, the
 * everyday one included: the kernel slots, the boot menu and GRUB's core
 * image. That has to hold on a machine that boots a RAM image and mounts
 * nothing from the disk, which is the recovery case, so the two depend on no
 * mount: a machine with no mounted root can still repair the boot partition
 * that stopped it booting.
 *
 * Nothing is published until sector 0 has been read and judged, and the two
 * devices are judged apart. `/dev/grubcore` covers the post-MBR gap, which no
 * partition may occupy: a table that puts one there describes a disk where
 * writing the boot loader would destroy a file system, so that window alone
 * is withheld. `/dev/bootpart` needs entry 0 judged against the whole table,
 * because a machine booting a RAM image has no mounted root to compare it
 * against; a partition in the gap does not make entry 0 unwritable.
 *
 * A disk with a GUID table is judged by the same rules, from its entries 1
 * to 4 as the partition service read them (`part_gpt_as_mbr`). Its gap holds
 * the table itself and GRUB's core is in the BIOS boot partition, so
 * `/dev/grubcore` is published over that partition instead, from the same
 * table (`devfs_grubcore_publish_gpt`).
 *
 * Silent when there is no disk: a machine booting a RAM image on a diskless
 * board is the ordinary case, not a failure.
 */
static void discover_boot_devices(void)
{
    static uint8_t mbr[BLOCK_SECTOR_SIZE];
    block_device_t *disk;
    struct disk *reg;

    if (block_ready() != 0 || !block0) {
        return;
    }
    disk = choose_boot_disk();
    boot_disk_device = disk;
    if (!disk) {
        return;
    }
    reg = disk_of(disk);
    if (reg && reg->table.kind == PART_GPT) {
        part_gpt_as_mbr(&reg->table, disc_parts);
        disc_table_ok = 1;
        devfs_grubcore_publish_gpt(disk, &reg->table);
    } else if (disk->read(disk, 0, 1, mbr) != 0) {
        klog(KLOG_WARN, "block", "MBR read failed; no boot devices");
        return;
    } else if (mbr_parse(mbr, disc_parts) != 0) {
        klog(KLOG_WARN, "block", "no MBR signature; no boot devices");
        return;
    } else {
        disc_table_ok = 1;
        if (mbr_gap_clear(disc_parts) != 0) {
            klog(KLOG_INFO, "block",
                 "a partition occupies the boot loader's gap; "
                 "/dev/grubcore absent\n");
        } else {
            devfs_grubcore_publish(disk);
        }
    }

    if (mbr_bootpart_ok(disc_parts, disk->sector_count) != 0) {
        klog(KLOG_WARN, "block", "entry 0 is not a boot partition; /dev/bootpart absent");
        return;
    }
    devfs_bootpart_publish(block_lag_wrap(disk), disc_parts[0].start_lba,
                           disc_parts[0].sector_count);
}

/* The partition device the ext2, ext3 or ext4 root is mounted on. */
static block_partition_t _ext_root_part;

/* The superblock `ext_root_at` read last, kept for the identity checks. */
static uint8_t ext_sb[BLOCK_SECTOR_SIZE * 2];

/**
 * The one look at a volume before any of the kernel's own mounts: the name of
 * the type the superblock of the `count` sectors at `start` of `disk` asks
 * for, "ext2", "ext3" or "ext4" (`extsuper_type`), or NULL for no superblock
 * of theirs, a partition too small, or a failed read.
 *
 * It reads the superblock alone, past the cache, and keeps of it what no
 * replay of a journal changes, the features, the UUID and the label. The
 * rest of the volume is read by the mount, which replays the journal first.
 */
static const char *ext_root_at(block_device_t *disk, uint64_t start, uint64_t count)
{
    if (count < 4 || disk->read(disk, start + 2, 2, ext_sb) != 0) {
        return 0;
    }
    return extsuper_type(ext_sb);
}

/** The driver of the type `name`, which `ext_root_at` read of the volume shown
 * as `path`, or NULL, logged with the volume's features, when this kernel has
 * none. */
static const struct vfs_type *ext_root_type(const char *name, const char *path)
{
    const struct vfs_type *type = vfs_type_named(name);
    char features[EXTSUPER_FEATURES_MAX];

    if (!type) {
        extsuper_features(ext_sb, features);
        klog(KLOG_ERR, "root", "%s: refused: %s, which this kernel does not mount: %s", path, name,
             features);
    }
    return type;
}

/**
 * Mount the root of the type `name`, which `ext_root_at` has just read of the
 * `count` sectors at `start` of `disk`, published as `path`. Returns 0
 * mounted, -1, logged, when this kernel has no such type, or `path` is not
 * published, is claimed already, or does not mount.
 *
 * A volume whose journal does not replay is refused, and so is one whose
 * superblock has a wrong checksum. With `repair` it is then mounted read-only
 * with `noload`, which leaves the journal and that checksum alone and is enough
 * for init to find it so and send the machine to recovery's e2fsck; without,
 * the caller has another way there.
 *
 * The root reads the disk itself, as the KRFFS root does: the partition nodes
 * are on the lag wrapper for the tests, and a root that slept behind it
 * would sleep outside any process.
 */
static int ext_root_mount(const char *name, block_device_t *disk, uint64_t start, uint64_t count,
                          const char *path, int repair)
{
    const struct vfs_type *type = ext_root_type(name, path);
    struct block_device *view;
    unsigned unclean;
    int claim, rc;

    if (!type) {
        return -1;
    }
    rc = devfs_window_claim(path, &view, &claim);
    if (rc != 0) {
        klog(KLOG_ERR, name, rc == -EBUSY ? "root: %s is claimed" : "root: %s is not published",
             path);
        return -1;
    }
    block_partition_init(&_ext_root_part, disk, start, count);
    devfs_window_alias(view, &_ext_root_part.device);
    rc = vfs_init_root(type, &_ext_root_part.device, path, claim, 0, 0);
    unclean = extsuper_unclean(ext_sb) & (EXTSUPER_JOURNAL | EXTSUPER_TORN);
    if (rc != 0 && rc != -ENOMEM && repair && unclean) {
        klog(KLOG_ERR, name,
             (unclean & EXTSUPER_TORN)
                 ? "root: %s: refused: %d, with a wrong checksum in its superblock; read-only"
                 : "root: %s: refused: %d, with a journal to replay; read-only without it",
             path, rc);
        rc = vfs_init_root(type, &_ext_root_part.device, path, claim, VFS_MS_RDONLY, "noload");
    }
    if (rc != 0) {
        devfs_window_release(view, claim);
        klog(KLOG_ERR, name, "root: %s refused", path);
        return -1;
    }
    set_fore_color(light_green);
    klog(KLOG_INFO, name, "root: %s%s", path,
         (vfs_root_mount()->flags & VFS_MS_RDONLY) ? ", read-only" : "");
    set_fore_color(light_grey);
    return 0;
}

/**
 * Mount an ext2, ext3 or ext4 root from the boot disk as entry zero of the
 * mount table (`rach2.root=ext2`, which names the driver): the first of the
 * table's entries 1 to 4 whose superblock is of a type this kernel has.
 * The check at mount decides whether that root is writable; a later
 * partition is not tried in its place. The window is claimed as `mount(2)`
 * claims one, so the same partition cannot be mounted twice. Returns 0
 * mounted, -1 otherwise, the reason logged.
 *
 * The entries and the reads are the boot disk's, which `rach2.boot=` can make
 * a disk other than the first the block layer published. The entries come
 * from the disk's registry, whose GUID table entries keep their 64-bit
 * extents, so a root past 2 TiB is found. The node is the one the entry has
 * in that registry, since naming another disk's partition would claim that
 * one and leave this one free to be mounted a second time.
 */
static int init_ext_root(void)
{
    block_device_t *disk;
    const char *type;
    struct disk *reg;
    int number;

    if (block_ready() != 0 || !block0 || !disc_table_ok) {
        klog(KLOG_ERR, "ext2", "root: no boot disk with a partition table");
        return -1;
    }
    disk = boot_disk_device ? boot_disk_device : block0;
    reg = disk_of(disk);
    for (number = 1; reg && number <= MBR_PART_COUNT; number++) {
        char path[24];
        int slot, found = -1;

        for (slot = 0; slot < reg->table.count; slot++) {
            if (reg->table.parts[slot].number == number) {
                found = slot;
            }
        }
        if (found < 0) {
            continue;
        }
        part_node_path(path, reg, found);
        type = ext_root_at(disk, reg->table.parts[found].start_lba,
                           reg->table.parts[found].sector_count);
        if (!type || !ext_root_type(type, path)) {
            continue;
        }
        return ext_root_mount(type, disk, reg->table.parts[found].start_lba,
                              reg->table.parts[found].sector_count, path, 1);
    }
    klog(KLOG_ERR, "ext2", "root: no ext2 partition on the disk");
    return -1;
}

static int krffs_root_mount(block_device_t *disk, uint32_t start_lba, uint32_t sector_count,
                            int found);

/** Whether the sector at `start_lba` of `disk` is a KRFFS root that fits
 * `count` sectors. */
static int krffs_root_at(block_device_t *disk, uint64_t start_lba, uint64_t count)
{
    static uint8_t part0[BLOCK_SECTOR_SIZE];
    krffs_node_t *root = (krffs_node_t *)part0;

    if (count == 0 || start_lba == 0 || disk->read(disk, start_lba, 1, part0) != 0) {
        return 0;
    }
    return root->magic == KRFFS_FILE_SYSTEM_MAGIC && root->type == KRFFS_ROOT_NODE &&
           root->size != 0 && root->size <= count * BLOCK_SECTOR_SIZE;
}

/**
 * Mount KRFFS from the boot disk through the page-cache window
 * (`rach2.fsdisk` or `rach2.root=disk`). Returns 0 mounted, -1 otherwise,
 * the reason logged.
 *
 * The partition is the first of the four entries discovery read and judged
 * (`disc_parts`) whose first sector is a KRFFS root: the 16-bit magic, the
 * root type, and a size that is not zero and fits the partition. Checking the
 * root makes up for the weak 16-bit magic and does not depend on the entry's
 * type byte, so a disk partitioned for GRUB, with the boot partition first
 * and KRFFS after it, still mounts. LBA 0, which has the boot code, is not
 * read. The node the root came from, for /proc/mounts, is the registry's
 * entry that starts where the partition does. `krffs_root_mount` mounts it.
 */
static int init_krffs_disk(void)
{
    const struct mbr_part *parts = disc_parts;
    uint32_t start_lba = 0;
    uint32_t sector_count = 0;
    int i;
    int found = -1;

    if (block_ready() != 0 || !block0) {
        klog(KLOG_WARN, "krffs", "no boot disk");
        return -1;
    }
    if (!disc_table_ok) {
        klog(KLOG_WARN, "krffs", "no usable partition table");
        return -1;
    }

    for (i = 0; i < MBR_PART_COUNT; ++i) {
        if (krffs_root_at(boot_disk_device ? boot_disk_device : block0, parts[i].start_lba,
                          parts[i].sector_count)) {
            start_lba = parts[i].start_lba;
            sector_count = parts[i].sector_count;
            found = i;
            break;
        }
    }
    if (found < 0) {
        klog(KLOG_WARN, "krffs", "no KRFFS partition on the disk");
        return -1;
    }
    root_source[0] = '\0';
    if (disk_of(boot_disk_device ? boot_disk_device : block0)) {
        int slot;
        struct disk *d = disk_of(boot_disk_device ? boot_disk_device : block0);

        for (slot = 0; slot < d->table.count; slot++) {
            if (d->table.parts[slot].start_lba == start_lba) {
                part_node_path(root_source, d, slot);
            }
        }
    }
    return krffs_root_mount(boot_disk_device ? boot_disk_device : block0, start_lba, sector_count,
                            found);
}

/**
 * The disk root's start once it is mounted: set the dirty flag and write it
 * through, logging one an unclean shutdown left, and then free the orphans,
 * as `krffs_root_mount` describes. -1 when the flag cannot be read, set or
 * written, which refuses the mount; 0 otherwise, a scan that halted the
 * root included, which keeps the flag and refuses writes until the next
 * mount.
 */
static int krffs_root_mark_and_reap(void)
{
    uint32_t reaped;
    uint16_t mode = 0;
    int read;

    if (krffs_root_halted()) {
        return 0;
    }
    read = pc_copy_out(KRFFS_FIELD_MODE, &mode, sizeof(mode));

    if (read == 0 && (mode & KRFFS_MODE_DIRTY)) {
        klog(KLOG_WARN, "krffs", "not cleanly unmounted last time; run fsck.krffs");
    }
    mode |= KRFFS_MODE_DIRTY;
    if (read != 0 ||
        pc_copy_in_checked(KRFFS_FIELD_MODE, &mode, sizeof(mode), krffs_root_halted) != 0 ||
        pc_sync() != 0) {
        krffs_root_halt();
        klog(KLOG_WARN, "krffs", "mount: refused: dirty flag or repair writeback failed");
        return -1;
    }

    reaped = krffs_reap_orphans();
    if (reaped != 0) {
        klog(KLOG_INFO, "krffs", "reaped %d orphan(s) with no descriptor left", (int)reaped);
    }
    if (krffs_root_halted()) {
        klog(KLOG_WARN, "krffs",
             "orphan scan: a read or a free failed; writes refused until the next mount");
    } else if (reaped != 0 && pc_sync() != 0) {
        krffs_root_halt();
        klog(KLOG_WARN, "krffs", "the orphan repair did not reach the disk");
    }
    return 0;
}

/**
 * Mount the KRFFS root at `start_lba` of `disk`, `sector_count` sectors,
 * through the page-cache window. `found` is the entry of `disc_parts` that
 * `init_krffs_disk` chose, or -1 for a root named by identity, whose overlap
 * with the boot partition is judged by range. Returns 0 mounted, -1
 * otherwise, the reason logged.
 *
 * A malformed partition is turned away before the mount, so that a bad table
 * fails here instead of faulting past the disk or the window later: it must
 * not be empty, must be a whole number of pages, since the cache moves a page
 * at a time, must lie within the disk, and must be no larger than the page
 * cache backs, which also keeps its size in bytes within 32 bits. The device
 * must be fault-safe (`BLOCK_FAULT_SAFE`): a caller that may not sleep polls
 * it, so a device that completes later cannot back the root.
 *
 * The root's dirty bit is read, a set one reported, and then set and written
 * through (`pc_sync`) with any backward links repaired by
 * `init_krffs_disk_root`. A failed writeback aborts the mount: a later
 * crash could leave an image fsck.krffs reads as clean. `krffs_fs` is
 * cleared before the backing is dropped.
 *
 * The root is read and written through the page cache's copies
 * (`krffs_window_backend`), so a read the disk fails, at the mount or later, is
 * an error the walk answers and not a fault in the window, which would panic.
 * The orphans a previous shutdown left, nodes that only descriptors kept and
 * that nothing freed once those were gone, are reclaimed only after the bit is
 * on the disk; a read that fails during that scan leaves the nodes it could not
 * judge counted and halts the root, which keeps the bit and refuses writes
 * until the next mount. No descriptor exists at mount, so a reserved node with
 * no name is garbage. The repair rewrites the allocator's metadata, and on an
 * image larger than the cache those pages can be evicted part way through, so a
 * reset during it must leave an image marked dirty, which fsck.krffs then
 * finishes. It runs whatever the bit said before the mount: a clean halt closes
 * no descriptors, so a cleanly unmounted image can have an orphan too, and one
 * left for later would remain once fsck.krffs cleared the bit. A repair write
 * that fails leaves the mount up with its pages dirty, and the page cache holds
 * the failure until `vfs_init` installs the root's hook (`pc_on_failure`),
 * which records it for the root's syncs to report.
 *
 * The boot partition was judged and published before any root was chosen
 * (`discover_boot_devices`), so a machine that mounts nothing still has it.
 * The mount adds what discovery cannot know, which entry has the root, and a
 * boot partition that overlaps the root is withdrawn.
 */
static int krffs_root_mount(block_device_t *disk, uint32_t start_lba, uint32_t sector_count,
                            int found)
{
    const struct mbr_part *parts = disc_parts;
    uint32_t part_bytes;

    if (sector_count == 0 || sector_count % (PAGE_SIZE / BLOCK_SECTOR_SIZE) != 0) {
        klog(KLOG_WARN, "krffs", "partition is empty or not page-aligned (%d sectors)",
             sector_count);
        return -1;
    }
    if (start_lba > disk->sector_count || sector_count > disk->sector_count - start_lba) {
        klog(KLOG_WARN, "krffs", "partition runs past the disk");
        return -1;
    }
    if (sector_count > PC_BACKING_MOST / BLOCK_SECTOR_SIZE) {
        klog(KLOG_WARN, "krffs", "partition %d sectors exceeds the cache's %d", sector_count,
             PC_BACKING_MOST / BLOCK_SECTOR_SIZE);
        return -1;
    }
    part_bytes = sector_count * BLOCK_SECTOR_SIZE;

    if (!(disk->flags & BLOCK_FAULT_SAFE)) {
        klog(KLOG_WARN, "krffs", "the device is not fault-safe; no root on it");
        return -1;
    }

    block_partition_init(&_krffs_disk_part, disk, start_lba, sector_count);
    pc_set_backing(krffs_disk_read, krffs_disk_write, krffs_disk_flush, part_bytes);
    if (init_krffs_disk_root((void *)PCWIN_BASE, part_bytes, BLOCK_SECTOR_SIZE, pc_sync_wait,
                             &krffs_window_backend) != 0) {
        pc_set_backing(0, 0, 0, 0);
        return -1;
    }

    if (krffs_root_mark_and_reap() != 0) {
        krffs_fs = 0;
        pc_set_backing(0, 0, 0, 0);
        return -1;
    }
    _krffs_on_disk = 1;

    if (found >= 0 && mbr_bootpart_pick(parts, found, disk->sector_count) != 0) {
        if (devfs_bootpart_withdraw()) {
            klog(KLOG_WARN, "krffs", "entry 0 has the root; /dev/bootpart withdrawn");
        }
    } else if (found < 0 && disk == boot_disk_device && disc_table_ok &&
               (uint64_t)start_lba <
                   (uint64_t)disc_parts[0].start_lba + disc_parts[0].sector_count &&
               (uint64_t)disc_parts[0].start_lba < (uint64_t)start_lba + sector_count) {
        if (devfs_bootpart_withdraw()) {
            klog(KLOG_WARN, "krffs",
                 "the root overlaps the boot partition; /dev/bootpart withdrawn");
        }
    }
    return 0;
}

/* A root named by identity, `rach2.root=`: the parsing and the matching, and
 * the mount, `init_root_by_identity`. */

/** Case-insensitive equality of two strings. */
static int str_equal_fold(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;

        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == *b;
}

/** Whether `s` begins with `prefix`. */
static int str_starts(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

/** Write the decimal `v` into `out` at `*n`, advancing `*n` past it, and end
 * the string there. */
static void put_number(char *out, int *n, unsigned v)
{
    char digits[12];
    int k = 0;

    do {
        digits[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (k > 0) {
        out[(*n)++] = digits[--k];
    }
    out[*n] = '\0';
}

/** The node path of partition `slot` of `d`, `/dev/diskNpM`. */
static void part_node_path(char out[24], const struct disk *d, int slot)
{
    static const char head[] = "/dev/disk";
    int n = 0;

    while (head[n]) {
        out[n] = head[n];
        n++;
    }
    put_number(out, &n, (unsigned)d->number);
    out[n++] = 'p';
    put_number(out, &n, (unsigned)d->table.parts[slot].number);
}

/**
 * The entry number after the comma of an identity, `,M`, at `p`: the number,
 * or -1 when `p` is not a comma and decimal digits to the end of the string.
 */
static int spec_entry_number(const char *p)
{
    int number = 0;

    if (*p++ != ',' || *p == '\0') {
        return -1;
    }
    for (; *p >= '0' && *p <= '9'; p++) {
        if (number > PART_MAX) {
            return -1; /* past any entry a table can hold */
        }
        number = number * 10 + (*p - '0');
    }
    return *p == '\0' ? number : -1;
}

/**
 * The disk id of an identity, eight hexadecimal digits at `p`, into `*id`:
 * 0, or -1 when a digit is not one.
 */
static int spec_mbr_id(const char *p, uint32_t *id)
{
    int i;

    *id = 0;
    for (i = 0; i < 8; i++) {
        int v = p[i] >= '0' && p[i] <= '9'   ? p[i] - '0'
                : p[i] >= 'a' && p[i] <= 'f' ? p[i] - 'a' + 10
                : p[i] >= 'A' && p[i] <= 'F' ? p[i] - 'A' + 10
                                             : -1;

        if (v < 0) {
            return -1;
        }
        *id = (*id << 4) | (uint32_t)v;
    }
    return 0;
}

/**
 * Whether partition `slot` of `d` is the one `spec` names.
 *
 * `LABEL=` and `UUID=` read the partition's ext superblock, since a label
 * may be the volume's, so a partition with neither a GPT name nor a
 * readable ext superblock does not match those.
 */
static int root_spec_matches(const char *spec, struct disk *d, int slot)
{
    const struct part_entry *e = &d->table.parts[slot];
    char text[40];
    int i;

    if (str_starts(spec, "PARTUUID=")) {
        uint8_t guid[16];

        return d->table.kind == PART_GPT && part_guid_parse(spec + 9, guid) == 0 &&
               part_guid_equal(guid, e->guid);
    }
    if (str_starts(spec, "MBRID=")) {
        uint32_t id;

        return spec_mbr_id(spec + 6, &id) == 0 && d->table.kind == PART_MBR &&
               d->table.mbr_id == id && e->number == spec_entry_number(spec + 14);
    }
    if (str_starts(spec, "GPTID=")) {
        uint8_t guid[16];

        for (i = 0; i < 36 && spec[6 + i] != '\0'; i++) {
            text[i] = spec[6 + i];
        }
        text[i] = '\0';
        return i == 36 && d->table.kind == PART_GPT && part_guid_parse(text, guid) == 0 &&
               part_guid_equal(guid, d->table.disk_guid) &&
               e->number == spec_entry_number(spec + 42);
    }
    if (str_starts(spec, "/dev/disk")) {
        part_node_path(text, d, slot);
        return str_equal(spec, text);
    }
    if (str_starts(spec, "LABEL=") && d->table.kind == PART_GPT && e->label[0] != '\0' &&
        str_equal(spec + 6, e->label)) {
        return 1;
    }
    if (str_starts(spec, "LABEL=") || str_starts(spec, "UUID=")) {
        if (!ext_root_at(d->dev, e->start_lba, e->sector_count)) {
            return 0;
        }
        if (str_starts(spec, "UUID=")) {
            extsuper_uuid(ext_sb, text);
            return str_equal_fold(spec + 5, text);
        }
        for (i = 0; i < 16; i++) {
            text[i] = (char)ext_sb[120 + i];
        }
        text[16] = '\0';
        return text[0] != '\0' && str_equal(spec + 6, text);
    }
    return 0;
}

/**
 * Resolve `spec` over every registered disk. Returns 1 with `m` filled
 * when exactly one partition matches, 0 when none does, and -1 when more
 * than one does; the last two are recorded by name.
 */
static int root_resolve(const char *spec, struct root_match *m)
{
    struct root_match first, second;
    char a[24], b[24];
    int found = 0, i, k;

    first.disk = 0;
    second.disk = 0;
    first.slot = second.slot = 0;
    for (i = 0; i < disk_count(); i++) {
        struct disk *d = disk_at(i);

        for (k = 0; k < d->table.count; k++) {
            if (!root_spec_matches(spec, d, k)) {
                continue;
            }
            if (found == 0) {
                first.disk = d;
                first.slot = k;
            } else if (found == 1) {
                second.disk = d;
                second.slot = k;
            }
            found++;
        }
    }
    if (found == 1) {
        *m = first;
        return 1;
    }
    if (found == 0) {
        klog(KLOG_ERR, "root", "%s: not found on any of %d disks", spec, disk_count());
        return 0;
    }
    part_node_path(a, first.disk, first.slot);
    part_node_path(b, second.disk, second.slot);
    klog(KLOG_ERR, "root", "%s: ambiguous: %s and %s%s", spec, a, b, found > 2 ? " and more" : "");
    return -1;
}

/**
 * Whether `rach2.root=` names the root by identity, its value read into
 * `root_spec`: not when the option is absent or is `ram`, `disk` or `ext2`.
 * A value too long for `root_spec` still names the root, with an empty
 * `root_spec` that matches nothing: an identity that cannot be read is not
 * an absent one, and the boot does not fall back to another root.
 */
static int root_spec_named(void)
{
    if (!kcmdline_value("rach2.root", root_spec, sizeof(root_spec))) {
        root_spec[0] = '\0';
        return kcmdline_count("rach2.root") > 0;
    }
    return !str_equal(root_spec, "ram") && !str_equal(root_spec, "disk") &&
           !str_equal(root_spec, "ext2");
}

/**
 * Mount the root `spec`, the identity `rach2.root=` names. Returns 0
 * mounted, -1 when it is not found, is ambiguous, or does not mount;
 * `*krffs_mounted` says whether a KRFFS root came up, for the caller's
 * report.
 *
 * An identity names the root by what the partition table says of it rather
 * than by its place: `PARTUUID=` a GPT entry's GUID, `MBRID=id,M` an MBR's
 * disk id and entry number, `GPTID=guid,M` a GUID table's disk GUID and
 * entry number, `UUID=` the UUID of an ext2, ext3 or ext4 volume, `LABEL=` a
 * GPT entry's name or such a volume's label, or `/dev/diskNpM` as the rescue
 * override. Every
 * partition of every registered disk is compared, and the root is mounted
 * only when exactly one matches: none is "not found", two is "ambiguous",
 * and both leave nothing mounted, because a first match would put a clone's
 * root where the named one was meant. `rach2.rootfstype=` names the driver:
 * `krffs`, or `ext2`, `ext3` or `ext4`, which are one driver, whose type the
 * superblock chooses, so that a menu written for an ext2 root starts it once
 * it is ext4. With `auto`, or without the word, the partition's first sectors
 * decide, KRFFS tried first. A KRFFS root must lie within the 32-bit sector
 * numbers the window addresses.
 */
static int init_root_by_identity(const char *spec, int *krffs_mounted)
{
    struct root_match m;
    const struct part_entry *e;
    char type[8];
    char path[24];
    const char *ext;
    int want_krffs = 0, want_ext = 0;

    *krffs_mounted = 0;
    if (block_ready() != 0 || root_resolve(spec, &m) != 1) {
        return -1;
    }
    e = &m.disk->table.parts[m.slot];
    part_node_path(path, m.disk, m.slot);
    if (kcmdline_value("rach2.rootfstype", type, sizeof(type))) {
        want_krffs = str_equal(type, "krffs");
        want_ext = extsuper_named(type);
        if (!want_krffs && !want_ext && !str_equal(type, "auto")) {
            klog(KLOG_ERR, "root", "%s: rach2.rootfstype=%s is not krffs, ext2, ext3, ext4 or auto",
                 path, type);
            return -1;
        }
    }
    if (!want_ext && krffs_root_at(m.disk->dev, e->start_lba, e->sector_count)) {
        if (e->start_lba > 0xFFFFFFFFull || e->sector_count > 0xFFFFFFFFull) {
            klog(KLOG_ERR, "root", "%s: past what the KRFFS window addresses", path);
            return -1;
        }
        klog(KLOG_INFO, "root", "%s: %s, KRFFS", spec, path);
        if (krffs_root_mount(m.disk->dev, (uint32_t)e->start_lba, (uint32_t)e->sector_count, -1) !=
            0) {
            return -1;
        }
        k_strncpy(root_source, path, sizeof(root_source));
        *krffs_mounted = 1;
        return 0;
    }
    ext = want_krffs ? 0 : ext_root_at(m.disk->dev, e->start_lba, e->sector_count);
    if (ext) {
        klog(KLOG_INFO, "root", "%s: %s, %s", spec, path, ext);
        return ext_root_mount(ext, m.disk->dev, e->start_lba, e->sector_count, path, 1);
    }
    klog(KLOG_ERR, "root", "%s: %s has no %s file system this kernel mounts", spec, path,
         want_krffs ? "KRFFS"
         : want_ext ? type
                    : "root");
    return -1;
}

/**
 * Whether `rach2.rootimage=` is on the boot line, its value read into
 * `root_image`. A value too long for `root_image` still asks for an image,
 * with an empty `root_image` that names none, so the boot fails and falls
 * back rather than mount some other root.
 */
static int root_image_named(void)
{
    if (!kcmdline_value("rach2.rootimage", root_image, sizeof(root_image))) {
        root_image[0] = '\0';
        return kcmdline_count("rach2.rootimage") > 0;
    }
    return 1;
}

/**
 * Mount the root from an image file, `rach2.rootimage=SPEC:/PATH`: the
 * partition `SPEC` names, by the forms of `rach2.root=`, mounted first as
 * the root; the file PATH on it attached to a loop device, writable; the
 * file system in the file mounted as the root in its place; and the
 * partition left mounted, entered as /data from the new root, since the
 * loop device reads the file through it. Each of the two is ext2, ext3 or
 * ext4, as its own superblock says, and the partition's journal is replayed
 * before the image on it is read. Returns 0, or -1 with the reason
 * logged under `root`, after which the partition may be mounted as the root
 * and the caller must not start init from it.
 *
 * This is the trial root of an installed machine: an unreleased system
 * kept as a file on the data partition and booted once by `bootctl
 * rootimage`, so that the installed root is never written to try it.
 */
static int init_root_image(void)
{
    struct root_match m;
    const struct part_entry *e;
    block_device_t *dev;
    const struct vfs_type *type;
    struct vfs_mount *host;
    const char *ext;
    char part[24], node[16], shown[LOOP_PATH_MAX];
    char *path = 0;
    int i, index, rc;

    for (i = 0; root_image[i] != '\0'; i++) {
        if (root_image[i] == ':' && root_image[i + 1] == '/') {
            root_image[i] = '\0';
            path = root_image + i + 1;
            break;
        }
    }
    if (!path || root_image[0] == '\0' || path[1] == '\0') {
        klog(KLOG_ERR, "root", "image: rach2.rootimage= is not SPEC:/PATH");
        return -1;
    }
    if (block_ready() != 0 || root_resolve(root_image, &m) != 1) {
        return -1;
    }
    e = &m.disk->table.parts[m.slot];
    part_node_path(part, m.disk, m.slot);
    ext = ext_root_at(m.disk->dev, e->start_lba, e->sector_count);
    if (!ext) {
        klog(KLOG_ERR, "root", "image: %s: %s has no ext file system", root_image, part);
        return -1;
    }
    if (ext_root_mount(ext, m.disk->dev, e->start_lba, e->sector_count, part, 0) != 0) {
        return -1;
    }
    index = loop_attach(-1, path, 1);
    if (index < 0) {
        klog(KLOG_ERR, "root", "image: %s on %s: the loop device refused it: %d", path, part,
             index);
        return -1;
    }
    dev = loop_mount_hold(index); /* for good: the root is never unmounted */
    ext = dev ? ext_root_at(dev, 0, dev->sector_count) : 0;
    if (!ext) {
        klog(KLOG_ERR, "root", "image: %s on %s has no ext file system", path, part);
        return -1;
    }
    type = ext_root_type(ext, path);
    if (!type) {
        return -1;
    }
    k_strncpy(node, "/dev/loop0", sizeof(node));
    node[9] = (char)('0' + index); /* LOOP_DEVICES is below ten */
    rc = vfs_root_over_image(type, dev, node, ROOT_IMAGE_PLACE, &host);
    if (rc != 0) {
        klog(KLOG_ERR, "root", "image: %s on %s did not mount: %d", path, part, rc);
        return -1;
    }
    image_host = host->seq;
    k_strncpy(shown, ROOT_IMAGE_PLACE, sizeof(shown));
    k_strncpy(shown + k_strlen(shown), path, sizeof(shown) - k_strlen(shown));
    shown[sizeof(shown) - 1] = '\0';
    loop_rename(index, shown);
    set_fore_color(light_green);
    klog(KLOG_INFO, "root", "image: %s on %s, %s through %s%s; %s is %s", path, part, ext, node,
         (vfs_root_mount()->flags & VFS_MS_RDONLY) ? ", read-only" : "", ROOT_IMAGE_PLACE, part);
    set_fore_color(light_grey);
    return 0;
}

/* How long a boot whose root image did not come up shows the reason before
 * it restarts, and the step of that wait, Linux's PANIC_TIMER_STEP
 * (kernel/panic.c), in milliseconds. */
#define FALL_BACK_WAIT_MS 10000u
#define FALL_BACK_STEP_MS 100u

/**
 * Restart a boot whose root image did not come up, so that the boot loader
 * takes its saved default, the installed root: the one boot `bootctl
 * rootimage` armed was spent on this one. The ten seconds leave the reason
 * on the screen. With `rach2.rescue` the boot goes on to the debug shell
 * instead. Returns only when the image came up or the shell was asked for.
 *
 * The wait keeps the processor with interrupts on and the lockup detectors
 * started, and a host short of processors makes it several times longer,
 * so it is made in steps of FALL_BACK_STEP_MS that each touch the
 * detectors, as Linux's wait before a panic's restart is (kernel/panic.c,
 * `vpanic`).
 */
static void fall_back_from_image(void)
{
    unsigned int waited;

    if (!root_image_failed || kcmdline_has("rach2.rescue") || kcmdline_has("init=rescue")) {
        return;
    }
    klog_quiet_end("the root image did not come up");
    set_fore_color(light_red);
    klog(KLOG_WARN, "boot",
         "refused: the root image did not come up; restarting into the "
         "saved default in 10 seconds");
    set_fore_color(light_grey);
    for (waited = 0; waited < FALL_BACK_WAIT_MS; waited += FALL_BACK_STEP_MS) {
        touch_nmi_watchdog();
        k_udelay(FALL_BACK_STEP_MS * 1000u);
    }
    kernel_shutdown(POWER_RESTART);
}

/**
 * Measure what the machine says about time, on the hardware it runs on, and
 * log it, at every boot and at the debug shell's `test`.
 *
 * Three things a program cannot check for itself and a host test cannot check
 * at all: that the tick arrives at all, that a delay of a given length takes
 * that long, and that the clock and the tick agree. The last has failed on
 * real hardware, where an interrupt handler took a latch of the 8254 between
 * two samples and 2000 us read as 1361 us (dev-log/43-machine/notes.md).
 *
 * The numbers are printed rather than a verdict. A machine whose delays run a
 * third short boots and logs in perfectly well, and the fault appears months
 * later as a device that fails now and then; a line with the measurements in
 * it is something a person can read and question. Paging, system calls,
 * context switching, isolation, the heap, the file system and the loader are
 * not checked here: the first program that starts exercises them, and the
 * host tests and the probe suites cover them.
 *
 * The record's level is the clock's period accounting, checked on fixed
 * readings by `timer_clock_check`: a sweep counted as a period, or a period
 * counted twice, fails it on every machine and a stopped machine cannot.
 * The delay, the wait and the walk are measured against time the host owns:
 * a hypervisor that stops the machine and then delivers the ticks it missed
 * reads a 200 ms delay as twice that, or puts the missed ticks inside a walk
 * and not its clock readings, and a suite that judged them would be judging
 * the host's load. They are printed as warnings for a person to read. The
 * reference that keeps the clock is logged last, after the time-stamp
 * counter is measured on a machine that needs it (`timer_calibrate`).
 */
static void check_timing(void)
{
    uint32_t measured_ms = 0;
    uint32_t measured_us = 0;
    uint32_t tick_us = 0;
    uint32_t walk_clock = 0, walk_tick = 0;
    const char *why = "", *reference;
    int delay_ok, walk_ok, clock_ok, tick_ok;

    tick_ok = test_timer(&tick_us);
    delay_ok = test_udelay(&measured_ms);
    walk_ok = test_clock(&measured_us, &why, &walk_clock, &walk_tick);
    clock_ok = timer_clock_check();
    (void)timer_calibrate();
    reference = timer_reference();

    klog(clock_ok ? KLOG_INFO : KLOG_ERR, "timing",
         "tick %d Hz, 200 ms delay measured %d ms, 2000 us wait measured %d us",
         (int)platform_timer_hz(), (int)measured_ms, (int)measured_us);
    if (!tick_ok) {
        klog(KLOG_WARN, "timing", "the tick did not arrive in %d us", (int)tick_us);
    }
    if (!delay_ok) {
        klog(KLOG_WARN, "timing", "the 200 ms delay was not 150 to 350 ms by the tick");
    }
    if (!walk_ok) {
        klog(KLOG_WARN, "timing", "%s; last walk %d us by the clock, %d by the tick", why,
             (int)walk_clock, (int)walk_tick);
    }
    if (!clock_ok) {
        klog(KLOG_ERR, "timing", "the clock's arithmetic failed its check on fixed readings");
    }
    if (reference) {
        klog(KLOG_INFO, "clock", "reference: the %s; a tick the timer misses or delays is counted",
             reference);
    } else {
        klog(KLOG_INFO, "clock", "reference: none; a tick the timer misses is lost");
    }
}

/**
 * Sweep the word-at-a-time copies, the fill and the move both ways, on this
 * processor, when `rach2.strings` is on the boot line.
 *
 * `k_memcpy` and `k_memset` move whole words with the architecture's string
 * instructions (`arch_copy_words` and `arch_fill_words`, `rep movs` and `rep
 * stos` on an x86) and the last bytes with a loop, and `k_memmove` copies
 * forward through `k_memcpy`, or backward through `arch_copy_words_down`
 * (sys/lib/kstring.c). The host test beside them
 * (tests/host/kstring_hosttest.c) builds the byte loops alone, so it never
 * runs the instructions the machine runs. Every boot uses these routines
 * constantly, which finds a broken one at once and says nothing about the
 * length or the alignment that breaks a rarely taken tail.
 *
 * So the sweep is here, where the instructions are, and runs only when asked
 * for, since it takes about a second: 68 lengths at four source alignments
 * and four destination alignments, each copied, filled and moved in both
 * directions, with the bytes on each side of the range required to be
 * untouched. The fill is tried with two bytes, one with the top bit set and
 * one without: a fill that sign-extended its byte, or took the tail from the
 * wrong end of the word, shows in one and not the other. The moves are
 * between ranges whose starts are `sa + 1` apart, and the upward move checks
 * both sides of the range it wrote, since a backward copy that went one byte
 * too far changes the byte before it and the next round would put the
 * pattern back over it.
 */
static void check_strings(void)
{
    static unsigned char pat[80], got[80];
    static const unsigned char fills[2] = {0xa5, 0x58};
    const char *what;
    size_t i;
    int len, sa, da, f, src, dst;

    for (i = 0; i < sizeof(pat); i++) {
        pat[i] = (unsigned char)(0x21 + (i * 7) % 90);
    }
    for (len = 0; len <= 67; len++) {
        for (sa = 0; sa < 4; sa++) {
            for (da = 1; da < 5; da++) {
                what = "copy";
                src = sa;
                dst = da;
                k_memset(got, 0x5a, sizeof(got));
                k_memcpy(got + da, pat + sa, (size_t)len);
                for (i = 0; i < (size_t)len; i++) {
                    if (got[da + i] != pat[sa + i]) {
                        goto broken;
                    }
                }
                if (got[da - 1] != 0x5a || got[da + len] != 0x5a) {
                    goto broken;
                }
                what = "fill";
                src = 0;
                dst = da;
                for (f = 0; f < 2; f++) {
                    k_memset(got, 0x5a, sizeof(got));
                    k_memset(got + da, (char)fills[f], (size_t)len);
                    for (i = 0; i < (size_t)len; i++) {
                        if (got[da + i] != fills[f]) {
                            goto broken;
                        }
                    }
                    if (got[da - 1] != 0x5a || got[da + len] != 0x5a) {
                        goto broken;
                    }
                }
                what = "move down";
                src = da + sa + 1;
                dst = da;
                k_memcpy(got, pat, sizeof(got));
                k_memmove(got + da, got + da + sa + 1, (size_t)len);
                for (i = 0; i < (size_t)len; i++) {
                    if (got[da + i] != pat[da + sa + 1 + i]) {
                        goto broken;
                    }
                }
                if (got[da - 1] != pat[da - 1] || got[da + len] != pat[da + len]) {
                    goto broken;
                }
                what = "move up";
                src = da;
                dst = da + sa + 1;
                k_memcpy(got, pat, sizeof(got));
                k_memmove(got + da + sa + 1, got + da, (size_t)len);
                for (i = 0; i < (size_t)len; i++) {
                    if (got[da + sa + 1 + i] != pat[da + i]) {
                        goto broken;
                    }
                }
                if (got[da + sa] != pat[da + sa] ||
                    got[da + sa + 1 + len] != pat[da + sa + 1 + len]) {
                    goto broken;
                }
            }
        }
    }
    if (k_strlen("hello") != 5 || k_strlen("") != 0) {
        klog(KLOG_ERR, "strings", "k_strlen is wrong about a string it was given");
        return;
    }
    klog(KLOG_INFO, "strings", "swept 68 lengths at 4 source and 4 destination offsets: ok");
    return;

broken:
    klog(KLOG_ERR, "strings", "%s wrong at length %d, source offset %d, destination offset %d",
         what, len, src, dst);
}

#ifdef RACH2_RECOVERY
/** Whether `sector` begins with the signature of a GPT header. */
static int holds_gpt_header(const uint8_t *sector)
{
    static const char gpt_signature[] = "EFI PART";
    uint32_t i;

    for (i = 0; i < 8; ++i) {
        if (sector[i] != (uint8_t)gpt_signature[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * The number, 1 to 4, of the primary MBR entry whose extent holds `lba`,
 * or 0 when none does or `mbr` has no partition table's signature.
 *
 * An extended partition's entry covers its logical partitions, so an entry
 * is enough to say the sector is in use.
 */
static int mbr_entry_covering(const uint8_t *mbr, uint64_t lba)
{
    uint32_t i;

    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        return 0;
    }
    for (i = 0; i < 4; ++i) {
        const uint8_t *e = mbr + 446 + i * 16;
        uint32_t start =
            (uint32_t)e[8] | (uint32_t)e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
        uint32_t count =
            (uint32_t)e[12] | (uint32_t)e[13] << 8 | (uint32_t)e[14] << 16 | (uint32_t)e[15] << 24;

        if (e[4] != 0 && count != 0 && lba >= start && lba - start < count) {
            return (int)i + 1;
        }
    }
    return 0;
}

/**
 * Prove the whole-disk write path, for the recovery kernel's `disk write`:
 * WRITE, FLUSH and READ of the last sector of disk 0, compared. Does nothing
 * while KRFFS is mounted from the disk.
 *
 * The last sector is written only when nothing holds it: past the boot gap,
 * it disturbs neither a file system nor a future bootloader. A GPT disk keeps
 * its backup header there, and overwriting it leaves a disk only a repair
 * tool can open. LBA 1 says which kind this is, and where it does not, the
 * last sector is read as well: a disk whose primary header is gone keeps its
 * table in the backup alone, and the write would destroy the one copy left.
 * On an MBR disk a partition may reach the last sector, as a root grown into
 * the whole disk does, and a sector one of the four entries holds is not
 * written.
 */
static void disk_write_roundtrip(void)
{
    static uint8_t disk_sector[BLOCK_SECTOR_SIZE];
    static uint8_t disk_scratch[BLOCK_SECTOR_SIZE];
    uint64_t lba;
    uint32_t i;
    int is_gpt;
    int ok = 1;

    if (_krffs_on_disk) {
        console_printf("disk: re-probe refused while KRFFS is mounted from disk\n");
        return;
    }
    if (block_ready() != 0 || !block0) {
        console_printf("disk: no boot disk\n");
        return;
    }
    lba = block0->sector_count - 1;
    if (block0->read(block0, 1, 1, disk_sector) != 0) {
        console_printf("disk: LBA 1 unreadable; the last sector is not written\n");
        return;
    }
    is_gpt = holds_gpt_header(disk_sector);
    if (!is_gpt) {
        if (block0->read(block0, lba, 1, disk_sector) != 0) {
            console_printf("disk: the last sector is unreadable; it is not written\n");
            return;
        }
        is_gpt = holds_gpt_header(disk_sector);
    }
    if (is_gpt) {
        console_printf("disk: GPT disk; the last sector is its backup header, not "
                       "a scratch sector\n");
        return;
    }
    if (block0->read(block0, 0, 1, disk_sector) != 0) {
        console_printf("disk: LBA 0 unreadable; the last sector is not written\n");
        return;
    }
    i = (uint32_t)mbr_entry_covering(disk_sector, lba);
    if (i != 0) {
        console_printf("disk: the last sector belongs to partition %d, not a scratch sector\n",
                       (int)i);
        return;
    }

    for (i = 0; i < BLOCK_SECTOR_SIZE; ++i) {
        disk_scratch[i] = (uint8_t)(i ^ 0x5A);
    }
    if (block0->write(block0, lba, 1, disk_scratch) != 0) {
        console_printf("disk: write of the last sector failed\n");
        return;
    }
    if (block0->read(block0, lba, 1, disk_sector) != 0) {
        console_printf("disk: read-back of the last sector failed\n");
        return;
    }
    for (i = 0; i < BLOCK_SECTOR_SIZE; ++i) {
        if (disk_sector[i] != disk_scratch[i]) {
            ok = 0;
            break;
        }
    }
    console_printf("disk: last-sector round-trip %s\n", ok ? "OK" : "MISMATCH");
}
#endif

/**
 * Copy the first word of `args`, up to its first space or its end, into
 * `word`, a buffer of CMD_BUFFER_SIZE bytes, which holds any word of a
 * command line. Returns what follows that space, or NULL when no space
 * follows the word.
 */
static const char *shell_split_word(const char *args, char *word)
{
    size_t i;

    for (i = 0; args[i] != '\0' && args[i] != ' '; i++) {
        word[i] = args[i];
    }
    word[i] = '\0';
    return args[i] == ' ' ? args + i + 1 : NULL;
}

/**
 * The `netping` and `netbad` commands: ping `ip`, an IPv4 address in host
 * order, and print the round trip or the timeout, in green when a reply
 * came and `want_reply` asks for one or none came and it does not, and in
 * red otherwise.
 */
static void shell_ping(uint32_t ip, bool want_reply)
{
    int rtt = icmp_ping(ip);

    set_fore_color((rtt >= 0) == want_reply ? light_green : light_red);
    console_printf("ping %d.%d.%d.%d: ", (int)((ip >> 24) & 0xFF), (int)((ip >> 16) & 0xFF),
                   (int)((ip >> 8) & 0xFF), (int)(ip & 0xFF));
    if (rtt >= 0) {
        console_printf("%s in %d ticks (%d ms)\n", want_reply ? "reply" : "unexpected reply", rtt,
                       rtt * (1000 / TICK_HZ));
    } else {
        console_puts(want_reply ? "timeout" : "timeout (expected)");
    }
    set_fore_color(light_grey);
}

/**
 * The `netping` command: ping the gateway of the first interface's default
 * route, the one the boot line or DHCP gives it or one a program adds with
 * SIOCADDRT or RTM_NEWROUTE (`netdev_default_gateway`), or say there is none.
 */
static void shell_ping_gateway(void)
{
    struct netdev *nd;
    uint32_t flags, gw = 0;

    flags = net_lock();
    nd = netdev_first();
    if (nd) {
        gw = netdev_default_gateway(nd);
    }
    net_unlock(flags);
    if (gw == 0) {
        set_fore_color(light_red);
        console_puts("netping: no default route");
        set_fore_color(light_grey);
        return;
    }
    shell_ping(gw, true);
}

/**
 * The `mmio` command: map BAR 0 of the first display function whole, as one
 * window of the MMIO region (`pci_bar_map`), write and read back its first
 * and last words, print the window, the size of the pages at its ends and
 * the region's use, and free it. It shows the largest framebuffer the
 * region can map on this architecture, and that its windows are freed.
 */
static void show_mmio_display(void)
{
    pci_device_t dev;
    struct pci_window w;
    size_t used, largest;
    volatile uint32_t *first, *last;
    uint64_t base;

    if (!pci_find_device(0x03, 0x00, &dev)) {
        console_puts("mmio: no display function");
        return;
    }
    base = pci_bar_address64(&dev, 0);
    w.bar_size = pci_bar_size64(&dev, 0);
    mmio_usage(&used, &largest);
    console_printf("mmio: %x:%x.%d bar 0 at 0x", dev.bus, dev.device, dev.function);
    if (base >> 32) {
        console_printf("%x%08x", (uint32_t)(base >> 32), (uint32_t)base);
    } else {
        console_printf("%x", (uint32_t)base);
    }
    console_printf(", %u KiB; region %u KiB used, %u KiB free in one run\n",
                   (unsigned)(w.bar_size >> 10), (unsigned)(used >> 10), (unsigned)(largest >> 10));
    if (w.bar_size == 0 || w.bar_size > (uint64_t)largest ||
        pci_bar_map(&dev, 0, 0, (size_t)w.bar_size, arch_pte_wc(), &w) == 0) {
        console_puts("mmio: result: fail: the bar does not map");
        return;
    }
    first = (volatile uint32_t *)w.va;
    last = (volatile uint32_t *)(w.va + w.size - 4);
    *first = 0x5A5A1234u;
    *last = 0xA5A54321u;
    mmio_usage(&used, &largest);
    console_printf("mmio: window at the region's 0x%x, %u KiB, pages of %u and %u bytes, "
                   "read 0x%x 0x%x; region %u KiB used\n",
                   (uint32_t)(w.va - KVA_MMIO), (unsigned)(w.size >> 10),
                   (unsigned)mmio_page_size(w.va), (unsigned)mmio_page_size(w.va + w.size - 1),
                   *first, *last, (unsigned)(used >> 10));
    pci_bar_unmap(&w);
    mmio_usage(&used, &largest);
    console_printf("mmio: unmapped; region %u KiB used, %u KiB free in one run\n",
                   (unsigned)(used >> 10), (unsigned)(largest >> 10));
}

/** Say that the shell command on `name` failed with the negative errno `rc`,
 * as `what` could not be done. */
static void shell_failed(const char *what, const char *name, int rc)
{
    console_printf("Failed to %s: %s: error %d\n", what, name, -rc);
}

/** Whether the attributes `st` are a directory's. */
static int shell_is_dir(const struct vfs_stat *st)
{
    return (st->mode & 0170000u) == 0040000u;
}

/** Open the file `path` for reading, for the shell's commands, its node held
 * in `*file` with its attributes in `*st`, for `shell_file_close`: 1, or 0 with
 * the reason printed. */
static int shell_file_open(const char *path, struct vfs_ref *file, void **handle,
                           struct vfs_stat *st)
{
    int rc;

    if (!vfs_root_mounted()) {
        console_puts("No file system mounted.");
        return 0;
    }
    if (vfs_resolve(0, path, 0, file, 0, 0) != 0) {
        console_printf("File not found: %s\n", path);
        return 0;
    }
    rc = vfs_getattr(file->mnt, file->node, st);
    if (rc == 0) {
        rc = vfs_open_node(file->mnt, file->node, 0, handle);
    }
    if (rc != 0) {
        shell_failed("open", path, rc);
        vfs_ref_release(file);
        return 0;
    }
    return 1;
}

/** Give back what `shell_file_open` opened. */
static void shell_file_close(struct vfs_ref *file, void *handle)
{
    vfs_release(file->mnt, handle);
    vfs_ref_release(file);
}

/** The `ls` command: the names in the directory `path`, each with its size. */
static void shell_ls(const char *path)
{
    struct vfs_ref dir, file;
    struct vfs_dirent ent;
    struct vfs_stat st;
    void *handle;
    uint32_t cursor = 0, count = 0;
    int rc;

    if (!shell_file_open(path, &dir, &handle, &st)) {
        return;
    }
    if (!shell_is_dir(&st)) {
        shell_failed("list", path, -ENOTDIR);
        shell_file_close(&dir, handle);
        return;
    }
    console_printf("Files in %s:\n", path);
    while ((rc = vfs_readdir(dir.mnt, handle, &cursor, &ent)) > 0) {
        if (vfs_resolve(&dir, ent.name, VFS_WALK_NOFOLLOW, &file, 0, 0) != 0) {
            continue;
        }
        if (vfs_getattr(file.mnt, file.node, &st) == 0) {
            console_printf("  %s  (%d bytes)\n", ent.name, (uint32_t)st.size);
            count++;
        }
        vfs_ref_release(&file);
    }
    if (rc < 0) {
        shell_failed("list", path, rc);
    } else if (count == 0) {
        console_puts("  (no files)");
    }
    shell_file_close(&dir, handle);
}

/** The `cat` command: the bytes of the file `path`, ended by a newline when
 * the file does not. */
static void shell_cat(const char *path)
{
    struct vfs_ref file;
    struct vfs_stat st;
    void *handle;
    char buffer[512];
    int32_t got;
    uint32_t offset = 0;
    char last = '\n';

    if (path[0] == '\0') {
        console_puts("Usage: cat <filename>");
        return;
    }
    if (!shell_file_open(path, &file, &handle, &st)) {
        return;
    }
    if (shell_is_dir(&st)) {
        shell_failed("read", path, -EISDIR);
        shell_file_close(&file, handle);
        return;
    }
    console_printf("--- %s (%d bytes) ---\n", path, (uint32_t)st.size);
    while ((got = vfs_read(file.mnt, handle, buffer, sizeof(buffer) - 1, offset)) > 0) {
        buffer[got] = '\0';
        last = buffer[got - 1];
        console_printf("%s", buffer);
        offset += (uint32_t)got;
    }
    if (last != '\n') {
        console_puts("");
    }
    console_puts(got < 0 ? "--- read error ---" : "--- EOF ---");
    shell_file_close(&file, handle);
}

/** Print the entry point and the PT_LOAD segments of the ELF image `image`. */
static void shell_elf_print(const char *image)
{
    const Elf_Phdr *phdrs = elf_program_headers(image);
    uint16_t phdr_count = elf_program_header_count(image);
    uint16_t i;

    console_printf("ELF Header:\n");
    console_printf("  Entry point:       0x%lX\n", (unsigned long)elf_entry_point(image));
    console_printf("  Program headers:   %d\n", phdr_count);
    for (i = 0; i < phdr_count; i++) {
        if (phdrs[i].p_type != PT_LOAD) {
            continue;
        }
        console_printf("  LOAD segment:\n");
        console_printf("    Virtual addr:  0x%lX\n", (unsigned long)phdrs[i].p_vaddr);
        console_printf("    File size:     %ld bytes\n", (long)phdrs[i].p_filesz);
        console_printf("    Memory size:   %ld bytes\n", (long)phdrs[i].p_memsz);
        console_printf("    Flags:         %s%s%s\n", (phdrs[i].p_flags & PF_R) ? "R" : "-",
                       (phdrs[i].p_flags & PF_W) ? "W" : "-",
                       (phdrs[i].p_flags & PF_X) ? "X" : "-");
    }
}

/** The `elf` command: the header and the segments of the program `path`, of
 * 8 KiB at most. */
static void shell_elf(const char *path)
{
    /* Static, off the 16 KiB stack: one command runs at a time. */
    static char buffer[8192];
    struct vfs_ref file;
    struct vfs_stat st;
    void *handle;
    int32_t got;

    if (path[0] == '\0') {
        console_puts("Usage: elf <filename>");
        return;
    }
    if (!shell_file_open(path, &file, &handle, &st)) {
        return;
    }
    if (st.size > sizeof(buffer)) {
        console_printf("File too large: %d bytes\n", (uint32_t)st.size);
    } else {
        got = vfs_read(file.mnt, handle, buffer, (uint32_t)st.size, 0);
        if (got != (int32_t)st.size) {
            console_printf("Read error: %d/%d bytes\n", got, (uint32_t)st.size);
        } else if (!elf_check(buffer, (uint32_t)st.size)) {
            console_printf("Not a valid ELF executable\n");
        } else {
            shell_elf_print(buffer);
        }
    }
    shell_file_close(&file, handle);
}

/** Walk to the directory of the last name of `path`, for a command that
 * changes that name, into `*dir`, held, with the name in `leaf`: 0, or a
 * negative errno. */
static int shell_parent(const char *path, struct vfs_ref *dir, char leaf[VFS_NAME_MAX + 1])
{
    return vfs_resolve(0, path, VFS_WALK_PARENT, dir, leaf, VFS_NAME_MAX + 1);
}

/** Make the regular file `path`, empty: 0 or a negative errno. */
static int shell_create(const char *path)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_ref dir, made;
    int rc = shell_parent(path, &dir, leaf);

    if (rc != 0) {
        return rc;
    }
    made.mnt = dir.mnt;
    vfs_node_lock(&dir);
    rc = vfs_create(dir.mnt, dir.node, leaf, 0644u, &made.node);
    vfs_node_unlock(&dir);
    if (rc == 0) {
        vfs_ref_put(&made);
    }
    vfs_ref_release(&dir);
    return rc;
}

/** The `touch` command; a file that exists stays as it is. */
static void shell_touch(const char *path)
{
    int rc;

    if (path[0] == '\0') {
        console_puts("Usage: touch <filename>");
        return;
    }
    rc = shell_create(path);
    if (rc != 0 && rc != -EEXIST) {
        shell_failed("create file", path, rc);
        return;
    }
    console_printf("Created file: %s\n", path);
}

/** The `rm` command. A program that has the file open keeps it, without a
 * name. */
static void shell_rm(const char *path)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_ref dir, child;
    int rc;

    if (path[0] == '\0') {
        console_puts("Usage: rm <filename>");
        return;
    }
    rc = shell_parent(path, &dir, leaf);
    if (rc == 0) {
        vfs_node_lock(&dir);
        rc = vfs_child_lock(&dir, leaf, &child);
        if (rc == 0) {
            rc = vfs_unlink_name(dir.mnt, dir.node, leaf, 0, &child);
            vfs_child_unlock(&child);
        }
        vfs_node_unlock(&dir);
        vfs_ref_release(&dir);
    }
    if (rc != 0) {
        shell_failed("delete file", path, rc);
        return;
    }
    console_printf("Deleted file: %s\n", path);
}

/** Rename `from` to `to`: 0 or a negative errno. */
static int shell_rename(const char *from, const char *to)
{
    char old_leaf[VFS_NAME_MAX + 1], new_leaf[VFS_NAME_MAX + 1];
    struct vfs_ref old_dir, new_dir;
    struct vfs_rename_hold hold;
    int rc = shell_parent(from, &old_dir, old_leaf);

    if (rc != 0) {
        return rc;
    }
    rc = shell_parent(to, &new_dir, new_leaf);
    if (rc == 0) {
        rc = new_dir.mnt != old_dir.mnt
                 ? -EXDEV
                 : vfs_rename_lock(&old_dir, old_leaf, &new_dir, new_leaf, &hold);
        if (rc == 0) {
            rc = vfs_rename(&old_dir, old_leaf, &new_dir, new_leaf, &hold);
            vfs_rename_unlock(&hold);
        }
        vfs_ref_release(&new_dir);
    }
    vfs_ref_release(&old_dir);
    return rc;
}

/** The `mv` command, of the two names in `args`. */
static void shell_mv(const char *args)
{
    char from[CMD_BUFFER_SIZE];
    const char *to = shell_split_word(args, from);
    int rc;

    if (from[0] == '\0' || !to || to[0] == '\0') {
        console_puts("Usage: mv <oldname> <newname>");
        return;
    }
    rc = shell_rename(from, to);
    if (rc != 0) {
        shell_failed("rename file", from, rc);
        return;
    }
    console_printf("Renamed '%s' to '%s'\n", from, to);
}

/** Make `data`, of `len` bytes, the contents of the file at `file`: the bytes
 * written, or a negative errno, -EBUSY for a file that backs a loop device. */
static int32_t shell_replace(const struct vfs_ref *file, const char *data, uint32_t len)
{
    struct vfs_stat st;
    void *handle = NULL;
    int32_t rc = vfs_getattr(file->mnt, file->node, &st);

    if (rc == 0 && shell_is_dir(&st)) {
        rc = -EISDIR;
    }
    if (rc == 0) {
        rc = vfs_open_node(file->mnt, file->node, 1, &handle);
    }
    if (rc != 0) {
        return rc;
    }
    vfs_write_lock(file);
    vfs_node_lock(file);
    if (loop_backs(file->mnt, file->node)) {
        rc = -EBUSY;
    } else {
        rc = vfs_truncate(file->mnt, handle, 0, 1);
    }
    if (rc == 0) {
        rc = vfs_write(file->mnt, handle, data, len, 0);
    }
    vfs_node_unlock(file);
    vfs_write_unlock(file);
    vfs_release(file->mnt, handle);
    return rc;
}

/** The `write` command, of the file and the text in `args`. */
static void shell_write(const char *args)
{
    char path[CMD_BUFFER_SIZE];
    const char *data = shell_split_word(args, path);
    struct vfs_ref file;
    int32_t rc;

    if (path[0] == '\0' || !data) {
        console_puts("Usage: write <filename> <data>");
        return;
    }
    rc = vfs_resolve(0, path, 0, &file, 0, 0);
    if (rc == -ENOENT) {
        rc = shell_create(path);
        rc = rc == 0 ? vfs_resolve(0, path, 0, &file, 0, 0) : rc;
    }
    if (rc == 0) {
        rc = shell_replace(&file, data, (uint32_t)k_strlen(data));
        vfs_ref_release(&file);
    }
    if (rc < 0) {
        shell_failed("write to", path, rc);
        return;
    }
    console_printf("Wrote %d bytes to %s\n", rc, path);
}

/**
 * Begin a stretch of the debug shell that runs as a system call does: with the
 * scheduler on, which the shell runs without, and marked as in a call, so that
 * the tick does not switch away from it (`sched_preempt`). The program the
 * shell ran last may have ended while a kernel thread, the flusher above all,
 * was in the middle of a disk write; the thread holds the blocks it writes
 * until it runs again, and what the shell does may wait for them.
 */
static void shell_call_begin(void)
{
    current_proc->in_syscall = 1;
    sched_enable();
}

/** End the stretch that `shell_call_begin` began. */
static void shell_call_end(void)
{
    sched_disable();
    current_proc->in_syscall = 0;
}

/** Stop the machine from the debug shell as reboot(2) stops it. */
static void shell_shutdown(int how)
{
    shell_call_begin();
    kernel_shutdown(how);
}

/**
 * Run one line `cmd` of the debug shell: the commands `help` lists, the
 * audio commands `audio_debug_handle_command` takes, and `poweroff` and
 * `reboot`, which `help` does not list. An empty line does nothing.
 *
 * The file commands go through the VFS under the locks of a system call, since
 * a program that is asleep may hold a file while the shell runs, and those that
 * change a volume run as one (`shell_call_begin`). `write` replaces the file's
 * contents. `mv` and `write` end their first argument at
 * the first space, and `exec` splits its line at spaces and tabs into at most
 * fifteen arguments.
 * `netbad` pings 10.0.2.99, an address on QEMU's user network that does not
 * answer, to show the timeout. `lockup` holds a lockup for the detectors
 * to report (`shell_lockup`).
 *
 * `ahci` probes the controller again. `ahci_init` clears `block0` and the
 * controller's state before its reset, so the boot partition, GRUB's core and
 * the whole-disk nodes, which point at the old `block0`, are withdrawn first
 * and published again from whatever answers, on success and on failure
 * alike, so that no published device is left on a driver with no port.
 * `disk` and `ahci` do nothing while KRFFS is mounted from the disk. `cat`
 * ends with a newline when the file does not.
 */
static void process_command(const char *cmd)
{
    if (str_equal(cmd, "help")) {
        console_puts("Available commands:");
        console_puts("  help                - Show this help message");
        console_puts("  info                - Display system information");
        console_puts("  modules             - List loaded multiboot modules");
        console_puts("  disk                - Probe the boot disk and dump sector 0");
#ifdef RACH2_RECOVERY
        console_puts("  disk write          - Round-trip the last sector (destructive)");
#endif
        console_puts("  ls [dir]            - List a directory, / without a name");
        console_puts("  cat <file>          - Display file contents");
        console_puts("  elf <file>          - Display ELF header info");
        console_puts("  exec <file>         - Execute ELF program");
        console_puts("  touch <file>        - Create an empty file");
        console_puts("  rm <file>           - Delete a file");
        console_puts("  mv <old> <new>      - Rename a file");
        console_puts("  write <file> <data> - Write data to file");
        console_puts("  test                - Run self-tests again");
        console_puts("  clear               - Clear the screen");
        console_puts("  switch              - Test context switching");
        console_puts("  preempt             - Test preemptive scheduling");
        console_puts("  isolate             - Test memory isolation");
        console_puts("  usermode            - Test ring 3 execution");
        console_puts("  audio ...           - Audio tests, routing, and HDA diagnostics");
        console_puts("  ahci                - Probe the AHCI/SATA HBA, dump registers, read LBA 0");
        console_puts("  mmio                - Map the display's BAR 0 whole, then free it");
        console_puts("  netping             - Ping the default route's gateway");
        console_puts("  netbad              - Ping an unreachable host (timeout demo)");
        console_puts("  fault               - Trigger page fault (panic)");
        console_puts("  badop               - Run an invalid opcode (panic)");
        console_puts("  lockup <k> <secs>   - Hold a soft, hard or hung lockup");
        console_puts("  halt                - Halt the CPU");
        console_puts("  poweroff            - Power the machine off");
        console_puts("  reboot              - Restart the machine");
    } else if (str_equal(cmd, "info")) {
        console_printf("Memory pointer:  0x%X\n", mem_reserved_ptr);
        console_printf("Timer ticks:     %u\n", (unsigned)kernel_ticks);
        console_printf("Kernel end:      0x%X\n", (uintptr_t)&_end);
        console_printf("Modules loaded:  %d\n", module_count);
    } else if (str_equal(cmd, "modules")) {
        uint32_t i;
        if (module_count == 0) {
            console_puts("No modules loaded.");
        } else {
            console_printf("Loaded modules: %d\n", module_count);
            for (i = 0; i < module_count; i++) {
                module_info_t *m = get_module(i);
                console_printf("  [%d] 0x%X - 0x%X (%d bytes)\n", i, m->start, m->end, m->size);
            }
        }
    } else if (str_equal(cmd, "disk")) {
        static uint8_t disk_sector[BLOCK_SECTOR_SIZE];

        if (_krffs_on_disk) {
            console_printf("disk: re-probe refused while KRFFS is mounted from disk\n");
        } else if (block_ready() != 0 || !block0) {
            console_printf("disk: no boot disk\n");
        } else {
            console_printf("disk: block0: %d sectors, %d MiB\n", (uint32_t)block0->sector_count,
                           (uint32_t)(block0->sector_count / 2048));

            if (block0->read(block0, 0, 1, disk_sector) != 0) {
                console_printf("disk: read of sector 0 failed\n");
            } else {
                uint32_t i;
                for (i = 0; i < BLOCK_SECTOR_SIZE; i += 16) {
                    uint32_t j;
                    console_printf("%X:", i);
                    for (j = 0; j < 16; ++j) {
                        uint8_t b = disk_sector[i + j];
                        console_putc(' ');
                        if (b < 0x10) {
                            console_putc('0');
                        }
                        console_printf("%X", b);
                    }
                    console_putc('\n');
                }
                console_printf("disk: MBR signature %X%X (expect 55AA)\n", disk_sector[510],
                               disk_sector[511]);
            }
        }
    } else if (str_equal(cmd, "disk write")) {
#ifdef RACH2_RECOVERY
        disk_write_roundtrip();
#else
        console_printf("disk: writing the whole disk needs a recovery kernel\n");
#endif
    } else if (str_equal(cmd, "ahci")) {
        if (_krffs_on_disk) {
            console_printf("ahci: re-probe refused while KRFFS is mounted from disk\n");
        } else {
            devfs_bootpart_withdraw();
            devfs_grubcore_withdraw();
            devfs_disk_withdraw();
            disc_table_ok = 0;
            if (ahci_init() != 0) {
                console_printf("ahci: no AHCI HBA on the PCI bus\n");
            } else {
                ahci_dump();
                ahci_selftest();
                block_scan_disks();
            }
            discover_boot_devices();
            if (kcmdline_has("rach2.diskdiag")) {
                diskinfo_probe(_krffs_on_disk);
            } else {
                diskinfo_publish();
            }
        }
    } else if (str_equal(cmd, "ls")) {
        shell_ls("/");
    } else if (str_starts_with(cmd, "ls ")) {
        shell_ls(cmd + 3);
    } else if (str_starts_with(cmd, "cat ")) {
        shell_cat(cmd + 4);
    } else if (str_starts_with(cmd, "elf ")) {
        shell_elf(cmd + 4);
    } else if (str_starts_with(cmd, "exec ")) {
        const char *args = cmd + 5;

        if (args[0] == '\0') {
            console_puts("Usage: exec <filename> [args...]");
        } else {
            static char exec_cmd_buf[256];
            static char *exec_argv[16];
            int exec_argc = 0;
            char *p;
            int in_arg = 0;

            k_strncpy(exec_cmd_buf, args, sizeof(exec_cmd_buf) - 1);
            exec_cmd_buf[sizeof(exec_cmd_buf) - 1] = '\0';

            for (p = exec_cmd_buf; *p && exec_argc < 15; p++) {
                if (*p == ' ' || *p == '\t') {
                    if (in_arg) {
                        *p = '\0';
                        in_arg = 0;
                    }
                } else {
                    if (!in_arg) {
                        exec_argv[exec_argc++] = p;
                        in_arg = 1;
                    }
                }
            }
            exec_argv[exec_argc] = (char *)0;

            if (exec_argc > 0) {
                exec_program(exec_argc, exec_argv);
            } else {
                console_puts("Usage: exec <filename> [args...]");
            }
        }
    } else if (str_starts_with(cmd, "touch ")) {
        shell_call_begin();
        shell_touch(cmd + 6);
        shell_call_end();
    } else if (str_starts_with(cmd, "rm ")) {
        shell_call_begin();
        shell_rm(cmd + 3);
        shell_call_end();
    } else if (str_starts_with(cmd, "mv ")) {
        shell_call_begin();
        shell_mv(cmd + 3);
        shell_call_end();
    } else if (str_starts_with(cmd, "write ")) {
        shell_call_begin();
        shell_write(cmd + 6);
        shell_call_end();
    } else if (str_equal(cmd, "test")) {
        check_timing();
    } else if (str_equal(cmd, "clear")) {
        k_cls();
    } else if (str_equal(cmd, "switch")) {
        test_switch();
    } else if (str_equal(cmd, "preempt")) {
        test_preempt();
    } else if (str_equal(cmd, "isolate")) {
        console_puts("Testing memory isolation between processes...");
        console_puts("Two processes will write different values to same virtual address.");
        if (test_isolation()) {
            set_fore_color(light_green);
            console_puts("Memory isolation test passed!");
        } else {
            set_fore_color(light_red);
            console_puts("Memory isolation test FAILED!");
        }
        set_fore_color(light_grey);
    } else if (audio_debug_handle_command(cmd)) {
    } else if (str_equal(cmd, "mmio")) {
        show_mmio_display();
    } else if (str_equal(cmd, "netping")) {
        shell_ping_gateway();
    } else if (str_equal(cmd, "netbad")) {
        shell_ping(0x0A000263UL, false); /* 10.0.2.99 */
    } else if (str_equal(cmd, "fault")) {
        volatile uint32_t *bad_ptr = (volatile uint32_t *)0xA0000000;
        console_puts("Triggering page fault at 0xA0000000...");
        *bad_ptr = 0xDEADBEEF;
    } else if (str_equal(cmd, "badop")) {
        arch_invalid_opcode();
    } else if (str_starts_with(cmd, "lockup ")) {
        shell_lockup(cmd + 7);
    } else if (str_equal(cmd, "halt")) {
        shell_shutdown(POWER_HALT);
    } else if (str_equal(cmd, "poweroff")) {
        shell_shutdown(POWER_OFF);
    } else if (str_equal(cmd, "reboot")) {
        shell_shutdown(POWER_RESTART);
    } else if (str_equal(cmd, "usermode")) {
        console_puts("Testing user mode (ring 3) transition...");
        console_puts("Expected: the payload's greeting, then this shell again.");
        test_usermode();
    } else if (cmd[0] != '\0') {
        console_printf("Unknown command: '%s'\n", cmd);
        console_puts("Type 'help' for available commands.");
    }
}

/**
 * Reset the kernel shell's command-line and stdin-wait state to a fresh prompt.
 *
 * Called on every transition back to the debug shell. An exec'd program never
 * returns through process_command (`enter_program` enters user mode), so the
 * post-process_command `cmd_pos = 0` never runs for it; without this reset the
 * next keystrokes append to the previous command's buffer and the shell re-runs
 * it. It also drops any stale stdin-wait state from a program that exited mid
 * read, and releases the console controlling terminal so the timer-IRQ drain
 * does not steal the input the debug shell polls itself. The release is one
 * update with interrupts off (`tty_set_session`), so the drain never sees an
 * owner changed in part; a program started later takes the terminal again
 * (`enter_program`).
 *
 * The exit paths (sys_exit, terminate_current_process) call this with
 * interrupts off, before they enable them and jump here, so a keyboard IRQ in
 * the jump window cannot observe stale state; shell_loop calls it again on
 * entry as the catch-all for boot and any path that did not. No thread runs
 * beside the shell, so one that ended the system with `tty_mutex` held never
 * gives it back: the release goes on without it.
 */
void shell_reset_input(void)
{
    int held = mutex_trylock(&tty_mutex);

    cmd_pos = 0;
    cmd_ready = false;
    stdin_waiting_proc = NULL;
    tty_set_session(&console_tty, 0, 0, 0);
    if (held) {
        mutex_unlock(&tty_mutex);
    }
}

/**
 * Run the kernel debug shell: read a command line and dispatch it, forever.
 *
 * Accepts input both from the keyboard, whose keys the input layer puts in
 * cmd_buffer (`shell_input_char`), and from the serial port, which it polls
 * here so piped commands work; serial CR is folded to newline. Waits for an
 * interrupt only when no command or serial input is ready, testing both with
 * interrupts off so that input arriving at the check wakes the wait. No
 * thread runs here, so the shell serves the USB stack (`usb_serve_idle`) and
 * looks after its sticks (`usbdisk_service`) itself, at each turn, which the
 * tick makes one a millisecond (`usb_idle_ticks`). Does not return.
 */
void shell_loop(void)
{
    uint32_t flags;

    shell_reset_input();

    kernel_shell_active = true;
    console_puts("Type 'help' for available commands.");
    console_puts("");
    console_printf("> ");

    while (1) {
        if (cmd_ready) {
            cmd_ready = false;
            process_command(cmd_buffer);
            cmd_pos = 0;
            console_printf("> ");
        }

        while (serial_data_available()) {
            int ch = serial_try_getc();
            if (ch < 0)
                break;

            /* Terminals send CR on Enter. */
            if (ch == '\r')
                ch = '\n';

            if (ch == '\n') {
                if (k_scrollback_is_active()) {
                    k_scrollback_end();
                }
                cmd_buffer[cmd_pos] = '\0';
                cmd_ready = true;
                console_putc('\n');
                break;
            } else if (ch == '\b' || ch == 0x7F) {
                if (k_scrollback_is_active()) {
                    k_scrollback_end();
                }
                if (cmd_pos > 0) {
                    --cmd_pos;
                    console_putc('\b');
                    console_putc(' ');
                    console_putc('\b');
                    console_putc(' ');
                    console_putc('\b');
                }
            } else if (ch >= 0x20 && ch < 0x7F) {
                if (k_scrollback_is_active()) {
                    k_scrollback_end();
                }
                if (cmd_pos < CMD_BUFFER_SIZE - 1) {
                    cmd_buffer[cmd_pos++] = (char)ch;
                    console_putc((char)ch);
                }
            }
        }

        usb_serve_idle();
        (void)usbdisk_service();
        flags = kirq_save();
        if (!cmd_ready && !serial_data_available()) {
            idle_wait_irq_off();
        }
        kirq_restore(flags);
    }
}

/**
 * Publish the disks' nodes after the root is mounted.
 *
 * With `rach2.diskdiag` this is the disk diagnostic: it probes a disk only if
 * the boot's mount did not, publishes /proc/disk and /dev/disk0, and issues
 * nothing but IDENTIFY and a sector read, so the read-only build runs it
 * unchanged. Without the flag no disk is probed, and the disks the boot
 * registered get their whole-disk nodes, mode 0400, whose writes the
 * everyday kernel's write handler fails, as Linux gives root a node for a
 * disk; /proc/disk is a synthfs name that always resolves and reports
 * whatever disks are registered. The recovery build needs no flag: the
 * whole-disk window is what that build is for.
 */
static void publish_disks(void)
{
    if (kcmdline_has("rach2.diskdiag") || recovery_publishes_disk()) {
        if (diskinfo_probe(_krffs_on_disk) == 0) {
            klog(KLOG_INFO, "diskdiag", "ready: /proc/disk and /dev/disk0");
        } else {
            klog(KLOG_WARN, "diskdiag", "absent: no disk answered");
        }
    } else {
        diskinfo_publish();
    }
}

/**
 * Whether the boot is a quiet one, whose screen shows the progress bar alone
 * until a desktop takes it (klog.c): a root image's, which a desktop's login
 * window follows, whose line asks for none of the log on the screen
 * (`rach2.loglevel=N`, printk's `ignore_loglevel`), the console with no
 * desktop (`rach2.desktop=console`, which the image's desktop units read as
 * this does, anywhere on the line), a rescue, a check of the file systems
 * (`rach2.fsck`) or the diagnostic report (`rach2.diag`). Each of those
 * shows the screen as before.
 */
static int boot_is_quiet(void)
{
    return kcmdline_count("rach2.rootimage") > 0 && !klog_screen_level_was_asked_for() &&
           !klog_ignore_loglevel() && !kcmdline_has("rach2.desktop=console") &&
           !kcmdline_has("rach2.rescue") && !kcmdline_has("init=rescue") &&
           !kcmdline_has("rach2.fsck") && !kcmdline_has("rach2.diag");
}

/**
 * Take the boot record's command line `cmdline` into the kernel's buffer
 * (`kcmdline_capture`), and log a line too long to keep whole: the bytes
 * kept, and the bytes the record has, "or more" when the record cut the
 * loader's line at its own limit too, after the screen's level from
 * `rach2.loglevel=` and printk's parameters (`printk_params_early`), and the
 * quiet boot's start (`boot_is_quiet`), which that record and those after it
 * follow. Then read `netpoll.carrier_timeout=` (`netconsole_read_params`), as
 * Linux's `parse_args` reads its parameters once the line is in place
 * (init/main.c:912-915).
 */
static void capture_cmdline(const char *cmdline)
{
    unsigned int given;
    int cut = kcmdline_capture(cmdline);
    char level[8];

    if (kcmdline_value("rach2.loglevel", level, sizeof(level)) && level[0] >= '0' &&
        level[0] <= '9' && level[1] == '\0') {
        klog_set_screen_level_from_cmdline(level[0] - '0');
    }
    printk_params_early();
    if (boot_is_quiet()) {
        klog_quiet_begin();
    }
    if (cut) {
        given = (unsigned int)k_strlen(cmdline);
        klog(KLOG_WARN, "boot", "command line cut: kept %u of %u%s bytes, at its last whole option",
             (unsigned int)k_strlen(kcmdline_get()), given,
             given + 1 >= BOOT_CMDLINE_MAX ? " or more" : "");
    }
    netconsole_read_params();
}

/** Start the sound card, unless `rach2.noaudio` says not to, and record
 * which, or that there is none. */
static void start_audio(void)
{
    if (kcmdline_has("rach2.noaudio")) {
        klog(KLOG_INFO, "audio", "skipped: rach2.noaudio");
    } else {
        klog(KLOG_DEBUG, "audio", "started");
        init_audio();
        hdmi_audio_init();
        if (audio) {
            klog(KLOG_INFO, "audio", "ready: %s", audio_get_boot_status());
        } else {
            klog(KLOG_WARN, "audio", "absent: no supported card");
        }
    }
}

/**
 * Start the network unless `rach2.nonet` is given: the wired card, the
 * network console's targets with `netconsole=` and its frames with
 * `rach2.netconsole`, /dev/net/tun, /dev/vhost-net and its thread, and the
 * cards' drivers in /sys, then the simulated radios and the ath9k card,
 * which needs the wireless registry, logging what each start found. Of
 * several `netconsole=`, the last is read, as Linux's `option_setup` keeps
 * the last one it is called with (drivers/net/netconsole.c).
 */
static void start_network(void)
{
    static char targets[BOOT_CMDLINE_MAX];
    int radios;

    if (kcmdline_has("rach2.nonet")) {
        klog(KLOG_INFO, "net", "skipped: rach2.nonet");
        return;
    }
    klog(KLOG_INFO, "net", "started");
    if (init_network()) {
        klog(KLOG_INFO, "net", "ready: %s", net_status());
        if (kcmdline_count("netconsole") > 0 &&
            kcmdline_value_nth("netconsole", kcmdline_count("netconsole") - 1, targets,
                               sizeof(targets))) {
            (void)netconsole_setup(targets, kcmdline_has("rach2.netconsole"));
        } else if (kcmdline_has("rach2.netconsole")) {
            netconsole_enable();
        }
        net_print_info();
    } else {
        klog(KLOG_WARN, "net", "absent: %s", net_error());
    }
    tap_start();
    vhost_net_start();
    netdev_sys_start();
    radios = wlan_init();
    if (radios > 0) {
        klog(KLOG_INFO, "wsim", "ready: %d radios", radios);
    }
    (void)ath9k_probe();
}

/* debugfs's counts of the kernel's entries and the profile of its time, each
 * zeroed by a write (proc/callstat.c). */
static const struct debugfs_text_ops calls_ops = {callstat_calls_show, callstat_calls_store};
static const struct debugfs_text_ops profile_ops = {callstat_profile_show, callstat_profile_store};
/* debugfs's cputime_test, the faults the CPU-time rows of the suites force
 * (io/timerfd.c). */
static const struct debugfs_text_ops cputime_test_ops = {ptimer_test_show, ptimer_test_store};
#ifdef RACH2_LOCKDEP
/* debugfs's lockdep/inject, which makes the checker's two reports on
 * demand (lib/lockdep.c). */
static const struct debugfs_text_ops lockdep_inject_ops = {lockdep_inject_show,
                                                           lockdep_inject_store};
#endif

/** Start the processors past the first (`smp_start`), give each its list of
 * free frames (`paging_lists_start`), register their devices
 * (`platform_cpus_started`), give virtio-net a queue pair for each
 * (`virtio_net_cpus_started`) and each mount a line of visits for each
 * (`vfs_cpus_started`), and start the lockup detectors on all of them
 * (`watchdog_init`), the grace-period thread (`rcu_init`), the flusher
 * (`writeback_init`) and khugepaged (`thp_init`), then register calls,
 * profile, cputime_test, the scheduler's files (`sched_debugfs_init`), the
 * lag device's block/lag (`block_lag_ctl_init`), vfs/walk_gate
 * (`walk_gate_init`) and, with the checker, lockdep/inject in debugfs; a
 * failure there is logged. The vDSO's clock comes next (`vclock_start`), and
 * the processors take interrupts and work once all of it is made
 * (`smp_let_go`). */
static void start_processors(void)
{
    smp_start();
    paging_lists_start();
    platform_cpus_started();
    pci_msi_rebalance();
    virtio_net_cpus_started();
    vfs_cpus_started();
    watchdog_init();
    rcu_init();
    writeback_init();
    thp_init();
    if (debugfs_create_text("calls", 0644u, &calls_ops, NULL) != 0 ||
        debugfs_create_text("profile", 0644u, &profile_ops, NULL) != 0) {
        klog(KLOG_WARN, "callstat", "debugfs: files not registered");
    }
    if (debugfs_create_text("cputime_test", 0600u, &cputime_test_ops, NULL) != 0) {
        klog(KLOG_WARN, "cputime", "debugfs: cputime_test not registered");
    }
    sched_debugfs_init();
    block_lag_ctl_init();
    drm_frame_trace_init();
    walk_gate_init();
#ifdef RACH2_LOCKDEP
    if (debugfs_create_text("lockdep/inject", 0600u, &lockdep_inject_ops, NULL) != 0) {
        klog(KLOG_WARN, "lockdep", "debugfs: inject not registered");
    }
#endif
    vclock_start();
    smp_let_go();
}

/** Publish the virtio devices and start the console and tablet drivers.
 * The console replays the log if the boot line names its port. */
static void start_virtio(void)
{
    virtio_pci_probe();
    (void)virtio_console_start();
    virtio_input_start();
}

/**
 * The order of the boot is the hardware's and the allocator's.
 *
 * Before anything is allocated, the modules are checked (`modlayout_check`) and
 * the bump allocator is moved past the highest end of those below the window,
 * since the modules need not be in address order, so that it does not carve
 * page tables over their bytes; a module above the window is reserved in the
 * frame map and mapped into the module region once paging is up. A module past
 * 4 GiB, before the kernel image or over another panics, with the reason in the
 * panic's own message: `k_panic` clears the screen, on a machine with no serial
 * port a line printed before it would be gone before a camera could read it,
 * and the panic's record goes to the port and netconsole. The command line is
 * taken next (`kcmdline_capture`), from the boot record's own copy of the
 * loader's string, before the first boot option is read; a line too long to
 * keep whole is logged as cut (`capture_cmdline`). `panic=` and `oops=panic`
 * are read at once (`k_panic_setup`), so that a panic from then on resets as
 * they ask; one before halts. `rach2.loglevel=N` sets how much of the log the
 * screen shows; the ring and the port keep every record, and a boot being
 * brought up wants all of them on the screen, since the screen is then the only
 * instrument there is.
 *
 * The firmware's memory map is logged a range to a line at the debug level,
 * since only a person debugging the allocator asks where each range is, and
 * the totals at the info level; a machine with less than
 * `FRAME_MIN_MANAGED_KIB` managed after the kernel's reservations panics. The
 * page cache's page tables are made in the kernel directory before the first
 * fork copies it, and a cache slot takes its frame when it is first filled.
 * RDSEED and RDRAND are trusted entropy, so getrandom and /dev/random work;
 * jitter is a best effort, and the cryptographic sources then fail. Process
 * 0, the idle process, is the boot's own context on the boot stack.
 *
 * The disk policy this kernel was built with is logged before any disk is
 * touched; tools/inspect/check_diskpolicy.sh reads the policy from the built
 * kernel through diskcmd.c's banner. The boot devices are published, and then
 * the root is mounted: with `rach2.root=ext2` an ext2 root from the boot
 * disk, with an identity in `rach2.root=` the partition it names, with
 * `rach2.fsdisk` or `rach2.root=disk` KRFFS from the disk through the page
 * cache, which needs no module, with `rach2.fswindow` the module through the
 * cache's window, and otherwise the module in place. The source and the
 * options /proc/mounts shows, which tell a window mount from a module mounted
 * in place, are recorded in the branch that chose the mount, since afterwards
 * only whether the root is on a disk is known. An ext2 root, or a root named
 * by identity that is not KRFFS, reports itself, mounted or not, and the
 * module is not mounted in its place, so a candidate root that does not come
 * up leaves nothing mounted and a trial boot falls back to the menu entry
 * that works.
 *
 * USB comes up after the root, since a root is on a disk the block layer
 * found and never on a stick, and `rach2.root=ext2` reads the partitions
 * before any USB device exists. The SATA and NVMe disks go over to their
 * interrupts after the root too: the boot's reads were polled, where no
 * process could sleep, and from here a transfer lets the processor run
 * another. The pipe and pty lists are started before a program can make
 * either; each pipe and pty is allocated from the heap when it is made. The
 * address is applied before the network card is started, so the boot line
 * reports what the machine will use and a refused address is on the screen
 * before anything depends on it. The timing is measured after the network
 * (`check_timing`), and the string routines swept with `rach2.strings`.
 * `rach2.diag` shows the diagnostic numbers once more, on a screen nothing
 * scrolls, before init takes the console. The other processors start last,
 * and take interrupts and work once what they use is made
 * (`start_processors`).
 *
 * A normal boot then halts when no root is mounted (`refuse_unmounted_root`),
 * and otherwise starts /sbin/init as PID 1 (`boot_init_process`), which does
 * not return while init runs; the end of init is a panic
 * (`panic_init_died`), so a normal machine does not reach the debug shell.
 * `boot_init_process` returns only when the root has no /sbin/init (the test
 * image), having halted on a lookup that failed for any other reason; that
 * boot, and a `rach2.rescue` boot, make the debug shell the supervisor. The
 * shell reads commands and runs programs with `exec` as transient inits,
 * whose end runs `shell_loop` again while the shell supervises, which is what
 * the test harness drives.
 */
void kernel_main(const struct boot_info *boot)
{
    uint32_t num_modules = boot->modules;

    if (num_modules > 0) {
        static struct modlayout_range ranges[MAX_MODULES];
        uint32_t m;
        uint32_t nranges = 0;
        uintptr_t modules_end = 0;
        uint32_t bad = 0;
        int verdict;

        for (m = 0; m < num_modules && m < MAX_MODULES; m++) {
            module_info_t *mod = get_module(m);

            if (!mod) {
                continue;
            }
            ranges[nranges].start = mod->start;
            ranges[nranges].end = mod->end;
            nranges++;
            if (mod->end <= HARD_MEMORY_LIMIT && mod->end > modules_end) {
                modules_end = mod->end;
            }
        }

        verdict = modlayout_check(ranges, nranges, (uint32_t)(uintptr_t)&_end, 0xFFFFFFFFu, &bad);
        if (verdict != MODLAYOUT_OK) {
            static char verdict_msg[128];

            modlayout_describe(verdict, bad, ranges[bad].start, ranges[bad].end, verdict_msg,
                               (uint32_t)sizeof(verdict_msg));
            k_panic(verdict_msg);
        }
        if (modules_end > mem_reserved_ptr) {
            mem_reserved_ptr = (modules_end + 0xFFF) & ~0xFFF;
        }
    }

    capture_cmdline(boot->cmdline);
    k_panic_setup();

    k_cls();
    k_font_init();

    klog(KLOG_DEBUG, "boot", "Initializing system components");

    platform_cpu_init((uintptr_t)stack + KERNEL_STACK_SIZE);
    if (arch_crc32c_has()) {
        crc32c_use(arch_crc32c);
    }

    fpu_init();
    block_request_init();
    fd_init();

    init_mm();
    klog(KLOG_DEBUG, "boot", "memory manager: ready");

    {
        static struct frame_map map;
        const void *mmap = boot->mmap;
        uint32_t mmap_len = boot->mmap_len;
        uint32_t m;
        uint64_t addr, len;
        uint32_t type;

        for (m = 0; frame_map_entry(mmap, mmap_len, m, &addr, &len, &type); m++) {
            char line[64];

            memory_map_line(line, sizeof(line), addr, len, type);
            klog(KLOG_DEBUG, "memory", "map: %s", line);
        }
        if (frame_map_build(&map, mmap, mmap_len, boot->mem_upper_kb, mmu_phys_reach()) != 0) {
            k_panic("memory: the firmware's map has more ranges than the kernel keeps");
        }
        frame_map_host_ranges(&map, mmap, mmap_len, boot->mem_upper_kb, host_memory_hold);
        if (map.from_mem_upper) {
            klog(KLOG_WARN, "memory", "no usable map; mem_upper taken as one range");
        }
        frame_map_reserve(&map, 0, (uintptr_t)&_end);
        for (m = 0; m < num_modules && m < MAX_MODULES; m++) {
            module_info_t *mod = get_module(m);

            if (mod) {
                frame_map_reserve(&map, mod->start, mod->end);
            }
        }
        platform_memory_reserve(&map);
        ramoops_reserve(&map, boot);
        start_paging(&map);
        klog(KLOG_INFO, "memory",
             "usable %lu KiB, unreachable %lu KiB, reserved %lu KiB, managed %lu KiB",
             (unsigned long)(map.usable_bytes / 1024),
             (unsigned long)(map.unreachable_bytes / 1024),
             (unsigned long)(map.reserved_bytes / 1024),
             (unsigned long)(frame_total_count() * (PAGE_SIZE / 1024)));
        if (frame_total_count() * (PAGE_SIZE / 1024) < FRAME_MIN_MANAGED_KIB) {
            klog(KLOG_ERR, "memory",
                 "refused: %lu KiB managed after the kernel's reservations, at least %d KiB needed",
                 (unsigned long)(frame_total_count() * (PAGE_SIZE / 1024)),
                 (int)FRAME_MIN_MANAGED_KIB);
            k_panic("memory: too little for this kernel");
        }
    }
    klog(KLOG_DEBUG, "boot", "paging: ready");
    ramoops_init();

    pci_init();
    init_pagecache();
    klog(KLOG_DEBUG, "boot", "page cache: ready");
    init_filecache();
    thp_boot();

    platform_firmware_init(boot);

    platform_report();

    hrtimer_setup();
    platform_timer_start(&timer_handler);
    klog(KLOG_DEBUG, "boot", "timer: ready");

    rtc_init();
    if (rtc_is_anchored()) {
        klog(KLOG_DEBUG, "clock", "ready");
    } else {
        klog(KLOG_WARN, "clock", "none: times run from the epoch");
    }

    krandom_seed();
    {
        int src = krandom_source();
        const char *desc = (src == KRANDOM_SRC_RDSEED)   ? "RDSEED, trusted"
                           : (src == KRANDOM_SRC_RDRAND) ? "RDRAND, trusted"
                                                         : "jitter, best-effort; "
                                                           "the crypto RNG fails closed";
        klog(src == KRANDOM_SRC_JITTER ? KLOG_WARN : KLOG_INFO, "entropy", "ready: %s", desc);
    }
    set_fore_color(light_grey);

    platform_board_init();

    platform_keyboard_init();
    tty_console_init();     /* console_tty: the screen and COM1, for fds 0, 1 and 2 */
    serial_enable_rx_irq(); /* COM1's bytes taken as they arrive, not at the tick */
    klog(KLOG_DEBUG, "boot", "keyboard: ready");

    init_syscall();
    klog(KLOG_DEBUG, "boot", "syscall: ready");

    init_proc();
    {
        process_t *proc0 = alloc_process();
        if (proc0) {
            proc0->state = PROC_RUNNING;
            proc0->space_root = 0; /* shares the kernel page directory */
            proc0->kernel_stack = (uintptr_t)stack + KERNEL_STACK_SIZE;
            proc0->parent_pid = 0;
            proc_idle = proc0;
            current_proc = proc0;
        }
    }
    klog(KLOG_DEBUG, "boot", "process: ready");

    init_sched();
    klog(KLOG_DEBUG, "boot", "scheduler: ready");

    platform_firmware_start(); /* before any driver enables a message (platform.c) */

    /* After ACPICA, whose PNP IDs choose the touchpad's quirks. */
    platform_mouse_init();

    kstack_overrun_test();

    start_audio();

    klog(diskcmd_policy() == DISKCMD_READ_WRITE ? KLOG_INFO : KLOG_WARN, "disk", "policy: %s",
         diskcmd_policy() == DISKCMD_READ_WRITE ? "read-write" : "read-only");

    if (num_modules > 0) {
        module_info_t *ramdisk = get_ramdisk();
        set_fore_color(light_green);
        klog(KLOG_INFO, "modules", "found %d", num_modules);
        set_fore_color(light_grey);
        if (ramdisk) {
            klog(KLOG_INFO, "modules", "ram disk: %p, %d bytes", (void *)ramdisk->start,
                 ramdisk->size);
        }
    } else {
        set_fore_color(light_brown);
        klog(KLOG_INFO, "modules", "none");
        set_fore_color(light_grey);
    }

    refuse_contradictory_boot_line();

    discover_boot_devices();

    {
        int mounted = -1;
        int root_ext2 = 0;
        const char *via = "";
        const char *source = "none";
        const char *options = "ro";

        if (root_image_named()) {
            mounted = init_root_image();
            root_ext2 = 1;
            root_image_failed = mounted != 0;
        } else if (kcmdline_has("rach2.root=ext2")) {
            mounted = init_ext_root();
            root_ext2 = 1;
        } else if (root_spec_named()) {
            int krffs_root = 0;

            mounted = init_root_by_identity(root_spec, &krffs_root);
            if (krffs_root) {
                via = " (disk)";
                source = root_source;
                options = "rw,relatime";
            } else {
                root_ext2 = 1;
            }
        } else if (kcmdline_has("rach2.fsdisk") || kcmdline_has("rach2.root=disk")) {
            mounted = init_krffs_disk();
            via = " (disk)";
            source = root_source[0] ? root_source : "/dev/disk0";
            options = "rw,relatime";
        } else if (num_modules > 0) {
            module_info_t *ramdisk = get_ramdisk();
            if (ramdisk && kcmdline_has("rach2.fswindow")) {
                mounted = init_krffs_window((uint8_t *)ramdisk->start, ramdisk->size);
                via = " (window)";
                source = "module";
                options = "rw,relatime,window";
            } else if (ramdisk) {
                mounted = init_krffs((void *)ramdisk->start, ramdisk->size);
                source = "module";
                options = "rw,relatime";
            }
        }

        if (root_ext2) {
            /* reported above */
        } else if (mounted == 0) {
            krffs_set_mount(source, options);
            vfs_init();
            set_fore_color(light_green);
            klog(KLOG_INFO, "krffs", "mounted: %d files%s", krffs_count_files(), via);
            set_fore_color(light_grey);
        } else if (kcmdline_has("rach2.fsdisk") || kcmdline_has("rach2.root=disk") ||
                   num_modules > 0) {
            set_fore_color(light_red);
            klog(KLOG_ERR, "krffs", "refused: the image is not a KRFFS");
        } else {
            set_fore_color(light_brown);
            klog(KLOG_INFO, "krffs", "none: no ramdisk");
        }
    }
    set_fore_color(light_grey);

    if (kcmdline_has("rach2.nousb")) {
        klog(KLOG_INFO, "usb", "skipped: rach2.nousb");
    } else {
        klog(KLOG_INFO, "usb", "started");
        usb_report_controllers();
        usb_init();
    }

    ahci_start();
    nvme_start();
    virtio_blk_start();

    publish_disks();

    pipe_init_pool();
    pty_init_pool();

    {
        const char *why = "";
        int verdict = netconf_apply(&why);

        if (verdict == NETCONF_REFUSED) {
            set_fore_color(light_brown);
            klog(KLOG_WARN, "net", "address refused: %s", why);
            set_fore_color(light_grey);
        }
    }

    start_virtio();
    start_network();
    drm_start();
    vtest_init();
    pstore_start();
    printk_params_start();
    blank_params_start();
#if defined(__x86_64__)
    kvm_start();
    vfio_start();
#endif
    timer_load_event(&load_timer);
    components_start();
    if (devtree_make(DEVTREE_ROOT, "log", 0, DEVTREE_LOG_TARGET, 0, 0) < 0) {
        klog(KLOG_ERR, "devfs", "log: no memory for the link");
    }

    check_timing();
    if (kcmdline_has("rach2.strings")) {
        check_strings();
    }

    if (kcmdline_has("rach2.diag")) {
        platform_report_hold();
    }

    start_processors();

    rescue_mode = kcmdline_has("rach2.rescue") || kcmdline_has("init=rescue");

    if (!rescue_mode) {
        fall_back_from_image();
        refuse_unmounted_root();
        boot_init_process();
    }

    debug_shell_is_home = true;
    klog_boot_progress_end();
    while (1) {
        const char *banner =
            rescue_mode ? "Kernel debug shell active (rescue mode)." : "Kernel debug shell active.";

        console_puts("");
        console_puts(banner);
        shell_loop();
    }
}

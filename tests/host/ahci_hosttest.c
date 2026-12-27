/*
 * ahci_hosttest.c: the AHCI driver of rach2/sys/block/ahci.c against a model
 * of a controller, for the failures QEMU's ich9-ahci does not produce.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 *
 * The disk suites boot the driver on QEMU's ich9-ahci, which resets when
 * told, answers the handoff, brings its link up and completes every command.
 * This test compiles ahci.c natively and gives it a model through its
 * register interface (`ahci_set_io`). The model answers reads from a register
 * array and moves its state on when the driver writes, so a row can make a
 * reset that never completes, firmware that never answers the handoff, a
 * port whose link never comes up, a command that never completes, or a
 * device that reports a fatal task-file status.
 *
 * A row checks what the driver returned and the registers and records it
 * left; for a failed polled command it also checks the warning logged.
 */

#include <stdarg.h>

extern int printf(const char *fmt, ...);
extern int strcmp(const char *a, const char *b);

#include "../../rach2/sys/block/ahci.h"
#include "../../rach2/sys/block/block.h"
#include "../../rach2/sys/klog.h"
#include "../../rach2/sys/latency.h"
#include "../../rach2/sys/proc/percpu.h"
#include "../../rach2/sys/proc/process.h"
#include "../../rach2/sys/proc/wait_queue.h"
#include "../../rach2/sys/svctimer.h"

#define REGS 0x400

static uint32_t reg[REGS];
/* What this run's controller does, set before each case. `fatal_status` 1
   gives a task-file error, and 2 also raises the port's task-file error
   interrupt. `engine_stuck` keeps port 0's PxCMD.CR set when ST is cleared,
   once `good_stops` stops have ended well: 1 for good, and 2 until the
   port's COMRESET. */
static int reset_completes;
static int handoff_answers;
static int link_comes_up;
/* Ports, as a mask, whose link stays down after a reset, and whose DET reads
   1 after it: a device seen that never negotiates. */
static uint32_t empty_ports;
static uint32_t det_one_ports;
/* Whether port 0's DET turns between 1 and 3 at each read of PxSSTS: a link
   that never holds. With `steady_spd` not 0, it holds once its PxSCTL.SPD
   limits it to 1 to `steady_spd`, and then reads that speed. */
static int link_flaps;
static uint32_t steady_spd;
/* The fastest speed that port 0's link runs at, as SSTS.SPD has it, below which
   its PxSCTL.SPD may hold it; and the changes of that limit written with the PHY
   on, PxSCTL.DET not 4 before and after. */
static uint32_t link_speed;
static unsigned live_limits;
/* Port 0's COMRESETs, and the PxSCTL.SPD of the first eight. */
static unsigned p0_resets;
static uint8_t p0_reset_spd[8];
/* The starts of port 0's command engine with the device busy, PxTFD with BSY or
   DRQ, which AHCI 1.3.1, 10.3.1, forbids. */
static unsigned busy_starts;
/* The starts of port 0's command engine while it still ran, PxCMD.CR set, which
   10.3.1 forbids too. */
static unsigned running_starts;
/* Whether port 0's engine has stopped at an error, which only PxCMD.ST written
   0 and then 1 ends, and the commands issued to it so. */
static int engine_failed;
static unsigned failed_issues;
/* The order of two events, in a count the model keeps: port 0's PxSIG read,
   and the COMRESET of port 1. */
static unsigned model_seq;
static unsigned p0_sig_read_at;
static unsigned p1_reset_at;
/* Calls of the kernel's delay, which the link's debounce counts its polls
   in. */
static unsigned delays;
static int command_completes;
static int fatal_status;
static int engine_stuck;
static unsigned good_stops;
static int immediate_interrupt;
/* Reads of the command-issue register a command takes to complete, 0 for at
   once: a slow device, such as a flush a busy emulator's host takes seconds
   over, which the driver's polled wait must outlast. */
static unsigned complete_after;
/* The reads of PxCI left before a slow command completes. */
static unsigned pending_reads;
/* Warnings the driver logged, since a polled command that fails is reported
   only as EIO to its caller and the log is what says why, with the command
   and the reason the last one gave, when it gave them. */
static unsigned ahci_warnings;
static unsigned logged_command;
static const char *logged_why;
/* The tag a queued command's failure logged, from the device's log. */
static int logged_tag = -1;
/* How often the log said that the queuing ended, and that the link's speed was
   limited. */
static int logged_queue, logged_speed;
/* Commands issued, those issued while port 0's bit of IS was still set, and
   the block layer's completions. */
static unsigned issued;
static unsigned stale_issues;
/* The driver's writes of port 0's PxIS. */
static unsigned is_writes;
static unsigned completed;
static struct block_request *last_completed;
static uint32_t last_generation;
static int last_status;
/* The requests the driver told the block layer the controller keeps for good
   (`block_request_lost`). */
static unsigned lost;
static struct block_request *last_lost;
/* Each generation's last status and its answers, by generation modulo 64. */
static int gen_status[64];
static unsigned gen_answers[64];
static uint32_t interrupts_masked;
/* The byte count the model writes back for a command, which the driver
   compares with what it asked for. */
static uint32_t moved_bytes;
/* Set after `ahci.c` is included, because what it does reaches into the
   driver's own command list, which is defined there. */
static void (*on_command_issued)(void);
static void (*on_command_pending)(void); /* called once with PxCI still set */
/* The model's queued commands, set after `ahci.c` is included: whether the
   command issued in a slot is a queued one, which the model then holds in
   flight until a row ends it, and what a read of PxSACT does. */
static int (*on_queued_issue)(uint32_t slot);
static void (*on_sact_read)(void);
static void (*on_comreset)(void);    /* port 0's COMRESET, its DET 1 */
static void (*on_engine_stop)(void); /* called once, port 0's engine told to stop */
/* Called once, before port 0's PxSERR is cleared for a start of its engine. */
static void (*on_errors_clear)(void);
/* Whether port 0 waits for its device's signature after a COMRESET, its
   PxTFD busy, until PxSERR.DIAG.X is cleared with the link up. */
static int signature_held;
/* Whether that signature never comes. */
static int signature_never;

#define R_CAP  0x00
#define R_GHC  0x04
#define R_IS   0x08
#define R_PI   0x0C
#define R_VS   0x10
#define R_CAP2 0x24
#define R_BOHC 0x28
#define P0     0x100
#define P1     0x180
#define P_CLB  0x00
#define P_FB   0x08
#define P_IS   0x10
#define P_IE   0x14
#define P_CMD  0x18
#define P_TFD  0x20
#define P_SIG  0x24
#define P_SSTS 0x28
#define P_SCTL 0x2C
#define P_SERR 0x30
#define P_SACT 0x34
#define P_CI   0x38

#define GHC_AE   0x80000000u
#define GHC_HR   0x00000001u
#define CMD_ST   0x0001u
#define CMD_FRE  0x0010u
#define CMD_FR   0x4000u
#define CMD_CR   0x8000u
#define SERR_X   0x04000000u
#define IS_PCS   0x00000040u
#define BOHC_BOS 0x0001u
#define BOHC_OOS 0x0002u

/* How many times the driver read the command-issue register: a wait that
   polls and gives up reads it many times and returns, and a wait that does
   not bound itself never returns at all. */
static unsigned ci_reads;

/** Whether port 0's flapping link holds at the speed its PxSCTL.SPD sets. */
static int link_steady(void)
{
    uint32_t spd = (reg[P0 + P_SCTL] >> 4) & 0xFu;

    return steady_spd != 0 && spd >= 1u && spd <= steady_spd;
}

/**
 * Read register `off` of the model; an offset past the array reads 0.
 *
 * A read of PxCI is counted in `ci_reads`, and the read that ends a slow
 * command's `complete_after` clears PxCI and runs `on_command_issued`. A read
 * of port 0's PxSIG is stamped in `p0_sig_read_at`, and with `link_flaps` a
 * read of its PxSSTS turns its DET between 1 and 3 first, unless its link is
 * steady (`link_steady`). Port 0's PxIS has PCS while its PxSERR has DIAG.X.
 */
static uint32_t model_r32(uint32_t off)
{
    if (off >= REGS) {
        return 0;
    }
    if (off == P0 + P_SIG) {
        p0_sig_read_at = ++model_seq;
    }
    if (off == P0 + P_SSTS && link_flaps && !link_steady()) {
        reg[off] ^= 0x122u; /* DET 3, IPM 1 to DET 1, IPM 0, and back */
    }
    if (off == P0 + P_SACT && on_sact_read) {
        on_sact_read();
    }
    if (off == P0 + P_IS && (reg[P0 + P_SERR] & SERR_X)) {
        return reg[off] | IS_PCS; /* which shows PxSERR.DIAG.X */
    }
    if (off == P0 + P_CI) {
        ci_reads++;
        if (pending_reads && --pending_reads == 0) {
            reg[off] = 0;
            if (on_command_issued) {
                on_command_issued();
            }
        }
    }
    return reg[off];
}

/**
 * Issue the commands of PxCI bits `v`, as a write of PxCI does.
 *
 * A command the controller completes clears its bit and reports the bytes it
 * moved, through `on_command_issued`; one it does not complete leaves the bit
 * set until the driver's wait gives up, and a slow one clears it after
 * `complete_after` reads of the register. The driver checks the byte count,
 * so the model must give one. With `immediate_interrupt` a completion also
 * sets port 0's bits of PxIS and IS. The issue is counted in `issued`, and in
 * `stale_issues` when port 0's bit of IS is still set. A queued command,
 * which `on_queued_issue` takes, leaves PxCI at once and stays in flight.
 */
static void model_issue(uint32_t base, uint32_t v)
{
    uint32_t slot = 0;

    if (reg[R_IS] & (1u << ((base - P0) / 0x80))) {
        stale_issues++;
    }
    failed_issues += base == P0 && engine_failed;
    issued++;
    while (slot < 31 && !(v & (1u << slot))) {
        slot++;
    }
    if (on_queued_issue && base == P0 && on_queued_issue(slot)) {
        reg[base + P_CI] &= ~v;
        return;
    }
    if (complete_after && command_completes) {
        reg[base + P_CI] = v;
        pending_reads = complete_after;
        return;
    }
    reg[base + P_CI] = command_completes ? 0 : v;
    if (command_completes && on_command_issued) {
        on_command_issued();
        if (immediate_interrupt) {
            reg[base + P_IS] |= 1u;
            reg[R_IS] |= 1u << ((base - P0) / 0x80);
        }
    }
    if (fatal_status == 2) {
        reg[base + P_IS] |= 0x40000000u;
        reg[R_IS] |= 1u << ((base - P0) / 0x80);
    }
    if (fatal_status) {
        reg[base + P_TFD] = 0x4041; /* DRDY, ERR and UNC set, BSY clear */
    }
}

/**
 * Write `v` to the PxCMD of the port whose registers start at `base`: CR and
 * FR follow ST and FRE, except that port 0's stuck engine keeps CR, and an
 * engine that stops clears PxCI and PxSACT. A start with port 0's device busy
 * is counted in `busy_starts`, and one with its engine running in
 * `running_starts`.
 */
static void model_cmd(uint32_t base, uint32_t v)
{
    if (v & CMD_ST) {
        if (base == P0 && !(reg[base + P_CMD] & CMD_ST)) {
            busy_starts += (reg[P0 + P_TFD] & 0x88u) != 0;
            running_starts += (reg[P0 + P_CMD] & CMD_CR) != 0;
        }
        v |= CMD_CR;
    } else if (base != P0 || !engine_stuck || good_stops) {
        engine_failed = base == P0 ? 0 : engine_failed;
        if (base == P0 && on_engine_stop && (reg[P0 + P_CMD] & CMD_ST)) {
            void (*stop)(void) = on_engine_stop;

            on_engine_stop = 0;
            stop();
        }
        if (base == P0 && good_stops && (reg[P0 + P_CMD] & CMD_ST)) {
            good_stops--;
        }
        v &= ~CMD_CR;
        reg[base + P_CI] = 0;
        reg[base + P_SACT] = 0;
    }
    if (v & CMD_FRE) {
        v |= CMD_FR;
    } else {
        v &= ~CMD_FR;
    }
    reg[base + P_CMD] = v;
}

/**
 * Write `v` to the PxSCTL of the port whose registers start at `base`: DET 1
 * takes the link down, and DET 0 brings it up when `link_comes_up`, unless the
 * port is one of `empty_ports`, to DET 1 for one of `det_one_ports`, and for
 * port 0 to DET 3 at the speed that PxSCTL.SPD allows, `link_speed` at most.
 * Port 1's COMRESET is stamped in `p1_reset_at`, and port 0's are counted in
 * `p0_resets`, their limit kept in `p0_reset_spd`, and passed to `on_comreset`;
 * a limit changed with the PHY on is counted in `live_limits`. The device
 * answers port 0's with COMINIT, PxSERR.DIAG.X, and its signature is held back
 * (`signature_held`). A stuck engine that a COMRESET helps, `engine_stuck` 2,
 * stops at port 0's.
 */
static void model_sctl(uint32_t base, uint32_t v)
{
    uint32_t bit = 1u << ((base - P0) / 0x80), spd = (v >> 4) & 0xFu;

    live_limits += base == P0 && ((reg[P0 + P_SCTL] ^ v) & 0xF0u) != 0 &&
                   ((reg[P0 + P_SCTL] & 0xFu) != 4u || (v & 0xFu) != 4u);
    reg[base + P_SCTL] = v;
    if ((v & 0xFu) == 1u) {
        reg[base + P_SSTS] = 0x000u;
        if (base == P1) {
            p1_reset_at = ++model_seq;
        } else {
            p0_reset_spd[p0_resets % 8] = (uint8_t)spd;
            p0_resets++;
            if (engine_stuck == 2 && (reg[base + P_CMD] & (CMD_ST | CMD_CR)) == CMD_CR) {
                engine_stuck = 0;
                model_cmd(base, reg[base + P_CMD]);
            }
            if (on_comreset) {
                on_comreset();
            }
        }
    } else if ((v & 0xFu) == 0u && link_comes_up && !(empty_ports & bit)) {
        spd = spd != 0 && spd < link_speed ? spd : link_speed;
        reg[base + P_SSTS] = (det_one_ports & bit) ? 0x001u : 0x103u | (spd << 4);
        if (base == P0) {
            reg[base + P_SERR] |= SERR_X;
            reg[base + P_TFD] = 0x80;
            signature_held = 1;
        }
    }
}

/** Clear the bits `v` of the model's register `off`, IS or a port's PxIS or
 * PxSERR. */
static void model_clear(uint32_t off, uint32_t v)
{
    reg[off] &= ~v;
    if (off == R_IS) {
        reg[R_IS] |= (reg[P0 + P_IS] ? 1u : 0u) | (reg[P1 + P_IS] ? 2u : 0u);
        reg[R_IS] |= (reg[P0 + P_SERR] & SERR_X) ? 1u : 0u;
    }
    if (off == P0 + P_SERR && signature_held && !(reg[off] & SERR_X)) {
        signature_held = 0;
        reg[P0 + P_TFD] = signature_never ? 0x80 : 0x50;
    }
}

/**
 * Write `v` to register `off` of the model, which moves its state as a
 * controller's would; an offset past the array is dropped.
 *
 * GHC.HR clears itself when the reset completes, and a controller that never
 * finishes keeps it set. A reset also clears GHC.AE, so a driver that does
 * not set AE again afterwards fails. The firmware answers BOHC.OOS by
 * clearing its BOS. A PxSCTL write of DET 1 takes the link down, and DET 0
 * brings it up when `link_comes_up`, so a port that starts with no link gets
 * one only through a reset (`model_sctl`). PxCMD moves the port's engine and
 * its FIS receiver (`model_cmd`). PxSACT is write-one-to-set.
 * IS, PxIS and PxSERR are write-one-to-clear; port 0's device posts its
 * signature once PxSERR.DIAG.X is cleared. A bit of IS cleared while
 * its port's PxIS is still set comes back, since IS latches the ports' status
 * (AHCI 1.3.1, 10.6.2). A write of PxCI issues commands, and is lost while
 * the port's engine is stopped.
 */
static void model_w32(uint32_t off, uint32_t v)
{
    uint32_t base = off >= P1 ? P1 : P0;

    if (off >= REGS) {
        return;
    }
    if (off == R_GHC) {
        if (v & GHC_HR) {
            if (reset_completes) {
                v &= ~GHC_HR;
                v &= ~GHC_AE;
            }
        }
        reg[off] = v;
        return;
    }
    if (off == R_BOHC) {
        if ((v & BOHC_OOS) && handoff_answers) {
            v &= ~BOHC_BOS;
        }
        reg[off] = v;
        return;
    }
    if (off == base + P_SCTL) {
        model_sctl(base, v);
        return;
    }
    if (off == base + P_CMD) {
        model_cmd(base, v);
        return;
    }
    if (off == P0 + P_IS) {
        is_writes++;
    }
    if (off == P0 + P_SERR && v != SERR_X && on_errors_clear) {
        void (*clear)(void) = on_errors_clear;

        on_errors_clear = 0;
        clear();
    }
    if (off == R_IS || off == base + P_IS || off == base + P_SERR) {
        model_clear(off, v);
        return;
    }
    if (off == base + P_SACT) {
        reg[off] |= v;
        return;
    }
    if (off == base + P_CI && !(reg[base + P_CMD] & CMD_ST)) {
        return;
    }
    if (off == base + P_CI) {
        model_issue(base, v);
        if (reg[off] && on_command_pending) {
            void (*pending)(void) = on_command_pending;

            on_command_pending = 0;
            pending();
        }
        return;
    }
    reg[off] = v;
}

/** The model's delay, which passes no time. */
static void model_udelay(uint32_t us)
{
    (void)us;
}

/* The register interface `model_reset` gives the driver. */
static const struct ahci_io model_io = {model_r32, model_w32, model_udelay};

#include "../../rach2/sys/pci.h"

/** Find one controller, an Intel ICH9 AHCI function (8086:2922) at 0:31.2
 *  with its ABAR at 0xFEBF0000, and none after it. */
bool pci_find_device_skip(uint8_t cls, uint8_t sub, pci_device_t *skip, pci_device_t *out)
{
    (void)cls;
    (void)sub;
    if (skip) {
        return 0;
    }
    out->vendor_id = 0x8086;
    out->device_id = 0x2922;
    out->bus = 0;
    out->device = 31;
    out->function = 2;
    out->prog_if = 0x01;
    out->bar[4] = 0;
    out->bar[5] = 0xFEBF0000u;
    out->irq = 11;
    return 1;
}

/** Whether a BAR's type field says 64-bit. */
bool pci_bar_is_64bit(uint32_t bar)
{
    return (bar & 0x6u) == 0x4u;
}

/** Whether a BAR is a memory BAR: bit 0 clear. */
bool pci_bar_is_memory(uint32_t bar)
{
    return (bar & 1u) == 0;
}

/** A memory BAR's address, without its flag bits. */
uint32_t pci_bar_address(uint32_t bar)
{
    return bar & ~0xFu;
}

/** Configuration space reads 0. */
uint16_t pci_read_config16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    (void)bus;
    (void)dev;
    (void)fn;
    (void)off;
    return 0;
}

/** Configuration space reads 0. */
uint8_t pci_read_config8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    (void)bus;
    (void)dev;
    (void)fn;
    (void)off;
    return 0;
}

/** A configuration space write is dropped. */
void pci_write_config16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint16_t v)
{
    (void)bus;
    (void)dev;
    (void)fn;
    (void)off;
    (void)v;
}

/** Nothing to enable. */
void pci_enable_bus_master(pci_device_t *dev)
{
    (void)dev;
}

/** Nothing to enable. */
void pci_enable_memory_space(pci_device_t *dev)
{
    (void)dev;
}

/* The window the driver would map. Its address is never dereferenced here:
   every register access goes through the model. */
static uint8_t window[REGS];

/** Map the controller's registers: the address of `window`. */
uintptr_t map_mmio(uintptr_t phys, size_t size)
{
    (void)phys;
    (void)size;
    return (uintptr_t)(unsigned long)window;
}

/* A row's other polled caller: while `claim_release_after` is not 0, each
   kernel delay counts in `claim_waits`, and the one that reaches it ends the
   claim that caller held on port 0 (`ahci_disks[0].polling`). */
static unsigned claim_waits;
static unsigned claim_release_after;
static void release_other_claim(void);

/* What happens in the `delay_event_at`th delay of a row, 0 for nothing. */
static unsigned delay_event_at;
static void (*on_delay)(void);

/** The kernel's delay, which passes no time, and in which a row's other
 *  polled caller ends its claim and its `on_delay` runs. */
void k_udelay(uint32_t us)
{
    (void)us;
    delays++;
    if (delay_event_at && delays == delay_event_at) {
        on_delay();
    }
    if (claim_release_after && ++claim_waits == claim_release_after) {
        release_other_claim();
    }
}

/* The calls of `smp_service`, which a polled wait with interrupts off makes
   at each step. */
static unsigned services;

/** Answer no other processor's request: there is none; count the call. */
void smp_service(void)
{
    services++;
}

/* The processors' records: the caller's, whose thread `caller_proc` is,
   and the claim's holder's. */
struct percpu cpu_table[NR_CPUS];

/** The exchange behind `sched_mb`, the barrier the wait and its wakers
 * pass: one thread here, so a plain swap. */
unsigned int arch_atomic_xchg(volatile unsigned int *p, unsigned int value)
{
    unsigned int was = *p;

    *p = value;
    return was;
}
static struct process caller_proc;

/* Whether the caller is inside a system call, which with interrupts on lets
   a wait for another's claim sleep. */
static int in_call;

/** Inside a system call when `in_call`. */
int proc_in_syscall(void)
{
    return in_call;
}

/** The scheduler runs. */
int sched_is_enabled(void)
{
    return 1;
}

/* The sleeps for another's claim. Each ends the other caller's claim, as the
   holder does once it can go on, but for the next `sleep_reclaims`, when a third caller takes the
   port before the sleeper runs. Each sleep moves the clock, `ticks_now`, by `sleep_ticks`, and the
   deadline the sleeper armed is the one it slept with. */
static unsigned claim_sleeps;
static unsigned sleep_reclaims;
static uint64_t ticks_now, sleep_ticks, slept_due;

/** The clock in ticks: `ticks_now`. */
uint64_t rtc_ticks_now(void)
{
    return ticks_now;
}

/* The ticks the driver's look for a device that is away was last asked in, 0
   for none since a row cleared it. */
static uint32_t look_in;

/** The timer's function; a row runs the look itself. */
void svc_timer_event(struct hrtimer *timer)
{
    (void)timer;
}

/** Have the look run in `ticks`: keep them in `look_in`. */
void svc_timer_in(struct svc_timer *t, uint32_t ticks)
{
    (void)t;
    look_in = ticks;
}

/** Sleep for the port: the holder ends its claim meanwhile, or another
 *  takes it again when `sleep_reclaims`, and the clock moves. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    claim_sleeps++;
    slept_due = current_proc ? current_proc->wakeup_tick : 0;
    ticks_now += sleep_ticks;
    if (sleep_reclaims != 0) {
        sleep_reclaims--;
    } else {
        release_other_claim();
    }
    return cond(arg) ? 0 : -1;
}

/** No one sleeps in the model when a claim ends. */
int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 0;
}

/** Nothing to wake. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** The model's tables are in host memory, with no cache to write back. */
void arch_dma_flush(const volatile void *p, size_t len)
{
    (void)p;
    (void)len;
}

/* What `diskcmd_allowed` answers for every command; a row clears it. */
static int policy_allows = 1;

/** The disk command policy: `policy_allows`. */
int diskcmd_allowed(uint8_t command)
{
    (void)command;
    return policy_allows;
}

/* The policy's name, which the driver's refusal logs. */
const char diskcmd_policy_banner[] = "the model's policy";

/** The kernel log: count the driver's warnings in `ahci_warnings`, and from
 *  a failed command's warning record the command and the reason in
 *  `logged_command` and `logged_why`. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    va_list ap;

    if (level != KLOG_WARN || strcmp(subsystem, "ahci") != 0) {
        return;
    }
    ahci_warnings++;
    logged_queue += strcmp(format, "port %d: too many errors: NCQ off, one command at a time") == 0;
    logged_speed += strcmp(format, "port %d: limiting the link to %s") == 0;
    logged_command = 0;
    logged_why = NULL;
    if (strcmp(format, "port %d: command 0x%X failed: %s") == 0) {
        va_start(ap, format);
        (void)va_arg(ap, int);
        logged_command = va_arg(ap, unsigned);
        logged_why = va_arg(ap, const char *);
        va_end(ap);
    }
    if (strcmp(format, "port %d: a queued command failed: tag %d, status 0x%X, error 0x%X; "
                       "%d others run again alone") == 0) {
        va_start(ap, format);
        (void)va_arg(ap, int);
        logged_tag = va_arg(ap, int);
        va_end(ap);
    }
}

/** Interrupts are on unless `interrupts_masked`. */
int kirq_enabled(void)
{
    return !interrupts_masked;
}

/** The console; output is dropped. */
void console_printf(const char *format, ...)
{
    (void)format;
}

block_device_t *block0;

/** Count a command for /proc/disk; this test reads no counter. */
void block_count_command(void)
{}

/** Count a flush for /proc/disk. */
void block_count_flush(void)
{}

/** Count a poll for /proc/disk. */
void block_count_poll(void)
{}

/* The queued commands a polled command found active, `disk-drains`. */
static unsigned drains;

/** Count a queued command a polled one finished first, in `drains`. */
void block_count_drain(void)
{
    drains++;
}

/** Count a batch of `sectors` for /proc/disk. */
void block_count_batch(uint32_t sectors)
{
    (void)sectors;
}

/* The most queued commands in flight when one was issued, and the
   recoveries from a queued command's failure. */
static unsigned queued_most, queued_errors;

/** Count a queued command for /proc/disk: the most `tags` held at once. */
void block_count_queued(uint32_t tags)
{
    unsigned n = 0;

    for (; tags; tags &= tags - 1) {
        n++;
    }
    if (n > queued_most) {
        queued_most = n;
    }
}

/** Count a queued command's recovery, in `queued_errors`. */
void block_count_queued_error(void)
{
    queued_errors++;
}

/* The model and firmware revision IDENTIFY gives, for the queuing quirks. */
static const char *model_text = "";
static const char *rev_text = "";

/** An IDENTIFY string: `model_text` for the model's words from 27 and
 *  `rev_text` for the firmware's from 23, cut to `chars`. */
void diskinfo_ata_string(char *out, int chars, const volatile uint16_t *id, int first_word)
{
    const char *t = first_word == 27 ? model_text : rev_text;
    int i;

    (void)id;
    for (i = 0; i < chars && t[i]; i++) {
        out[i] = t[i];
    }
    out[i] = '\0';
}

/* The completions made with no port's lock held, which every row must be
   without. */
static unsigned unlocked;

/** Whether the lock of either port is held. */
static int port_locked(void);

/** The block layer's completion: count it in `completed`. A completion
 *  releases the request's DMA buffer, so the recovery rows require none. */
void block_request_complete(struct block_request *request, uint32_t generation, int status)
{
    unlocked += !port_locked();
    last_completed = request;
    last_generation = generation;
    last_status = status;
    completed++;
    gen_status[generation % 64] = status;
    gen_answers[generation % 64]++;
}

/* How often the driver had the periods of a request begin, the last of these
   requests, and the commands issued by then. */
static unsigned sent_requests, sent_at;
static struct block_request *last_sent;

/** The block layer's start of a request's periods: count it in
 *  `sent_requests`. */
void block_request_sent(struct block_request *request)
{
    request->unsent = 0;
    last_sent = request;
    sent_at = issued;
    sent_requests++;
}

/** The block layer's start of the periods of a request to be sent again: count
 *  it too. */
void block_request_returned(struct block_request *request)
{
    block_request_sent(request);
    request->unsent = 1;
}

/** The block layer's end of a request whose buffer the controller keeps: count
 *  it in `lost`, apart from the completions. */
void block_request_lost(struct block_request *request, uint32_t generation)
{
    last_lost = request;
    last_generation = generation;
    lost++;
}

/* Whether the controller's messages work, for a row that runs `ahci_start`. */
static int msi_works;

/** An interrupt vector is free when the messages work. */
int isr_alloc_vector(void)
{
    return msi_works ? 48 : -1;
}

/** No vector is given out, so none comes back. */
void isr_free_vector(int vector)
{
    (void)vector;
}

/* The one token on the command line, or NULL for none. */
static const char *token_on;

/** Whether `token` is `token_on`. */
int kcmdline_has(const char *token)
{
    return token_on && strcmp(token, token_on) == 0;
}

/** Mask interrupts, and return whether they were masked. */
uint32_t kirq_save(void)
{
    uint32_t old = interrupts_masked;

    interrupts_masked = 1;
    return old;
}

/** Restore the mask `kirq_save` returned. */
void kirq_restore(uint32_t flags)
{
    interrupts_masked = flags;
}

/** MSI is ready when the messages work. */
int isr_msi_ready(void)
{
    return msi_works;
}

static int disk_spans;          /* delays noted for the disk */
static uint32_t disk_span_from; /* the last one's start */

/** Note a delay: for the disk, count it and keep its start. */
void latency_span(int which, uint32_t from, uint32_t to)
{
    if (which == LAT_DISK) {
        disk_spans++;
        disk_span_from = from;
    }
    (void)to;
}

/** MSI can be enabled when the messages work. */
int pci_msi_enable(const pci_device_t *dev, uint8_t vector)
{
    (void)dev;
    (void)vector;
    return msi_works ? 0 : -1;
}

/** The clock reads 0. */
uint32_t timer_now_us(void)
{
    return 0;
}

/** The disk registry makes no record. */
struct disk *disk_register(block_device_t *dev, const char *transport, int location,
                           const volatile uint16_t *identify)
{
    (void)dev;
    (void)transport;
    (void)location;
    (void)identify;
    return 0;
}

/* The identity window is turned off for the host build, as the xHCI test
   does: the kernel's 32-bit addresses are the host's low words, so a buffer
   would otherwise look as if it lay in the window by the accident of its
   address, and the command table's page walk would never run. */
#include "../../rach2/sys/mm/paging.h"
#undef HARD_MEMORY_LIMIT
#define HARD_MEMORY_LIMIT 0u
#ifndef AHCI_SOURCE
#define AHCI_SOURCE "../../rach2/sys/block/ahci.c"
#endif
#include AHCI_SOURCE

/* The heap and the DMA pool, for a controller without 64-bit addressing:
   the record of the pages a buffer above 4 GiB moves through, and those
   pages, from an arena whose pages are counted out and back. The paging
   model places ordinary buffers above 4 GiB regardless of where the host
   maps this program; the DMA pool uses the driver's low physical window. */
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *p);

#define POOL_PAGES 8
static uint8_t pool[POOL_PAGES][4096] __attribute__((aligned(4096)));
static int pool_taken[POOL_PAGES];
static unsigned pool_out;

/** Whether the disk `device` lost writes from its cache since it was last asked
 *  here: -EIO once for each such loss, and 0 after it. */
int block_restart_told(block_device_t *device)
{
    int rc = device->restarts_told == device->restarts ? 0 : -EIO;

    device->restarts_told = device->restarts;
    return rc;
}

/** The memory of the machine, 1 GiB: `ahci_init` alone asks. */
size_t frame_total_count(void)
{
    return 0x40000u;
}

/** Place ordinary pages above 4 GiB, retaining their offsets and low words. */
uintptr_t paging_virt_to_phys(uintptr_t va)
{
    return va | ((uintptr_t)1 << 32);
}

/** The kernel heap: zeroed host memory. */
void *kzalloc(size_t size)
{
    return calloc(1, size);
}

/** Heap pages, which only `ahci_init` takes: none, as no row calls it. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    (void)count;
    (void)phys;
    return NULL;
}

/** Free host memory from `kzalloc`. */
void kfree(void *p)
{
    free(p);
}

/** Take a free page of `pool`, counting it in `pool_out`; NULL when every
 *  page is taken. */
void *alloc_kernel_frame(void)
{
    int i;

    for (i = 0; i < POOL_PAGES; i++) {
        if (!pool_taken[i]) {
            pool_taken[i] = 1;
            pool_out++;
            return pool[i];
        }
    }
    return 0;
}

/** Return 1 when `p` is the start of a page of `pool`, and 0 otherwise. */
static int in_pool(const volatile void *p)
{
    int i;

    for (i = 0; i < POOL_PAGES; i++) {
        if ((const volatile uint8_t *)p == pool[i]) {
            return 1;
        }
    }
    return 0;
}

/** Register no handler. */
void register_isr_handler(uint8_t vector, isr_handler_t handler, const char *name)
{
    (void)vector;
    (void)handler;
    (void)name;
}

/** End the claim of the row's other polled caller on port 0. */
static void release_other_claim(void)
{
    ahci_disks[0].polling = 0;
}

/* Commands port 0 completed that were issued with its lock held, as a
   queued command is, and without it, as a polled command is. */
static unsigned issued_locked, issued_unlocked;

/** What the controller does when a command completes: write `moved_bytes`
 *  back into the command header's byte count, and count whether port 0's
 *  lock was held when it was issued. */
static void complete_command(void)
{
    volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist;

    hdr->prdbc = moved_bytes;
    if (ahci_disks[0].lock.locked) {
        issued_locked++;
    } else {
        issued_unlocked++;
    }
}

/** Return 1 when the strings are equal, and 0 otherwise. */
static int same_text(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int fails;

/* The pages each port's polled commands move their data through. */
static uint8_t polled_pages[2][AHCI_POLL_PAGES * 4096] __attribute__((aligned(4096)));

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/** Reset the model to a controller that does everything right, with no BIOS
 *  handoff and 64-bit addressing, and give it to the driver; a row then
 *  changes one thing about it. */
static void model_reset(void)
{
    unsigned i;

    for (i = 0; i < REGS; i++) {
        reg[i] = 0;
    }
    reg[R_CAP] = 0x80000001u | (31u << 8); /* S64A, NCS 31 (32 slots), NP 1 */
    reg[R_PI] = 0x1u;                      /* port 0 implemented */
    reg[R_VS] = 0x10300u;
    reg[P0 + P_SSTS] = 0x123u;     /* DET 3, IPM 1, SPD 2: a live link */
    reg[P0 + P_SIG] = 0x00000101u; /* a disk, not an ATAPI device */
    reg[P0 + P_TFD] = 0;
    reg[P0 + P_CMD] = CMD_ST | CMD_CR; /* running, as firmware leaves it */
    ci_reads = 0;
    complete_after = 0;
    pending_reads = 0;
    ahci_warnings = 0;
    moved_bytes = 512;
    on_command_issued = complete_command;
    on_command_pending = 0;
    on_queued_issue = 0;
    on_sact_read = 0;
    on_comreset = 0;
    on_engine_stop = on_errors_clear = 0;
    signature_held = signature_never = 0;
    reset_completes = 1;
    handoff_answers = 1;
    link_comes_up = 1;
    empty_ports = det_one_ports = 0;
    link_flaps = 0;
    steady_spd = 0;
    link_speed = 2;
    live_limits = 0;
    p0_resets = busy_starts = running_starts = 0;
    model_seq = p0_sig_read_at = p1_reset_at = 0;
    delays = 0;
    command_completes = 1;
    fatal_status = 0;
    engine_stuck = engine_failed = 0;
    failed_issues = 0;
    good_stops = 0;
    immediate_interrupt = 0;
    lost = issued = completed = stale_issues = is_writes = 0;
    interrupts_masked = 0;
    reg[R_CAP2] = 0u;
    block0 = 0;
    ahci_dma64 = 1;
    ahci_disks[0].alone = 0;
    for (i = 0; i < 2; i++) {
        ahci_disks[i].down = ahci_disks[i].halting = ahci_disks[i].asked = 0;
        ahci_disks[i].relink = ahci_disks[i].relinked = ahci_disks[i].questioned = 0;
        ahci_disks[i].resets = ahci_disks[i].lowered = 0;
        ahci_disks[i].away = ahci_disks[i].unnamed = 0;
        ahci_disks[i].pace = 0;
        ahci_disks[i].tried = 0;
        ahci_disks[i].recv_fis[AHCI_RFIS_STATUS] = 0x50;
        ahci_disks[i].recv_fis[AHCI_RFIS_STATUS + 1] = 0;
        ahci_disks[i].dead = ahci_disks[i].stuck = 0;
        ahci_disks[i].counts = ahci_disks[i].uncounted = 0;
        ahci_disks[i].polled = polled_pages[i];
        ahci_disks[i].polled_pages = AHCI_POLL_PAGES;
    }
    delay_event_at = 0;
    look_in = 0;
    ahci_look_due = 0;
    ahci_set_io(&model_io);
}

/* The requests the recovery and completion rows hand the driver. */
static struct block_request active_request;
static struct block_request queued_request;

/** Whether the lock of either port is held. */
static int port_locked(void)
{
    return ahci_disks[0].lock.locked || ahci_disks[1].lock.locked;
}

/** Run a polled command on `buf` itself, as the driver reads a disk's error
 *  log, where `ahci_run_command` moves the data through the port's pages. */
static int direct_command(struct ahci_disk *d, uint8_t command, uint64_t lba, uint32_t count,
                          volatile uint8_t *buf, uint32_t bytes)
{
    uint32_t steps = ahci_cmd_steps();
    int rc;

    if (ahci_claim(d, command, &steps) != 0) {
        return -EIO;
    }
    rc = ahci_port_wait(d, &steps);
    if (rc == 0) {
        rc = ahci_command_claimed(d, command, lba, count, buf, bytes, command == ATA_WRITE_DMA_EXT,
                                  &steps);
    }
    ahci_release(d);
    return rc;
}

/**
 * Check the interrupt handler when completions arrive at once.
 *
 * A completed write issues its flush, and the flush completes before the
 * handler returns. The handler clears the port's status before it handles
 * the port, so that completion stays pending, with another port's bit of
 * IS; its next call completes the request and starts the queued read, and
 * the call after that completes the read and notes its delay from the time
 * it was taken. The issues write PxCI alone.
 */
static void quick_completions(void)
{
    static uint8_t buf[512];

    model_reset();
    CHECK("the flush row starts a port",
          ahci_select_port() == 0 && ahci_port_start(&ahci_disks[0]) == 0);
    active_request.count = 1;
    active_request.write = 1;
    active_request.page = buf;
    ahci_disks[0].active = &active_request;
    ahci_disks[0].flushing = 0;
    queued_request.count = 1;
    queued_request.page = buf;
    ahci_disks[0].queue_head = ahci_disks[0].queue_tail = &queued_request;
    ((volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist)->prdbc = 512;
    reg[P0 + P_IS] = 1;
    reg[P0 + P_CI] = 0;
    reg[R_IS] = 3;
    immediate_interrupt = 1;
    is_writes = 0;
    ahci_handler(0);
    CHECK("the completed write issued its flush", issued == 1 && ahci_disks[0].flushing);
    CHECK("the quick flush completion is still pending", (reg[P0 + P_IS] & 1) != 0);
    CHECK("the flush keeps its controller interrupt pending", (reg[R_IS] & 1) != 0);
    CHECK("another port keeps its controller interrupt pending", (reg[R_IS] & 2) != 0);
    ahci_handler(0);
    CHECK("the quick flush completes its request", completed == 1);
    CHECK("the next request is active", ahci_disks[0].active == &queued_request);
    CHECK("the next completion keeps both interrupt bits pending",
          (reg[P0 + P_IS] & 1) && (reg[R_IS] & 1));
    queued_request.taken_us = 4200;
    disk_spans = 0;
    ahci_handler(0);
    CHECK("the next request completes", completed == 2 && !ahci_disks[0].active);
    CHECK("and its delay is noted from the time it was taken",
          disk_spans == 1 && disk_span_from == 4200);
    CHECK("the other port remains pending", reg[R_IS] == 2);
    CHECK("no issue cleared the port's status", is_writes == 3);
}

/**
 * Check that the interrupt judges a completed command by the status of the
 * D2H register FIS the controller wrote, where PxTFD reads clean: a sector that
 * cannot be read, with a device fault or without one, fails the request with
 * -EIO after the port's recovery, and a clean status completes it.
 */
static void received_status(void)
{
    static const uint8_t bad[2] = {0x41, 0x61};
    static uint8_t buf[512];
    int i;

    for (i = 0; i < 3; i++) {
        model_reset();
        CHECK("the received status row starts a port",
              ahci_select_port() == 0 && ahci_port_start(&ahci_disks[0]) == 0);
        k_memset(&active_request, 0, sizeof(active_request));
        active_request.count = 1;
        active_request.page = buf;
        ahci_disks[0].active = &active_request;
        ahci_disks[0].flushing = 0;
        ((volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist)->prdbc = 512;
        ahci_disks[0].recv_fis[AHCI_RFIS_STATUS] = i < 2 ? bad[i] : 0x40;
        ahci_disks[0].recv_fis[AHCI_RFIS_STATUS + 1] = 0x40;
        reg[P0 + P_TFD] = 0x40;
        reg[P0 + P_CI] = 0;
        reg[P0 + P_IS] = 1;
        reg[R_IS] = 1;
        ahci_handler(0);
        CHECK("a completion is judged by the received FIS's status",
              completed == 1 && last_completed == &active_request &&
                  last_status == (i < 2 ? -EIO : 0) && !ahci_disks[0].active);
        CHECK("and the port's and the controller's status are cleared",
              reg[P0 + P_IS] == 0 && reg[R_IS] == 0);
    }
}

/** Complete a selected port's command without advancing time. */
static void answer_port(int port, uint32_t bytes)
{
    uint32_t base = port == 0 ? P0 : P1;
    volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)ahci_disks[port].cmdlist;

    hdr->prdbc = bytes;
    reg[base + P_CI] = 0;
    reg[base + P_IS] |= 1;
    reg[R_IS] |= 1u << port;
    ahci_handler(0);
}

/**
 * The link's debounce, in the polls of 5 ms that Linux's `sata_link_debounce`
 * takes with its normal timings: a port settles after 100 ms of one DET, 21
 * polls, except that a DET of 1 waits for the 2 s deadline, 400, and a DET
 * that still changes one poll past it fails the debounce. Every count also
 * has the two delays before the polls, COMRESET held and the PHY's 200 ms. A
 * failed link is reset again after one delay to the try's deadline, at a
 * lower speed, four tries in all, as Linux's `ata_eh_reset`: a link that
 * never holds is dropped at the lowest speed, and one that holds only at
 * 1.5 Gb/s is found there. The ports are reset together, both before port 0's
 * signature is read, unless the controller has staggered spin-up, when port 1
 * is reset only after it.
 */
static void link_rows(void)
{
    const unsigned before = 2;

    model_reset();
    reg[R_PI] = 3;
    empty_ports = 2;
    CHECK("an empty port beside a disk is skipped",
          ahci_select_port() == 0 && ahci_ndisks == 1 && ahci_port == 0);
    CHECK("after 100 ms of polls, with the disk's in the same polls",
          delays == before + AHCI_DEB_STEADY + 1);
    CHECK("and the empty port is stopped", (reg[P1 + P_CMD] & (CMD_FRE | CMD_FR)) == 0);

    model_reset();
    det_one_ports = 1;
    CHECK("a port whose DET stays 1 is refused", ahci_select_port() != 0);
    CHECK("after the 2 s deadline of polls", delays == before + AHCI_DEB_LIMIT);

    model_reset();
    link_flaps = 1;
    CHECK("a link that never holds is dropped", ahci_select_port() != 0 && ahci_ndisks == 0);
    CHECK("after four resets, each failing one poll past the deadline",
          p0_resets == AHCI_RESET_TRIES &&
              delays == AHCI_RESET_TRIES * (before + AHCI_DEB_LIMIT + 1) + AHCI_RESET_TRIES - 1);
    CHECK("its speed lowered to 1.5 Gb/s", (reg[P0 + P_SCTL] & 0xF0u) == 0x10u);

    model_reset();
    reg[R_CAP] |= 3u << 20; /* ISS 3: up to 6 Gb/s */
    link_flaps = 1;
    steady_spd = 1;
    CHECK("a link that holds only at 1.5 Gb/s is found",
          ahci_select_port() == 0 && ahci_ndisks == 1 && ahci_port == 0);
    CHECK("on its third reset, the first two failing at 6 and 3 Gb/s",
          p0_resets == 3 &&
              delays == 2 * (before + AHCI_DEB_LIMIT + 1 + 1) + before + AHCI_DEB_STEADY + 1);
    CHECK("at 1.5 Gb/s",
          (reg[P0 + P_SCTL] & 0xF0u) == 0x10u && (reg[P0 + P_SSTS] & 0xFFu) == 0x13u);

    model_reset();
    reg[R_PI] = 3;
    reg[P1 + P_SIG] = 0x101;
    CHECK("two disks are taken", ahci_select_port() == 0 && ahci_ndisks == 2);
    CHECK("their links reset together, before a signature is read",
          p1_reset_at != 0 && p1_reset_at < p0_sig_read_at);
    CHECK("in one debounce", delays == before + AHCI_DEB_STEADY + 1);

    model_reset();
    reg[R_CAP] |= AHCI_CAP_SSS;
    reg[R_PI] = 3;
    reg[P1 + P_SIG] = 0x101;
    CHECK("with staggered spin-up two disks are taken",
          ahci_select_port() == 0 && ahci_ndisks == 2);
    CHECK("port 1 reset only once port 0's signature is read",
          p0_sig_read_at != 0 && p1_reset_at > p0_sig_read_at);
    CHECK("each in a debounce of its own", delays == 2 * (before + AHCI_DEB_STEADY + 1));
}

/** A held read or write flush on port zero cannot hold a read on port one. */
static void independent_ports(int write)
{
    static uint8_t pages[2][512];
    struct block_request slow, fast;
    unsigned before;

    model_reset();
    reg[R_PI] = 3;
    reg[P1 + P_SSTS] = 0x123;
    reg[P1 + P_SIG] = 0x101;
    CHECK("two independent ports start", ahci_select_port() == 0 && ahci_ndisks == 2 &&
                                             ahci_port_start(&ahci_disks[0]) == 0 &&
                                             ahci_port_start(&ahci_disks[1]) == 0);
    k_memset(&slow, 0, sizeof(slow));
    k_memset(&fast, 0, sizeof(fast));
    slow.count = fast.count = 1;
    slow.page = pages[0];
    fast.page = pages[1];
    slow.generation = 101;
    fast.generation = 102;
    slow.write = write;
    command_completes = 0;
    CHECK("both ports accept a held request", ahci_start_request(&ahci_disks[0], &slow) == 0 &&
                                                  ahci_start_request(&ahci_disks[1], &fast) == 0);
    if (write) {
        answer_port(0, 512);
        CHECK("a write waits for its held flush", ahci_disks[0].flushing &&
                                                      ahci_disks[0].active == &slow &&
                                                      completed == 0 && reg[P0 + P_CI] != 0);
    }
    before = completed;
    answer_port(1, 512);
    CHECK("the independent port completes while port zero is held",
          completed == before + 1 && last_completed == &fast && last_generation == 102 &&
              last_status == 0 && ahci_disks[1].active == 0 && ahci_disks[0].active == &slow &&
              reg[P0 + P_CI] != 0);
    answer_port(0, write ? 0 : 512);
    CHECK("the held port completes only on its own answer",
          completed == before + 2 && last_completed == &slow && last_generation == 101 &&
              last_status == 0 && ahci_disks[0].active == 0);
    ahci_handler(0);
    CHECK("an acknowledged interrupt completes no request twice", completed == before + 2);
}

/**
 * Check that a polled command's interrupt is acknowledged before the queue
 * it held back resumes, whatever its result.
 *
 * `fault` 0 completes the command, 1 completes it with a fatal task-file
 * status, and 2 never completes it and raises the task-file error interrupt.
 * The queued request starts after it, and the queued completion and another
 * port's bit of IS stay pending.
 */
static void polled_queue_restart(int fault)
{
    static uint8_t buf[512];
    int rc;

    model_reset();
    CHECK("the polled queue row starts a port",
          ahci_select_port() == 0 && ahci_port_start(&ahci_disks[0]) == 0);
    queued_request.count = 1;
    queued_request.page = buf;
    ahci_disks[0].queue_head = ahci_disks[0].queue_tail = &queued_request;
    reg[R_IS] = 2;
    immediate_interrupt = 1;
    p0_resets = 0;
    fatal_status = fault;
    command_completes = fault != 2;
    rc = ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0);
    CHECK("the polled command reports its result", rc == (fault ? -EIO : 0));
    CHECK("the polled command starts the queued request", ahci_disks[0].active == &queued_request);
    CHECK("the queue resumes after the polled interrupt is acknowledged", stale_issues == 0);
    CHECK("the queued completion and the other port remain pending", reg[R_IS] == 3);
    CHECK("a command the device ended resets no link", p0_resets == 0);
}

/** Run the looks that the driver asked for, the clock going on to each, until
 *  port `d` takes commands or is given up, or for `ticks`. Returns the ticks
 *  that went by. */
static uint32_t look_on(struct ahci_disk *d, uint32_t ticks)
{
    uint64_t from = ticks_now;

    while (d->down && look_in != 0 && ticks_now - from + look_in <= ticks) {
        ticks_now += look_in;
        look_in = 0;
        ahci_look_run();
    }
    return (uint32_t)(ticks_now - from);
}

/** Port 0's engine, which was told to stop and runs on, stops now. */
static void engine_stops(void)
{
    engine_stuck = 0;
    model_cmd(P0, reg[P0 + P_CMD]);
}

/** The device begins the command just issued, which it will not end: BSY. */
static void device_busy(void)
{
    reg[P0 + P_TFD] = 0xD0;
}

/** The device ends the command just issued with an error, and still asks for
 *  data: ERR and DRQ. */
static void device_failed_busy(void)
{
    reg[P0 + P_TFD] = 0x59;
    reg[P0 + P_IS] |= AHCI_PxIS_TFES;
}

/** A COMRESET after which the device answers commands again. */
static void device_revived(void)
{
    command_completes = 1;
}

/** Complete a command as another disk does, whose serial number differs. */
static void another_disk(void)
{
    complete_command();
    ahci_disks[0].logbuf[2 * AHCI_IDENT_SERIAL] = 1;
}

/** Port 0 started on a fresh model, with the device to stop at the next
 *  command, busy when `busy`; NULL when the port does not start. */
static struct ahci_disk *silent_port(int busy)
{
    struct ahci_disk *d = &ahci_disks[0];

    model_reset();
    if (ahci_select_port() != 0 || ahci_port_start(d) != 0) {
        CHECK("the silent device's row starts a port", 0);
        return NULL;
    }
    d->sectors = d->dev.sector_count = 1000;
    d->dev.drvdata = d;
    d->depth = 0;
    k_memset(&active_request, 0, sizeof(active_request));
    active_request.count = 1;
    command_completes = 0;
    on_command_pending = busy ? device_busy : 0;
    p0_resets = 0;
    return d;
}

/**
 * Check the recovery from a command given up while the device still works on
 * it, by the slot alone, by its BSY, or by the DRQ it keeps with its error: the
 * link is reset before the engine starts, never with the device busy, and the
 * next command runs. The one with an error, whose caller has time left, runs
 * again itself. When the device does not come back in the reset's second
 * the engine stays stopped, a request waits with nothing issued, and the
 * interrupt of the signature starts it. A port that comes back with another
 * disk takes no command more, so that no write meant for the first reaches it.
 */
static void held_command_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d;
    int busy;

    for (busy = 0; busy < 3; busy++) {
        d = silent_port(busy);
        if (!d) {
            return;
        }
        if (busy == 2) {
            on_command_pending = device_failed_busy;
        }
        on_comreset = device_revived;
        CHECK("a command the device keeps is given up, or sent again after an error",
              ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) ==
                  (busy == 2 ? 0 : -EIO));
        CHECK("and its link reset before the engine starts",
              p0_resets == 1 && busy_starts == 0 && (reg[P0 + P_CMD] & CMD_ST) && !d->down);
        CHECK("and the next command runs",
              ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == 0 &&
                  p0_resets == 1);
    }

    d = silent_port(1);
    if (!d) {
        return;
    }
    on_comreset = device_revived;
    link_comes_up = 0;
    (void)ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1);
    issued = completed = 0;
    active_request.page = buf;
    (void)ahci_submit(&d->dev, &active_request);
    CHECK("while the device is away the engine is stopped and a request waits",
          !(reg[P0 + P_CMD] & CMD_ST) && !d->active && d->queue_head == &active_request &&
              issued == 0 && completed == 0);
    reg[P0 + P_SSTS] = 0x123;
    reg[P0 + P_TFD] = 0x50;
    reg[P0 + P_IS] = 1;
    reg[R_IS] = 1;
    ahci_handler(0);
    CHECK("the device's signature starts it",
          d->active == &active_request && issued == 2 && busy_starts == 0 && !d->down);
    d->active = 0;

    d = silent_port(1);
    if (!d) {
        return;
    }
    on_comreset = device_revived;
    on_command_issued = another_disk;
    (void)ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1);
    issued = 0;
    CHECK("another disk on the port is written nothing",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == -EIO &&
              issued == 0 && d->dead);
    d->dead = 0;
    d->logbuf[2 * AHCI_IDENT_SERIAL] = 0;
}

/**
 * Check that a polled command counts the queued command it finds active once
 * for `disk-drains`, finishing it and its flush first, and that one on an
 * idle port counts none.
 */
static void polled_drain_counted(void)
{
    static uint8_t page[512], buf[512];

    model_reset();
    CHECK("the drain row starts a port",
          ahci_select_port() == 0 && ahci_port_start(&ahci_disks[0]) == 0);
    active_request.count = 1;
    active_request.write = 1;
    active_request.flags = 0;
    active_request.page = page;
    ahci_disks[0].active = &active_request;
    ahci_disks[0].flushing = 0;
    ((volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist)->prdbc = 512;
    reg[P0 + P_CI] = 0;
    drains = 0;
    CHECK("a polled command beside an active write succeeds",
          ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0);
    CHECK("and first finished the write and its flush, counted once",
          drains == 1 && completed == 1 && last_completed == &active_request && last_status == 0 &&
              !ahci_disks[0].active);
    CHECK("a polled command on an idle port counts no drain",
          ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 &&
              drains == 1);
}

/** Issue IDENTIFY on the model's port, with interrupts on or off as
 * `masked` says, for a command that completes after `after` polls of the
 * command-issue register, or never for `after` of 0 with completion off. */
static int polled_identify(unsigned after, int masked)
{
    static uint8_t buf[512];
    int rc;

    model_reset();
    (void)ahci_select_port();
    (void)ahci_port_start(&ahci_disks[0]);
    command_completes = after != 0;
    complete_after = after;
    ci_reads = 0;
    ahci_warnings = 0;
    interrupts_masked = (uint32_t)masked;
    rc = ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0);
    interrupts_masked = 0;
    return rc;
}

/**
 * Check a buffer above 4 GiB on controllers with and without 64-bit
 * addressing.
 *
 * With CAP.S64A set the table names the buffer's own pages, both halves.
 * With it clear a write's pieces are copied into pages of the DMA pool and
 * the table names those pages, each address's high half 0; a read's are
 * copied back from them into the buffer after the command. The pages are
 * taken once and kept for the read after the write. The paging model puts
 * every ordinary buffer above 4 GiB, so every piece goes through a page.
 */
static void dma32_rows(void)
{
    static uint8_t out[3 * 4096] __attribute__((aligned(4096)));
    static uint8_t back[3 * 4096] __attribute__((aligned(4096)));
    struct ahci_disk *d = &ahci_disks[0];
    volatile ahci_prdt_t *prdt = (volatile ahci_prdt_t *)(d->cmdtable[0] + AHCI_PRDT_OFFSET);
    uint64_t at;
    unsigned i, n, same;

    model_reset();
    CHECK("the port starts for the 32-bit rows",
          ahci_select_port() == 0 && ahci_port_start(d) == 0);
    moved_bytes = 2 * 4096;
    CHECK("a 64-bit controller is given a read of a buffer above 4 GiB",
          direct_command(d, ATA_READ_DMA_EXT, 0, 16, out + 2048, 2 * 4096) == 0);
    at = ((uint64_t)prdt[1].dbau << 32) | prdt[1].dba;
    CHECK("named by its own pages, both halves",
          paging_virt_to_phys((uintptr_t)(out + 4096)) > 0xFFFFFFFFu &&
              at == paging_virt_to_phys((uintptr_t)(out + 4096)) && pool_out == 0);

    ahci_dma64 = 0;
    d->bounce = kzalloc(sizeof(*d->bounce));
    for (i = 0; i < sizeof(out); i++) {
        out[i] = (uint8_t)(i * 13u + 5u);
    }
    CHECK("a 32-bit controller is given a write of a buffer above 4 GiB",
          direct_command(d, ATA_WRITE_DMA_EXT, 0, 16, out + 2048, 2 * 4096) == 0);
    CHECK("in three pieces, each through a page of the DMA pool",
          (((ahci_cmd_header_t *)d->cmdlist)->dw0 >> 16) == 3 && pool_out == 3 &&
              in_pool(d->bounce->page[0]) && in_pool(d->bounce->page[2]));
    for (n = 0, same = 1; n < 3; n++) {
        same &= prdt[n].dbau == 0 && prdt[n].dba == (uint32_t)(uintptr_t)d->bounce->page[n];
    }
    CHECK("the table names the pages, the high halves 0", same);
    if (!d->bounce->page[0] || !d->bounce->page[1] || !d->bounce->page[2]) {
        CHECK("the pages exist for the rows after", 0);
        ahci_dma64 = 1;
        return;
    }
    for (i = 0, same = 1; i < 2048; i++) {
        same &= d->bounce->page[0][i] == out[2048 + i] && d->bounce->page[2][i] == out[8192 + i];
    }
    for (i = 0; i < 4096; i++) {
        same &= d->bounce->page[1][i] == out[4096 + i];
    }
    CHECK("holding the bytes written, the whole page of the middle piece", same);

    for (n = 0; n < 3; n++) {
        for (i = 0; i < 4096; i++) {
            d->bounce->page[n][i] = (uint8_t)(n * 31u + i * 3u);
        }
    }
    for (i = 0; i < sizeof(back); i++) {
        back[i] = 0;
    }
    CHECK("a read into a buffer above 4 GiB is given",
          direct_command(d, ATA_READ_DMA_EXT, 0, 16, back + 2048, 2 * 4096) == 0);
    for (i = 0, same = 1; i < 2048; i++) {
        same &= back[2048 + i] == (uint8_t)(i * 3u) && back[4096 + i] == (uint8_t)(31u + i * 3u) &&
                back[6144 + i] == (uint8_t)(31u + (i + 2048) * 3u) &&
                back[8192 + i] == (uint8_t)(62u + i * 3u);
    }
    CHECK("and the bytes come back from the pages into it", same && back[2047] == 0);
    CHECK("the pages taken once and kept", pool_out == 3);
    ahci_dma64 = 1;
}

/**
 * Check a polled command's wait.
 *
 * One that never completes is refused after the wait polled and gave up, and
 * the driver logs the command and why, since its caller sees only EIO. With
 * interrupts on, one that answers after ten seconds of polls, as a flush on
 * a busy emulator's host can, completes; with them off, where every tick of
 * the wait is lost to the clock, it is refused after five, and one that
 * answers after a second and a half completes. A command that moves fewer
 * bytes than asked is refused and logged.
 */
static void command_waits(void)
{
    static uint8_t buf[512];

    CHECK("a command that never completes is refused", polled_identify(0, 0) != 0);
    CHECK("and the wait polled and then gave up", ci_reads > 1);
    CHECK("and the driver logged the command and why",
          ahci_warnings == 1 && logged_command == ATA_IDENTIFY && logged_why &&
              same_text(logged_why, "no answer in thirty seconds"));
    CHECK("with interrupts on, a command that answers after ten seconds of polls completes",
          polled_identify(1000000, 0) == 0 && ahci_warnings == 0);
    CHECK("with interrupts off, it is refused after five seconds",
          polled_identify(1000000, 1) != 0 && ahci_warnings == 1 && logged_why &&
              same_text(logged_why, "no answer in five seconds with interrupts off"));
    CHECK("with interrupts off, one that answers after a second and a half completes",
          polled_identify(150000, 1) == 0 && ahci_warnings == 0);

    model_reset();
    (void)ahci_select_port();
    (void)ahci_port_start(&ahci_disks[0]);
    moved_bytes = 256;
    ahci_warnings = 0;
    CHECK("a command that moves fewer bytes than asked is refused and logged",
          ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) != 0 &&
              ahci_warnings == 1);
}

/**
 * Check the port lock and a polled command's claim of the port.
 *
 * A request submitted while a polled command has claimed the port is queued
 * and nothing is issued, and the submit gives the lock back; the interrupt
 * leaves the claimed port's status to its caller; the claim's release
 * starts the queued request with the lock held, and the request's interrupt
 * completes it. A second polled command waits for the first's claim to end,
 * and then issues under a claim of its own, with the lock let go.
 */
static void port_lock_rows(void)
{
    static uint8_t page[512], buf[512];
    struct ahci_disk *d = &ahci_disks[0];
    struct block_request r;

    model_reset();
    CHECK("the port lock row starts a port", ahci_select_port() == 0 && ahci_port_start(d) == 0);
    d->dev.sector_count = 1000;
    d->dev.drvdata = d;
    k_memset(&r, 0, sizeof(r));
    r.count = 1;
    r.page = page;
    r.generation = 7;
    d->polling = 1;
    CHECK("a submit beside a claimed port queues the request and issues nothing",
          ahci_submit(&d->dev, &r) == 0 && d->queue_head == &r && !d->active && issued == 0 &&
              !d->lock.locked);
    reg[P0 + P_IS] = 1;
    reg[R_IS] = 1;
    ahci_handler(0);
    CHECK("the interrupt leaves a claimed port's status to its caller",
          reg[P0 + P_IS] == 1 && completed == 0 && !d->lock.locked);
    reg[P0 + P_IS] = 0;
    reg[R_IS] = 0;
    issued_locked = issued_unlocked = 0;
    ahci_release(d);
    CHECK("the release starts the queued request under the port lock",
          d->active == &r && !d->polling && issued_locked == 1 && issued_unlocked == 0 &&
              !d->lock.locked);
    reg[P0 + P_IS] = 1;
    reg[R_IS] = 1;
    ahci_handler(0);
    CHECK("its interrupt completes it", completed == 1 && last_completed == &r &&
                                            last_generation == 7 && last_status == 0 && !d->active);
    d->polling = 1;
    claim_waits = 0;
    claim_release_after = 3;
    issued_locked = issued_unlocked = 0;
    CHECK("a polled command waits out another's claim",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && claim_waits == 3);
    CHECK("and issues under its own claim with the lock let go, then ends the claim",
          issued_unlocked == 1 && issued_locked == 0 && !d->polling && !d->lock.locked);
    claim_release_after = 0;
}

/**
 * Check a polled command's bound on its wait for another's claim: one with
 * interrupts off whose wait outlasts its bound fails with `EIO`, the other
 * claim and the port untouched, having answered other processors' requests
 * at each step of the wait.
 */
static void claim_bound_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = &ahci_disks[0];

    model_reset();
    CHECK("the claim bound row starts a port", ahci_select_port() == 0 && ahci_port_start(d) == 0);
    d->dev.sector_count = 1000;
    d->dev.drvdata = d;
    d->polling = 1;
    claim_waits = 0;
    claim_release_after = AHCI_CMD_STEPS_MASKED + 1;
    issued_locked = issued_unlocked = 0;
    services = 0;
    logged_why = NULL;
    interrupts_masked = 1;
    CHECK("a polled command with interrupts off gives up another's claim at its own bound",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == -EIO &&
              claim_waits == AHCI_CMD_STEPS_MASKED - 1 && logged_why &&
              same_text(logged_why, "another polled command held the port"));
    interrupts_masked = 0;
    CHECK("and leaves the other claim and the port alone, answering requests at each step",
          d->polling && issued_locked == 0 && issued_unlocked == 0 && !d->lock.locked &&
              services == claim_waits);
    d->polling = 0;
    claim_release_after = 0;
}

/**
 * Check how a polled command waits for another's claim. A caller inside a
 * system call with interrupts on sleeps for the port; one with interrupts
 * off spins until the holder ends its claim. The sleep spends the bound's
 * ticks, of which none pass here.
 */
static void claim_wait_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = &ahci_disks[0];

    model_reset();
    CHECK("the claim wait row starts a port", ahci_select_port() == 0 && ahci_port_start(d) == 0);
    d->dev.sector_count = 1000;
    d->dev.drvdata = d;
    cpu_table[0].current = &caller_proc;
    caller_proc.disk_waits = 0;
    d->polling = 1;
    claim_sleeps = 0;
    issued_locked = issued_unlocked = 0;
    in_call = 1;
    CHECK("a caller that can sleep sleeps for another's claim and then issues",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && claim_sleeps == 1 &&
              caller_proc.disk_waits == 1 && issued_unlocked == 1 && !d->polling);
    in_call = 0;
    d->polling = 1;
    issued_locked = issued_unlocked = 0;
    interrupts_masked = 1;
    claim_waits = 0;
    claim_release_after = 3;
    CHECK("one with interrupts off spins until the holder ends its claim and then issues",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && claim_sleeps == 1 &&
              claim_waits == 3 && issued_unlocked == 1 && !d->polling);
    claim_release_after = 0;
    interrupts_masked = 0;
    cpu_table[0].current = 0;
}

/**
 * Check the deadline of a sleeping wait for another's claim. Each sleep
 * passes ten seconds and the port is claimed again before the sleeper runs,
 * so the sleeper's thirty seconds, and one tick, run out at its fourth
 * sleep, with every sleep armed for the same deadline: it fails with `EIO`,
 * the other claim and the port untouched, and its timer is as it was. A
 * sleep of 29.5 seconds that ends with the port free leaves the command
 * the half second that is left, which a command of 0.6 seconds outlasts.
 */
static void claim_deadline_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = &ahci_disks[0];

    model_reset();
    CHECK("the claim deadline row starts a port",
          ahci_select_port() == 0 && ahci_port_start(d) == 0);
    d->dev.sector_count = 1000;
    d->dev.drvdata = d;
    cpu_table[0].current = &caller_proc;
    caller_proc.wakeup_tick = 7;
    d->polling = 1;
    claim_sleeps = 0;
    issued_locked = issued_unlocked = 0;
    logged_why = NULL;
    in_call = 1;
    ticks_now = 1000;
    sleep_ticks = 10u * TICK_HZ;
    sleep_reclaims = 100;
    CHECK("a sleeper the port is claimed from again and again gives up at its deadline",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == -EIO &&
              claim_sleeps == 4 &&
              slept_due == 1000 + AHCI_CMD_STEPS * AHCI_CMD_POLL_US / AHCI_TICK_US + 1 &&
              logged_why && same_text(logged_why, "another polled command held the port"));
    CHECK("and leaves the other claim, the port and its own timer alone",
          d->polling && issued_locked == 0 && issued_unlocked == 0 && !d->lock.locked &&
              caller_proc.wakeup_tick == 7);
    sleep_reclaims = 0;
    ticks_now = 1000;
    sleep_ticks = 29500u * TICK_HZ / 1000u;
    claim_sleeps = 0;
    complete_after = 60000;
    logged_why = NULL;
    CHECK("a sleep that takes most of the bound leaves the command only the rest",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == -EIO &&
              claim_sleeps == 1 && !d->polling && logged_why &&
              same_text(logged_why, "no answer in thirty seconds"));
    complete_after = 0;
    pending_reads = 0;
    sleep_ticks = 0;
    ticks_now = 0;
    in_call = 0;
    caller_proc.wakeup_tick = 0;
    cpu_table[0].current = 0;
}

/**
 * Check a wait for the claim of a caller that waits for the port to recover,
 * which may take longer than any bound: with interrupts on the wait goes on,
 * spinning or in its sleeps, until the claim ends, and the command then runs;
 * with them off it ends at its own five seconds.
 */
static void claim_recovery_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d;
    int way;

    for (way = 0; way < 3; way++) {
        d = silent_port(0);
        if (!d) {
            return;
        }
        command_completes = 1;
        d->polling = d->down = 1;
        claim_waits = claim_sleeps = 0;
        claim_release_after = way == 0 ? 2 * AHCI_CMD_STEPS + 1000 : 0;
        cpu_table[0].current = &caller_proc;
        in_call = way == 1;
        ticks_now = 1000;
        sleep_ticks = 10u * TICK_HZ;
        sleep_reclaims = way == 1 ? 9 : 0;
        interrupts_masked = way == 2;
        CHECK("a command outwaits the recovery that another one waits for, but with interrupts off",
              ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0) ==
                  (way == 2 ? -EIO : 0));
        CHECK("which it does by its own way of waiting",
              claim_sleeps == (way == 1 ? 10u : 0u) && d->polling == (way == 2));
        interrupts_masked = claim_release_after = 0;
        in_call = d->polling = d->down = 0;
        sleep_ticks = ticks_now = 0;
        cpu_table[0].current = 0;
    }
}

/** A concurrent block_flush samples its skip condition while PxCI is set. */
static void check_flush_pending(void)
{
    CHECK("a concurrent flush sees pending writes while the command runs",
          !block_flush_skips(&ahci_disks[0].dev));
}

/** A failed polled flush keeps pending writes until a successful retry. */
static void polled_flush_pending(void)
{
    struct ahci_disk *d = &ahci_disks[0];
    block_device_t *dev = &d->dev;

    model_reset();
    CHECK("the pending flush row starts a port",
          ahci_select_port() == 0 && ahci_port_start(d) == 0);
    dev->flags = BLOCK_WRITE_THROUGH;
    dev->flush = ahci_flush_submit;
    dev->drvdata = d;
    dev->unflushed = 1;
    fatal_status = 2;
    command_completes = 0;
    on_command_pending = check_flush_pending;
    CHECK("the failed polled flush leaves the write pending",
          ahci_flush_now(dev) == -EIO && !block_flush_skips(dev));
    CHECK("the skip condition was sampled during the failed command", !on_command_pending);

    fatal_status = 0;
    command_completes = 1;
    reg[P0 + P_TFD] = 0;
    complete_after = 2;
    on_command_pending = check_flush_pending;
    CHECK("a successful polled flush leaves no write pending",
          ahci_flush_now(dev) == 0 && block_flush_skips(dev));
    CHECK("the skip condition was sampled during the successful command", !on_command_pending);
}

/* The queued commands the model holds in flight, a bit a tag, with each
   one's command and first sector; the queued commands issued wrong: a tag
   that is not the slot, a header that is not the slot's 32 bytes of the
   list, a PxSACT bit not set before PxCI's, or a tag already held; and the
   commands that ran alone while queued ones were in flight. */
static uint32_t ncq_held;
static uint8_t ncq_op[AHCI_TAGS];
static uint32_t ncq_lba[AHCI_TAGS];
static unsigned ncq_bad, alone_beside;
/* The commands run alone, by their command byte, in order. */
static uint8_t alone_ops[16];
static unsigned alone_count;
/* The sector of the request the device fails when it runs alone, the tag of
   the queued command it failed whose log has not been read, or -1, whether
   the device has no such log and fails READ LOG EXT, as QEMU's does, and
   the reads of PxSACT after which the queued commands end, 0 for never. */
static uint32_t fail_lba;
/* The error register of the commands the device fails: a sector it cannot read,
   unless a row says otherwise. */
static uint8_t ncq_error;
static int ncq_failed_tag, ncq_no_log;
static unsigned sact_end_after;
static struct block_request ncq_req[12];
static uint8_t ncq_page[12][4096];

/** The little-endian word at `p`. */
static uint32_t le32_at(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/** The low 32 bits of the LBA in the register FIS `fis`. */
static uint32_t fis_lba(const volatile uint8_t *fis)
{
    return (uint32_t)fis[4] | (uint32_t)fis[5] << 8 | (uint32_t)fis[6] << 16 |
           (uint32_t)fis[8] << 24;
}

/**
 * The command issued in `slot`, as the controller reads it: the slot's
 * 32-byte header in the command list and the FIS of the table it names. A
 * queued command, READ or WRITE FPDMA QUEUED, is held and checked, and 1 is
 * returned, so that it stays in flight. Any other command is recorded in
 * `alone_ops`, counted in `alone_beside` when queued ones are in flight, and
 * left to `ncq_alone_done`, with 0 returned.
 */
static int ncq_issue(uint32_t slot)
{
    struct ahci_disk *d = &ahci_disks[0];
    const volatile uint8_t *h = d->cmdlist + slot * 32u;
    const volatile uint8_t *fis = d->cmdtable[slot];
    uint64_t table = virt_to_phys(d->cmdtable[slot]);

    if (fis[2] != ATA_READ_FPDMA && fis[2] != ATA_WRITE_FPDMA) {
        if (reg[P0 + P_SACT] || ncq_held) {
            alone_beside++;
        }
        if (alone_count < 16) {
            alone_ops[alone_count] = fis[2];
        }
        alone_count++;
        return 0;
    }
    if (le32_at(h + 8) != (uint32_t)table || le32_at(h + 12) != (uint32_t)(table >> 32) ||
        (uint32_t)(fis[12] >> 3) != slot || !(reg[P0 + P_SACT] & (1u << slot)) ||
        (ncq_held & (1u << slot)) || slot >= AHCI_TAGS) {
        ncq_bad++;
        return 1;
    }
    ncq_held |= 1u << slot;
    ncq_op[slot] = fis[2];
    ncq_lba[slot] = fis_lba(fis);
    return 1;
}

/**
 * A command that runs alone completes, in slot 0: the header's byte count
 * is the command's, and the status of the D2H FIS has ERR for a transfer at
 * `fail_lba`, whose error is `ncq_error`. READ LOG EXT of page 10h writes the
 * log of the failed queued command into the driver's buffer, its tag, status
 * 0x41 and the same error, and clears the device's error; with `ncq_no_log` it
 * fails.
 */
static void ncq_alone_done(void)
{
    struct ahci_disk *d = &ahci_disks[0];
    volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)d->cmdlist;
    const volatile uint8_t *fis = d->cmdtable[0];
    uint32_t count = (uint32_t)fis[12] | (uint32_t)fis[13] << 8;

    hdr->prdbc = fis[2] == ATA_IDENTIFY ? 512u : count * 512u;
    d->recv_fis[AHCI_RFIS_STATUS] = 0x50;
    d->recv_fis[AHCI_RFIS_STATUS + 1] = ncq_error;
    if ((fis[2] == ATA_READ_DMA_EXT || fis[2] == ATA_WRITE_DMA_EXT) && fis_lba(fis) == fail_lba) {
        d->recv_fis[AHCI_RFIS_STATUS] = 0x41;
    }
    if (fis[2] == ATA_READ_LOG_EXT && ncq_no_log) {
        d->recv_fis[AHCI_RFIS_STATUS] = 0x41;
    } else if (fis[2] == ATA_READ_LOG_EXT && fis[4] == ATA_LOG_NCQ && ncq_failed_tag >= 0) {
        d->logbuf[0] = (uint8_t)ncq_failed_tag;
        d->logbuf[2] = 0x41;
        d->logbuf[3] = ncq_error;
        ncq_failed_tag = -1;
        reg[P0 + P_TFD] = 0x50;
    }
}

/** End the queued commands of `tags`, as a Set Device Bits FIS does: their
 *  bits leave PxSACT, and PxIS.SDBS and the port's bit of IS are set. */
static void model_ncq_end(uint32_t tags)
{
    ncq_held &= ~tags;
    reg[P0 + P_SACT] &= ~tags;
    reg[P0 + P_IS] |= AHCI_PxIS_SDBS;
    reg[R_IS] |= 1u;
}

/** Fail the queued command of `tag`, as a device does: every queued command
 *  is aborted with PxSACT left as it was, the task file has ERR, and
 *  PxIS.TFES is set. */
static void model_ncq_fail(int tag)
{
    ncq_failed_tag = tag;
    ncq_held = 0;
    reg[P0 + P_TFD] = 0x41;
    reg[P0 + P_IS] |= AHCI_PxIS_TFES;
    reg[R_IS] |= 1u;
}

/** Fail the queued command of `tag` as QEMU does: the others stay in flight,
 *  every bit stays in PxSACT, the task file has ERR, and PxIS.TFES is set;
 *  the device keeps no log of it. */
static void model_qemu_fail(int tag)
{
    ncq_no_log = 1;
    ncq_held &= ~(1u << tag);
    reg[P0 + P_TFD] = 0x41;
    reg[P0 + P_IS] |= AHCI_PxIS_TFES;
    reg[R_IS] |= 1u;
}

/** A COMRESET: the device drops every queued command, as QEMU's port reset
 *  ends each. */
static void ncq_comreset(void)
{
    ncq_held = 0;
}

/** A read of PxSACT: the queued commands end at the `sact_end_after`th. */
static void ncq_sact_read(void)
{
    if (sact_end_after && --sact_end_after == 0) {
        model_ncq_end(ncq_held);
    }
}

/** A read of 8 sectors at `lba`, or a write with `flags`, as request `i`,
 *  generation 100 + `i`. */
static struct block_request *ncq_request(int i, uint32_t lba, int write, uint32_t flags)
{
    struct block_request *r = &ncq_req[i];

    k_memset(r, 0, sizeof(*r));
    r->lba = lba;
    r->count = 8;
    r->write = write;
    r->flags = flags;
    r->page = ncq_page[i];
    r->generation = 100u + (uint32_t)i;
    gen_status[r->generation % 64] = 1;
    gen_answers[r->generation % 64] = 0;
    return r;
}

/** Submit request `i` on port 0. */
static int ncq_submit(int i, uint32_t lba, int write, uint32_t flags)
{
    return ahci_submit(&ahci_disks[0].dev, ncq_request(i, lba, write, flags));
}

/** Whether request `i` was answered once, with `status`. */
static int ncq_answered(int i, int status)
{
    uint32_t g = (100u + (uint32_t)i) % 64;

    return gen_answers[g] == 1 && gen_status[g] == status;
}

/** Port 0 of a controller with NCQ, started, its disk on its interrupt with
 *  eight queued commands at once, and the model holding queued commands;
 *  NULL when the port does not start. */
static struct ahci_disk *ncq_port(void)
{
    struct ahci_disk *d = &ahci_disks[0];

    model_reset();
    reg[R_CAP] |= AHCI_CAP_SNCQ;
    on_queued_issue = ncq_issue;
    on_command_issued = ncq_alone_done;
    on_sact_read = ncq_sact_read;
    on_comreset = ncq_comreset;
    immediate_interrupt = 1;
    ncq_held = 0;
    ncq_bad = alone_beside = alone_count = 0;
    queued_most = queued_errors = 0;
    fail_lba = 0xFFFFFFFFu;
    ncq_error = 0x40;
    ncq_failed_tag = -1;
    ncq_no_log = 0;
    logged_tag = -1;
    sact_end_after = 0;
    drains = 0;
    if (ahci_select_port() != 0 || ahci_port_start(d) != 0) {
        return 0;
    }
    d->dev.sector_count = 1u << 20;
    d->dev.drvdata = d;
    d->dev.flags = BLOCK_WRITE_THROUGH | BLOCK_FRAMES;
    d->dev.unflushed = 0;
    d->depth = AHCI_TAGS;
    d->sactive = 0;
    d->alone = 0;
    d->active = 0;
    d->flushing = 0;
    d->polling = 0;
    d->dead = 0;
    d->queue_head = d->queue_tail = 0;
    return d;
}

/**
 * Check the depth a disk queues at: the least of the device's, the
 * controller's slots and eight; none without SNCQ, without NCQ in IDENTIFY,
 * at a depth of one or under `rach2.noncq`; and none for the models and
 * firmware of Linux's quirks, the ATI-only ones only on an ATI controller,
 * whose patterns' `*` and `[...]` match as Linux's `glob_match` does.
 */
static void ncq_depth_rows(void)
{
    struct ahci_disk *d = &ahci_disks[0];

    model_reset();
    reg[R_CAP] |= AHCI_CAP_SNCQ;
    ahci_idbuf[ATA_ID_QUEUE_DEPTH] = 31;
    ahci_idbuf[ATA_ID_SATA_CAP] = 0x0106;
    ahci_pci.vendor_id = 0x8086;
    model_text = "Samsung SSD 870 EVO 1TB";
    rev_text = "SVT02B6Q";
    CHECK("a disk with NCQ on a controller with it queues eight", ahci_ncq_depth(d) == 8);
    ahci_pci.vendor_id = 0x1002;
    CHECK("the same disk on an ATI controller runs one at a time", ahci_ncq_depth(d) == 0);
    ahci_pci.vendor_id = 0x8086;
    model_text = "ST3320613AS";
    rev_text = "SD15";
    CHECK("a model and firmware whose queuing Linux does not use run one at a time",
          ahci_ncq_depth(d) == 0);
    rev_text = "SD14";
    CHECK("and another firmware of the model queues", ahci_ncq_depth(d) == 8);
    model_text = "ST3640623AS";
    rev_text = "SD19";
    CHECK("a character of a pattern's set matches", ahci_ncq_depth(d) == 0);
    model_text = "ST3640723AS";
    CHECK("and one outside it does not", ahci_ncq_depth(d) == 8);
    model_text = "Maxtor 6L250S0";
    rev_text = "BANC1G10";
    CHECK("a pattern's star matches a run of characters", ahci_ncq_depth(d) == 0);
    model_text = "QEMU HARDDISK";
    rev_text = "2.5+";
    reg[R_CAP] = (reg[R_CAP] & ~(AHCI_CAP_NCS_MASK << AHCI_CAP_NCS_SHIFT)) | (3u << 8);
    CHECK("a controller's four slots hold the depth to four", ahci_ncq_depth(d) == 4);
    reg[R_CAP] = (reg[R_CAP] | (31u << 8)) & ~AHCI_CAP_SNCQ;
    CHECK("a controller without SNCQ runs one at a time", ahci_ncq_depth(d) == 0);
    reg[R_CAP] |= AHCI_CAP_SNCQ;
    ahci_idbuf[ATA_ID_QUEUE_DEPTH] = 0;
    CHECK("a device queue of one is no queuing", ahci_ncq_depth(d) == 0);
    ahci_idbuf[ATA_ID_QUEUE_DEPTH] = 31;
    ahci_idbuf[ATA_ID_SATA_CAP] = 0x0006;
    CHECK("a device without NCQ runs one at a time", ahci_ncq_depth(d) == 0);
    ahci_idbuf[ATA_ID_SATA_CAP] = 0xFFFF;
    CHECK("a word 76 of all ones is no NCQ", ahci_ncq_depth(d) == 0);
    ahci_idbuf[ATA_ID_SATA_CAP] = 0x0106;
    token_on = "rach2.noncq";
    CHECK("rach2.noncq runs it one at a time", ahci_ncq_depth(d) == 0);
    token_on = 0;
    CHECK("and without it the disk queues", ahci_ncq_depth(d) == 8);
    model_text = rev_text = "";
}

/**
 * Check the end of the ten queued reads ncq_issue_rows started: tags that
 * end out of order complete their own requests and go to the requests that
 * waited, oldest first, and none runs alone beside them.
 */
static void ncq_complete_rows(struct ahci_disk *d)
{
    int i, each = 1;

    model_ncq_end(0x24u);
    ahci_handler(0);
    CHECK("two tags that end out of order complete their own requests",
          completed == 2 && ncq_answered(2, 0) && ncq_answered(5, 0) && ncq_answered(0, 1) == 0);
    CHECK("and the waiting reads take those tags, oldest first",
          d->sactive == 0xFFu && ncq_held == 0xFFu && ncq_lba[2] == 9000u && ncq_lba[5] == 10000u &&
              !d->queue_head && ncq_bad == 0);
    model_ncq_end(0xFFu);
    ahci_handler(0);
    for (i = 0; i < 10; i++) {
        each &= ncq_answered(i, 0);
    }
    CHECK("every read is answered once, and none ran alone beside the queued",
          each && completed == 10 && d->sactive == 0 && alone_count == 0 && reg[P0 + P_IS] == 0 &&
              reg[R_IS] == 0);
}

/**
 * Check queued reads: eight in flight at once, each READ FPDMA QUEUED in
 * the slot of its tag with its own header and PxSACT set first, and the
 * rest waiting; ncq_complete_rows then ends them.
 */
static void ncq_issue_rows(void)
{
    struct ahci_disk *d = ncq_port();
    uint32_t t;
    int i, each = 1;

    CHECK("the queued issue row starts a port", d != 0);
    if (!d) {
        return;
    }
    for (i = 0; i < 10; i++) {
        (void)ncq_submit(i, 1000u * (uint32_t)(i + 1), 0, 0);
    }
    for (t = 0; t < AHCI_TAGS; t++) {
        each &= ncq_op[t] == ATA_READ_FPDMA && ncq_lba[t] == 1000u * (t + 1);
    }
    CHECK("eight reads are in flight, each in its tag's slot with its own header",
          d->sactive == 0xFFu && ncq_held == 0xFFu && reg[P0 + P_SACT] == 0xFFu &&
              reg[P0 + P_CI] == 0 && ncq_bad == 0 && queued_most == 8);
    CHECK("each READ FPDMA QUEUED at its own sector, the other two waiting",
          each && d->queue_head == &ncq_req[8] && d->queue_tail == &ncq_req[9] && completed == 0);
    ncq_complete_rows(d);
}

/**
 * Check the order of transfers of one sector: a write that shares a sector
 * with a queued read waits for it, and the requests behind it wait too; a
 * read of a sector a queued write holds waits for the write; requests that
 * share none go beside; and a queued write marks the disk unflushed.
 */
static void ncq_order_rows(void)
{
    struct ahci_disk *d = ncq_port();

    CHECK("the order row starts a port", d != 0);
    if (!d) {
        return;
    }
    (void)ncq_submit(0, 100, 0, 0);
    (void)ncq_submit(1, 104, 1, BLOCK_REQ_NOFLUSH);
    (void)ncq_submit(2, 5000, 0, 0);
    CHECK("a write of a sector a queued read holds waits, with the read behind it",
          ncq_held == 0x1u && d->queue_head == &ncq_req[1] && d->queue_tail == &ncq_req[2]);
    model_ncq_end(0x1u);
    ahci_handler(0);
    CHECK("once the read ends the write goes queued, and the read behind it beside it",
          ncq_held == 0x3u && ncq_op[0] == ATA_WRITE_FPDMA && ncq_lba[0] == 104u &&
              ncq_op[1] == ATA_READ_FPDMA && ncq_lba[1] == 5000u && !d->queue_head);
    (void)ncq_submit(3, 110, 0, 0);
    CHECK("a read of a sector a queued write holds waits for it",
          ncq_held == 0x3u && d->queue_head == &ncq_req[3]);
    model_ncq_end(0x1u);
    ahci_handler(0);
    CHECK("the queued write marks the disk unflushed, and the read goes in its tag",
          ncq_answered(1, 0) && d->dev.unflushed && ncq_held == 0x3u && ncq_lba[0] == 110u);
    model_ncq_end(0x3u);
    ahci_handler(0);
    CHECK("all four are answered and none ran alone",
          completed == 4 && ncq_answered(3, 0) && alone_count == 0 && ncq_bad == 0);
}

/**
 * Check a write that owes a flush: it waits at the head while any queued
 * command is in flight, with the read behind it, then runs alone as WRITE
 * DMA EXT and its FLUSH CACHE EXT, which clears the unflushed mark; then the
 * read behind it goes queued.
 */
static void ncq_flush_rows(void)
{
    struct ahci_disk *d = ncq_port();

    CHECK("the flush row starts a port", d != 0);
    if (!d) {
        return;
    }
    d->dev.unflushed = 1;
    (void)ncq_submit(0, 100, 0, 0);
    (void)ncq_submit(1, 200, 0, 0);
    (void)ncq_submit(2, 300, 1, 0);
    (void)ncq_submit(3, 400, 0, 0);
    CHECK("a write that owes a flush waits behind the queued reads, with the read behind it",
          ncq_held == 0x3u && d->queue_head == &ncq_req[2] && !d->active);
    model_ncq_end(0x1u);
    ahci_handler(0);
    CHECK("it waits while any queued command is in flight",
          ncq_held == 0x2u && d->queue_head == &ncq_req[2] && !d->active && alone_count == 0);
    model_ncq_end(0x2u);
    ahci_handler(0);
    CHECK("then it runs alone as WRITE DMA EXT",
          d->active == &ncq_req[2] && alone_count == 1 && alone_ops[0] == ATA_WRITE_DMA_EXT);
    ahci_handler(0);
    CHECK("and its flush follows alone",
          d->flushing && alone_count == 2 && alone_ops[1] == ATA_FLUSH_EXT && completed == 2);
    ahci_handler(0);
    CHECK("the write is answered after its flush, which clears the unflushed mark",
          ncq_answered(2, 0) && !d->active && !d->dev.unflushed);
    CHECK("and the read behind it goes queued",
          ncq_held == 0x1u && ncq_lba[0] == 400u && alone_beside == 0 && ncq_bad == 0);
}

/**
 * Check a queued command the device fails once: the port's recovery reads
 * the device's error log, which names the tag, whose request ends with EIO
 * and never runs again, while the other requests in flight run again alone,
 * oldest first, and end well; then the disk queues again.
 */
static void ncq_error_rows(void)
{
    struct ahci_disk *d = ncq_port();
    unsigned resets = p0_resets;
    int i;

    CHECK("the error row starts a port", d != 0);
    if (!d) {
        return;
    }
    for (i = 0; i < 4; i++) {
        (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 0, 0);
    }
    model_ncq_fail(1);
    ahci_handler(0);
    CHECK("the failure reads the device's error log, and the tag it names ends with EIO",
          queued_errors == 1 && logged_tag == 1 && ncq_failed_tag == -1 && alone_count >= 1 &&
              alone_ops[0] == ATA_READ_LOG_EXT && completed == 1 && ncq_answered(1, -EIO));
    CHECK("and the other requests in flight run again alone, oldest first",
          d->active == &ncq_req[0] && alone_count == 2 && alone_ops[1] == ATA_READ_DMA_EXT &&
              d->alone == 2 && d->sactive == 0 && reg[P0 + P_SACT] == 0 && p0_resets == resets);
    for (i = 0; i < 3; i++) {
        ahci_handler(0);
    }
    CHECK("they end well, and the failed one never ran again",
          ncq_answered(0, 0) && ncq_answered(2, 0) && ncq_answered(3, 0) && completed == 4 &&
              alone_count == 4 && d->alone == 0 && !d->active);
    (void)ncq_submit(4, 500, 0, 0);
    CHECK("the next read goes queued again",
          ncq_held == 0x1u && d->sactive == 0x1u && alone_beside == 0 && ncq_bad == 0);
}

/**
 * Check a queued command failed by a device with no error log, as QEMU's,
 * which goes on with the other queued commands: the port is reset, which
 * ends them, every request in flight runs again alone, oldest first, and the
 * disk queues again. The one that the device fails again ends with EIO, and it
 * alone.
 */
static void ncq_nolog_rows(void)
{
    struct ahci_disk *d = ncq_port();
    unsigned resets = p0_resets;
    int i;

    CHECK("the no-log row starts a port", d != 0);
    if (!d) {
        return;
    }
    for (i = 0; i < 4; i++) {
        (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 1, BLOCK_REQ_NOFLUSH);
    }
    model_ncq_end(0x1u);
    model_qemu_fail(2);
    fail_lba = 300;
    ahci_warnings = 0;
    ahci_handler(0);
    CHECK("a tag that ended before the failure ends well",
          ncq_answered(0, 0) && queued_errors == 1 && alone_ops[0] == ATA_READ_LOG_EXT);
    CHECK("the failure with no log resets the port, which ends the queued commands",
          p0_resets == resets + 1 && ncq_held == 0 && d->sactive == 0 && ahci_warnings == 3 &&
              (reg[P0 + P_CMD] & CMD_ST));
    CHECK("and every request in flight runs again alone, once the disk has said which it is",
          completed == 1 && d->active == &ncq_req[1] && d->alone == 2 && alone_count == 3 &&
              alone_ops[1] == ATA_IDENTIFY && alone_ops[2] == ATA_WRITE_DMA_EXT);
    for (i = 0; i < 3; i++) {
        ahci_handler(0);
    }
    CHECK("the one that the device fails again ends with EIO, and it alone",
          ncq_answered(1, 0) && ncq_answered(2, -EIO) && ncq_answered(3, 0) && completed == 4 &&
              alone_count == 5 && d->alone == 0 && !d->active && !d->queue_head);
    (void)ncq_submit(4, 500, 0, 0);
    CHECK("the next read goes queued again, and only the log's read ran beside queued ones",
          ncq_held == 0x1u && d->sactive == 0x1u && alone_beside == 1 && ncq_bad == 0);
}

/** Check that the read and the write that `ncq_drain_rows` had taken back run
 *  again on `d`, one at a time, and end well. */
static void ncq_drained_again(const struct ahci_disk *d)
{
    CHECK("then they run again alone",
          d->active == &ncq_req[3] && d->alone == 1 && alone_ops[3] == ATA_READ_DMA_EXT);
    ahci_handler(0);
    ahci_handler(0);
    CHECK("and end well", ncq_answered(3, 0) && ncq_answered(4, 0) && completed == 5 &&
                              alone_ops[4] == ATA_WRITE_DMA_EXT && d->dev.unflushed &&
                              alone_beside == 0);
}

/**
 * Check a polled command on a disk with queued commands in flight: it
 * finishes them first, counted as a drain, then runs alone; and queued
 * commands that have not ended after the drain's five seconds are taken back,
 * once the link is reset, which ends them in the device, so that the polled
 * command runs with none in flight, and then run again alone and end well.
 */
static void ncq_drain_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = ncq_port();
    unsigned resets = p0_resets;

    CHECK("the drain row starts a port", d != 0);
    if (!d) {
        return;
    }
    (void)ncq_submit(0, 100, 0, 0);
    (void)ncq_submit(1, 200, 1, BLOCK_REQ_NOFLUSH);
    (void)ncq_submit(2, 300, 0, 0);
    sact_end_after = 3;
    CHECK("a polled command finishes the queued commands first, then runs alone",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && completed == 3 &&
              ncq_answered(1, 0) && drains == 1 && d->sactive == 0 && alone_beside == 0 &&
              alone_count == 1 && alone_ops[0] == ATA_IDENTIFY);
    (void)ncq_submit(3, 400, 0, 0);
    (void)ncq_submit(4, 500, 1, BLOCK_REQ_NOFLUSH);
    ahci_warnings = 0;
    CHECK("queued commands still out after the drain's bound are taken back, not failed",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && completed == 3 &&
              d->sactive == 0 && ahci_warnings == 2 && drains == 2);
    CHECK("the link is reset first, so none is in flight beside the polled command",
          p0_resets == resets + 1 && ncq_held == 0 && alone_beside == 0 && alone_count == 4 &&
              alone_ops[1] == ATA_IDENTIFY && alone_ops[2] == ATA_IDENTIFY &&
              (reg[P0 + P_CMD] & CMD_ST));
    ncq_drained_again(d);
}

static uint8_t silent_page[512]; /* the late rows' buffer */

/** The write of a sector that the late rows submit to the silent port `d` at
 *  tick 1000, or a flush alone. */
static void late_submit(struct ahci_disk *d, int flush)
{
    active_request.lba = 5;
    active_request.write = !flush;
    active_request.page = silent_page;
    ticks_now = 1000;
    completed = 0;
    (void)(flush ? ahci_flush_submit(&d->dev, &active_request)
                 : ahci_submit(&d->dev, &active_request));
}

/** End the `n`th period of the late rows' request, of which the pool tells the
 *  disk `d`. */
static int late_period(struct ahci_disk *d, uint32_t n)
{
    active_request.periods = n;
    return ahci_late(&d->dev);
}

/** Whether the periods of the late rows' request have begun twice since they
 * had
 *  `begun` times: as a reset took it back, and as it was sent again. */
static int begun_again(unsigned begun)
{
    return sent_requests == begun + 2 && last_sent == &active_request;
}

/** Raise port 0's interrupt for the command that has left the slot. */
static void late_answer(void)
{
    reg[P0 + P_CI] = 0;
    reg[P0 + P_TFD] = 0x50;
    ((volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist)->prdbc =
        ahci_disks[0].cmdtable[0][2] == ATA_FLUSH_EXT ? 0 : 512;
    reg[P0 + P_IS] |= 1;
    reg[R_IS] |= 1;
    ahci_handler(0);
}

/** Complete IDENTIFY, the first command after a reset, and no other. */
static void identify_only(void)
{
    complete_command();
    command_completes = 0;
}

/**
 * Check a healthy disk that is slow: a read, a write or a flush that takes it
 * 28, 31, 58, 61 or 88 seconds each time it is sent ends well and once. The
 * link is reset only for a command that has been out for 30 seconds, a flush 60
 * and a command that runs again 30 more each time, and the port is kept.
 */
static void slow_disk_rows(void)
{
    static const unsigned after[5] = {28, 31, 58, 61, 88};
    static const unsigned resets[2][5] = {{0, 1, 1, 2, 2}, {0, 0, 0, 1, 1}};
    unsigned i, s, periods;
    int told = 0;

    for (i = 0; i < 15; i++) {
        struct ahci_disk *d = silent_port(1);
        unsigned kind = i / 5;

        if (!d) {
            return;
        }
        active_request.write = kind == 1;
        active_request.flags = kind == 2 ? BLOCK_REQ_FLUSH : BLOCK_REQ_NOFLUSH;
        active_request.page = silent_page;
        d->dev.unflushed = kind == 2;
        ticks_now = 1000;
        on_comreset = device_revived;
        on_command_issued = identify_only;
        completed = 0;
        periods = 0;
        (void)ahci_submit(&d->dev, &active_request);
        for (s = 1; s < after[i % 5]; s++) {
            unsigned was = p0_resets;

            ticks_now += TICK_HZ;
            if (s % 30 == 0) {
                told += late_period(d, ++periods);
                s = p0_resets == was ? s : 0;
            }
        }
        CHECK("a slow command is waited for, and its flush owed",
              told == 0 && completed == 0 && d->active == &active_request &&
                  p0_resets == resets[kind == 2][i % 5] && d->dev.unflushed == (kind == 2));
        late_answer();
        CHECK("and ends well, once, on a port that has all its resets again",
              completed == 1 && last_status == 0 && !d->active && !d->dead && d->resets == 0 &&
                  p0_resets == resets[kind == 2][i % 5] && d->dev.unflushed == (kind == 1));
    }
}

/** Check that the end of a request's period makes up for an interrupt that was
 *  lost, and for a command that was not issued. */
static void late_lost_rows(void)
{
    struct ahci_disk *d = silent_port(1);

    if (!d) {
        return;
    }
    d->polling = 1;
    late_submit(d, 0);
    d->polling = 0;
    command_completes = 1;
    (void)ahci_late(&d->dev);
    CHECK("a request no command was issued for is started", d->active == &active_request);
    reg[P0 + P_IS] |= 1;
    (void)ahci_late(&d->dev);
    CHECK("a command whose interrupt was lost goes on to its flush",
          d->active == &active_request && d->flushing && completed == 0);
    reg[P0 + P_IS] |= 1;
    (void)ahci_late(&d->dev);
    CHECK("and ends well with no reset",
          completed == 1 && last_status == 0 && !d->active && p0_resets == 0);
}

/**
 * Check a command with no answer on a port that runs one at a time. It is
 * waited for until it has been out for 30 seconds, and a flush for 60, less the
 * second that a period may be early; then the link is reset and the command
 * runs again and ends well, and what a flush covers is owed until then.
 */
static void late_alone_rows(void)
{
    unsigned begun;
    int flush;

    for (flush = 0; flush < 2; flush++) {
        struct ahci_disk *d = silent_port(1);

        if (!d) {
            return;
        }
        on_comreset = device_revived;
        d->dev.unflushed = 1;
        late_submit(d, flush);
        ticks_now += (flush ? 59 : 29) * TICK_HZ - 1;
        (void)late_period(d, flush ? 2 : 1);
        CHECK("a command is waited for until it has been out for its time",
              p0_resets == 0 && d->active == &active_request && completed == 0);
        ticks_now++;
        d->polling = 1;
        (void)ahci_late(&d->dev);
        CHECK("and longer on a port that a polled command has claimed", p0_resets == 0);
        d->polling = 0;
        begun = sent_requests;
        (void)ahci_late(&d->dev);
        CHECK("then its link is reset, and its periods begin again as it waits and as it is sent",
              begun_again(begun));
        CHECK("and it runs again",
              p0_resets == 1 && busy_starts == 0 && d->active == &active_request &&
                  completed == 0 && d->dev.unflushed &&
                  d->cmdtable[0][2] == (flush ? ATA_FLUSH_EXT : ATA_WRITE_DMA_EXT));
        late_answer();
        if (!flush) {
            late_answer();
        }
        CHECK("and ends well, once", completed == 1 && last_completed == &active_request &&
                                         last_status == 0 && !d->active && !d->queue_head &&
                                         d->alone == 0 && !d->dev.unflushed && d->resets == 0);
    }
}

/**
 * Check the request after the one that a silent device let end with EIO on
 * `d`'s port, at the third reset: it ends so at the sixth, which gives the port
 * up, since no command ended between them. One that comes later ends with EIO
 * at once, with no reset more.
 */
static void late_silent_next(struct ahci_disk *d)
{
    static struct block_request next;
    unsigned i;

    next = active_request;
    next.again = 0;
    next.periods = 0;
    (void)ahci_submit(&d->dev, &next);
    for (i = 1; i <= 2; i++) {
        ticks_now += i * 30 * TICK_HZ;
        next.periods += i;
        (void)ahci_late(&d->dev);
        CHECK("the next request runs again after the fourth reset and the fifth",
              p0_resets == 3 + i && !d->dead && completed == 1 && d->active == &next);
    }
    ticks_now += 90 * TICK_HZ;
    next.periods += 3;
    (void)ahci_late(&d->dev);
    CHECK("the sixth reset in a row gives the port up, and the request ends with EIO",
          p0_resets == 6 && d->dead && completed == 2 && last_completed == &next &&
              last_status == -EIO && !d->active);
    issued = 0;
    next.again = 0;
    (void)ahci_submit(&d->dev, &next);
    ticks_now += 300 * TICK_HZ;
    (void)ahci_late(&d->dev);
    CHECK("a later one ends at once, with nothing sent and no reset",
          completed == 3 && last_status == -EIO && issued == 0 && p0_resets == 6);
    d->dead = 0;
}

/**
 * Check a device that comes back from each reset and still answers nothing, on
 * a link at its lowest speed: its command runs three times, for 30, 60 and 90
 * seconds, and at the third reset ends with EIO, once.
 */
static void late_silent_rows(void)
{
    struct ahci_disk *d = silent_port(1);

    if (!d) {
        return;
    }
    on_comreset = device_revived;
    on_command_issued = identify_only;
    d->spd = d->speed = 1;
    late_submit(d, 0);
    ticks_now += 30 * TICK_HZ;
    (void)late_period(d, 1);
    CHECK("the command of a silent device runs again",
          p0_resets == 1 && completed == 0 && d->active == &active_request && !d->dead);
    ticks_now += 30 * TICK_HZ;
    (void)late_period(d, 2);
    CHECK("and is waited for longer", p0_resets == 1 && d->active == &active_request);
    ticks_now += 30 * TICK_HZ;
    (void)late_period(d, 3);
    CHECK("then it runs a third time",
          p0_resets == 2 && completed == 0 && d->active == &active_request && !d->dead);
    ticks_now += 60 * TICK_HZ;
    (void)late_period(d, 5);
    CHECK("which is waited for longer still", p0_resets == 2 && d->active == &active_request);
    ticks_now += 30 * TICK_HZ;
    (void)late_period(d, 6);
    CHECK("it runs no fourth time, and ends with EIO once",
          p0_resets == 3 && completed == 1 && last_completed == &active_request &&
              last_status == -EIO && !d->active && !d->queue_head && !d->dead);
    late_silent_next(d);
}

/** Whether port 0's device, away or silent, has had its time after a reset, and
 *  no more than a second over it: run the looks, which come with no period's
 *  end, until its link is reset again or the port is given up. */
static int away_over(struct ahci_disk *d)
{
    uint64_t from = ticks_now;
    unsigned resets = p0_resets;
    const uint32_t time = d->questioned ? ahci_name_ticks[d->unnamed] : ahci_away_ticks[d->away];

    while (d->down && p0_resets == resets && look_in != 0) {
        ticks_now += look_in;
        look_in = 0;
        ahci_look_run();
    }
    return ticks_now - from >= time && ticks_now - from <= time + TICK_HZ;
}

/**
 * Check a silent device that does not come back. While it is away its request
 * waits, and the looks reset the link again each time its time is over: the
 * request ends well when a look finds the device back after the last of these
 * resets, and else with EIO at the end of its time, with the port given up.
 */
static void late_away_rows(void)
{
    struct ahci_disk *d;
    uint64_t from;
    unsigned i;
    int back;

    for (back = 0; back < 2; back++) {
        d = silent_port(1);
        if (!d) {
            return;
        }
        on_comreset = device_revived;
        link_comes_up = 0;
        late_submit(d, 0);
        ticks_now += 90 * TICK_HZ;
        (void)late_period(d, 3);
        delays = 0;
        from = ticks_now;
        for (i = 1; i < AHCI_AWAY_TRIES; i++) {
            link_comes_up = back && i + 1 == AHCI_AWAY_TRIES;
            CHECK("the link of a device that stays away is reset again once its time is over",
                  p0_resets == i && away_over(d) && p0_resets == i + 1);
        }
        CHECK("with its request waiting, and no wait but that of each COMRESET",
              completed == 0 && delays == (AHCI_AWAY_TRIES - 1) * 200u &&
                  (back ? d->active : d->queue_head) == &active_request);
        if (back) {
            late_answer();
            late_answer();
        } else {
            CHECK("no reset follows the last", away_over(d) && p0_resets == AHCI_AWAY_TRIES);
            CHECK("and all of them have taken a minute",
                  ticks_now - from >= 60 * TICK_HZ && ticks_now - from <= 64 * TICK_HZ);
        }
        CHECK("which ends it well with the device back, and else with EIO",
              completed == 1 && last_status == (back ? 0 : -EIO) && !d->active && !d->queue_head &&
                  d->dead == !back);
        CHECK("and a device that is back has all its resets again", !back || d->away == 0);
        d->dead = 0;
    }
}

/** A COMRESET during which the machine stands for 47 seconds, as a guest does
 *  until its host's disk has ended the command. */
static void host_stands(void)
{
    ticks_now += 47 * TICK_HZ;
    command_completes = 1;
}

/**
 * Check a device that needs some seconds to come back from a reset. The end of
 * another request's period then leaves its link alone, where each reset would
 * begin its start anew and the third give the port up within a second. The
 * driver looks for it at each tick of the first second and then each second,
 * and the look that finds it
 * back, with no interrupt of its signature, sends the write again, which ends
 * well.
 */
static void late_return_rows(void)
{
    struct ahci_disk *d = silent_port(1);
    static struct block_request next;
    int i;

    if (!d) {
        return;
    }
    on_comreset = host_stands;
    link_comes_up = 0;
    late_submit(d, 0);
    ticks_now += 90 * TICK_HZ;
    CHECK("the link of a silent device is reset, and it is away",
          late_period(d, 3) == 0 && p0_resets == 1 && d->down && !d->active && look_in == 1);
    next = active_request;
    next.again = 0;
    (void)ahci_submit(&d->dev, &next);
    for (i = 0; i < 3; i++) {
        ticks_now += TICK_HZ / 4;
        (void)ahci_late(&d->dev);
    }
    CHECK("periods of other requests that end soon after reset it no more",
          p0_resets == 1 && d->down && !d->dead && completed == 0);
    look_in = 0;
    ticks_now += TICK_HZ;
    ahci_look_run();
    CHECK("a look finds it away still and asks for another",
          look_in == TICK_HZ && d->down && p0_resets == 1);
    reg[P0 + P_SSTS] = 0x123;
    reg[P0 + P_TFD] = 0x50;
    look_in = 0;
    ahci_look_run();
    CHECK("the look that finds it back sends the write again, with no interrupt and no reset",
          !d->down && d->active == &active_request && p0_resets == 1 && look_in == 0 &&
              d->cmdtable[0][2] == ATA_WRITE_DMA_EXT);
    for (i = 0; i < 4; i++) {
        late_answer();
    }
    CHECK("and it and the one behind it end well",
          completed == 2 && last_completed == &next && last_status == 0 && !d->queue_head);
}

/** A COMRESET after which the device is back at once and answers no command. */
static void device_mute(void)
{
    command_completes = 0;
    fatal_status = 0;
}

/** A COMRESET after which the device refuses commands for now. */
static void device_refuses(void)
{
    fatal_status = 2;
}

/** The device answers the IDENTIFY in its slot, which raises no interrupt that
 *  the driver takes, and every command after it. */
static void identify_answered(void)
{
    reg[P0 + P_CI] = 0;
    reg[P0 + P_TFD] = 0x50;
    ((volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist)->prdbc = 512;
    command_completes = 1;
}

/** Port 0 with its link just reset under a write that had no answer for 90 s,
 *  `comreset` saying what its device does then; NULL when it does not start. */
static struct ahci_disk *asked_port(void (*comreset)(void))
{
    struct ahci_disk *d = silent_port(1);

    if (!d) {
        return NULL;
    }
    d->dev.late = ahci_late;
    on_comreset = comreset;
    late_submit(d, 0);
    ticks_now += 90 * TICK_HZ;
    ci_reads = delays = 0;
    look_in = 0;
    CHECK("the reset leaves the write of a device that does not say which it is to wait",
          late_period(d, 3) == 0 && p0_resets == 1 && d->down && !d->active && completed == 0);
    return d;
}

/**
 * Check a device that is back after a reset and is slow to say which disk it
 * is. The reset leaves IDENTIFY in its slot and waits only the 2 ms of its
 * COMRESET; a look at each tick finds the answer whenever it comes, with none
 * of them waiting, and the write runs again. One the device refuses, as a disk
 * may that still starts, is left at once, no look asks again within a second,
 * and the look a second later that finds it accepted sends the write again,
 * with no reset more.
 */
static void late_identify_rows(void)
{
    struct ahci_disk *d = asked_port(device_mute);
    unsigned i;

    if (!d) {
        return;
    }
    CHECK("a device is asked which it is, and the question stays out with no wait for it",
          delays == 200 && look_in == 1 && reg[P0 + P_CI] == 1u &&
              d->cmdtable[0][2] == ATA_IDENTIFY);
    issued = delays = 0;
    for (i = 0; i < 4u * TICK_HZ && delays == 0; i++) {
        ticks_now++;
        ahci_look_run();
    }
    CHECK("no look waits for the answer or asks again",
          delays == 0 && issued == 0 && look_in == 1 && d->down && p0_resets == 1);
    identify_answered();
    ahci_look_run();
    CHECK("the look that finds it, 4 seconds on, sends the write again, with no reset more",
          !d->down && d->active == &active_request && p0_resets == 1 && completed == 0);
    d->active = 0;

    d = asked_port(device_refuses);
    if (!d) {
        return;
    }
    CHECK("one that refuses to say it is left at once",
          ci_reads < 100u && look_in == TICK_HZ && !(reg[P0 + P_CMD] & CMD_ST));
    fatal_status = 0;
    command_completes = 1;
    reg[P0 + P_TFD] = 0x50;
    issued = 0;
    ticks_now += TICK_HZ - 1;
    ahci_look_run();
    CHECK("and not asked again within a second", d->down && issued == 0);
    ticks_now++;
    ahci_look_run();
    CHECK("and the look that finds it willing sends the write again, with no reset more",
          !d->down && d->active == &active_request && p0_resets == 1 && completed == 0 &&
              busy_starts == 0);
    d->active = 0;
}

/**
 * Check a refusal that comes once the question was left out. Its status is lost
 * to the interrupt, or to a clearing of the status, and the command stays in
 * its slot: the device is asked again a second later all the same.
 */
static void late_refusal_rows(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        struct ahci_disk *d = asked_port(device_mute);

        if (!d) {
            return;
        }
        reg[P0 + P_TFD] = 0x41;
        reg[P0 + P_IS] |= AHCI_PxIS_TFES;
        reg[R_IS] |= 1u;
        if (i == 0) {
            ahci_handler(0);
        } else {
            ahci_acknowledge(d);
        }
        ticks_now++;
        ahci_look_run();
        CHECK("a refusal that comes later stops the engine, and the next look is a second on",
              d->down && !d->asked && !(reg[P0 + P_CMD] & CMD_ST) && look_in == TICK_HZ &&
                  p0_resets == 1);
        command_completes = 1;
        reg[P0 + P_TFD] = 0x50;
        ticks_now += TICK_HZ;
        ahci_look_run();
        CHECK("which asks again and sends the write",
              !d->down && d->active == &active_request && p0_resets == 1 && completed == 0);
        d->active = 0;
    }
}

/**
 * Check the end of a device that never says which it is, silent or refusing:
 * its link is reset again when it has not said so in 5 seconds and in 10, and
 * after 35 more the port is given up, its write ended with EIO. The interrupts
 * are off
 * for the 2 ms of each COMRESET and in no look between. One that came back just
 * before its time was over keeps its link for the five seconds it has to
 * answer.
 */
static void late_mute_rows(void)
{
    struct ahci_disk *d;
    int refuses;
    unsigned i;

    for (refuses = 0; refuses < 2; refuses++) {
        d = asked_port(refuses ? device_refuses : device_mute);
        if (!d) {
            return;
        }
        for (i = 1; i < AHCI_NAME_TRIES; i++) {
            CHECK("the link of a device that does not say which it is is reset again",
                  away_over(d) && p0_resets == i + 1);
        }
        issued = 0;
        CHECK("it is asked anew, and then the port is given up, and the write ends with EIO",
              away_over(d) && p0_resets == AHCI_NAME_TRIES && d->dead && completed == 1 &&
                  last_status == -EIO && !d->queue_head && (issued != 0) == refuses);
        CHECK("with no wait but that of each COMRESET", delays == p0_resets * 200);
        d->dead = d->resets = 0;
    }

    d = silent_port(1);
    if (!d) {
        return;
    }
    d->dev.late = ahci_late;
    on_comreset = device_mute;
    link_comes_up = 0;
    late_submit(d, 0);
    ticks_now += 90 * TICK_HZ;
    (void)late_period(d, 3);
    (void)look_on(d, ahci_away_ticks[0] - TICK_HZ);
    link_comes_up = 1;
    reg[P0 + P_SSTS] = 0x123;
    reg[P0 + P_TFD] = 0x50;
    (void)look_on(d, TICK_HZ);
    CHECK("a device that comes back late is asked", p0_resets == 1 && d->asked == AHCI_ASK_OUT);
    (void)look_on(d, 5 * TICK_HZ - 1);
    CHECK("and has five seconds to answer", p0_resets == 1 && d->asked == AHCI_ASK_OUT);
    (void)look_on(d, 1);
    CHECK("after which its link is reset", p0_resets == 2);
    identify_answered();
    (void)look_on(d, 1);
    CHECK("and its answer then sends the write again",
          !d->down && d->active == &active_request && completed == 0);
    d->active = 0;
    d->resets = 0;
}

/** The COMRESET of the polled rows after which the device answers again. */
static unsigned polled_helps;

/** A COMRESET after which the device stays away, until the `polled_helps`th. */
static void polled_comreset(void)
{
    link_comes_up = p0_resets >= polled_helps;
    command_completes = link_comes_up;
}

/**
 * Check a port whose driver polls every command, as early in the start and on a
 * controller with no interrupt. A command that finds the device away waits, and
 * resets the link again each time the device has had its time, with the clock
 * standing still: it ends well when a reset has helped, and else with EIO, the
 * port given up. With interrupts off each command waits five seconds, and the
 * resets come as they do for one that waits on.
 */
static void polled_away_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d;
    unsigned masked;

    for (polled_helps = 2; polled_helps <= AHCI_AWAY_TRIES + 1; polled_helps++) {
        int well = polled_helps <= AHCI_AWAY_TRIES;
        unsigned resets = well ? polled_helps : AHCI_AWAY_TRIES, time = 0, n;

        for (n = 0; n < polled_helps - 1; n++) {
            time += ahci_away_ticks[n] * (AHCI_TICK_US / 10u);
        }
        for (masked = 0; masked < 2; masked++) {
            int rc = -EIO;

            d = silent_port(1);
            if (!d) {
                return;
            }
            d->dev.late = 0;
            on_comreset = polled_comreset;
            (void)ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0);
            CHECK("the reset under a polled command leaves the device away",
                  p0_resets == 1 && d->down);
            delays = 0;
            interrupts_masked = masked;
            for (n = 0; n < (masked ? 100 : 1) && rc != 0 && !d->dead; n++) {
                rc = ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0);
            }
            interrupts_masked = 0;
            CHECK("polled commands reset the link of a device that is away until it is back",
                  rc == (well ? 0 : -EIO) && d->dead == !well && !d->polling &&
                      p0_resets == resets);
            CHECK("after the time it has each time, whatever the clock says",
                  delays >= time && delays <= time + 1000 * resets);
            CHECK("in one command, or in several of five seconds with interrupts off",
                  n == (masked ? delays / AHCI_CMD_STEPS_MASKED + 1 : 1));
            d->dead = 0;
        }
    }
}

/** Port 0 `down` after a polled command's reset, its IDENTIFY out for a device
 *  that is mute and no request waiting; NULL when it does not start. */
static struct ahci_disk *idle_asked_port(uint8_t *buf)
{
    struct ahci_disk *d = silent_port(1);

    if (!d) {
        return NULL;
    }
    d->dev.late = ahci_late;
    on_comreset = device_mute;
    (void)ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, 512, 0);
    CHECK("the reset under a polled command leaves the question out",
          d->down && d->asked == AHCI_ASK_OUT && p0_resets == 1 && !d->queue_head);
    issued = 0;
    return d;
}

/**
 * Check a question that was left out while no request waited, so that no look
 * came. An answer the port's disk gave before another came to the port, which
 * its COMINIT tells, is not taken for the other's: that one is asked, and
 * written nothing. A question lost to a disk that began its start anew is asked
 * again with no reset. A refusal noted long ago does not fail the next polled
 * command: the disk is asked again and the command runs.
 */
static void old_question_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = idle_asked_port(buf);

    if (!d) {
        return;
    }
    identify_answered();
    reg[P0 + P_SERR] |= SERR_X;
    on_command_issued = another_disk;
    CHECK("the answer of the disk before is not taken for that of another on the port",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == -EIO && d->dead &&
              issued == 1 && d->cmdtable[0][2] == ATA_IDENTIFY);
    d->dead = 0;
    d->logbuf[2 * AHCI_IDENT_SERIAL] = 0;

    d = idle_asked_port(buf);
    if (!d) {
        return;
    }
    reg[P0 + P_SERR] |= SERR_X;
    command_completes = 1;
    CHECK("a disk that began its start anew is asked again, and the command runs",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == 0 && !d->down &&
              issued == 2 && p0_resets == 1 && busy_starts == 0);

    d = idle_asked_port(buf);
    if (!d) {
        return;
    }
    reg[P0 + P_TFD] = 0x41;
    reg[P0 + P_IS] |= AHCI_PxIS_TFES;
    reg[R_IS] |= 1u;
    ahci_handler(0);
    command_completes = 1;
    reg[P0 + P_TFD] = 0x50;
    CHECK("a refusal of long ago does not fail a command, whose disk is asked again",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == 0 && !d->down &&
              issued == 2 && p0_resets == 1);
}

/** Port 0's queued write of the late rows, which the device has failed, with a
 *  read behind it, `behind`, and an engine that runs on after it was told to
 *  stop; NULL when the port does not start. */
static struct ahci_disk *stopping_port(struct block_request *behind)
{
    struct ahci_disk *d = silent_port(0);

    if (!d) {
        return NULL;
    }
    late_submit(d, 0);
    *behind = active_request;
    behind->write = 0;
    behind->lba = 9;
    (void)ahci_submit(&d->dev, behind);
    engine_stuck = 1;
    reg[P0 + P_TFD] = 0x4041;
    reg[P0 + P_IS] |= AHCI_PxIS_TFES;
    reg[R_IS] |= 1u;
    delays = 0;
    ahci_handler(0);
    CHECK("the interrupt of a failed command tells the engine to stop, and waits for nothing",
          d->down && !(reg[P0 + P_CMD] & CMD_ST) && delays == 0 && look_in == 1);
    return d;
}

/** Check that until the engine of port `d` has stopped, its failed write is not
 *  let go and the read `behind` is not sent, with nothing waited for. */
static void stop_waits(const struct ahci_disk *d, const struct block_request *behind)
{
    CHECK("until the engine has stopped, its command is not let go",
          d->active == &active_request && completed == 0 && lost == 0 && d->down);
    CHECK("and none is sent, nor the link reset, and nothing waits",
          d->queue_head == behind && p0_resets == 0 && delays == 0 && running_starts == 0);
}

/**
 * Check an engine that needs some time to stop. The interrupts are never off
 * for it: a look at each tick finds when it has, and until then the failed
 * write stays the controller's and the read behind it is not sent. Then the
 * write ends with EIO, the read runs, and the link was left alone. A COMINIT
 * that comes meanwhile, with its interrupt or without one, has the link reset
 * once the engine has stopped, and not before.
 */
static void stop_slow_rows(void)
{
    static struct block_request behind;
    struct ahci_disk *d;
    unsigned cominit;

    for (cominit = 0; cominit < 3; cominit++) {
        d = stopping_port(&behind);
        if (!d) {
            return;
        }
        reg[P0 + P_SERR] |= cominit ? SERR_X : 0;
        if (cominit == 1) {
            reg[R_IS] |= 1u;
            ahci_handler(0);
        }
        (void)look_on(d, TICK_HZ - 1);
        stop_waits(d, &behind);
        engine_stops();
        (void)look_on(d, 1);
        CHECK("then the failed one ends with EIO", completed == 1 &&
                                                       last_completed == &active_request &&
                                                       last_status == -EIO && lost == 0);
        CHECK("and the link is reset for a COMINIT alone",
              p0_resets == (cominit ? 1u : 0u) && delays == p0_resets * 200u);
        CHECK("the next is sent at once, or once the disk has said which it is",
              cominit ? d->asked == AHCI_ASK_OUT : !d->down && d->active == &behind);
        d->active = 0;
        d->queue_head = d->queue_tail = 0;
    }
}

/** Check that an engine that needs more than a second to stop has its link
 *  reset, and is given another second. */
static void stop_later_rows(void)
{
    static struct block_request behind;
    struct ahci_disk *d = stopping_port(&behind);

    if (!d) {
        return;
    }
    on_comreset = device_revived;
    (void)look_on(d, 2 * TICK_HZ - 1);
    CHECK("an engine that runs on has the link reset after a second, and a second more",
          d->down && !d->dead && p0_resets == 1 && delays == 200 && completed == 0);
    engine_stops();
    (void)look_on(d, 1);
    CHECK("in which it may stop, and the port goes on", !d->down && !d->dead && p0_resets == 1 &&
                                                            completed == 1 && lost == 0 &&
                                                            d->active == &behind);
    d->active = 0;
}

/**
 * Check the log of a failed queued command that the device answers late, or not
 * at all. It is waited for by looks and not with interrupts off, and every
 * request stays in flight meanwhile. An answer that comes within five seconds
 * is taken; after them the link is reset, which costs the 2 ms of its COMRESET,
 * and all of them run again.
 */
static void log_slow_rows(void)
{
    int i, answers;

    for (answers = 0; answers < 2; answers++) {
        struct ahci_disk *d = ncq_port();

        CHECK("the slow log's row starts a port", d != 0);
        if (!d) {
            return;
        }
        ticks_now = 1000;
        for (i = 0; i < 4; i++) {
            (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 0, 0);
        }
        command_completes = 0;
        p0_resets = delays = 0;
        model_ncq_fail(1);
        ahci_handler(0);
        (void)look_on(d, 5 * TICK_HZ - 1);
        CHECK("the log is waited for with the interrupts on, and nothing is let go",
              d->down && d->asked == AHCI_ASK_LOG && d->sactive == 0xFu && completed == 0 &&
                  delays == 0 && p0_resets == 0);
        command_completes = 1;
        if (answers) {
            reg[P0 + P_CI] = 0;
            ncq_alone_done();
        }
        (void)look_on(d, 1);
        CHECK("the tag that a late log names ends with EIO, and none without one",
              completed == (unsigned)answers && ncq_answered(1, -EIO) == answers && lost == 0);
        CHECK("with no reset of the link, or one, and no more waiting than for it",
              p0_resets == !answers && delays == (answers ? 0u : 200u));
        for (i = 0; i < 8; i++) {
            ahci_handler(0);
        }
        CHECK("and the others run again, or all",
              ncq_answered(0, 0) && ncq_answered(1, answers ? -EIO : 0) && ncq_answered(3, 0) &&
                  completed == 4 && !d->down && !d->active);
    }
}

/** The first byte of port 0's polled pages when its engine stopped. */
static uint8_t polled_at_stop;

/** Port 0's engine stops, and the polled pages are read. The commands after it
 *  end with no error. */
static void engine_stops_polled(void)
{
    reg[P0 + P_TFD] = 0x50;
    polled_at_stop = ahci_disks[0].polled[0];
    engine_stops();
}

/**
 * Check a polled command on a port that recovers, with interrupts off. It waits
 * for the engine within its own bound, puts a write's bytes into the port's
 * pages only once the engine has stopped, since that may still read them, and
 * then runs. One that finds the device away to the end of its bound fails,
 * with the port still recovering, and the next one, after the device came back,
 * runs.
 */
static void polled_recovery_rows(void)
{
    static struct block_request behind;
    static uint8_t buf[512];
    struct ahci_disk *d = stopping_port(&behind);

    if (!d) {
        return;
    }
    command_completes = 1;
    interrupts_masked = 1;
    d->polled[0] = 0xEE;
    buf[0] = 0x11;
    delays = 0;
    on_delay = engine_stops_polled;
    delay_event_at = 5000;
    CHECK("a polled write waits for the engine and runs",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == 0 &&
              p0_resets == 0 && delays < 5010 && completed == 1 && last_status == -EIO &&
              polled_at_stop == 0xEE);
    d->active = 0;

    d = silent_port(0);
    if (!d) {
        return;
    }
    fatal_status = 2;
    engine_stuck = 1;
    (void)ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1);
    CHECK("the engine of a failed polled command is looked at with no request waiting",
          d->down && look_in == 1);
    fatal_status = 0;
    command_completes = 1;
    d->polled[0] = 0xEE;
    delays = 0;
    delay_event_at = 5000;
    CHECK("a polled write after a failed one waits for the engine and runs",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 1, buf, sizeof(buf), 1) == 0 &&
              p0_resets == 0 && delays < 5010);
    CHECK("and its bytes go into the port's pages only once the engine has stopped",
          polled_at_stop == 0xEE && d->polled[0] == 0x11);
    d->active = 0;

    d = silent_port(1);
    if (!d) {
        return;
    }
    interrupts_masked = 1;
    on_comreset = device_revived;
    link_comes_up = 0;
    (void)ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0);
    delays = 0;
    CHECK("one that finds the device away fails at the end of its bound, and not before",
          ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0) == -EIO && d->down &&
              !d->dead && delays == AHCI_CMD_STEPS_MASKED - 1u && p0_resets == 1);
    reg[P0 + P_SSTS] = 0x123;
    reg[P0 + P_TFD] = 0x50;
    CHECK("and the next one runs, with the device back",
          ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0) == 0 && !d->down &&
              p0_resets == 1);
    interrupts_masked = 0;
}

/** Check that two ports share the timer of their looks: the look that is due
 *  first is kept whichever port asks last, and one look serves both. */
static void look_shared_rows(void)
{
    struct ahci_disk *d = silent_port(0), *other = &ahci_disks[1];

    if (!d) {
        return;
    }
    ticks_now = 1000;
    d->down = other->down = 1;
    d->pace = AHCI_LOOK_TICKS;
    other->pace = 1;
    ahci_look_again(other);
    ahci_look_again(d);
    CHECK("a look a second on does not put off the next tick's", look_in == 1);
    ahci_look_due = 0;
    ahci_look_again(d);
    CHECK("alone it comes a second on", look_in == TICK_HZ);
    ahci_look_again(other);
    CHECK("and the next tick's comes before it", look_in == 1);
    d->down = other->down = 0;
    d->pace = other->pace = 0;
}

/**
 * Check a clock that moves on by ten minutes at once, as in a guest whose host
 * slept: the write that was out is given a whole period more before the link of
 * a disk that could not answer meanwhile is reset, and ends well in it. The two
 * it had waited before its command was issued do not count.
 */
static void late_jump_rows(void)
{
    struct ahci_disk *d = silent_port(1);
    int i;

    if (!d) {
        return;
    }
    active_request.periods = 2;
    late_submit(d, 0);
    ticks_now += 600 * TICK_HZ;
    i = late_period(d, 3);
    ticks_now += 29 * TICK_HZ;
    CHECK("a clock that jumped resets no link",
          i == 0 && p0_resets == 0 && d->active == &active_request && completed == 0);
    late_answer();
    late_answer();
    CHECK("and the write ends well", completed == 1 && last_status == 0 && p0_resets == 0);
}

/**
 * Check a polled command on a port whose write a slow disk has not answered.
 * After five seconds the write is taken back, the polled command runs, and the
 * write runs again. A second polled command with interrupts off waits for it no
 * longer than its own five seconds and fails, and the write, which could not be
 * sent a third time, stays out; one with interrupts on waits thirty. The next
 * waits the twelve seconds more that the write takes, which ends well, and
 * runs.
 */
static void drain_slow_rows(void)
{
    static uint8_t buf[512];
    unsigned begun;
    struct ahci_disk *d = silent_port(1);

    if (!d) {
        return;
    }
    on_comreset = device_revived;
    late_submit(d, 0);
    begun = sent_requests;
    CHECK("a polled command runs once a slow write is taken back",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && p0_resets == 1 &&
              completed == 0 && d->resets == 0);
    CHECK("and the write runs again after it",
          d->active == &active_request && !d->polling && d->cmdtable[0][2] == ATA_WRITE_DMA_EXT);
    reg[P0 + P_CI] = 1;
    CHECK("with its periods begun again, and no reset at the next one",
          begun_again(begun) && late_period(d, 1) == 0 && p0_resets == 1);
    logged_why = NULL;
    interrupts_masked = 1;
    CHECK("a second one gives up at its own bound",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == -EIO && logged_why &&
              same_text(logged_why, "a command in flight had no answer"));
    interrupts_masked = 0;
    CHECK("and leaves the write out, with no reset", p0_resets == 1 && completed == 0 &&
                                                         d->active == &active_request &&
                                                         !d->polling && !d->lock.locked);
    ci_reads = 0;
    CHECK("one with interrupts on waits for the write for its thirty seconds, and no longer",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == -EIO &&
              ci_reads == AHCI_CMD_STEPS && p0_resets == 1 && completed == 0 &&
              d->active == &active_request && !d->polling);
    pending_reads = 1200000;
    CHECK("the next, with interrupts on, waits until the write has ended well, and runs",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0 && pending_reads == 0 &&
              completed == 1 && last_status == 0 && !d->active && p0_resets == 1);
}

/**
 * Check queued commands the device does not answer: a tag that ended without
 * its interrupt ends well, the link is reset once the others have been out for
 * 30 seconds, and they run again alone, the lowest tag first, with none beside
 * them, each answered once; then the disk queues again.
 */
static void ncq_late_rows(void)
{
    struct ahci_disk *d = ncq_port();
    unsigned resets = p0_resets;
    int i;

    CHECK("the late queued row starts a port", d != 0);
    if (!d) {
        return;
    }
    ticks_now = 1000;
    for (i = 0; i < 4; i++) {
        (void)ncq_submit(i, 100u * (uint32_t)(i + 1), i & 1, BLOCK_REQ_NOFLUSH);
    }
    model_ncq_end(0x2u);
    ticks_now += 30 * TICK_HZ;
    for (i = 0; i < 4; i++) {
        ncq_req[i].periods = 1;
    }
    (void)ahci_late(&d->dev);
    CHECK("the tag that ended is answered and the link reset for the others",
          ncq_answered(1, 0) && completed == 1 && p0_resets == resets + 1 && ncq_held == 0 &&
              d->sactive == 0 && alone_ops[0] == ATA_IDENTIFY);
    CHECK("which run again alone, the lowest tag first",
          d->active == &ncq_req[0] && d->alone == 2 && alone_ops[1] == ATA_READ_DMA_EXT);
    CHECK("and the others wait as ones to be sent",
          !ncq_req[0].unsent && ncq_req[2].unsent && ncq_req[3].unsent);
    for (i = 0; i < 3; i++) {
        ahci_handler(0);
    }
    CHECK("and end well", ncq_answered(0, 0) && ncq_answered(2, 0) && ncq_answered(3, 0) &&
                              completed == 4 && alone_count == 4 &&
                              alone_ops[3] == ATA_WRITE_DMA_EXT && d->alone == 0 &&
                              alone_beside == 0);
    (void)ncq_submit(4, 500, 0, 0);
    CHECK("the next read goes queued again",
          ncq_held == 0x1u && d->sactive == 0x1u && ncq_bad == 0);
    ticks_now = 0;
}

/**
 * Check the order of what a reset sends again: a write in flight, a newer write
 * of the same sectors that waited for it, and a flush behind both. The older
 * write runs again first, whether the disk had done it or not, then the newer
 * and then the flush, and the disk owes a flush until that one has ended.
 */
static void ncq_late_order_rows(void)
{
    struct ahci_disk *d = ncq_port();

    CHECK("the late order row starts a port", d != 0);
    if (!d) {
        return;
    }
    ticks_now = 1000;
    (void)ncq_submit(0, 100, 1, BLOCK_REQ_NOFLUSH);
    (void)ncq_submit(1, 100, 1, BLOCK_REQ_NOFLUSH);
    (void)ahci_flush_submit(&d->dev, ncq_request(2, 0, 0, 0));
    CHECK("the newer write waits for the older", ncq_held == 0x1u && d->queue_head == &ncq_req[1]);
    ticks_now += 30 * TICK_HZ;
    ncq_req[0].periods = 1;
    (void)ahci_late(&d->dev);
    CHECK("the older write runs again first", d->active == &ncq_req[0] && ncq_held == 0 &&
                                                  completed == 0 &&
                                                  alone_ops[alone_count - 1] == ATA_WRITE_DMA_EXT);
    ahci_handler(0);
    CHECK("then the newer, with the flush behind it",
          ncq_answered(0, 0) && ncq_held == 0x1u && d->tag_req[0] == &ncq_req[1] &&
              d->queue_head == &ncq_req[2] && d->dev.unflushed);
    model_ncq_end(0x1u);
    ahci_handler(0);
    CHECK("then the flush, owed until it has ended",
          ncq_answered(1, 0) && d->active == &ncq_req[2] && d->dev.unflushed &&
              alone_ops[alone_count - 1] == ATA_FLUSH_EXT);
    ahci_handler(0);
    CHECK("and each ends once", ncq_answered(0, 0) && ncq_answered(1, 0) && ncq_answered(2, 0) &&
                                    completed == 3 && !d->dev.unflushed && ncq_bad == 0 &&
                                    alone_beside == 0);
    ticks_now = 0;
}

/** Fail a queued read of a new port with no log, its link staying down after
 * the reset, and submit a flush, request 1, which is owed, behind it. NULL when
 *  the port does not start. */
static struct ahci_disk *ncq_lost_port(void)
{
    struct ahci_disk *d = ncq_port();
    struct block_request *r;

    CHECK("the lost row starts a port", d != 0);
    if (!d) {
        return NULL;
    }
    ticks_now = 1000;
    d->dev.unflushed = 1;
    (void)ncq_submit(0, 100, 0, 0);
    link_comes_up = 0;
    model_qemu_fail(0);
    ahci_handler(0);
    CHECK("a device that is away after the reset of a failure keeps what it had waiting",
          completed == 0 && d->queue_head == &ncq_req[0] && !(reg[P0 + P_CMD] & CMD_ST));
    r = ncq_request(1, 0, 0, 0);
    r->count = 1;
    issued = 0;
    (void)ahci_flush_submit(&d->dev, r);
    CHECK("a flush of it waits, looked for, with nothing issued",
          completed == 0 && !d->active && d->queue_tail == r && d->dev.unflushed && look_in == 1 &&
              issued == 0);
    return d;
}

/**
 * Check a port whose link does not come up at once after the reset of a failure
 * that no log names, since a sound disk may need longer to start: its
 * signature, seconds later, answers no request, and starts the read that failed
 * and then the flush behind it, once the disk has said which it is.
 */
static void ncq_back_rows(void)
{
    struct ahci_disk *d = ncq_lost_port();

    if (!d) {
        return;
    }
    d->recv_fis[AHCI_RFIS_STATUS] = 0x50;
    reg[P0 + P_SSTS] = 0x123;
    reg[P0 + P_TFD] = 0x50;
    reg[P0 + P_IS] |= AHCI_PxIS_DHRS;
    reg[R_IS] |= 1u;
    alone_count = 0;
    ahci_handler(0);
    CHECK("the signature that comes late starts the read and does not answer it",
          !d->down && !d->dead && d->active == &ncq_req[0] && completed == 0 && alone_count == 2 &&
              alone_ops[0] == ATA_IDENTIFY && alone_ops[1] == ATA_READ_DMA_EXT);
    ahci_handler(0);
    CHECK("then the flush, owed until it has ended",
          ncq_answered(0, 0) && d->active == &ncq_req[1] && d->dev.unflushed && alone_count == 3 &&
              alone_ops[2] == ATA_FLUSH_EXT);
    ahci_handler(0);
    CHECK("which ends well, and the disk queues again", ncq_answered(1, 0) && !d->dev.unflushed &&
                                                            ncq_submit(2, 200, 0, 0) == 0 &&
                                                            ncq_held == 0x1u && ncq_bad == 0);
}

/**
 * Check the same port with a disk that stays away. The link is reset again each
 * time its time is over, and then the port is given up: the read and the flush
 * end with EIO, and so do a read and a polled flush after them, the disk stays
 * unflushed, and no command is issued.
 */
static void ncq_dead_rows(void)
{
    struct ahci_disk *d = ncq_lost_port();
    unsigned resets, i;

    if (!d) {
        return;
    }
    resets = p0_resets;
    for (i = 1; i <= AHCI_AWAY_TRIES; i++) {
        CHECK("until the time after the last reset is over both wait",
              d->queue_tail == &ncq_req[1] && completed == 0 && !d->dead && away_over(d));
    }
    CHECK("which gives the port up, and both end with EIO",
          p0_resets == resets + AHCI_AWAY_TRIES - 1 && d->dead && ncq_answered(0, -EIO) &&
              ncq_answered(1, -EIO) && d->dev.unflushed);
    (void)ncq_submit(2, 200, 0, 0);
    CHECK("a read ends with EIO at once", ncq_answered(2, -EIO) && !d->active && !d->queue_head);
    CHECK("so does a polled flush, and no command was issued",
          ahci_flush(d) == -EIO && d->dev.unflushed && issued == 0);
    d->dead = 0;
    ticks_now = 0;
}

/* The disk of the power rows: where it says how often it was powered on
   (AHCI_COUNT_*, 0 for nowhere), that count, the pages its Device Statistics
   log has, how many of the next questions for the count it refuses, and what is
   wrong with its answer: 1 for another page of the log, 2 for a count that is
   not valid, 3 for a checksum, 4 for no such attribute. */
static int power_says;
static uint32_t power_count;
static unsigned power_pages, power_refusals;
static int power_wrong;
/* The command that the disk ends beside a COMINIT, 0 for none, for how many of
   them, and whether each tells of a loss of power. */
static uint8_t power_beside;
static unsigned power_besides;
static int power_lost;

/** Port 0's device sends a COMINIT, as one does that has its power again, with
 *  `lost`, and one that lost only the link: it holds no command. */
static void power_cominit(int lost)
{
    ncq_held = 0;
    power_count += lost ? 1u : 0u;
    reg[P0 + P_SERR] |= SERR_X;
    reg[R_IS] |= 1u;
}

/** Write what the disk answers to the command in the FIS `fis`, a log's sector
 *  or its SMART data, to `p`. */
static void power_sector(volatile uint8_t *p, const volatile uint8_t *fis)
{
    volatile uint8_t *count = p + 8;
    uint8_t sum = 0;
    int i;

    for (i = 0; i < 512; i++) {
        p[i] = 0;
    }
    if (fis[2] == ATA_READ_LOG_EXT && fis[4] == 0) {
        p[8] = (uint8_t)power_pages;
        return;
    }
    if (fis[2] == ATA_READ_LOG_EXT) {
        p[0] = 1;
        p[2] = power_wrong == 1 ? 2 : fis[5];
        p[15] = power_wrong == 2 ? 0x80 : 0xC0;
    } else {
        p[2] = 9; /* the hours, before the starts */
        p[7] = 99;
        p[14] = power_wrong == 4 ? 13 : 12;
        count = p + 19;
    }
    for (i = 0; i < 4; i++) {
        count[i] = (uint8_t)(power_count >> (8 * i));
    }
    for (i = 0; i < 511; i++) {
        sum = (uint8_t)(sum + p[i]);
    }
    p[511] = (uint8_t)(power_wrong == 3 ? 1 - sum : -sum);
}

/** A command of the power rows completes (`ncq_alone_done`): a question for the
 *  count is answered to the port's `logbuf` and `polled`, or refused, and one
 *  of `power_beside` ends beside a COMINIT. */
static void power_done(void)
{
    struct ahci_disk *d = &ahci_disks[0];
    const volatile uint8_t *fis = d->cmdtable[0];
    int asked = (fis[2] == ATA_READ_LOG_EXT && fis[4] != ATA_LOG_NCQ) ||
                (fis[2] == ATA_SMART && fis[3] == 0xD0 && fis[5] == 0x4F && fis[6] == 0xC2);

    ncq_alone_done();
    if (fis[2] == ATA_IDENTIFY) {
        reg[P0 + P_TFD] = 0x50;
        k_memset((void *)(uintptr_t)d->logbuf, 0, 512);
    } else if (asked && power_refusals != 0) {
        power_refusals--;
        d->recv_fis[AHCI_RFIS_STATUS] = 0x41;
        reg[P0 + P_TFD] = 0x41;
        reg[P0 + P_IS] |= AHCI_PxIS_TFES;
        engine_failed = 1;
    } else if (asked) {
        reg[P0 + P_TFD] = 0x50;
        power_sector(d->logbuf, fis);
        power_sector(d->polled, fis);
    }
    if (fis[2] == power_beside && power_besides != 0) {
        power_besides--;
        power_cominit(power_lost);
    }
}

/** A COMRESET of the power rows' port: its device takes commands after it. */
static void power_comreset(void)
{
    ncq_held = 0;
    command_completes = 1;
}

/** Port 0 as `ncq_port` starts it, with a disk that was powered on seven times
 *  and says so where `says` names, with writes in its cache when `unflushed`;
 *  NULL when it does not start. */
static struct ahci_disk *power_port(int says, int unflushed)
{
    struct ahci_disk *d = ncq_port();

    CHECK("the power row starts a port", d != 0);
    if (!d) {
        return NULL;
    }
    on_command_issued = power_done;
    on_comreset = power_comreset;
    power_says = says;
    power_count = 7;
    power_pages = 8;
    power_refusals = power_besides = 0;
    power_wrong = power_beside = 0;
    power_lost = 1;
    p0_resets = 0;
    d->sectors = 1000;
    d->counts = says;
    d->powered = 7;
    d->uncounted = 0;
    d->asked = 0;
    d->dev.late = ahci_late;
    d->dev.unflushed = unflushed;
    d->dev.restarts = d->dev.restarts_told = 0;
    ticks_now = 1000;
    return d;
}

/** Take port 0's interrupts and run the looks that the driver asked for, until
 *  nothing is left to do. */
static void power_settle(void)
{
    int i;

    for (i = 0; i < 40; i++) {
        if (reg[R_IS] & 1u) {
            ahci_handler(0);
        }
        if (look_in != 0) {
            ticks_now += look_in;
            look_in = 0;
            ahci_look_run();
        }
    }
}

/** Bring `d` into the state `state` of `power_state`, its COMINIT pending, with
 *  `lost` for one that lost its power. Returns how many requests are out. */
static int power_begin(struct ahci_disk *d, int state, int lost)
{
    int n = 0;

    command_completes = state >= 4;
    complete_after = state == 6;
    if (state == 1 || state >= 5) {
        power_beside = state == 1 ? 0 : ATA_FLUSH_EXT;
        power_besides = 1;
        power_lost = lost;
        (void)ahci_flush_submit(&d->dev, ncq_request(n++, 0, 0, 0));
    } else if (state == 2 || state == 4) {
        d->depth = 0;
        (void)ncq_submit(n++, 100, 1, state == 2 ? BLOCK_REQ_NOFLUSH : 0);
    }
    if (state == 4) {
        command_completes = 0;
        ahci_handler(0);
        CHECK("the write's flush is out", d->active && d->flushing);
    }
    for (; state == 3 && n < 4; n++) {
        (void)ncq_submit(n, 100u * (uint32_t)(n + 1), n & 1, BLOCK_REQ_NOFLUSH);
    }
    complete_after = 0;
    CHECK("nothing has ended before the COMINIT", completed == 0);
    if (state < 5) {
        power_cominit(lost);
    } else if (state == 6) {
        reg[P0 + P_IS] |= 1u;
        reg[R_IS] |= 1u;
    }
    delays = 0;
    return n;
}

/**
 * Check a COMINIT that comes to a port in the state `state`: with nothing in
 * flight, 0; beside a flush, 1, a write alone, 2, four queued commands, 3, or
 * the flush of a write, 4, that is out; or beside a flush whose end the
 * interrupt finds with it, 5, or only after it has read the port's status, 6.
 * Every request ends well and once after one reset of the link, and so does a
 * flush after it. The writes the disk had answered before are counted as lost
 * when it lost its power, `lost`, with some in its cache, and says how often it
 * was powered on, and else are not.
 */
static void power_state(int says, int lost, int unflushed, int state)
{
    struct ahci_disk *d = power_port(says, unflushed);
    int n, i, well = 1;

    if (!d) {
        return;
    }
    n = power_begin(d, state, lost);
    ahci_handler(0);
    CHECK("the interrupt of a COMINIT resets the link, and waits for no device",
          p0_resets == 1 && delays <= 200u && completed == 0 && d->sactive == 0);
    power_settle();
    for (i = 0; i < n; i++) {
        well &= ncq_answered(i, 0);
    }
    CHECK("each request that was out ends well and once, with no other reset",
          well && completed == (unsigned)n && p0_resets == 1 && !d->dead && alone_beside == 0);
    (void)ahci_flush_submit(&d->dev, ncq_request(n, 0, 0, 0));
    power_settle();
    CHECK("and a flush after it", ncq_answered(n, 0) && !d->dev.unflushed && !d->down);
    CHECK("the writes in the cache are lost when the disk had lost its power, and else are not",
          d->dev.restarts == (lost && unflushed && says != 0));
}

/**
 * Check a disk that loses its power while the log of a queued command's failure
 * is awaited: its COMINIT has the link reset, the commands in flight run again,
 * and the writes in its cache are counted as lost. The log of the disk that
 * started again is empty, and would name the command of tag 0.
 */
static void power_log_rows(void)
{
    struct ahci_disk *d = power_port(AHCI_COUNT_LOG, 1);
    int i, well = 1;

    if (!d) {
        return;
    }
    for (i = 0; i < 4; i++) {
        (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 0, 0);
    }
    command_completes = 0;
    model_ncq_fail(1);
    ahci_handler(0);
    (void)look_on(d, 2);
    CHECK("the log is awaited", d->down && d->asked == AHCI_ASK_LOG && p0_resets == 0);
    ncq_failed_tag = -1;
    k_memset((void *)(uintptr_t)d->logbuf, 0, 512);
    power_cominit(1);
    reg[P0 + P_TFD] = 0x50; /* its signature's */
    command_completes = 1;
    power_settle();
    for (i = 0; i < 4; i++) {
        well &= ncq_answered(i, 0);
    }
    CHECK("a COMINIT beside the log has the link reset, once, and every command runs again",
          p0_resets == 1 && well && !d->dead && !d->down);
    CHECK("and the writes that the disk lost with its power are told", d->dev.restarts == 1);
    CHECK("and the command's failure counts, once", d->failures == 1);
}

/** Port 0's disk loses its power and has it again. */
static void power_dips(void)
{
    power_cominit(1);
}

/**
 * Check a disk whose power dips just as the port's engine starts again after a
 * failed command, between the driver's last look for a COMINIT and its clearing
 * of the errors: the COMINIT is not cleared with them, and the writes in the
 * disk's cache are counted as lost.
 */
static void power_start_rows(void)
{
    struct ahci_disk *d = power_port(AHCI_COUNT_LOG, 1);

    if (!d) {
        return;
    }
    command_completes = 0;
    d->depth = 0;
    (void)ncq_submit(0, 100, 0, 0);
    reg[P0 + P_TFD] = 0x4041;
    reg[P0 + P_IS] |= AHCI_PxIS_TFES;
    reg[R_IS] |= 1u;
    on_errors_clear = power_dips;
    ahci_handler(0);
    CHECK("the failed command ends with no reset of the link", ncq_answered(0, -EIO));
    command_completes = 1;
    power_settle();
    CHECK("a COMINIT that comes at the engine's start is answered",
          !on_errors_clear && p0_resets == 1 && !d->down && d->dev.restarts == 1);
}

/** Check where a disk is asked how often it was powered on: `standards`, `logs`
 *  and `smart` are the words 80, 84 and 85 of its IDENTIFY answer, and `want`
 *  the place found. */
static void power_place(const char *what, uint16_t standards, uint16_t logs, uint16_t smart,
                        int wrong, int want)
{
    struct ahci_disk *d = power_port(0, 0);

    if (!d) {
        return;
    }
    d->powered = 0;
    power_wrong = wrong;
    ahci_idbuf[80] = standards;
    ahci_idbuf[82] = 1;
    ahci_idbuf[83] = 0x4000;
    ahci_idbuf[84] = logs;
    ahci_idbuf[85] = smart;
    ahci_count_find(d);
    CHECK(what, d->counts == want && (want == 0 || d->powered == 7) && !d->dead && !d->down &&
                    (reg[P0 + P_CMD] & CMD_ST));
}

/**
 * Check where the count is looked for: in the Device Statistics log of a disk
 * of ACS-2 or later whose directory has it, then in the SMART data, and nowhere
 * when neither says it or the disk policy allows no question.
 */
static void power_place_rows(void)
{
    power_place("a disk with the log is asked there", 0x07F0, 0x4020, 1, 0, AHCI_COUNT_LOG);
    power_place("one of an older standard by SMART", 0x01F0, 0x4020, 1, 0, AHCI_COUNT_SMART);
    power_place("and one that names no standard", 0xFFFF, 0x4020, 1, 0, AHCI_COUNT_SMART);
    power_place("or has no logs", 0x07F0, 0x4000, 1, 0, AHCI_COUNT_SMART);
    power_place("or gives another page", 0x07F0, 0x4020, 1, 1, AHCI_COUNT_SMART);
    power_place("or no valid count", 0x07F0, 0x4020, 1, 2, AHCI_COUNT_SMART);
    power_place("one whose SMART data has a bad checksum nowhere", 0x01F0, 0x4020, 1, 3, 0);
    power_place("nor one whose data lacks the count", 0x01F0, 0x4020, 1, 4, 0);
    power_place("nor one whose SMART is off", 0x01F0, 0x4020, 0, 0, 0);
    model_text = "SATADOM-ML 3ME";
    power_place("the model that a read of the directory stops is asked by SMART", 0x07F0, 0x4020, 1,
                0, AHCI_COUNT_SMART);
    CHECK("and gets no such read", alone_count == 1 && alone_ops[0] == ATA_SMART);
    model_text = "";
    policy_allows = 0;
    power_place("a policy that allows no question finds none", 0x07F0, 0x4020, 1, 0, 0);
    policy_allows = 1;
}

/**
 * Check the polled commands of a disk whose power dips, with interrupts on and
 * off: before a flush, beside it, and between a write and its own flush. The
 * flush that finds writes lost fails, once, and the next is well; an error of
 * the link alone fails none.
 */
static void power_polled_rows(void)
{
    static uint8_t buf[512];
    int i;

    for (i = 0; i < 16; i++) {
        struct ahci_disk *d = power_port(i & 1 ? AHCI_COUNT_LOG : AHCI_COUNT_SMART, 1);
        int lost = (i >> 1) & 1, beside = (i >> 2) & 1, rc;

        if (!d) {
            return;
        }
        d->dev.late = 0;
        interrupts_masked = (uint32_t)i >> 3;
        power_lost = lost;
        power_beside = ATA_FLUSH_EXT;
        if (beside) {
            power_besides = 1;
        } else {
            power_cominit(lost);
        }
        rc = ahci_flush_now(&d->dev);
        CHECK("a polled flush fails when the disk lost its power before its end, and else is well",
              rc == (lost ? -EIO : 0) && p0_resets == 1 && !d->dev.unflushed);
        CHECK("and the next one is well", ahci_flush_now(&d->dev) == 0 && p0_resets == 1);
        CHECK("as is a write with its flush", ahci_write(&d->dev, 5, 1, buf) == 0);
        power_besides = 1;
        CHECK("which fails when the disk lost its power between the two, and else is well",
              ahci_write(&d->dev, 5, 1, buf) == (lost ? -EIO : 0) && p0_resets == 2);
        interrupts_masked = 0;
    }
}

/**
 * Check a disk that says which it is and refuses its count after a COMINIT.
 * Four refusals ask it again and lose nothing when the count is then the same;
 * five are taken for a loss of power. Neither gives the port up, and the
 * request that waits ends well, polled or not.
 */
static void power_refused_rows(void)
{
    int i;

    for (i = 0; i < 4; i++) {
        struct ahci_disk *d = power_port(AHCI_COUNT_LOG, 1);
        unsigned lost = i & 1;

        if (!d) {
            return;
        }
        power_refusals = 4 + lost;
        power_cominit(0);
        if (i & 2) {
            CHECK("a polled flush fails after five refusals and not after four",
                  ahci_flush_now(&d->dev) == (lost ? -EIO : 0));
        } else {
            (void)ahci_flush_submit(&d->dev, ncq_request(0, 0, 0, 0));
            power_settle();
            CHECK("the request that waits ends well", ncq_answered(0, 0));
        }
        CHECK("a count refused five times counts as a loss, and four times not",
              d->dev.restarts == lost && power_refusals == 0 && !d->dead && !d->down &&
                  p0_resets == 1 && (reg[P0 + P_CMD] & CMD_ST));
        CHECK("and the engine that a refusal stopped is started again before the next command",
              failed_issues == 0);
    }
}

/**
 * Check a device that sends a COMINIT at every flush: its link, at 3 Gb/s, is
 * slowed at the second, and the sixth after that gives its port up, and the
 * flush ends with EIO, polled or not. One that sends them with no command out
 * keeps its port however many come.
 */
static void power_endless_rows(void)
{
    struct ahci_disk *d;
    int i;

    for (i = 0; i < 2; i++) {
        d = power_port(AHCI_COUNT_LOG, 1);
        if (!d) {
            return;
        }
        power_beside = ATA_FLUSH_EXT;
        power_besides = 1000;
        power_lost = 0;
        if (i == 0) {
            (void)ahci_flush_submit(&d->dev, ncq_request(0, 0, 0, 0));
            power_settle();
            CHECK("a flush that meets a COMINIT each time ends with EIO", ncq_answered(0, -EIO));
        } else {
            CHECK("and a polled one", ahci_flush_now(&d->dev) == -EIO);
        }
        CHECK("with the port given up at the eighth reset",
              d->dead && p0_resets == 8 && d->spd == 1);
        d->dead = d->resets = 0;
    }
    d = power_port(AHCI_COUNT_LOG, 1);
    if (!d) {
        return;
    }
    for (i = 0; i < 10; i++) {
        power_cominit(0);
        ahci_handler(0);
    }
    CHECK("ten that meet no command leave the port in use", !d->dead && d->resets == 0);
    (void)ahci_flush_submit(&d->dev, ncq_request(0, 0, 0, 0));
    power_settle();
    CHECK("and the flush after them is well", ncq_answered(0, 0) && d->dev.restarts == 0);
}

/** Another disk answers the IDENTIFY after a COMINIT, and says nothing of a
 *  count. */
static void power_other_disk(void)
{
    ncq_alone_done();
    another_disk();
}

/**
 * Check a COMINIT that comes while the driver stops the engine for a command
 * that failed: it is not cleared with the failure's status, and the next flush
 * tells of the writes lost. And one that no interrupt has told of when a polled
 * write comes, with another disk on the port: the write is not sent to it.
 */
static void power_hidden_rows(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = power_port(AHCI_COUNT_LOG, 1);

    if (!d) {
        return;
    }
    fail_lba = 9;
    d->depth = 0;
    on_engine_stop = power_dips;
    (void)ncq_submit(0, 9, 0, 0);
    ahci_handler(0);
    CHECK("the read failed, and the disk lost its power meanwhile", !on_engine_stop);
    power_settle();
    CHECK("a loss beside a failure is told by the next flush",
          ahci_flush_now(&d->dev) == -EIO && d->dev.restarts == 1 && !d->dead);

    d = power_port(AHCI_COUNT_LOG, 0);
    if (!d) {
        return;
    }
    power_cominit(1);
    on_command_issued = power_other_disk;
    CHECK("a polled write is not sent to a disk put in the port's",
          ahci_write(&d->dev, 5, 1, buf) == -EIO && d->dead && alone_count == 1 &&
              alone_ops[0] == ATA_IDENTIFY);
    d->dead = 0;
    d->logbuf[2 * AHCI_IDENT_SERIAL] = 0;
}

/** Check a disk whose power dips, and one whose link alone fails, in each state
 *  of the port (`power_state`). */
static void power_rows(void)
{
    int says, i;

    power_start_rows();
    power_log_rows();
    power_place_rows();
    for (says = 0; says <= AHCI_COUNT_SMART; says++) {
        for (i = 0; i < 28; i++) {
            power_state(says, i & 1, (i >> 1) & 1, i >> 2);
        }
    }
    power_polled_rows();
    power_refused_rows();
    power_endless_rows();
    power_hidden_rows();
    ticks_now = 0;
}

/**
 * Check when the block layer is told that a request is sent, which begins its
 * periods: just before its first command, queued or alone, and not while it
 * waits behind others nor when its command is sent again.
 */
static void sent_rows(void)
{
    struct ahci_disk *d = ncq_port();
    int i;

    CHECK("the sent row starts a port", d != 0);
    if (!d) {
        return;
    }
    msi_works = 1;
    ahci_ndisks = 1;
    ahci_base = (uintptr_t)(unsigned long)window;
    ahci_start();
    ahci_base = 0;
    msi_works = 0;
    CHECK("a disk on its interrupt says when it sends a request", d->dev.sender == d);
    ticks_now = 1000;
    sent_requests = issued = 0;
    ncq_request(0, 100, 1, BLOCK_REQ_NOFLUSH)->unsent = 1;
    ncq_request(1, 100, 1, BLOCK_REQ_NOFLUSH)->unsent = 1;
    ncq_request(2, 0, 0, 0)->unsent = 1;
    (void)ahci_submit(&d->dev, &ncq_req[0]);
    CHECK("a write is sent as its queued command is issued",
          sent_requests == 1 && last_sent == &ncq_req[0] && sent_at == 0 && issued == 1);
    (void)ahci_submit(&d->dev, &ncq_req[1]);
    (void)ahci_flush_submit(&d->dev, &ncq_req[2]);
    CHECK("the two behind it wait unsent",
          sent_requests == 1 && ncq_req[1].unsent && ncq_req[2].unsent);
    ticks_now += 90 * TICK_HZ;
    ncq_req[0].periods = 3;
    (void)ahci_late(&d->dev);
    CHECK("the write's periods begin again when a reset takes it back and as it is sent again",
          p0_resets == 2 && d->active == &ncq_req[0] && sent_requests == 3 &&
              last_sent == &ncq_req[0]);
    ahci_handler(0);
    CHECK("the one behind it is sent after it", sent_requests == 4 && last_sent == &ncq_req[1]);
    model_ncq_end(0x1u);
    ahci_handler(0);
    CHECK("and then the flush, just before its command",
          sent_requests == 5 && last_sent == &ncq_req[2] && sent_at + 1 == issued);
    ahci_handler(0);
    (void)ahci_submit(&d->dev, ncq_request(3, 100, 1, 0));
    ahci_handler(0);
    CHECK("the periods of a write begin with its transfer and again with its flush",
          sent_requests == 7 && last_sent == &ncq_req[3] && d->flushing && sent_at + 1 == issued);
    ahci_handler(0);
    for (i = 0; i < 4; i++) {
        CHECK("each ends well", ncq_answered(i, 0));
    }
    d->dev.sender = NULL;
    ticks_now = 0;
}

/* The ways in which a command fails in the retry rows: the bits of PxIS and of
   PxTFD, its status and error, that it ends with, none for one that moved no
   byte; whether the link must be reset; whether a read or a write that failed
   so is not sent again; and the failure in a row that slows the link, 0 for
   none (`retry_slows`). */
static const struct retry_error {
    const char *name;
    uint32_t is;
    uint32_t tfd;
    int link;
    int final;
    int slows;
} retry_errors[] = {
    {"an aborted command", 0x40000000u, 0x0441, 0, 0, 7},
    {"an address that is not found", 0x40000000u, 0x1041, 0, 0, 0},
    {"a device fault", 0x40000000u, 0x4060, 0, 0, 7},
    {"a transfer that moved nothing", 0, 0x0050, 0, 0, 0},
    {"a wrong checksum", 0x40000000u, 0x8441, 1, 0, 2},
    {"an error of the link", 0x08000000u, 0x0050, 1, 0, 2},
    {"an error of the host's bus", 0x20000000u, 0x0050, 1, 0, 0},
    {"wrong data from the host's bus", 0x10000000u, 0x0050, 1, 0, 0},
    {"an error of a device still at work", 0x40000000u, 0x0459, 1, 0, 2},
    {"a sector that cannot be read", 0x40000000u, 0x4041, 0, 1, 0},
    {"a missing address mark", 0x40000000u, 0x0141, 0, 1, 0},
};
#define RETRY_ERRORS (sizeof(retry_errors) / sizeof(retry_errors[0]))

/* What fails: a read, a write that owes its flush, a flush, and the flush half
   of a write. */
enum { RETRY_READ, RETRY_WRITE, RETRY_FLUSH, RETRY_HALF, RETRY_WHATS };
static const char *const retry_whats[RETRY_WHATS] = {"read", "write", "flush", "write's flush"};
static const uint8_t retry_ops[RETRY_WHATS] = {ATA_READ_DMA_EXT, ATA_WRITE_DMA_EXT, ATA_FLUSH_EXT,
                                               ATA_FLUSH_EXT};

/* The row under way: its error, what fails, whether the command stays in its
   slot, how often it fails, and the failures left to the request `retry_of`,
   NULL for a polled command; and the sends of the command that fails. */
static const struct retry_error *retry_error;
static int retry_what, retry_held, retry_times, retry_left;
static const struct block_request *retry_of;
static unsigned retry_sends;

#define RETRY_CHECK(what, cond)                                                             \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            printf("  FAIL: %s, %d times, of a %s%s: %s\n", retry_error->name, retry_times, \
                   retry_whats[retry_what], retry_held ? ", held" : "", (what));            \
            fails++;                                                                        \
        }                                                                                   \
    } while (0)

/** The device ends the command just issued on port 0: with the row's error when
 *  it is the one that fails and has failures left, and else well. */
static void retry_command(void)
{
    struct ahci_disk *d = &ahci_disks[0];
    uint8_t op = d->cmdtable[0][2];
    int bad = 0;

    if (d->active && d->active != retry_of) {
        retry_of = d->active;
        retry_left = retry_times;
    }
    if (op == retry_ops[retry_what]) {
        retry_sends++;
        bad = retry_left > 0;
        retry_left -= bad;
    }
    moved_bytes = bad && !retry_error->is ? 0 : 512;
    complete_command();
    reg[P0 + P_TFD] = bad ? retry_error->tfd : 0x50;
    reg[P0 + P_IS] |= bad ? retry_error->is : 0;
    reg[P0 + P_CI] = bad && retry_held;
    d->recv_fis[AHCI_RFIS_STATUS] = (uint8_t)reg[P0 + P_TFD];
    d->recv_fis[AHCI_RFIS_STATUS + 1] = (uint8_t)(reg[P0 + P_TFD] >> 8);
}

/** Port 0 started for the row under way, its device to fail as it says; NULL
 *  when the port does not start. */
static struct ahci_disk *retry_port(void)
{
    struct ahci_disk *d = silent_port(0);

    if (d) {
        command_completes = immediate_interrupt = 1;
        on_command_issued = retry_command;
        retry_of = NULL;
        retry_left = retry_times;
        retry_sends = 0;
        d->dev.unflushed = 1;
        ticks_now = 1000;
    }
    return d;
}

/** Whether what fails is sent again after the row's error: a flush only after
 *  one that says nothing of the data. */
static int retry_again(void)
{
    int flush = retry_what == RETRY_FLUSH || retry_what == RETRY_HALF;

    return flush ? retry_error->link : !retry_error->final;
}

/** The failure in a row that slows the link, 0 for none. An error of the link
 *  does at the second, or at the fourth once data has moved, as before the
 *  flush half of a write; an error of the device's own only at the seventh once
 *  data has moved, as when a request before ended well. */
static int retry_slows(void)
{
    if (retry_error->slows == 7) {
        return retry_times <= AHCI_TRIES ? 7 : 0;
    }
    return retry_error->slows && retry_what == RETRY_HALF ? 4 : retry_error->slows;
}

/** How often a command is sent whose failures come after `before` others of its
 *  kind: `AHCI_TRIES` times again after the first, or after the one that slows
 *  the link. */
static int retry_sent(int before)
{
    int slows = retry_slows(), most = 1 + AHCI_TRIES;

    if (!retry_again()) {
        return 1;
    }
    if (slows > before && slows - before <= most) {
        most = slows - before + AHCI_TRIES;
    }
    return retry_times < most ? retry_times + 1 : most;
}

/** How a request ends whose failures come after `before` others. */
static int retry_end(int before)
{
    return retry_times < retry_sent(before) ? 0 : -EIO;
}

/** Whether the commands of `n` requests, one after the other, were sent as
 * often
 *  as they should be, with a reset of the link after each failure that asks for
 *  one, and else only for a lower speed. */
static int retry_counts(int n)
{
    int i, sends = 0, bad = 0, resets;

    for (i = 0; i < n; i++) {
        int sent = retry_sent(bad);

        sends += sent;
        bad += retry_times < sent ? retry_times : sent;
    }
    resets = retry_error->link ? bad : retry_slows() && bad >= retry_slows();
    return retry_sends == (unsigned)sends && p0_resets == (unsigned)resets;
}

/** Request `r`, of generation `generation`, for what fails in the row. */
static void retry_submit(struct ahci_disk *d, struct block_request *r, uint32_t generation)
{
    static uint8_t page[512];

    k_memset(r, 0, sizeof(*r));
    r->count = 1;
    r->page = page;
    r->generation = generation;
    r->write = retry_what == RETRY_WRITE || retry_what == RETRY_HALF;
    r->flags = retry_what == RETRY_WRITE ? BLOCK_REQ_NOFLUSH : 0;
    gen_answers[generation % 64] = 0;
    if (retry_what == RETRY_FLUSH) {
        (void)ahci_flush_submit(&d->dev, r);
    } else {
        (void)ahci_submit(&d->dev, r);
    }
}

/** Check the row on two requests, one behind the other, each of which fails as
 *  often: a request's tries are its own. */
static void retry_requests(void)
{
    struct ahci_disk *d = retry_port();
    int i, end = retry_end(0),
           next = retry_end(retry_times < retry_sent(0) ? retry_times : retry_sent(0));

    if (!d) {
        return;
    }
    retry_submit(d, &active_request, 1);
    retry_submit(d, &queued_request, 2);
    for (i = 0; i < 40 && completed < 2; i++) {
        ahci_handler(0);
        (void)look_on(d, 3 * TICK_HZ);
    }
    RETRY_CHECK("each request ends once, as it should",
                completed == 2 && gen_answers[1] == 1 && gen_answers[2] == 1 &&
                    gen_status[1] == end && gen_status[2] == next && lost == 0);
    RETRY_CHECK("after as many tries and resets as it should", retry_counts(2));
    RETRY_CHECK("a flush that failed is still owed",
                d->dev.unflushed == (retry_what < RETRY_FLUSH || (end != 0 && next != 0)));
    RETRY_CHECK("the port goes on, no engine started with its device busy",
                !d->active && !d->queue_head && !d->dead && !d->down && d->alone == 0 &&
                    busy_starts == 0 && (reg[P0 + P_CMD] & CMD_ST));
}

/** Check the row on a polled command. */
static void retry_polled(void)
{
    static uint8_t buf[512];
    struct ahci_disk *d = retry_port();
    int rc, end = retry_end(0);

    if (!d) {
        return;
    }
    if (retry_what == RETRY_READ) {
        rc = ahci_read(&d->dev, 0, 1, buf);
    } else if (retry_what == RETRY_WRITE) {
        rc = ahci_write_cached(&d->dev, 0, 1, buf);
    } else if (retry_what == RETRY_FLUSH) {
        rc = ahci_flush_now(&d->dev);
    } else {
        rc = ahci_write(&d->dev, 0, 1, buf);
    }
    RETRY_CHECK("polled, it ends as it should", rc == end);
    RETRY_CHECK("polled, after as many tries and resets as it should", retry_counts(1));
    RETRY_CHECK("polled, a flush that failed is still owed",
                d->dev.unflushed == (end != 0 || retry_what < RETRY_FLUSH));
    RETRY_CHECK("polled, the port goes on", !d->polling && !d->dead && busy_starts == 0);
}

/**
 * Check each error on each command that runs alone, once, as often as a command
 * is sent again, once more, and always. One that passes is not seen by the
 * caller; one that stays ends with EIO after `AHCI_TRIES` tries, which begin
 * anew when too many errors slow the link; a sector that the device cannot
 * read, and a flush that the device itself failed, end at the first. An error
 * of the link has it reset before each try. The command may stay in its
 * slot or leave it, but for one that ended with no error. The error register
 * says nothing without ERR in the status, as beside a device fault.
 */
static void retry_rows(void)
{
    static const int often[4] = {1, AHCI_TRIES, AHCI_TRIES + 1, 1000};
    unsigned e;
    int i;

    for (e = 0; e < RETRY_ERRORS; e++) {
        retry_error = &retry_errors[e];
        for (i = 0; i < RETRY_WHATS * 4 * 2; i++) {
            retry_what = i % RETRY_WHATS;
            retry_times = often[i / RETRY_WHATS % 4];
            retry_held = i >= RETRY_WHATS * 4;
            if (retry_error->is || (!retry_held && retry_what < RETRY_FLUSH)) {
                retry_requests();
                retry_polled();
            }
        }
    }
    ticks_now = 0;
}

/**
 * Check a queued command that the device failed for a reason that may pass, as
 * its log says: it runs again first, alone, and the others behind it, after a
 * reset of the link when the log tells of a wrong checksum. It ends well, or
 * with EIO after `AHCI_TRIES` tries from its second failure on, which slowed
 * the link or, when the device failed it, ended the queuing; and the others
 * well in either case.
 */
static void ncq_again_rows(void)
{
    int row, i;

    for (row = 0; row < 4; row++) {
        struct ahci_disk *d = ncq_port();
        int link = row & 1, stays = row >> 1;
        unsigned tries = stays ? 1 + AHCI_TRIES : 1;

        CHECK("the row of a queued command that runs again starts a port", d != 0);
        if (!d) {
            return;
        }
        ticks_now = 1000;
        p0_resets = 0;
        ncq_error = link ? 0x84 : 0x04;
        for (i = 0; i < 4; i++) {
            (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 0, 0);
        }
        fail_lba = stays ? 200 : fail_lba;
        model_ncq_fail(1);
        ahci_handler(0);
        (void)look_on(d, TICK_HZ);
        CHECK("a queued command whose error may pass runs again first, alone",
              completed == 0 && d->active == &ncq_req[1] && d->alone == 3 && d->sactive == 0 &&
                  alone_ops[0] == ATA_READ_LOG_EXT && p0_resets == (unsigned)link);
        for (i = 0; i < 20 && completed < 4; i++) {
            ahci_handler(0);
            (void)look_on(d, TICK_HZ);
        }
        CHECK("it ends well when the error passed, and else with EIO",
              ncq_answered(1, stays ? -EIO : 0));
        CHECK("and the others end well",
              ncq_answered(0, 0) && ncq_answered(2, 0) && ncq_answered(3, 0) && completed == 4);
        CHECK("after as many tries, and resets of the link, as it should",
              p0_resets == (link ? 1 + (stays ? tries : 0) : 0) &&
                  alone_count == 1 + tries + 3 + p0_resets && alone_beside == 0);
        (void)ncq_submit(4, 500, 0, 0);
        CHECK("and the next read goes queued, unless the queuing ended",
              ncq_held == (stays && !link ? 0u : 1u) && ncq_bad == 0);
    }
    ticks_now = 0;
}

/**
 * Check queued commands that an error of the link ended, or an error with the
 * device still at work: the device is not asked for its log, which could not
 * say more, the link is reset once, and all of them run again alone, oldest
 * first, and end well.
 */
static void ncq_link_rows(void)
{
    int row, i;

    for (row = 0; row < 2; row++) {
        struct ahci_disk *d = ncq_port();

        CHECK("the row of queued commands and the link starts a port", d != 0);
        if (!d) {
            return;
        }
        ticks_now = 1000;
        p0_resets = 0;
        for (i = 0; i < 4; i++) {
            (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 0, 0);
        }
        reg[P0 + P_TFD] = row ? 0xD1 : 0x50;
        reg[P0 + P_IS] |= row ? AHCI_PxIS_TFES : AHCI_PxIS_IFS;
        reg[R_IS] |= 1u;
        ahci_handler(0);
        (void)look_on(d, TICK_HZ);
        CHECK("an error of the link has it reset with no question for the log",
              p0_resets == 1 && completed == 0 && alone_count == 2 &&
                  alone_ops[0] == ATA_IDENTIFY && alone_ops[1] == ATA_READ_DMA_EXT);
        CHECK("and every queued command runs again alone, the oldest first",
              d->active == &ncq_req[0] && d->alone == 3 && d->sactive == 0);
        for (i = 0; i < 4; i++) {
            ahci_handler(0);
        }
        CHECK("and ends well", ncq_answered(0, 0) && ncq_answered(1, 0) && ncq_answered(2, 0) &&
                                   ncq_answered(3, 0) && completed == 4 && alone_beside == 0);
    }
    ticks_now = 0;
}

/* The rows of the steps by which too many failures lower a port's setting: what
   the device answers to each command that moves data, in order, and what the
   driver lowers after each answer, for a disk that queues and for one that runs
   one command at a time. The counts and the times are those of
   `ata_eh_speed_down_verdict` (drivers/ata/libata-eh.c, in 6.18.67).

   Answers: `.` the command ends well; `L` an interface error, `C` a wrong
   checksum, `D` and `P` an aborted command with SERR.ERR.T and .P, `X` a
   COMINIT; `T` none in time, `S` none with the disk not busy, `E` none with
   SERR.ERR.T, `R` an aborted command with a breach of the link's
   protocol, `W` an error with DRQ, `Y` an error without DRDY; `A` an aborted
   command, `F` a device fault; `U` a sector that cannot be read, `I` one that is
   not found, `M` a missing address mark, `B` and `b` the errors of the host's
   bus. Between them `m` is a minute since the row's first failure or the last
   `m`, and `t` a tick more.

   Steps: `-` none, `q` the queuing ends, `s` the link is slowed, from 6 Gb/s to
   3 and to 1.5, and `x` the port is given up. The link runs at `link`, as
   SSTS.SPD has it, with no limit, at 6 Gb/s for 0; and with `no_log` the disk
   keeps no log of queued commands. */
static const struct setting_row {
    const char *answers;
    const char *queued;
    const char *alone;
    uint8_t link;
    uint8_t no_log;
} setting_rows[] = {
    /* Of a disk that has moved no data two are too many, and go on counting. */
    {"LLLLLLLL", "-ss-----", "-ss-----"},
    {"CDPL", "-ss-", "-ss-"},
    {"AAAAAAAAAAAA", "-q----------", "------------"},
    {"FA", "-q", "--"},
    {"TTT", "-qs", "-ss"},
    {"SST", "-qs", "-ss"},
    {"EE", "-s", "-s"},
    {"WYR", "-qs", "-ss"},
    {"RL", "-s", "-s"},
    {"LA", "--", "--"},
    {"ALA", "--q", "---"},
    {"XXXXXXXXX", "-ss-----x", "-ss-----x"},
    /* Of one that has, four, or seven of the device's, and the count begins
       anew after each step. */
    {".LLLLLLLLL", "----s---s-", "----s---s-"},
    {".L.C.D.P.L.L.L.L", "-------s-------s", "-------s-------s"},
    {".AAAAA", "----q-", "------"},
    {".A.A.A.A", "-------q", "--------"},
    {".A.A.A.A.A.A.A.A.A.A.A", "-------q-------------s", "-------------s--------"},
    {".TTTTTTT", "----q-ss", "----s---"},
    {".T.T.T.T", "-------q", "-------s"},
    {".EEEE", "----s", "----s"},
    {".D.D.D.D", "-------s", "-------s"},
    {".TLATA", "-----q", "------"},
    {".TLWL", "----s", "----s"},
    {"L.LLL", "----s", "----s"},
    {".XXXXXXXXXXXXXX", "----s---s-----x", "----s---s-----x"},
    /* A link that runs slower than it may, which is slowed from there. */
    {"LLL", "-s-", "-s-", 2},
    {"LLL", "---", "---", 1},
    {".A.A.A.AXXXXXX", "-------q-----x", "-------------x", 1},
    /* A disk whose failed queued command nothing names. */
    {".A.A.A.A", "-------q", "--------", 0, 1},
    {"AA", "-q", "--", 0, 1},
    /* More than are kept. */
    {".LLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLL", "----s---s--------------------------------",
     "----s---s--------------------------------"},
    /* What the disk explains, and the host's bus, never count. */
    {"UUUUUUUU", "--------", "--------"},
    {"IIIIIIII", "--------", "--------"},
    {"MMMMMMMM", "--------", "--------"},
    {"BBBBbbbb", "--------", "--------"},
    {".UUUUUUUU", "---------", "---------"},
    {".LULIL", "------", "------"},
    /* Five minutes and ten, to the tick. */
    {"LmmmmmL", "-s", "-s"},
    {"LmmmmmtL", "--", "--"},
    {".LLLmmmmmmmmmmL", "----s", "----s"},
    {".LLLmmmmmmmmmmtL", "-----", "-----"},
};
#define SETTING_ROWS (sizeof(setting_rows) / sizeof(setting_rows[0]))

/* The row under way: the next answer and the step it is due, the setting after
   the last answer, a minute's mark, and whether the step of the last answer is
   still to be looked at; and the answers whose step was wrong. */
static const char *setting_answer, *setting_step;
static uint32_t setting_speed;
static int setting_depth, setting_open;
static uint64_t setting_mark;
static unsigned setting_wrong;
/* The status and error of the queued command that failed, for the log. */
static uint8_t setting_status;

/** The speed that `d`'s port allows its link, `link_speed` at most. */
static uint32_t setting_limit(const struct ahci_disk *d)
{
    return d->spd && d->spd < link_speed ? d->spd : link_speed;
}

/** Look at the step after the last answer, as the next command is issued and
 * what  that answer began is over: the driver lowered what the row says, and
 * logged it
 *  once, and the link runs at the speed it may. */
static void setting_look(struct ahci_disk *d)
{
    int queue = setting_depth > 0 && d->depth == 0, slow = setting_limit(d) < setting_speed;
    char step = d->dead ? 'x' : queue ? 'q' : slow ? 's' : '-';

    if (!setting_open) {
        return;
    }
    setting_open = 0;
    setting_wrong += step != *setting_step || (queue && slow) || logged_queue != queue ||
                     logged_speed != slow || (slow && setting_speed - setting_limit(d) != 1) ||
                     d->dev.one_at_a_time != (d->depth == 0) ||
                     (!d->dead && ahci_link_speed(0) != setting_limit(d));
    setting_step++;
    setting_speed = setting_limit(d);
    setting_depth = d->depth;
    logged_queue = logged_speed = 0;
}

/** The next answer of the row, `.` after its end, with the time gone on to it.
 * */
static char setting_next(struct ahci_disk *d)
{
    char answer;

    setting_look(d);
    if (*setting_answer == 'm') {
        setting_mark = d->failure[0].tick;
    }
    while (*setting_answer == 'm' || *setting_answer == 't') {
        setting_mark += *setting_answer == 'm' ? 60u * TICK_HZ : 1u;
        ticks_now = setting_mark;
        setting_answer++;
    }
    answer = *setting_answer;
    if (!answer) {
        return '.';
    }
    setting_answer++;
    setting_open = 1;
    return answer;
}

/** Put `answer`, one of a failure, in port 0's registers, for the command of
 *  `tag` when it is queued and for the one that runs alone when `tag` is -1. */
static void setting_fail(char answer, int tag)
{
    struct ahci_disk *d = &ahci_disks[0];
    uint32_t is = AHCI_PxIS_TFES, tfd = 0x0441, serr = 0;

    switch (answer) {
    case 'L':
        is = AHCI_PxIS_IFS;
        tfd = 0x50;
        break;
    case 'B':
        is = AHCI_PxIS_HBFS;
        tfd = 0x50;
        break;
    case 'b':
        is = AHCI_PxIS_HBDS;
        tfd = 0x50;
        break;
    case 'C':
        tfd = 0x8441;
        break;
    case 'D':
        serr = 0x100;
        break;
    case 'P':
        serr = 0x200;
        break;
    case 'R':
        serr = 0x400;
        break;
    case 'W':
        tfd = 0x0459;
        break;
    case 'Y':
        tfd = 0x0401;
        break;
    case 'F':
        tfd = 0x4060;
        break;
    case 'U':
        tfd = 0x4041;
        break;
    case 'I':
        tfd = 0x1041;
        break;
    case 'M':
        tfd = 0x0141;
        break;
    default:
        break;
    }
    if (tag >= 0 && is == AHCI_PxIS_TFES && ncq_no_log) {
        model_qemu_fail(tag);
    } else if (tag >= 0 && is == AHCI_PxIS_TFES) {
        model_ncq_fail(tag);
        setting_status = answer == 'F' ? 0x60 : 0x41;
        ncq_error = (uint8_t)(tfd >> 8);
    }
    d->recv_fis[AHCI_RFIS_STATUS] = (uint8_t)tfd;
    d->recv_fis[AHCI_RFIS_STATUS + 1] = (uint8_t)(tfd >> 8);
    reg[P0 + P_TFD] = tfd;
    reg[P0 + P_IS] |= is;
    reg[P0 + P_SERR] |= serr;
    reg[R_IS] |= 1u;
}

/** Whether `answer` leaves the command out. */
static int setting_mute(char answer)
{
    return answer == 'T' || answer == 'S' || answer == 'E' || answer == 'X';
}

/** Leave the command that is out on port 0 without an answer, as `answer` says.
 * */
static void setting_silent(char answer)
{
    reg[P0 + P_TFD] = answer == 'S' ? 0x50 : 0xD0;
    if (answer == 'X') {
        reg[P0 + P_SERR] |= SERR_X;
        reg[R_IS] |= 1u;
    } else if (answer == 'E') {
        reg[P0 + P_SERR] |= 0x100;
    }
}

/** Answer the command just issued alone on port 0: a question well, and one
 * that
 *  moves data as the row says. */
static void setting_alone(void)
{
    struct ahci_disk *d = &ahci_disks[0];
    uint8_t op = d->cmdtable[0][2];
    char answer;

    immediate_interrupt = 1;
    ncq_alone_done();
    reg[P0 + P_TFD] = 0x50;
    if (op == ATA_READ_LOG_EXT && ncq_no_log) {
        setting_fail('A', -1);
    } else if (op == ATA_READ_LOG_EXT) {
        d->logbuf[2] = setting_status;
    }
    if (op != ATA_READ_DMA_EXT && op != ATA_WRITE_DMA_EXT) {
        return;
    }
    answer = setting_next(d);
    if (setting_mute(answer)) {
        immediate_interrupt = 0;
        reg[P0 + P_CI] = 1;
        setting_silent(answer);
    } else if (answer != '.') {
        setting_fail(answer, -1);
    }
}

/** Answer the queued command that is out on port 0 as the row says. */
static void setting_queued(void)
{
    int tag = 0;
    char answer = setting_next(&ahci_disks[0]);

    while (!(ncq_held & (1u << tag))) {
        tag++;
    }
    if (answer == '.') {
        model_ncq_end(1u << tag);
    } else if (setting_mute(answer)) {
        setting_silent(answer);
    } else {
        setting_fail(answer, tag);
    }
}

/** Port 0 for the row `row`, on a controller of 6 Gb/s, `queued` or not; NULL
 *  when it does not start. */
static struct ahci_disk *setting_port(const struct setting_row *row, int queued)
{
    struct ahci_disk *d = ncq_port();

    if (!d) {
        return NULL;
    }
    link_speed = row->link ? row->link : 3;
    reg[P0 + P_SSTS] = 0x103u | (link_speed << 4);
    ncq_no_log = row->no_log;
    d->dev.late = ahci_late;
    if (ahci_port_start(d) != 0) {
        return NULL;
    }
    d->depth = queued ? AHCI_TAGS : 0;
    d->dev.one_at_a_time = !queued;
    on_command_issued = setting_alone;
    setting_answer = row->answers;
    setting_step = queued ? row->queued : row->alone;
    setting_speed = link_speed;
    setting_depth = d->depth;
    setting_open = logged_queue = logged_speed = 0;
    setting_wrong = 0;
    p0_resets = 0;
    ticks_now = 1000u * TICK_HZ;
    return d;
}

/** Whether the row went as it says: every answer given and each followed by its
 *  step, no request lost, and each limit written with the PHY off. */
static int setting_went(struct ahci_disk *d)
{
    setting_look(d);
    if (!*setting_answer && !*setting_step && !setting_wrong && lost == 0 && live_limits == 0 &&
        busy_starts == 0 && running_starts == 0 && ncq_bad == 0 && alone_beside == 0) {
        d->dead = 0;
        return 1;
    }
    printf("  at \"%s\", \"%s\": %u wrong, limit %u, depth %d, %u resets, live %u\n",
           setting_answer, setting_step, setting_wrong, (unsigned)d->spd, d->depth, p0_resets,
           live_limits);
    d->dead = 0;
    return 0;
}

/** Run the row on requests, a read at a time, each sent again as the driver
 *  does, until its answers are given; 1 when it went as it says. */
static int setting_requests(const struct setting_row *row, int queued)
{
    struct ahci_disk *d = setting_port(row, queued);
    int i, n = 0, once = 1;

    if (!d) {
        return 0;
    }
    for (i = 0; i < 400 && (*setting_answer || setting_open) && !d->dead; i++) {
        if (completed == (unsigned)n) {
            once &= n == 0 || gen_answers[(100u + (uint32_t)((n - 1) % 12)) % 64] == 1;
            (void)ncq_submit(n % 12, 100u, 0, 0);
            n++;
        }
        if (ncq_held) {
            setting_queued();
        }
        if ((d->active || d->sactive) && !(reg[R_IS] & 1u)) {
            ticks_now += 90u * TICK_HZ;
            ncq_req[(n - 1) % 12].periods += 3;
            (void)ahci_late(&d->dev);
        }
        ahci_handler(0);
        (void)look_on(d, 5u * TICK_HZ);
    }
    return setting_went(d) && once;
}

/** Run the row on polled reads, which have no queue. */
static int setting_polled(const struct setting_row *row)
{
    static uint8_t buf[512];
    struct ahci_disk *d = setting_port(row, 0);
    int i;

    if (!d) {
        return 0;
    }
    for (i = 0; i < 400 && (*setting_answer || setting_open) && !d->dead; i++) {
        (void)ahci_read(&d->dev, 100, 1, buf);
    }
    return setting_went(d);
}

/**
 * Check what is lowered after each failure (`setting_rows`), on queued
 * commands, on requests that run alone, and on polled commands; the log says it
 * once.
 */
static void setting_step_rows(void)
{
    unsigned i;

    for (i = 0; i < SETTING_ROWS; i++) {
        const struct setting_row *row = &setting_rows[i];
        int queued = setting_requests(row, 1), alone = setting_requests(row, 0);

        if (!queued || !alone || !setting_polled(row)) {
            printf("  FAIL: \"%s\" lowers the setting step by step, %s\n", row->answers,
                   !queued  ? "queued"
                   : !alone ? "alone"
                            : "polled");
            fails++;
        }
    }
    ticks_now = 0;
}

/** Run the row on a port whose requests are a write, a flush, a write of the
 * same  sector and a read of it, each command that moves data failing at the
 * link four
 *  times; 1 when they end in the order they came, each once and well, with the
 *  link at its lowest speed. */
static int setting_order(int queued)
{
    static const struct setting_row row = {"LLLL.LLLL.LLLL.", "-ss------------", "-ss------------"};
    struct ahci_disk *d = setting_port(&row, queued);
    int i, ends = 0, ordered = 1;

    if (!d) {
        return 0;
    }
    (void)ncq_submit(0, 100, 1, BLOCK_REQ_NOFLUSH);
    (void)ahci_flush_submit(&d->dev, ncq_request(1, 0, 0, 0));
    (void)ncq_submit(2, 100, 1, BLOCK_REQ_NOFLUSH);
    (void)ncq_submit(3, 100, 0, 0);
    for (i = 0; i < 100 && ends < 4; i++) {
        if (ncq_held) {
            setting_queued();
        }
        ahci_handler(0);
        (void)look_on(d, 5u * TICK_HZ);
        while (ends < 4 && gen_answers[(100u + (uint32_t)ends) % 64] != 0) {
            ends++;
        }
        ordered &= completed == (unsigned)ends;
    }
    for (i = 0; i < 4; i++) {
        ordered &= ncq_answered(i, 0);
    }
    setting_open = 0;
    return ordered && !*setting_answer && !setting_wrong && d->spd == 1 && d->dev.unflushed &&
           alone_beside == 0 && ncq_bad == 0;
}

/** A COMRESET after which port 0's device stays busy: its signature never
 * comes. */
static void device_busy_on(void)
{
    signature_never = 1;
}

/** A COMRESET after which port 0's link runs at 3 Gb/s, and stays down after
 * the
 *  next. */
static void link_worsens(void)
{
    link_comes_up = p0_resets == 1;
    link_speed = 2;
}

/**
 * Check the speed at which the link of a disk that does not come back is reset
 * again, as `ata_eh_reset` and `ata_eh_handle_dev_fail` choose it: a step lower
 * each time when the link stays down; at the third and last reset when the disk
 * is there and answers no question; and at the last when it stays busy. Then
 * the port is given up. A link that ran at 3 Gb/s when the disk was last there,
 * with no limit, is slowed from that speed.
 */
static void setting_away_rows(void)
{
    static const struct setting_row row = {"LL", "--", "--"};
    static const uint8_t speeds[4][AHCI_AWAY_TRIES + 1] = {
        {0, 2, 1, 1}, {0, 0, 2}, {0, 0, 0, 2}, {0, 0, 1, 1, 1}};
    static void (*const comes[4])(void) = {ncq_comreset, device_mute, device_busy_on, link_worsens};
    int away;
    unsigned i, same, resets;

    for (away = 0; away < 4; away++) {
        struct ahci_disk *d = setting_port(&row, 0);

        CHECK("the row of a disk that stays away starts a port", d != 0);
        if (!d) {
            return;
        }
        d->proved = 1;
        on_comreset = comes[away];
        link_comes_up = away != 0;
        (void)ncq_submit(0, 100, 0, 0);
        ahci_handler(0);
        (void)look_on(d, 120u * TICK_HZ);
        resets = away == 1 ? AHCI_NAME_TRIES : AHCI_AWAY_TRIES + (away == 3);
        if (away == 3) {
            ahci_handler(0);
            (void)look_on(d, 120u * TICK_HZ);
        }
        for (i = 0, same = 0; i < resets; i++) {
            same += p0_reset_spd[i] == speeds[away][i];
        }
        CHECK("a disk that stays away has its link reset at the speeds of Linux's",
              same == resets && p0_resets == resets && live_limits == 0);
        CHECK("and then its port is given up", d->dead && ncq_answered(0, -EIO));
        d->dead = 0;
    }
}

/** The disk refuses the command just issued, a question, as one it does not
 *  know. */
static void question_refused(void)
{
    setting_fail('A', -1);
}

/**
 * Check that a request without an answer at the time-out that lowers the
 * setting runs again at the new one, though it had run twice, and ends well
 * there.
 */
static void setting_again_rows(void)
{
    static const struct setting_row rows[2] = {{"TT.", "-q-", "-s-"}, {"TTT.", "-qs-", "-ss-"}};
    int i;

    for (i = 0; i < 4; i++) {
        CHECK("a request runs again at each lowered setting, and ends well",
              setting_requests(&rows[i & 1], i >> 1) && ncq_answered(0, 0));
    }
}

/**
 * Check what is no failure of a port: a command that a polled caller could wait
 * for less than five seconds, one taken back for such a caller, and a question
 * that the disk refuses. A command that had its five seconds is one, and so is
 * an error of the link under a question. The next start of the port forgets
 * them all.
 */
static void setting_count_rows(void)
{
    static const struct setting_row row = {"TT", "--", "--"};
    static uint8_t buf[512];
    struct ahci_disk *d = setting_port(&row, 0);
    uint32_t steps, i;

    CHECK("the row of what counts starts a port", d != 0);
    if (!d) {
        return;
    }
    for (i = 0; i < 2; i++) {
        steps = AHCI_CMD_STEPS_MASKED - 1 + i;
        CHECK("a polled read without an answer fails",
              ahci_claim(d, ATA_READ_DMA_EXT, &steps) == 0 &&
                  ahci_command_claimed(d, ATA_READ_DMA_EXT, 0, 1, buf, 512, 0, &steps) == -EIO);
        ahci_release(d);
        CHECK("and counts when it had five seconds", d->failures == i);
        steps = AHCI_CMD_STEPS;
        CHECK("and the port recovers", ahci_port_wait(d, &steps) == 0);
    }
    d = setting_port(&row, 0);
    if (!d) {
        return;
    }
    (void)ncq_submit(0, 100, 0, 0);
    CHECK("a read taken back after five seconds for a polled command does not count",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, 512, 0) == 0 && p0_resets == 1 &&
              d->failures == 0);
    d = setting_port(&row, 0);
    if (!d) {
        return;
    }
    on_command_issued = question_refused;
    CHECK("nor does a question that the disk refuses",
          ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, 512, 0) == -EIO && d->failures == 0);
    d = setting_port(&row, 0);
    if (!d) {
        return;
    }
    CHECK("and a flush that ends well says nothing of data", ahci_flush_now(&d->dev) == 0);
    (void)ahci_flush_submit(&d->dev, ncq_request(0, 0, 0, 0));
    ahci_handler(0);
    CHECK("polled or not", ncq_answered(0, 0) && !d->proved);
    d->proved = d->unread = d->lowered = 1;
    d->failures = 7;
    CHECK("and a port that starts has no failure and no data behind it",
          ahci_port_start(d) == 0 && !d->proved && !d->unread && !d->lowered && d->failures == 0);
    d->active = 0;
    ticks_now = 0;
}

/** Check native command queuing. */
static void ncq_rows(void)
{
    ncq_again_rows();
    ncq_link_rows();
    setting_step_rows();
    CHECK("requests end in the order they came as the link is slowed, queued", setting_order(1));
    CHECK("and alone", setting_order(0));
    setting_again_rows();
    setting_away_rows();
    setting_count_rows();
    ncq_depth_rows();
    ncq_issue_rows();
    ncq_order_rows();
    ncq_flush_rows();
    ncq_error_rows();
    ncq_nolog_rows();
    ncq_drain_rows();
    ncq_late_rows();
    ncq_late_order_rows();
    ncq_back_rows();
    ncq_dead_rows();
    sent_rows();
}

/** Check queued completions, independent ports and restart after polling. */
static void interrupt_rows(void)
{
    quick_completions();
    received_status();
    independent_ports(0);
    independent_ports(1);
    polled_queue_restart(0);
    polled_queue_restart(1);
    polled_queue_restart(2);
    held_command_rows();
    retry_rows();
    slow_disk_rows();
    late_lost_rows();
    late_alone_rows();
    late_silent_rows();
    late_away_rows();
    late_return_rows();
    late_identify_rows();
    late_refusal_rows();
    late_mute_rows();
    polled_away_rows();
    old_question_rows();
    stop_slow_rows();
    stop_later_rows();
    log_slow_rows();
    polled_recovery_rows();
    look_shared_rows();
    late_jump_rows();
    drain_slow_rows();
    polled_drain_counted();
    polled_flush_pending();
    port_lock_rows();
    claim_bound_rows();
    claim_wait_rows();
    claim_deadline_rows();
    claim_recovery_rows();
}

/**
 * Check that a polled transfer moves through the port's own pages: the
 * controller is given those and never the caller's buffer, a write's bytes are
 * in them when its command is issued, a read's come back from them, and a read
 * that failed leaves the caller's buffer as it was. A transfer of more than the
 * pages hold is refused with no command issued.
 */
static void polled_pages_rows(void)
{
    static uint8_t buf[3 * 4096] __attribute__((aligned(4096)));
    struct ahci_disk *d = &ahci_disks[0];
    volatile ahci_prdt_t *prdt = (volatile ahci_prdt_t *)(d->cmdtable[0] + AHCI_PRDT_OFFSET);
    unsigned i, same;

    model_reset();
    CHECK("the port starts for the polled pages' rows",
          ahci_select_port() == 0 && ahci_port_start(d) == 0);
    d->dev.sector_count = 1000;
    d->dev.drvdata = d;
    for (i = 0; i < sizeof(buf); i++) {
        buf[i] = (uint8_t)(i * 7u + 3u);
    }
    moved_bytes = 2 * 4096;
    CHECK("a polled write from the middle of a page is given",
          ahci_run_command(d, ATA_WRITE_DMA_EXT, 0, 16, buf + 2048, 2 * 4096, 1) == 0);
    CHECK("with the port's two pages in the table",
          (((ahci_cmd_header_t *)d->cmdlist)->dw0 >> 16) == 2 &&
              prdt[0].dba == (uint32_t)paging_virt_to_phys((uintptr_t)d->polled) &&
              prdt[1].dba == (uint32_t)paging_virt_to_phys((uintptr_t)d->polled + 4096));
    for (i = 0, same = 1; i < 2 * 4096; i++) {
        same &= d->polled[i] == buf[2048 + i];
        d->polled[i] = (uint8_t)(i * 5u + 1u);
    }
    CHECK("which hold the bytes written", same);
    CHECK("a polled read into the middle of a page is given",
          ahci_read(&d->dev, 0, 16, buf + 2048) == 0);
    for (i = 0, same = 1; i < 2 * 4096; i++) {
        same &= buf[2048 + i] == (uint8_t)(i * 5u + 1u);
        d->polled[i] = 0xEE;
    }
    CHECK("and its bytes come back from the pages, and no more",
          same && buf[2047] == (uint8_t)(2047 * 7u + 3u) &&
              buf[2048 + 2 * 4096] == (uint8_t)((2048 + 2 * 4096) * 7u + 3u));
    fatal_status = 1;
    CHECK("a read that fails leaves the buffer as it was",
          ahci_read(&d->dev, 0, 16, buf + 2048) == -EIO && buf[2048] == 1);
    fatal_status = 0;
    d->dev.sector_count = 1u << 20;
    issued = 0;
    CHECK("a transfer larger than the pages is refused with nothing issued",
          ahci_read(&d->dev, 0, AHCI_REQ_SECTORS + 1, buf) == -EIO && issued == 0);

    CHECK("a port has 64 KiB for polled commands on 32 MiB, and all of 1 MiB from 256 MiB",
          poll_pages(2247u) == 16u && poll_pages(0x8000u) == 128u && poll_pages(0x10000u) == 256u &&
              poll_pages(0x400000u) == 256u);
}

/* The ways into the recovery of a port, which stops its command engine: what
   fails, whether its commands are queued ones, how many of them are in flight,
   the stops that end well before the engine sticks, and, when a reset of the
   link stops it, the resets made in all and the requests that end with EIO, a
   bit each; the others in flight run again. */
enum {
    ENGINE_SLOT,
    ENGINE_LEFT,
    ENGINE_POLLED,
    ENGINE_LOG,
    ENGINE_NO_LOG,
    ENGINE_LINK,
    ENGINE_LATE,
    ENGINE_LATE_QUEUED,
    ENGINE_DRAIN,
    ENGINE_REFUSED,
    ENGINE_PATHS
};
static const struct {
    const char *name;
    int queued;
    int flight;
    unsigned stops;
    unsigned resets;
    unsigned failed;
} engine_path[ENGINE_PATHS] = {
    {"a fatal error with the command in its slot", 0, 1, 0, 1, 1},
    {"a fatal error once the command had left its slot", 0, 1, 0, 1, 1},
    {"a failed polled command", 0, 0, 0, 1, 0},
    {"a failed queued command whose log is lost with the reset", 1, 3, 0, 1, 0},
    {"a failed read of the log", 1, 3, 1, 1, 0},
    {"a link error with commands queued", 1, 3, 0, 1, 0},
    {"a command with no answer", 0, 1, 0, 1, 0},
    {"queued commands with no answer", 1, 3, 0, 1, 0},
    {"a polled command behind one with no answer", 0, 1, 0, 1, 0},
    {"a refused IDENTIFY after a reset", 0, 1, 1, 2, 0},
};

/* The way the row is on, whose name a failed check prints. */
static int engine_at;

#define ENGINE_CHECK(what, cond)                                             \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("  FAIL: %s: %s\n", engine_path[engine_at].name, (what)); \
            fails++;                                                         \
        }                                                                    \
    } while (0)

/** A COMRESET after which the device holds no command and answers again. */
static void engine_comreset(void)
{
    ncq_held = 0;
    command_completes = 1;
    fatal_status = 0;
}

/** A COMRESET after which the device holds no command and refuses IDENTIFY. */
static void engine_refuses(void)
{
    ncq_held = 0;
    fatal_status = 2;
}

/** Submit the flush that waits behind the commands in flight: the request after
 *  theirs. */
static void engine_submit_flush(void)
{
    int i = engine_path[engine_at].flight;

    (void)ahci_flush_submit(&ahci_disks[0].dev, ncq_request(i, 0, 0, 0));
}

/** Two ports started, port 0 with the commands of way `engine_at` in flight and
 *  a flush behind them, its engine to stick as `stuck` says (`engine_stuck`);
 *  NULL when they do not start. */
static struct ahci_disk *engine_port(int stuck)
{
    struct ahci_disk *d = ncq_port(), *other = &ahci_disks[1];
    int i, queued = engine_path[engine_at].queued;

    if (!d) {
        return NULL;
    }
    reg[R_PI] = 3;
    reg[P1 + P_SSTS] = 0x123;
    reg[P1 + P_SIG] = 0x101;
    if (ahci_select_port() != 0 || ahci_ndisks != 2 || ahci_port_start(d) != 0 ||
        ahci_port_start(other) != 0) {
        return NULL;
    }
    d->dev.late = ahci_late;
    d->depth = queued ? AHCI_TAGS : 0;
    other->dev.sector_count = 1000;
    other->dev.drvdata = other;
    other->depth = 0;
    other->active = 0;
    other->queue_head = other->queue_tail = 0;
    on_comreset = engine_at == ENGINE_REFUSED ? engine_refuses : engine_comreset;
    command_completes = 0;
    ticks_now = 1000;
    for (i = 0; i < engine_path[engine_at].flight; i++) {
        (void)ncq_submit(i, 100u * (uint32_t)(i + 1), 0, 0);
    }
    if (engine_at == ENGINE_POLLED) {
        on_command_pending = engine_submit_flush;
    } else {
        engine_submit_flush();
    }
    if (queued) {
        command_completes = 1; /* those that run alone */
    }
    reg[P0 + P_IE] = AHCI_PxIE_WANTED;
    engine_stuck = stuck;
    good_stops = engine_path[engine_at].stops;
    p0_resets = delays = 0;
    look_in = 0;
    return d;
}

/** Fail the commands in flight on `d` in the way `engine_at`, which recovers
 *  the port. Returns what the polled command of the way did, or 0. */
static int engine_fail(struct ahci_disk *d)
{
    static uint8_t buf[512];
    int i;

    switch (engine_at) {
    case ENGINE_SLOT:
    case ENGINE_LEFT:
        reg[P0 + P_TFD] = 0x4041;
        reg[P0 + P_IS] = AHCI_PxIS_TFES;
        reg[R_IS] = 1;
        if (engine_at == ENGINE_LEFT) {
            reg[P0 + P_CI] = 0;
        }
        ahci_handler(0);
        return 0;
    case ENGINE_POLLED:
        fatal_status = 2;
        return ahci_run_command(d, ATA_READ_DMA_EXT, 0, 1, buf, sizeof(buf), 0);
    case ENGINE_LOG:
        model_ncq_fail(1);
        ahci_handler(0);
        return 0;
    case ENGINE_NO_LOG:
        model_qemu_fail(1);
        ahci_handler(0);
        return 0;
    case ENGINE_LINK:
        reg[P0 + P_IS] |= AHCI_PxIS_IFS;
        reg[R_IS] |= 1u;
        ahci_handler(0);
        return 0;
    case ENGINE_DRAIN:
        return ahci_run_command(d, ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0);
    default:
        ticks_now += 30 * TICK_HZ;
        for (i = 0; i < 4; i++) {
            ncq_req[i].periods = 1;
        }
        (void)ahci_late(&d->dev);
        return 0;
    }
}

/** Whether the interrupts and the looks of the way `engine_at` have waited no
 *  longer than `steps`; a polled caller waits for the engine too, with the
 *  interrupts as they were, and for a command that has no answer. */
static int engine_waited(unsigned steps)
{
    if (engine_at == ENGINE_DRAIN) {
        steps += AHCI_CMD_STEPS_MASKED + 2u * AHCI_ENGINE_TICKS * (AHCI_TICK_US / 10u);
    } else if (engine_at == ENGINE_POLLED) {
        steps += AHCI_FATAL_EVERY;
    }
    return delays <= steps;
}

/** Whether port 1 reads a sector well, whatever port 0 is in. */
static int engine_other_reads(void)
{
    static uint8_t page[512];
    static struct block_request r;
    struct ahci_disk *other = &ahci_disks[1];
    unsigned before = completed;
    int was = command_completes, fatal = fatal_status;

    k_memset(&r, 0, sizeof(r));
    r.count = 1;
    r.page = page;
    r.generation = 63;
    command_completes = fatal_status = 0;
    if (ahci_submit(&other->dev, &r) != 0 || other->active != &r) {
        return 0;
    }
    answer_port(1, 512);
    command_completes = was;
    fatal_status = fatal;
    return completed == before + 1 && last_completed == &r && last_status == 0 && !other->active;
}

/** `sum` carried on over the `n` bytes at `p`. */
static uint32_t engine_sum(uint32_t sum, const volatile void *p, uint32_t n)
{
    const volatile uint8_t *at = (const volatile uint8_t *)p;

    while (n-- > 0) {
        sum = (sum ^ *at++) * 16777619u;
    }
    return sum;
}

/** The sum of all the memory of port `d` that a running engine may use: its
 *  command list and tables, its FIS area, its log and its polled commands'
 *  pages. */
static uint32_t engine_memory(const struct ahci_disk *d)
{
    uint32_t sum = engine_sum(2166136261u, d->cmdlist, sizeof(d->cmdlist));

    sum = engine_sum(sum, d->cmdtable, sizeof(d->cmdtable));
    sum = engine_sum(sum, d->recv_fis, sizeof(d->recv_fis));
    sum = engine_sum(sum, d->logbuf, sizeof(d->logbuf));
    return engine_sum(sum, d->polled, AHCI_POLL_PAGES * 4096u);
}

/**
 * Check a port whose engine stops only with a reset of its link: one reset
 * stops it, no engine is started while it runs or while the device is busy, and
 * the port goes on. The requests end as after any other recovery: the failed
 * ones with EIO, the others and the flush behind them well, each once; and so
 * does the next one.
 */
static void engine_helped(void)
{
    struct ahci_disk *d = engine_port(2);
    int i, rc, each = 1, flight = engine_path[engine_at].flight;
    uint32_t took = 0;

    ENGINE_CHECK("the row starts its ports", d != 0);
    if (!d) {
        return;
    }
    rc = engine_fail(d);
    ENGINE_CHECK("a polled command ends as its own answer says",
                 rc == (engine_at == ENGINE_POLLED ? -EIO : 0));
    if (engine_at == ENGINE_REFUSED) {
        took = look_on(d, TICK_HZ + 1);
        ENGINE_CHECK("the device is asked again a second later",
                     d->down && look_in == TICK_HZ && !(reg[P0 + P_CMD] & CMD_CR));
        engine_comreset();
        reg[P0 + P_TFD] = 0x50;
    }
    took += look_on(d, 3 * TICK_HZ);
    ENGINE_CHECK("with no interrupt of more than two COMRESETs, and in the time the engine has",
                 engine_waited(engine_path[engine_at].resets * 200u) &&
                     took <= (engine_at == ENGINE_REFUSED ? 3u * TICK_HZ : TICK_HZ + 1u));
    ENGINE_CHECK("the link's reset stops the engine, and the port goes on",
                 p0_resets == engine_path[engine_at].resets && !d->dead && !d->stuck && !d->down &&
                     (reg[P0 + P_CMD] & CMD_ST));
    for (i = 0; i < 8; i++) {
        ahci_handler(0);
    }
    for (i = 0; i <= flight; i++) {
        each &= ncq_answered(i, engine_path[engine_at].failed & (1u << i) ? -EIO : 0);
    }
    ENGINE_CHECK("each request ends once, the failed ones with EIO",
                 each && lost == 0 && completed == (unsigned)flight + 1 && !d->active &&
                     !d->sactive && !d->queue_head);
    (void)ncq_submit(5, 900, 0, 0);
    if (d->sactive) {
        model_ncq_end(ncq_held);
    }
    ahci_handler(0);
    ENGINE_CHECK("and the next one ends well", ncq_answered(5, 0));
    ENGINE_CHECK("no engine was started while it ran or its device was busy",
                 running_starts == 0 && busy_starts == 0);
}

/**
 * Check what comes to the port `d` that was given up: a read, a flush, polled
 * commands, a period's end, a look and an interrupt each end at once, with EIO
 * where they have an answer to give. No command is issued, the memory the
 * engine may use stays as it is, and no request ends twice.
 */
static void engine_left_alone(struct ahci_disk *d)
{
    static uint8_t buf[512];
    uint32_t sum = engine_memory(d);
    unsigned done = completed, gone = lost;

    issued = delays = 0;
    k_memset(buf, 0x3C, sizeof(buf));
    (void)ncq_submit(5, 900, 1, 0);
    (void)ahci_flush_submit(&d->dev, ncq_request(6, 0, 0, 0));
    ENGINE_CHECK("a later write and a later flush end with EIO at once",
                 ncq_answered(5, -EIO) && ncq_answered(6, -EIO) && completed == done + 2);
    ENGINE_CHECK("and so do a polled read, a polled write and a polled flush",
                 ahci_read(&d->dev, 0, 1, buf) == -EIO && ahci_write(&d->dev, 0, 1, buf) == -EIO &&
                     ahci_write_cached(&d->dev, 0, 1, buf) == -EIO &&
                     ahci_flush_now(&d->dev) == -EIO && buf[0] == 0x3C);
    reg[P0 + P_CI] = 0;
    reg[P0 + P_IS] = 1u | AHCI_PxIS_TFES;
    reg[R_IS] = 1;
    ahci_handler(0);
    ENGINE_CHECK("a period's end resets nothing", ahci_late(&d->dev) == 0);
    ahci_look_run();
    ENGINE_CHECK("and none of them, nor a late interrupt, waits or issues a command or ends more",
                 issued == 0 && delays == 0 && completed == done + 2 && lost == gone &&
                     p0_resets == engine_path[engine_at].resets && !(reg[P0 + P_CMD] & CMD_ST) &&
                     !d->lock.locked && !d->polling);
    ENGINE_CHECK("the memory that the engine may use is not written", engine_memory(d) == sum);
}

/**
 * Check a port whose engine runs on after the link's reset too: the port is
 * given up. Each command in flight is lost to the controller once, which has
 * its caller answered and its buffer kept, and is not completed; one that a
 * reset took from the controller before is not lost but waits; what
 * waited ends with EIO; the interrupts and the looks wait only for a COMRESET;
 * and port 1 goes on.
 */
static void engine_lost(void)
{
    struct ahci_disk *d = engine_port(1);
    unsigned flight = (unsigned)engine_path[engine_at].flight;
    unsigned held = engine_at == ENGINE_REFUSED ? 0 : flight, i, took;
    int rc, none = 1;

    ENGINE_CHECK("the row starts its ports", d != 0);
    if (!d) {
        return;
    }
    rc = engine_fail(d);
    ENGINE_CHECK("a polled command ends with EIO",
                 rc == (engine_at == ENGINE_POLLED || engine_at == ENGINE_DRAIN ? -EIO : 0));
    ENGINE_CHECK("until the port is given up, no command in flight is let go",
                 d->dead || (completed == 0 && lost == 0));
    took = look_on(d, 4 * TICK_HZ);
    ENGINE_CHECK("the port is given up, its engine told to stop and its interrupts off",
                 d->dead && d->stuck && !d->down && !(reg[P0 + P_CMD] & CMD_ST) &&
                     (reg[P0 + P_CMD] & CMD_CR) && reg[P0 + P_IE] == 0 && running_starts == 0);
    for (i = 0; i < held; i++) {
        none &= gen_answers[(100u + i) % 64] == 0;
    }
    ENGINE_CHECK("each command in flight is lost once and not completed",
                 lost == held && none && !d->active && !d->sactive);
    for (; i <= flight; i++) {
        none &= ncq_answered((int)i, -EIO);
    }
    ENGINE_CHECK("and what waits, the flush behind them too, ends with EIO",
                 completed == flight + 1 - held && none && !d->queue_head);
    ENGINE_CHECK("within two seconds, with no interrupt of more than two COMRESETs",
                 took <= 2u * TICK_HZ + 2u && engine_waited(2u * 200u));
    ENGINE_CHECK("the other port reads on", engine_other_reads());
    engine_left_alone(d);
    ENGINE_CHECK("and reads on after all that came to the lost one", engine_other_reads());
}

/**
 * Check a device that refuses IDENTIFY after each reset, with an engine that
 * each time stops only with another: those resets count too, so that the sixth
 * gives the port up, whose requests end with EIO. Its engine has stopped, so
 * none is lost.
 */
static void engine_refused_again(void)
{
    struct ahci_disk *d;
    unsigned resets;

    engine_at = ENGINE_REFUSED;
    d = engine_port(2);
    ENGINE_CHECK("the row starts its ports", d != 0);
    if (!d) {
        return;
    }
    (void)engine_fail(d);
    (void)look_on(d, TICK_HZ + 1);
    ENGINE_CHECK("a second refusal is waited for", d->down && !d->dead && completed == 0);
    for (resets = 3; resets <= 5; resets++) {
        engine_stuck = 2;
        (void)look_on(d, 3 * TICK_HZ);
        ENGINE_CHECK("and those after it",
                     d->down && !d->dead && p0_resets == resets && completed == 0);
    }
    engine_stuck = 2;
    (void)look_on(d, 3 * TICK_HZ);
    ENGINE_CHECK("and gives the port up at the sixth reset",
                 d->dead && !d->stuck && p0_resets == 6 && lost == 0 && completed == 2 &&
                     ncq_answered(0, -EIO) && ncq_answered(1, -EIO) && running_starts == 0);
}

/**
 * Check a port whose command engine does not stop, in each way into its
 * recovery: once with a reset of the link that stops it, and once with nothing
 * that does.
 */
static void engine_rows(void)
{
    for (engine_at = 0; engine_at < ENGINE_PATHS; engine_at++) {
        engine_helped();
        engine_lost();
    }
    engine_refused_again();
    model_reset();
    ticks_now = 0;
}

/**
 * Run the rows, each on a fresh model, and return the count of failed
 * checks, at most 255.
 *
 * Each row drives the step it is about rather than the whole of
 * `ahci_init`, which would fail on a model that cannot answer IDENTIFY and
 * so pass any row that expects a refusal.
 *
 * IDENTIFY data of a 4096-byte logical sector (word 106 with bit 14 valid
 * and bit 12 set, words 117 and 118 giving 2048 words) is refused by name,
 * as the block Readme states, and the same words with bit 12 clear are
 * taken, with the sector count from words 100 to 103. The controller's reset
 * leaves it in AHCI mode with its interrupts off, and a reset that never
 * completes is refused. Firmware that never answers the handoff does not
 * stop the driver, and firmware that answers clears its ownership bit. A
 * port with a disk is chosen; a port with no device, one with an ATAPI
 * signature and a controller with no implemented port are refused; a port
 * whose link comes up only on a reset is taken, with the reset released. A
 * started port has the command engine and the FIS receiver running.
 *
 * A 2048-sector read, the block layer's limit, into a buffer that starts in
 * the middle of a page is described as 257 entries, a half page at each end
 * and a page between, with the FIS naming the sectors. A buffer of 265 pages
 * from the middle of a page is 266 pieces, more than the table's 264
 * entries, and is refused with no command issued. A device that reports a
 * fatal status is refused, and a command the disk policy refuses never
 * reaches the port.
 */
int main(void)
{
    model_reset();
    {
        /* the words IDENTIFY moves into the port's pages */
        volatile uint16_t *w = (volatile uint16_t *)(void *)ahci_disks[0].polled;
        int i;

        for (i = 0; i < 256; i++) {
            w[i] = 0;
        }
        w[100] = 0x1000u;
        w[106] = 0x5000u;
        w[117] = 0x0800u;
        w[118] = 0;
        CHECK("a 4096-byte logical sector is refused", ahci_identify(&ahci_disks[0]) != 0);
        CHECK("by name", same_text(ahci_err, "the device's logical sector is not 512 bytes"));
        w[106] = 0x4000u;
        CHECK("and the same device with 512-byte sectors is taken",
              ahci_identify(&ahci_disks[0]) == 0 && ahci_disks[0].sectors == 0x1000u);
    }

    model_reset();
    CHECK("a controller that resets is taken", ahci_hba_own() == 0);
    CHECK("and is left in AHCI mode", (reg[R_GHC] & GHC_AE) != 0);
    CHECK("with interrupts off, because this driver polls", (reg[R_GHC] & 0x2u) == 0);

    model_reset();
    reset_completes = 0;
    CHECK("a reset that never completes is refused", ahci_hba_own() != 0);

    model_reset();
    reg[R_CAP2] = 0x1u;
    reg[R_BOHC] = BOHC_BOS;
    handoff_answers = 0;
    CHECK("firmware that never answers the handoff does not stop the driver", ahci_hba_own() == 0);
    CHECK("though the request was made", (reg[R_BOHC] & BOHC_OOS) != 0);

    model_reset();
    reg[R_CAP2] = 0x1u;
    reg[R_BOHC] = BOHC_BOS;
    handoff_answers = 1;
    CHECK("firmware that answers hands the controller over", ahci_hba_own() == 0);
    CHECK("and its ownership bit is clear", (reg[R_BOHC] & BOHC_BOS) == 0);

    model_reset();
    CHECK("a port with a disk on it is chosen", ahci_select_port() == 0);
    CHECK("and it is port 0", ahci_port == 0);

    model_reset();
    reg[P0 + P_SSTS] = 0x000u; /* DET 0: nothing on the link */
    link_comes_up = 0;
    CHECK("a port with no device is refused", ahci_select_port() != 0);

    model_reset();
    reg[P0 + P_SSTS] = 0x000u;
    link_comes_up = 1;
    CHECK("a port whose link comes up on reset is taken", ahci_select_port() == 0);
    CHECK("and the reset was released", (reg[P0 + P_SCTL] & 0xFu) != 1u);

    model_reset();
    reg[P0 + P_SSTS] = 0x113u;
    reg[P0 + P_SIG] = 0xEB140101u; /* an ATAPI signature */
    CHECK("a port whose device is not a disk is refused", ahci_select_port() != 0);

    model_reset();
    reg[R_PI] = 0; /* no port implemented at all */
    CHECK("a controller with no implemented port is refused", ahci_select_port() != 0);

    link_rows();

    model_reset();
    CHECK("a port can be selected", ahci_select_port() == 0);
    CHECK("and started", ahci_port_start(&ahci_disks[0]) == 0);
    CHECK("with the command engine running", (reg[P0 + P_CMD] & CMD_CR) != 0);
    CHECK("and the FIS receiver running", (reg[P0 + P_CMD] & CMD_FR) != 0);

    {
        static uint8_t buf[512];

        model_reset();
        CHECK("the port starts for the command rows",
              ahci_select_port() == 0 && ahci_port_start(&ahci_disks[0]) == 0);
        CHECK("a command that completes is accepted",
              ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) == 0);

        {
            static uint8_t huge[266 * 4096] __attribute__((aligned(4096)));
            volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)ahci_disks[0].cmdlist;
            volatile ahci_prdt_t *prdt =
                (volatile ahci_prdt_t *)(ahci_disks[0].cmdtable[0] + AHCI_PRDT_OFFSET);
            volatile uint8_t *cfis = ahci_disks[0].cmdtable[0];

            moved_bytes = 2048 * 512;
            CHECK("a 2048-sector read from a mid-page buffer is accepted",
                  direct_command(&ahci_disks[0], ATA_READ_DMA_EXT, 0x12345, 2048, huge + 2048,
                                 2048 * 512) == 0);
            CHECK("described as 257 entries", (hdr->dw0 >> 16) == 257);
            CHECK("the first and the last a half page, the ones between a page",
                  (prdt[0].dbc & AHCI_DBC_MASK) + 1 == 2048 &&
                      (prdt[1].dbc & AHCI_DBC_MASK) + 1 == 4096 &&
                      (prdt[255].dbc & AHCI_DBC_MASK) + 1 == 4096 &&
                      (prdt[256].dbc & AHCI_DBC_MASK) + 1 == 2048);
            CHECK("naming 2048 sectors at the address given",
                  cfis[12] == 0 && cfis[13] == 8 && cfis[4] == 0x45 && cfis[5] == 0x23 &&
                      cfis[6] == 0x01);
            moved_bytes = 512;
            {
                unsigned issued_before = issued;

                CHECK("a buffer of more pieces than the table holds is refused",
                      direct_command(&ahci_disks[0], ATA_READ_DMA_EXT, 0, 2048, huge + 2048,
                                     265 * 4096) != 0);
                CHECK("and no command was issued for it", issued == issued_before);
            }
        }

        command_waits();
        dma32_rows();

        model_reset();
        (void)ahci_select_port();
        (void)ahci_port_start(&ahci_disks[0]);
        fatal_status = 1;
        CHECK("a device that reports a fatal status is refused",
              ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) != 0);

        model_reset();
        (void)ahci_select_port();
        (void)ahci_port_start(&ahci_disks[0]);
        policy_allows = 0;
        ci_reads = 0;
        CHECK("a command the disk policy refuses is refused",
              ahci_run_command(&ahci_disks[0], ATA_IDENTIFY, 0, 0, buf, sizeof(buf), 0) != 0);
        CHECK("and never reaches the port", ci_reads == 0);
        policy_allows = 1;
    }

    interrupt_rows();
    ncq_rows();
    power_rows();
    polled_pages_rows();
    engine_rows();
    CHECK("every request was completed under its port's lock", unlocked == 0);

    if (fails == 0) {
        printf("ahci_hosttest: PASS\n");
    }
    return fails > 255 ? 255 : fails;
}

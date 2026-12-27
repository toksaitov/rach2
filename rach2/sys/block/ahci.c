/*
 * ahci.c: the AHCI driver: the SATA disks on the first controller in AHCI
 * mode, polled at boot and on the fault path, driven by its message after.
 * Each port's state is under the port's own lock.
 */

#include "../arch/arch.h"
#include "../klog.h"
#include "ahci.h"
#include "diskcmd.h"
#include "diskinfo.h"
#include "disk.h"
#include "../udelay.h"
#include "block.h"

#include "../pci.h"
#include "../serial.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../irq.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../timer.h"
#include "../rtc.h"
#include "../svctimer.h"
#include "../cmdline.h"
#include "../latency.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/wait_queue.h"

#include "../lib/kerrno.h"
#include "../lib/kint.h"
#include "../lib/kstring.h"

/* AHCI prog-if within PCI class 0x01 subclass 0x06 (PCI_CLASS_MASS_STORAGE /
   PCI_SUBCLASS_SATA). A controller in IDE-compat or RAID mode reports a
   different prog-if and is skipped. */
#define AHCI_PCI_PROGIF 0x01

/* The ABAR (BAR5) MMIO span: the generic host control block (0x100 bytes)
   and 0x80 for each of up to 32 ports, 0x1100 in all; 0x2000 covers it. */
#define AHCI_ABAR_MAP_SIZE 0x2000

/* Generic host control registers, as offsets from the ABAR. */
#define AHCI_CAP  0x00 /* host capabilities */
#define AHCI_GHC  0x04 /* global host control */
#define AHCI_IS   0x08 /* interrupt status, one bit per port */
#define AHCI_PI   0x0C /* ports implemented (bitmask) */
#define AHCI_VS   0x10 /* version */
#define AHCI_CAP2 0x24 /* extended capabilities */
#define AHCI_BOHC 0x28 /* BIOS/OS handoff control and status */

#define AHCI_GHC_AE        0x80000000u /* AHCI enable */
#define AHCI_GHC_IE        0x00000002u /* global interrupt enable */
#define AHCI_CAP2_BOH      0x1u        /* BIOS/OS handoff supported */
#define AHCI_BOHC_BOS      0x1u        /* BIOS owned */
#define AHCI_BOHC_OOS      0x2u        /* OS ownership request */
#define AHCI_CAP_NP_MASK   0x1Fu       /* CAP.NP: number of ports minus one */
#define AHCI_CAP_S64A      0x80000000u /* CAP.S64A: 64-bit addressing */
#define AHCI_CAP_SNCQ      0x40000000u /* CAP.SNCQ: native command queuing */
/* CAP.NCS: the command slots each port has, minus one. */
#define AHCI_CAP_NCS_SHIFT 8
#define AHCI_CAP_NCS_MASK  0x1Fu
#define AHCI_CAP_SSS       0x08000000u /* CAP.SSS: staggered spin-up */
/* CAP.ISS: the fastest link the controller supports, 1 for Gen1 (1.5 Gb/s),
   2 for Gen2 (3 Gb/s) and 3 for Gen3 (6 Gb/s); the other values are
   reserved. */
#define AHCI_CAP_ISS_SHIFT 20
#define AHCI_CAP_ISS_MASK  0xFu

/* Per-port register block N lives at ABAR + 0x100 + N*0x80. */
#define AHCI_PORT_BASE   0x100
#define AHCI_PORT_STRIDE 0x80
#define AHCI_PxCLB       0x00 /* command list base, low 32 */
#define AHCI_PxCLBU      0x04 /* command list base, high 32 */
#define AHCI_PxFB        0x08 /* received-FIS base, low 32 */
#define AHCI_PxFBU       0x0C /* received-FIS base, high 32 */
#define AHCI_PxIS        0x10 /* interrupt status */
#define AHCI_PxIE        0x14 /* interrupt enable */
#define AHCI_PxCMD       0x18 /* command and status */
#define AHCI_PxTFD       0x20 /* task file data (STS/ERR) */
#define AHCI_PxSIG       0x24 /* device signature */
#define AHCI_PxSSTS      0x28 /* SATA status */
#define AHCI_PxSCTL      0x2C /* SATA control: DET in bits 0-3 */
#define AHCI_PxSERR      0x30 /* SATA error (write 1 to clear) */
#define AHCI_PxSACT      0x34 /* SATA active */
#define AHCI_PxCI        0x38 /* command issue */

#define AHCI_PxCMD_ST  0x0001u /* start (command engine) */
#define AHCI_PxCMD_SUD 0x0002u /* spin-up device (staggered spin-up) */
#define AHCI_PxCMD_POD 0x0004u /* power on device (cold presence detect) */
#define AHCI_PxCMD_FRE 0x0010u /* FIS receive enable */
#define AHCI_PxCMD_FR  0x4000u /* FIS receive running */
#define AHCI_PxCMD_CR  0x8000u /* command list running */

/* PxCMD.ICC, the interface communication control: writing 1 requests that the
   link go active; the HBA clears the field when the transition is done. */
#define AHCI_PxCMD_ICC_MASK   0xF0000000u
#define AHCI_PxCMD_ICC_ACTIVE 0x10000000u

/* PCS, the Intel port control and status word in PCI configuration space:
   one enable bit per port. It is not an AHCI register, and Linux has a quirk
   of its own for it (`ahci_intel_pcs_quirk`). */
#define AHCI_INTEL_PCS 0x92

/* SSTS: DET (bits 0-3) == 3 is device present + PHY ready; SPD (bits 4-7) is
   the speed the link negotiated, numbered as CAP.ISS; IPM (bits 8-11) == 1 is
   the active power state. */
#define AHCI_DET_MASK    0xFu
#define AHCI_DET_PRESENT 0x3u
#define AHCI_IPM_ACTIVE  0x1u
#define AHCI_SPD_SHIFT   4
#define AHCI_SPD_MASK    0xFu

/* SERR.DIAG.X: the device has sent COMINIT, as it does after a COMRESET. A
   controller may hold the device's first FIS back, and leave PxTFD busy,
   until the bit is cleared. */
#define AHCI_SERR_DIAG_X 0x04000000u

/* SERR.ERR.T, .C and .P: data that the link did not bring over, a link that
   does not come right, and a breach of its protocol. */
#define AHCI_SERR_DATA       0x00000100u
#define AHCI_SERR_PERSISTENT 0x00000200u
#define AHCI_SERR_PROTOCOL   0x00000400u

/* SCTL.DET: 1 requests a COMRESET, 0 lets the link come up again, and 4 takes
   the PHY offline. SCTL.SPD, at the bits of SSTS.SPD, is the fastest speed
   the link may negotiate, 0 for no limit. */
#define AHCI_SCTL_DET_MASK    0xFu
#define AHCI_SCTL_DET_INIT    0x1u
#define AHCI_SCTL_DET_NONE    0x0u
#define AHCI_SCTL_DET_OFFLINE 0x4u
#define AHCI_SCTL_SPD_MASK    0xF0u

/* SCTL.IPM with every link power state disabled: partial, slumber and
   DevSleep. Disabled at the host, they are also denied to the device's
   requests to enter them, so one write covers both the host's and the
   device's power management, HIPM and DIPM. */
#define AHCI_SCTL_IPM_MASK        0xF00u
#define AHCI_SCTL_IPM_DISABLE_ALL 0x700u

/* GHC.HR: the HBA-wide reset, which the HBA clears when it is done. */
#define AHCI_GHC_HR 0x00000001u

/* PxSIG, the signature the device leaves after a reset. A plain SATA disk
 * answers 0x00000101, which is the one this driver takes; an ATAPI device
 * answers 0xEB140101, a port multiplier 0x96690101, and an enclosure service
 * 0xC33C0101. */
#define AHCI_SIG_ATA   0x00000101u
#define AHCI_SIG_ATAPI 0xEB140101u

/* Every wait is a count of steps of a measured delay (`k_udelay`), not of
   bare register reads, since how long a read takes depends on the machine:
   ten million reads are a moment under QEMU and several seconds on real
   hardware. The bounds: one second for a handshake (the specification allows
   the host reset that long, and the others are shorter), and, polled
   every 10 us, thirty seconds for a command with interrupts on and five with
   them off. A healthy device answers a read in microseconds, but a write here
   ends with a flush, which waits for the medium, and an emulator's host under
   load or a disk spinning up can take seconds for that; thirty is the block
   request deadline's period and Linux's ATA command timeout. With interrupts
   off the timer does not tick, so the clock and every timer lose each tick of
   the wait, and the bound is the ATA driver's polled one. */
#define AHCI_WAIT_POLL_US     100u
#define AHCI_WAIT_STEPS       10000u
#define AHCI_CMD_POLL_US      10u
#define AHCI_CMD_STEPS        3000000u
#define AHCI_CMD_STEPS_MASKED 500000u

/* The ticks from one look at a port whose device is away to the next, while a
   request waits for it (`ahci_look_again`): the interrupts of its COMINIT and
   its signature come sooner, but need not come. */
#define AHCI_LOOK_TICKS TICK_HZ

/* The ticks a command engine has at run time to stop once it was told to, a
   second, and as many again after the reset of its link when it runs on
   (`ahci_halt_look`). The specification lets it take half of that (AHCI 1.3.1,
   10.1.2). */
#define AHCI_ENGINE_TICKS TICK_HZ

/* The ticks a device has to answer a question about a failed command, five
   seconds. */
#define AHCI_ASK_TICKS (5u * TICK_HZ)

/* The ticks a device that is back after a reset has to say which disk it is,
   from the first question on, before its link is reset again: a disk may post
   its signature before it can read what it answers with. The port is given up
   after the last. They are Linux's `ata_eh_identify_timeouts`
   (drivers/ata/libata-eh.c:89), 5, 10 and 30 s, with five more for the last,
   which Linux's resets take between them. */
#define AHCI_NAME_TRIES 3u
static const uint32_t ahci_name_ticks[AHCI_NAME_TRIES] = {5u * TICK_HZ, 10u * TICK_HZ,
                                                          35u * TICK_HZ};

/* The ticks a device has to come back after each reset of its link in a row
   (`ahci_away_long`): those of Linux's `ata_eh_reset_timeouts`
   (drivers/ata/libata-eh.c:81), of which the first two are enough for most
   disks to spin up, the third is for one that needs more than 30 seconds of
   rest, and the fourth is a last chance. With `ahci_name_ticks` for a device
   that comes back late each time they take 110 s at most, less than the periods
   of a request that waits. */
#define AHCI_AWAY_TRIES 4u
static const uint32_t ahci_away_ticks[AHCI_AWAY_TRIES] = {10u * TICK_HZ, 10u * TICK_HZ,
                                                          35u * TICK_HZ, 5u * TICK_HZ};

/* How long a command on the interrupt-driven path has for its answer, in
   periods of 30 s of its request (`ahci_patience`): one, and a flush two, as on
   Linux (`SD_TIMEOUT` and `SD_FLUSH_TIMEOUT_MULTIPLIER`, drivers/scsi/sd.h), so
   that a dead disk is found out as soon. The command then runs again after a
   reset, with a period more each time, up to three of the four that the request
   pool waits and that begin again with each command sent (`ahci_issue`): a disk
   that needs a minute and a half for a command is slow and has it. AHCI_SENDS
   sendings take 180 s, those of Linux's six tries of 30 s, and a flush's 240.
   A period is taken for over a second early (`ahci_out_long`), since the pool
   and the port count from two moments. As many periods of the request must have
   ended too, and one more after a period in which the clock moved on by more
   than a period, as a guest's does that stood for minutes in which the disk
   could not answer: the pool takes them for one. */
#define AHCI_PERIOD_TICKS (30u * TICK_HZ)
#define AHCI_LATE_MOST    3u
#define AHCI_SENDS        3

/* The resets a port gets for a device that comes back from each and answers no
   command between them; at the next one the port is given up. Two requests that
   are sent AHCI_SENDS times each take it there, in six minutes. The fourth
   failure in a row lowers the port's setting (`ahci_too_many`), at which it has
   as many again, so it is given up only once nothing is left to lower. */
#define AHCI_RESETS 5

/* The steps of a polled command's wait from one read of the port's
   interrupt status to the next, for a fatal error that leaves the slot's
   PxCI bit set; PxCI alone is read at the others, as libahci's polled
   command reads PORT_CMD_ISSUE alone (`ahci_exec_polled_cmd`, drivers/ata/
   libahci.c) and judges the status after it. Under a hypervisor each read
   is an exit that holds the emulator's lock against the completion it
   waits for; a fatal error is still seen within 160 us. */
#define AHCI_FATAL_EVERY 16u

/* What follows a COMRESET is measured, not counted, since what it waits for
   happens on the wire and in the device, not at the processor's speed. The
   link is debounced as Linux 6.12.115 does it with `sata_deb_timing_normal`
   (drivers/ata/libata-sata.c:22): after the 200 ms that `sata_link_resume`
   gives the PHY before the first look (libata-sata.c:323), SStatus.DET is read
   every 5 ms and taken once it has held for 100 ms, so an empty port, whose DET
   stays 0, costs 300 ms. A DET of 1, a device seen that has not negotiated
   yet, is waited on for up to 2 s (`sata_link_debounce`, libata-sata.c:263).
   The device then has five seconds to finish its own reset and post its
   signature, polled every 100 us, which is generous for a disk and short
   enough that a port with something unresponsive on it does not hold up a
   boot. Every expiry is an ordinary answer: an empty port and a device that
   does not answer are both ports to move past. A DET that still changes after
   the 2 s is a failed reset, which is tried again at a lower speed, four tries
   in all, each after the deadline of the one before, 10, 10 and 35 s from its
   start, as Linux's `ata_eh_reset` does with `ata_eh_reset_timeouts`
   (libata-eh.c:81); the fourth's deadline, 5 s, is past its own debounce. */
#define AHCI_RESUME_DELAY_US 200000u
#define AHCI_DEB_POLL_US     5000u
#define AHCI_DEB_STEADY      20u  /* 100 ms of polls */
#define AHCI_DEB_LIMIT       400u /* 2 s of polls */
#define AHCI_RESET_TRIES     4u
#define AHCI_RESET_POLL_US   100u
#define AHCI_READY_STEPS     50000u

/* The DMA regions the HBA reads and writes, one set per disk. They are
   static so they land in the kernel image's .bss, below HARD_MEMORY_LIMIT,
   where their bytes are physically contiguous and below 4 GiB; the HBA is
   given `virt_to_phys` of each, both halves. The alignments are
   AHCI-mandated. A port has a command table for each slot it uses. */
#define AHCI_CMDLIST_SIZE  1024 /* 32 command headers of 32 bytes */
#define AHCI_RECV_FIS_SIZE 256
/* The command table: the 128-byte FIS area and then the PRDT, one 16-byte
 * entry per page of a heap buffer, so a request of BLOCK_REQ_MAX_SECTORS
 * that starts mid-page, 257 pieces, has room; 4352 is a multiple of the
 * 128-byte alignment the table needs. */
#define AHCI_CMDTABLE_SIZE 4352

/* How many disks one controller may publish. A port beyond the count is
   stopped and left, with a record. */
#define AHCI_DISKS 4

/* The command slots a port uses, and so the most queued commands it has at
   once: the request pool lets one device hold half of its 16 requests
   (`REQ_LIMIT` in request.c), so a ninth slot would never fill. Slot 0 also
   takes every command that runs alone. */
#define AHCI_TAGS 8

/* The words of the IDENTIFY answer that say which disk it is: the serial
   number, 10 to 19, and the model, 27 to 46 (`ahci_ident_word`). */
#define AHCI_IDENT_SERIAL 10u
#define AHCI_IDENT_WORDS  30u

/* What `asked` says of the question that is out while the port is `down`:
   IDENTIFY after a reset, then the count of the disk's starts, or the log of
   the queued command that failed; and, as a bit beside each, that the device
   refused it. */
#define AHCI_ASK_OUT     1
#define AHCI_ASK_COUNT   2
#define AHCI_ASK_REFUSED 4
#define AHCI_ASK_LOG     8

/* How the command engine of a port that is `down` is stopping (`halting`): it
   was told to, or its link was reset under it too. */
#define AHCI_HALT_TOLD 1
#define AHCI_HALT_LINK 2

/* Whether the link is reset once the engine has stopped (`relink`), and whether
   that reset counts as one that did not help when no command ends after it. */
#define AHCI_RELINK         1
#define AHCI_RELINK_COUNTED 2

/* What becomes of the requests that were in flight once the device holds their
   commands no more (`held`): the one that ran alone ends with `EIO`, or runs
   again while it has tries left (`ahci_try_again`); all run again, which is no
   try of theirs, or run again if they have not yet (`ahci_take_back`); or the
   device's log says which has failed. */
#define AHCI_HELD_FAIL  0
#define AHCI_HELD_TRY   1
#define AHCI_HELD_BACK  2
#define AHCI_HELD_AGAIN 3
#define AHCI_HELD_LOG   4

/* What the error of a command asks for (`ahci_error`): nothing, since another
   try would end as this one did or hide what was lost; another try; or a reset
   of the link and another try. */
#define AHCI_ERROR_FINAL 0
#define AHCI_ERROR_AGAIN 1
#define AHCI_ERROR_LINK  2

/* How often a command that failed is sent again, as Linux's `SD_MAX_RETRIES`
   (drivers/scsi/sd.h). */
#define AHCI_TRIES 5

/* What a failure says of the port's setting, its speed and its queue, sorted as
   Linux's `ata_eh_categorize_error` (drivers/ata/libata-eh.c, in 6.18.67) sorts
   it: nothing, as a sector the disk cannot read; an error of the disk's that
   says no more; no answer in time, or a status that ends no command; or an
   error of the link. */
#define AHCI_KIND_NONE   0
#define AHCI_KIND_DEVICE 1
#define AHCI_KIND_SILENT 2
#define AHCI_KIND_LINK   3
#define AHCI_KINDS       4

/* The failures of a port that are kept, Linux's ATA_ERING_SIZE, and the ticks
   within which they count: ten minutes, and five for those of a setting that
   has yet to bring data over (`ahci_too_many`). */
#define AHCI_FAILURES       32u
#define AHCI_FAILURE_TICKS  (600u * TICK_HZ)
#define AHCI_UNPROVED_TICKS (300u * TICK_HZ)

/* What too many failures ask for (`ahci_too_many`), each a bit: one command at
   a time, a lower speed of the link, and to go on counting those there were. */
#define AHCI_LOWER_QUEUE 1
#define AHCI_LOWER_SPEED 2
#define AHCI_LOWER_KEEP  4

/* What `ahci_drain` finds in the port's way: a command still out, or a recovery
   that has yet to let its requests go. */
#define AHCI_BUSY_OUT     1
#define AHCI_BUSY_RECOVER 2

/* Where a disk says how often it was powered on (`counts`): the General
   Statistics of its Device Statistics log, or its SMART data. */
#define AHCI_COUNT_LOG   1
#define AHCI_COUNT_SMART 2

/* How often in a row a disk that says which it is may refuse its count before
   it is taken for one that was powered on again. */
#define AHCI_COUNT_TRIES 5

struct ahci_bounce;

/**
 * A moment in the life of a port, for `ahci_age`: its tick, and the steps the
 * port's polled waits had made by then.
 */
struct ahci_moment {
    uint64_t tick;
    uint32_t steps;
};

/**
 * A failure of a port (`ahci_count_failure`): when it came, its kind
 * (AHCI_KIND_*), and whether the port's setting had brought data over by then.
 */
struct ahci_failure {
    uint64_t tick;
    uint8_t kind;
    uint8_t proved;
};

/**
 * One disk on one port: its DMA areas, its capacity, and the device the
 * block layer sees, whose `drvdata` points back here.
 *
 * `lock` is the port's lock, as libata's `ap->lock` (drivers/ata/
 * libata-core.c:5567), taken with interrupts off by `submit`, the interrupt and
 * a polled command's claim. It covers the command slot and its tables,
 * `active`, `active_generation`, `flushing`, `polling`, `dead`, `stuck`,
 * `down`, `asked`, `powered`, the failures and the setting they lower, the
 * queue, the bounce pages and the device's `unflushed`. Libata's is the host's
 * lock, one for all of a controller's ports; here each port has its own, since
 * ports share no state but the controller's interrupt status, whose bits each
 * port clears for itself alone. A completion is reported to the block layer
 * under it, as `ata_qc_complete` runs under `ap->lock`
 * (libata-core.c:4915-4927); the request pool's lock nests inside.
 */
struct ahci_disk {
    volatile uint8_t cmdlist[AHCI_CMDLIST_SIZE] __attribute__((aligned(1024)));
    volatile uint8_t recv_fis[AHCI_RECV_FIS_SIZE] __attribute__((aligned(256)));
    volatile uint8_t cmdtable[AHCI_TAGS][AHCI_CMDTABLE_SIZE] __attribute__((aligned(128)));
    struct spinlock lock;
    int port;
    uint64_t sectors; /* IDENTIFY words 100-103, 0 until known */
    block_device_t dev;
    /* The interrupt-driven path: one command active on the port, the
     * request it belongs to, and the requests waiting their turn, oldest
     * first. A write is two commands, the transfer and then the flush, and
     * `flushing` says which the active one is. */
    struct block_request *active;
    uint32_t active_generation;
    int flushing;
    /* A polled command has the port: its caller claimed the slot under
     * `lock` and runs the command without it, and its status belongs to
     * that caller. The handler leaves the port alone while this is set,
     * since acknowledging would clear the error bits that the caller
     * reads, no queued request starts, and a second polled caller waits
     * for the claim to end (`ahci_claim`). */
    int polling;
    /* The port is given up until the next boot: its resets did not help
     * (`ahci_halt_look`), its engine does not stop (`ahci_port_lost`), or
     * it came back with another disk (`ahci_port_up`). Its interrupts are off,
     * and every command for it is `-EIO`, sent nowhere, so that a FIS the
     * device posts late is not taken for the end of one. */
    int dead;
    /* The port is `dead` and its engine still runs: the controller may use the
     * command list, the tables, the FIS area, `logbuf`, `polled` and the bounce
     * pages for as long as the machine is up, so none of them is touched again,
     * and the buffers of the commands that were out are never given back
     * (`block_request_lost`). */
    int stuck;
    /* The port recovers from an error (`ahci_recover`): no command is sent
     * for a request, and requests wait in the queue. Each look at it
     * (`ahci_port_up`) takes it on as far as it goes without a wait: the engine
     * stops (`halting`, since `halted_at`), the link is reset (`relink`), the
     * requests that were in flight, still `active` or in `sactive` until then,
     * are let go (`held`), the device comes back and is asked which disk it is
     * and how often it was powered on, or for its log (`asked`). */
    int down;
    int halting;
    int relink;
    int held;
    int asked;
    /* The link was reset and the device has not said since which disk it is. */
    int relinked;
    /* Where the disk says how often it was powered on (AHCI_COUNT_*, 0 for
     * nowhere), what it said last, and how often it has refused to since. A
     * reset of the link leaves the count as it is and a loss of power does
     * not, so it tells the two apart (`ahci_powered`). */
    int counts;
    uint32_t powered;
    int uncounted;
    /* The resets made since the device last ended a command, for a command it
     * did not answer (`ahci_start_over`) or that met a COMINIT
     * (`ahci_restarted`), or an engine that a question it refused left running,
     * all of them at the port's present setting; how often the link was reset
     * again for a device that did not come back; and how often one that did had
     * not said in time which disk it is (`ahci_away_long`). */
    int resets;
    uint32_t away;
    uint32_t unnamed;
    /* The tries that the request `tried`, a generation, has had again after an
     * error, and those of the polled command that has the port. The request
     * runs at the head of the queue until it ends, so one count is enough. */
    uint32_t tried;
    int tries;
    int polled_tries;
    /* When the engine was told to stop, or the link reset under it; when the
     * link's last reset at run time let the device start; when the device was
     * first asked after it (`questioned`), or for its log; and when it refused
     * a question, which is put again `pace` ticks later. */
    struct ahci_moment halted_at, reset_at, asked_at, refused_at;
    int questioned;
    uint32_t pace;
    /* The steps of AHCI_CMD_POLL_US that polled callers have waited for the
     * port to recover, which `ahci_age` reads. */
    uint32_t waited;
    /* Which disk the port was brought up with (`ahci_same_disk`). */
    uint16_t ident[AHCI_IDENT_WORDS];
    /* The failures counted since the port was started or its setting was
     * lowered, `failures` in all, the newest at `failures` - 1 modulo
     * AHCI_FAILURES; whether a read or a write has ended well since the start
     * or the end of queuing (`proved`); the kind of a queued command's failure,
     * which is counted once the device's log says more of it, or cannot
     * (`unread`); and whether the recovery under way lowered the setting
     * (`lowered`), so that its requests have their tries anew. */
    struct ahci_failure failure[AHCI_FAILURES];
    uint32_t failures;
    int proved;
    int unread;
    int lowered;
    /* The fastest speed the link may take, as SCTL.SPD has it, 0 for any, which
     * each reset of the link sets; and the speed it ran at when the device was
     * last there, as SSTS.SPD has it. */
    uint32_t spd;
    uint32_t speed;
    /* The callers that sleep for the claim to end, which its release
     * wakes. */
    wait_queue_t claim_wq;
    struct block_request *queue_head, *queue_tail;
    /* The pages a controller without 64-bit addressing moves a buffer's
     * pieces above 4 GiB through, or NULL on one with it. */
    struct ahci_bounce *bounce;
    /* The `polled_pages` heap pages that a polled command's data moves
     * through, its claim's holder's (`ahci_transfer_claimed`): the caller has
     * its own buffer back when the command failed, and a controller whose
     * engine does not stop must not have that one. */
    uint8_t *polled;
    uint32_t polled_pages;
    /* Native command queuing. `depth` is the queued commands the port may
     * have at once, 0 when the disk runs one command at a time
     * (`ahci_ncq_depth`) or does so after too many failures
     * (`ahci_count_failure`). A queued command's tag is its slot. `sactive`
     * has a bit for each tag the port's PxSACT was given whose end has not
     * been seen, and `tag_req` and `tag_generation` hold its request.
     * `alone` counts the requests at the head of the queue that run one at
     * a time after a queued command failed (`ahci_queued_failed`) or a
     * command had no answer (`ahci_start_over`), and `logbuf` takes the
     * device's queued-command error log and its IDENTIFY answer after a
     * reset. */
    int depth;
    uint32_t sactive;
    struct block_request *tag_req[AHCI_TAGS];
    uint32_t tag_generation[AHCI_TAGS];
    /* The tick at which the command in each slot was issued on the
     * interrupt-driven path, the one that runs alone in slot 0, and the
     * periods its request had waited by then (`periods`). */
    uint64_t sent[AHCI_TAGS];
    uint32_t sent_periods[AHCI_TAGS];
    uint32_t alone;
    volatile uint8_t logbuf[BLOCK_SECTOR_SIZE] __attribute__((aligned(4)));
};

static struct ahci_disk ahci_disks[AHCI_DISKS];
static int ahci_ndisks;

static void ahci_look_run(void);

/* The look for the ports that recover, while requests wait for them, and the
   tick it comes at, 0 for none, under its lock, which nests inside a port's:
   the ports share the timer, and the soonest look asked for is the next. */
static struct svc_timer ahci_look_timer = SVC_TIMER_INIT(ahci_look_run);
static uint64_t ahci_look_due;
static struct spinlock ahci_look_lock = SPINLOCK_INIT_NAMED("ahci_look");

/* The vector the controller's messages arrive on once `ahci_start` has
   switched the disks to the interrupt-driven path, -1 before and under
   `rach2.ahcipoll`, which keeps every transfer polled. */
static int ahci_vector = -1;

/* The areas a port is pointed at while it is reset, before the scan knows
   whether it has a disk. Nothing reads them: a port that is kept gets its
   own areas when it is started, and a port that is skipped is stopped. The
   ports are reset together, so each has a FIS area of its own for the HBA to
   write; they share the command list, which the HBA reads only once the
   command engine runs, and it stays off. */
static volatile uint8_t ahci_reset_cmdlist[AHCI_CMDLIST_SIZE] __attribute__((aligned(1024)));
static volatile uint8_t ahci_reset_fis[32][AHCI_RECV_FIS_SIZE] __attribute__((aligned(256)));

/* Task-file status bits (PxTFD low byte) and the fatal port-interrupt bits. A
   command fails on a device error (PxTFD ERR or DF) or on a fatal PxIS bit (the
   task-file error or a host-bus or interface fault PxTFD never reflects). */
#define AHCI_PxTFD_BSY   0x80u
#define AHCI_PxTFD_DRDY  0x40u
#define AHCI_PxTFD_DRQ   0x08u
#define AHCI_PxTFD_DF    0x20u /* device fault, independent of ERR */
#define AHCI_PxTFD_ERR   0x01u
/* The bits of PxTFD's high byte, the device's error register: a checksum wrong
   on the link, data it cannot read, a sector it does not find, and an address
   mark it does not find. */
#define AHCI_PxTFD_ICRC  0x8000u
#define AHCI_PxTFD_UNC   0x4000u
#define AHCI_PxTFD_IDNF  0x1000u
#define AHCI_PxTFD_AMNF  0x0100u
#define AHCI_PxIS_TFES   0x40000000u /* task file error status */
#define AHCI_PxIS_HBFS   0x20000000u /* host bus fatal error */
#define AHCI_PxIS_HBDS   0x10000000u /* host bus data error */
#define AHCI_PxIS_IFS    0x08000000u /* interface fatal error */
#define AHCI_PxIS_FATAL  (AHCI_PxIS_TFES | AHCI_PxIS_HBFS | AHCI_PxIS_HBDS | AHCI_PxIS_IFS)
/* The port interrupts the driven path enables: a D2H register FIS, which
   every command that runs alone ends with, a Set Device Bits FIS, which
   reports the end of queued commands, a COMINIT, which PxIS.PCS shows for as
   long as PxSERR.DIAG.X is set, and the fatal ones. */
#define AHCI_PxIS_DHRS   0x00000001u
#define AHCI_PxIS_SDBS   0x00000008u
#define AHCI_PxIS_PCS    0x00000040u
#define AHCI_PxIE_WANTED (AHCI_PxIS_DHRS | AHCI_PxIS_SDBS | AHCI_PxIS_PCS | AHCI_PxIS_FATAL)
/* The status byte of the last D2H register FIS, which the HBA writes into
   the received-FIS area at 0x40 before it raises DHRS (Linux's
   RX_FIS_D2H_REG, drivers/ata/ahci.h:65); for a DMA or non-data command,
   which ends with that FIS, it is the status PxTFD holds. The error byte
   follows it. */
#define AHCI_RFIS_STATUS (0x40 + 2)

/* The H2D Register FIS and the ATA commands this driver issues. */
#define AHCI_FIS_H2D      0x27u
#define AHCI_FIS_H2D_C    0x80u /* C bit: this FIS has a command */
#define ATA_READ_DMA_EXT  0x25u
#define ATA_WRITE_DMA_EXT 0x35u
#define ATA_FLUSH_EXT     0xEAu /* FLUSH CACHE EXT, durability after a write */
#define ATA_IDENTIFY      0xECu
#define ATA_READ_FPDMA    0x60u /* READ FPDMA QUEUED */
#define ATA_WRITE_FPDMA   0x61u /* WRITE FPDMA QUEUED */
#define ATA_READ_LOG_EXT  0x2Fu
#define ATA_LOG_NCQ       0x10u /* the log of the queued command that failed */
#define ATA_LOG_NCQ_NQ    0x80u /* its byte 0: the error was not a queued command's */
#define ATA_DEV_LBA       0x40u /* device register: LBA mode */

/* The commands that read a disk's count of starts. READ LOG EXT takes the log's
   address in bits 0-7 of the LBA and the page in bits 8-15: the directory, a
   word for each log with its pages, and page 1 of the Device Statistics, whose
   byte 2 is its own number and whose entry at 8 is Lifetime Power-On Resets,
   four bytes, with the bits of a supported and a valid value in byte 7 of the
   entry, as smartmontools reads them (`devstat_info_0x01`, ataprint.cpp).
   SMART READ DATA is a feature of the SMART command with a key in bits 8-23 of
   the LBA. Its answer has from byte 2 on 30 attributes of 12 bytes, the number
   first and the raw value from byte 5 on, and a last byte that brings the sum
   of all to 0; attribute 12 counts the power cycles on every maker's disk that
   has it. */
#define ATA_SMART            0xB0u
#define ATA_SMART_READ_DATA  0xD0u
#define ATA_SMART_KEY        0xC24F00u
#define ATA_SMART_ATTRIBUTES 30u
#define ATA_SMART_POWER_ON   12u
#define ATA_LOG_DIRECTORY    0x00u
#define ATA_LOG_STATISTICS   0x04u
#define ATA_LOG_GENERAL      (ATA_LOG_STATISTICS | (1u << 8))
#define ATA_STATISTIC_VALID  0xC0u

/* IDENTIFY's words for queuing (ATA8-ACS): word 76 bit 8, the device has
   NCQ, and word 75 bits 0-4, its queue depth minus one. */
#define ATA_ID_QUEUE_DEPTH 75
#define ATA_ID_SATA_CAP    76
#define ATA_ID_SATA_NCQ    0x0100u
/* The word with the turns a minute, 1 for a disk that has no platters and 0 for
 * one that does not say (ACS-3, 7.12.7.93). */
#define ATA_ID_ROTATION    217
#define ATA_ROTATION_NONE  1u

/* The slot of a command that runs alone, its 5-dword H2D FIS, and the PRDT
   offset (after CFIS 64 + ACMD 16 + reserved 48) inside the command table. */
#define AHCI_SLOT        0
#define AHCI_CFL_DWORDS  5
#define AHCI_CMD_W       (1u << 6)  /* command header: write direction */
#define AHCI_PRDTL_ONE   (1u << 16) /* command header: one PRDT entry */
#define AHCI_PRDT_OFFSET 0x80
/* The entries the command table has room for after the FIS: 264, so a
 * buffer from the heap, one entry per page, may span the 1 MiB request. */
#define AHCI_PRDT_MAX    ((AHCI_CMDTABLE_SIZE - AHCI_PRDT_OFFSET) / 16)
/* The most one request to the disk may move: the block layer's whole
 * limit, which the table describes page by page. */
#define AHCI_REQ_SECTORS BLOCK_REQ_MAX_SECTORS
/* The pages of a port that its polled commands' data moves through: as many as
 * the largest request has, but within a share of the memory, which they stay
 * under from 256 MiB, and no fewer than AHCI_POLL_LEAST. A port with fewer
 * takes smaller requests (`max_sectors`), and a larger polled command fails. */
#define AHCI_POLL_PAGES  (AHCI_REQ_SECTORS / BLOCK_REQ_SECTORS)
#define AHCI_POLL_SHARE  256u
#define AHCI_POLL_LEAST  16u
#define AHCI_DBC_MASK    0x3FFFFFu /* PRDT byte count, bits 0-21 */

/* The first address a controller without CAP.S64A cannot reach. */
#define AHCI_FOUR_GIB 0x100000000ULL

/*
 * A controller whose CAP.S64A is clear takes only 32-bit addresses
 * (AHCI 1.3.1, 3.1.1), and a buffer of the heap may have pages above 4 GiB
 * on x86-64. Each piece of a buffer there moves through a page of the DMA
 * pool (`alloc_kernel_frame`), one page for each entry of the table, taken
 * when an entry first needs it and kept: a write's piece is copied in when
 * the command is built, and a read's is copied back when it is judged.
 * `to` is where a read's piece goes back, NULL for a write's piece and for an
 * entry the controller reaches directly, and `count` the entries of the
 * command in the slot.
 */
struct ahci_bounce {
    uint8_t *page[AHCI_PRDT_MAX];
    volatile uint8_t *to[AHCI_PRDT_MAX];
    uint32_t len[AHCI_PRDT_MAX];
    uint32_t count;
};

/* Whether the controller takes 64-bit addresses: CAP.S64A, unless the test
   switch `rach2.dma32` says to treat it as one that does not. */
static int ahci_dma64;

/* Typed overlays on the DMA byte regions: one command-list header, 32 bytes
   a slot, so that the list indexed by slot finds the slot's header; the
   H2D FIS at the command-table head; and one PRDT entry. */
typedef struct {
    uint32_t dw0;         /* CFL[4:0], W[6], PRDTL[31:16] */
    uint32_t prdbc;       /* byte count the HBA writes back */
    uint32_t ctba;        /* command table base, low 32 */
    uint32_t ctbau;       /* command table base, high 32 */
    uint32_t reserved[4]; /* zero */
} __attribute__((packed)) ahci_cmd_header_t;

typedef struct {
    uint8_t fis_type; /* 0x27 */
    uint8_t pmport_c; /* C bit and port-multiplier port */
    uint8_t command;
    uint8_t featurel;
    uint8_t lba0, lba1, lba2; /* LBA 7:0, 15:8, 23:16 */
    uint8_t device;           /* 0x40 for LBA mode */
    uint8_t lba3, lba4, lba5; /* LBA 31:24, 39:32, 47:40 */
    uint8_t featureh;
    uint8_t countl, counth;
    uint8_t icc;
    uint8_t control;
    uint32_t aux; /* reserved */
} __attribute__((packed)) ahci_h2d_fis_t;

typedef struct {
    uint32_t dba;  /* data base, low 32 */
    uint32_t dbau; /* data base, high 32 */
    uint32_t reserved;
    uint32_t dbc; /* byte count minus one [21:0], interrupt bit [31] */
} __attribute__((packed)) ahci_prdt_t;

/* The controller's PCI identity, the ABAR as discovery mapped it (zero until
   then, and left set if bring-up later fails), and the port of the
   controller's first disk, `block0`'s once one is published, -1 until a port
   is selected. Every read and write through the ABAR is volatile at the
   access (`mmio_read32`). */
static pci_device_t ahci_pci;
static uintptr_t ahci_base;
static int ahci_port = -1;

/** The machine's register read, through the mapped ABAR. */
static uint32_t ahci_mmio_r32(uint32_t offset)
{
    return mmio_read32(ahci_base + offset);
}

/** The high half of a physical address, which the controller takes apart
 * from its low half. */
static uint32_t ahci_hi(uint64_t phys)
{
    return (uint32_t)(phys >> 32);
}

/** The machine's register write, through the mapped ABAR. */
static void ahci_mmio_w32(uint32_t offset, uint32_t value)
{
    mmio_write32(ahci_base + offset, value);
}

/* The machine's table, and the table in use, which `ahci_set_io` changes. */
static const struct ahci_io ahci_mmio_io = {ahci_mmio_r32, ahci_mmio_w32, k_udelay};

static const struct ahci_io *ahci_io = &ahci_mmio_io;

void ahci_set_io(const struct ahci_io *ops)
{
    ahci_io = ops ? ops : &ahci_mmio_io;
}

/** Read the 32-bit ABAR register at `offset`. */
static uint32_t ahci_read32(uint32_t offset)
{
    return ahci_io->r32(offset);
}

/** Write `value` to the 32-bit ABAR register at `offset`. */
static void ahci_write32(uint32_t offset, uint32_t value)
{
    ahci_io->w32(offset, value);
}

/** The register offset of port `port`'s register `reg`. */
static uint32_t ahci_port_off(int port, uint32_t reg)
{
    return AHCI_PORT_BASE + (uint32_t)port * AHCI_PORT_STRIDE + reg;
}

/**
 * Poll the register at `offset` every 100 us until every bit of `mask` reads
 * 0. Returns 0, or -1 after a second, the handshake bound: a wedged HBA.
 */
static int ahci_wait_clear(uint32_t offset, uint32_t mask)
{
    uint32_t spin;

    for (spin = 0; spin < AHCI_WAIT_STEPS; ++spin) {
        if ((ahci_read32(offset) & mask) == 0) {
            return 0;
        }
        ahci_io->udelay(AHCI_WAIT_POLL_US);
    }
    return -1;
}

/* Why the last bring-up stopped, which `ahci_init` logs, so that a failed
   probe says which step failed and not only that one did. */
static const char *ahci_err = "no SATA controller in AHCI mode on the bus";

/**
 * Find the first SATA controller in AHCI mode on the bus, map its ABAR, and
 * turn on its memory decoding. Returns 0, or -1 with `ahci_err` set. Bus
 * mastering is turned on later, once a port's DMA bases are programmed.
 *
 * The ABAR is mapped uncached wherever it is, in a mapping of its own in the
 * kernel's MMIO region (`map_mmio`), and never reached through the identity
 * mapping a low ABAR has, which is cacheable. When no controller is found, a
 * debug line gives what is at 0:31.2, where an Intel PCH has its SATA
 * controller: the controller is function 2 of a multi-function device, and a
 * scan reaches it only when function 0 says it has siblings, so "nothing
 * matched" alone cannot tell an absent controller from one the scan missed.
 */
static int ahci_discover(void)
{
    pci_device_t dev;
    pci_device_t skip;
    pci_device_t *skip_dev = 0;
    uint32_t abar;
    uintptr_t mapped;
    int found = 0;

    while (pci_find_device_skip(PCI_CLASS_MASS_STORAGE, PCI_SUBCLASS_SATA, skip_dev, &dev)) {
        if (dev.prog_if == AHCI_PCI_PROGIF) {
            found = 1;
            break;
        }
        skip = dev;
        skip_dev = &skip;
    }
    if (!found) {
        klog(KLOG_DEBUG, "ahci", "no match: 0:31.2 reads %X:%X class %X:%X prog-if %X",
             (unsigned)pci_read_config16(0, 31, 2, PCI_VENDOR_ID),
             (unsigned)pci_read_config16(0, 31, 2, PCI_DEVICE_ID),
             (unsigned)pci_read_config8(0, 31, 2, PCI_CLASS),
             (unsigned)pci_read_config8(0, 31, 2, PCI_SUBCLASS),
             (unsigned)pci_read_config8(0, 31, 2, PCI_PROG_IF));
        ahci_err = "no SATA controller in AHCI mode on the bus";
        return -1;
    }

    klog(KLOG_DEBUG, "ahci", "found: %X:%X at %d:%d.%d, prog-if %X, BAR5 %X",
         (unsigned)dev.vendor_id, (unsigned)dev.device_id, (int)dev.bus, (int)dev.device,
         (int)dev.function, (unsigned)dev.prog_if, (unsigned)dev.bar[5]);

    /* The ABAR is BAR5; a 64-bit BAR4 would take BAR5 as its high half. */
    if (pci_bar_is_64bit(dev.bar[4]) || pci_bar_is_64bit(dev.bar[5]) ||
        !pci_bar_is_memory(dev.bar[5])) {
        ahci_err = "the controller's ABAR is not a plain 32-bit memory window";
        return -1;
    }
    abar = pci_bar_address(dev.bar[5]);
    if (abar == 0) {
        ahci_err = "the controller's ABAR was never programmed";
        return -1;
    }
    mapped = map_mmio(abar, AHCI_ABAR_MAP_SIZE);
    if (mapped == 0) {
        ahci_err = "the ABAR window could not be mapped";
        return -1;
    }
    ahci_base = mapped;

    ahci_pci = dev;
    pci_enable_memory_space(&ahci_pci);

    return 0;
}

/**
 * Limit the link of the port whose PxSCTL is at `sctl_off`, and `sctl` with DET
 * 0, to speed `spd`, an SCTL.SPD value, for the COMRESET that follows. Returns
 * `sctl` with the limit in it. A new limit is written with the PHY offline, DET
 * 4, as Linux's `sata_link_hardreset` writes one (libata-sata.c:634-646), since
 * the specification does not say how a running link takes the change.
 */
static uint32_t ahci_sctl_limit(uint32_t sctl_off, uint32_t sctl, uint32_t spd)
{
    if (((sctl & AHCI_SCTL_SPD_MASK) >> AHCI_SPD_SHIFT) != spd) {
        ahci_write32(sctl_off, sctl | AHCI_SCTL_DET_OFFLINE);
        sctl = (sctl & ~AHCI_SCTL_SPD_MASK) | (spd << AHCI_SPD_SHIFT);
        ahci_write32(sctl_off, sctl | AHCI_SCTL_DET_OFFLINE);
    }
    return sctl;
}

/**
 * Assert COMRESET on one port, with its reset areas programmed, its power up
 * and its FIS receive on, and its link limited to speed `spd`, an SCTL.SPD
 * value; `ahci_links_try` releases it.
 *
 * A warm reboot can leave a link where the port reports a device and the
 * device never becomes ready, as the Lenovo's does, and the HBA reset of
 * `ahci_hba_own` leaves every link down; the way back is to take the link
 * down and bring it up. DET=1 asserts COMRESET, which the specification
 * requires held for at least a millisecond, and DET=0 releases it, after
 * which the PHY negotiates again.
 *
 * The device answers a reset with a FIS that has its signature, and a FIS
 * arrives only when the port has somewhere to put it and is receiving, so
 * the reset areas are programmed and FIS receive turned on before the reset;
 * without them the task file never updates and every port looks like a
 * device that does not answer. The command engine stays off.
 *
 * The port's power comes up before its link. The HBA reset puts every port
 * at its defaults, and on a controller with staggered spin-up that leaves
 * PxCMD.SUD at 0, which the specification requires at 1 for a COMRESET to
 * act (AHCI 1.3.1, 10.4.2). QEMU's model resets ports with spin-up and power
 * already on, so only hardware shows this. Where the features are absent both
 * bits read as 1 and the writes change nothing, which is why Linux
 * (`ahci_power_up`) writes them unconditionally too; the ICC write then sets
 * the interface itself active.
 *
 * Link power management is disabled in the same write that asserts the
 * reset, and stays disabled. On the Lenovo, a warm reboot with the link power
 * states enabled left its drive invisible even to the firmware until power
 * was removed, and disabling them in the storage driver cured it. Linux's
 * quirk table marks the drive's family, "Samsung SSD 870*", scoped there to
 * ATI controllers, and its strongest policy, ATA_LPM_MAX_POWER, is this
 * value: SControl IPM = 7, every transition disabled (libata-sata.c). A
 * diagnostic that reads a sector an hour after boot must not find that the
 * link slept in between and the drive never woke.
 */
static void ahci_port_comreset(int port, uint32_t spd)
{
    uint32_t sctl_off = ahci_port_off(port, AHCI_PxSCTL);
    uint32_t cmd_off = ahci_port_off(port, AHCI_PxCMD);
    uint32_t sctl = ahci_read32(sctl_off);

    ahci_write32(ahci_port_off(port, AHCI_PxCLB), (uint32_t)virt_to_phys(ahci_reset_cmdlist));
    ahci_write32(ahci_port_off(port, AHCI_PxCLBU), ahci_hi(virt_to_phys(ahci_reset_cmdlist)));
    ahci_write32(ahci_port_off(port, AHCI_PxFB), (uint32_t)virt_to_phys(ahci_reset_fis[port]));
    ahci_write32(ahci_port_off(port, AHCI_PxFBU), ahci_hi(virt_to_phys(ahci_reset_fis[port])));

    {
        uint32_t cmd = ahci_read32(cmd_off) | AHCI_PxCMD_SUD | AHCI_PxCMD_POD;

        ahci_write32(cmd_off, cmd);
        ahci_write32(cmd_off, (cmd & ~AHCI_PxCMD_ICC_MASK) | AHCI_PxCMD_ICC_ACTIVE);
    }

    ahci_write32(cmd_off, ahci_read32(cmd_off) | AHCI_PxCMD_FRE);

    sctl = (sctl & ~(AHCI_SCTL_DET_MASK | AHCI_SCTL_IPM_MASK)) | AHCI_SCTL_IPM_DISABLE_ALL;
    sctl = ahci_sctl_limit(sctl_off, sctl, spd);
    ahci_write32(sctl_off, sctl | AHCI_SCTL_DET_INIT);
}

/**
 * Reset the SATA links of the ports in the mask `ports` together, each at the
 * speed limit `spd[port]`, and debounce them. Returns the mask of those whose
 * link came up, DET 3, with their PxSERR cleared; sets `*failed` to the mask
 * of those whose debounce failed and `*spent_us` to the time the delays took.
 *
 * This is one try of Linux's `sata_link_hardreset` (drivers/ata/
 * libata-sata.c:624, in 6.12.115), which `ahci_hardreset` runs
 * (libahci.c:1641): COMRESET held for at least a millisecond
 * (libata-sata.c:663), released, 200 ms for the PHY (`sata_link_resume`,
 * :323), then `sata_link_debounce` (:235) with the normal timings. A port is
 * settled once its DET has held for 100 ms, except that a DET of 1 is waited
 * on until the 2 s deadline. A DET that changes after the deadline fails the
 * port's debounce, where Linux returns -EPIPE (:275-279); the port is then
 * neither linked nor settled, and `ahci_links_reset` tries it again. Every
 * port is settled or failed within the deadline and a steady stretch past it.
 *
 * An empty port is not a failure: every implemented port is reset at
 * bring-up, and most machines have ports with nothing on them. Its DET stays
 * 0 and it is settled 300 ms after the release, which is what an empty port
 * costs Linux; a debug line gives each such port's status.
 */
static uint32_t ahci_links_try(uint32_t ports, const uint32_t *spd, uint32_t *failed,
                               uint32_t *spent_us)
{
    uint32_t last[32], since[32];
    uint32_t pending = ports, linked = 0, step;
    int p;

    *failed = 0;
    for (p = 0; p < 32; ++p) {
        if (ports & (1u << p)) {
            ahci_port_comreset(p, spd[p]);
        }
    }
    /* At least 1 ms with COMRESET asserted. */
    k_udelay(2000);
    for (p = 0; p < 32; ++p) {
        if (ports & (1u << p)) {
            uint32_t sctl_off = ahci_port_off(p, AHCI_PxSCTL);

            ahci_write32(sctl_off,
                         (ahci_read32(sctl_off) & ~AHCI_SCTL_DET_MASK) | AHCI_SCTL_DET_NONE);
        }
    }
    k_udelay(AHCI_RESUME_DELAY_US);

    for (p = 0; p < 32; ++p) {
        if (ports & (1u << p)) {
            last[p] = ahci_read32(ahci_port_off(p, AHCI_PxSSTS)) & AHCI_DET_MASK;
            since[p] = 0;
        }
    }
    for (step = 1; pending != 0; ++step) {
        k_udelay(AHCI_DEB_POLL_US);
        for (p = 0; p < 32; ++p) {
            uint32_t ssts, cur;

            if (!(pending & (1u << p))) {
                continue;
            }
            ssts = ahci_read32(ahci_port_off(p, AHCI_PxSSTS));
            cur = ssts & AHCI_DET_MASK;
            if (cur == last[p]) {
                if ((cur == 1 && step < AHCI_DEB_LIMIT) || step - since[p] <= AHCI_DEB_STEADY) {
                    continue;
                }
            } else {
                last[p] = cur;
                since[p] = step;
                if (step > AHCI_DEB_LIMIT) {
                    pending &= ~(1u << p);
                    *failed |= 1u << p;
                }
                continue;
            }
            pending &= ~(1u << p);
            if (cur == AHCI_DET_PRESENT) {
                uint32_t serr_off = ahci_port_off(p, AHCI_PxSERR);

                /* PxSERR is write-1-to-clear: clears the link-up's errors. */
                ahci_write32(serr_off, ahci_read32(serr_off));
                linked |= 1u << p;
            } else {
                klog(KLOG_DEBUG, "ahci",
                     "port %d: no link after %d ms; SStatus 0x%X, DET %d (0 is nothing attached, "
                     "1 is a device that did not negotiate)",
                     p, (int)((AHCI_RESUME_DELAY_US + step * AHCI_DEB_POLL_US) / 1000u), ssts,
                     (int)cur);
            }
        }
    }
    *spent_us = 2000u + AHCI_RESUME_DELAY_US + (step - 1u) * AHCI_DEB_POLL_US;
    return linked;
}

/** The speed the link of port `port` runs at, as SSTS.SPD has it, or 0 when it
 * is not up. */
static uint32_t ahci_link_speed(int port)
{
    uint32_t ssts = ahci_read32(ahci_port_off(port, AHCI_PxSSTS));

    return (ssts & AHCI_DET_MASK) == AHCI_DET_PRESENT ? (ssts >> AHCI_SPD_SHIFT) & AHCI_SPD_MASK
                                                      : 0;
}

/** The speeds that a link limited to `spd`, an SCTL.SPD value, may take on this
 * controller, CAP.ISS, as a mask in which bit N-1 allows SCTL.SPD N. */
static uint32_t ahci_speeds(uint32_t spd)
{
    uint32_t iss = (ahci_read32(AHCI_CAP) >> AHCI_CAP_ISS_SHIFT) & AHCI_CAP_ISS_MASK;
    uint32_t mask;

    if (iss == 0) {
        iss = 3; /* reserved; the fastest SATA speed there is */
    }
    mask = (1u << iss) - 1u;
    return spd != 0 ? mask & ((1u << spd) - 1u) : mask;
}

/**
 * Lower the speed limit `*limit` of port `port`, a mask as `ahci_speeds` gives
 * one, and log it. `known` is the speed the link ran at last, 0 while the port
 * is brought up. Returns the new limit's SCTL.SPD, or 0 when the limit or the
 * link is already at its lowest, and the limit is left as it is.
 *
 * This is Linux's `sata_down_spd_limit` (libata-sata.c:540): the fastest
 * speed allowed is dropped, and so is every speed from the one the link runs
 * at up, or, when it is not up, from the one it ran at last. Linux starts a
 * limit that SControl does not set at UINT_MAX, and dropping its top bit with
 * no speed known writes a reserved SPD, 15 (dev-log/84-locks/upstream.md);
 * `ahci_speeds` starts it at the controller's, so the first such step drops the
 * fastest of those.
 */
static uint32_t ahci_link_slow(int port, uint32_t *limit, uint32_t known)
{
    uint32_t mask = *limit, cur = ahci_link_speed(port), spd = 0;
    static const char *const speeds[] = {"1.5 Gb/s", "3 Gb/s", "6 Gb/s"};

    if (cur == 0) {
        cur = known;
    }
    if (mask <= 1u || (cur == 1u && known != 0)) {
        return 0;
    }
    while ((mask >> spd) > 1u) {
        ++spd;
    }
    mask &= ~(1u << spd);
    if (cur > 1u) {
        mask &= (1u << (cur - 1u)) - 1u;
    }
    if (mask == 0) {
        return 0;
    }
    *limit = mask;
    for (spd = 0; mask != 0; mask >>= 1) {
        ++spd;
    }
    klog(KLOG_WARN, "ahci", "port %d: limiting the link to %s", port,
         spd <= 3u ? speeds[spd - 1u] : "a lower speed");
    return spd;
}

/* How long each failed try of a link reset lasts before the next starts, from
   its own start, in ms: Linux's `ata_eh_reset_timeouts` (libata-eh.c:81). */
static const uint32_t ahci_reset_wait_ms[AHCI_RESET_TRIES - 1u] = {10000u, 10000u, 35000u};

/**
 * Reset the SATA links of the ports in the mask `ports` together and debounce
 * them, trying a link whose debounce fails again at a lower speed. Returns
 * the mask of those whose link came up, DET 3, with their PxSERR cleared.
 *
 * This is the hardreset loop of Linux's `ata_eh_reset` (libata-eh.c:2775 and
 * 2942-3029), for the ports together. A port whose DET still changes after
 * the debounce's deadline, a link that does not hold, waits out the try's
 * deadline, `ahci_reset_wait_ms`, has its speed lowered (`ahci_link_slow`)
 * and is reset again, with the other failed ports, four tries in all; a link
 * that has not held by then is skipped with a warning, as Linux gives up on
 * it. A port whose link held, or that settled with no link, is done after its
 * first try; most links hold at once, and an empty port costs only that.
 */
static uint32_t ahci_links_reset(uint32_t ports)
{
    uint32_t spd[32], limit[32];
    uint32_t linked = 0, failed, spent_us, try;
    int p;

    for (p = 0; p < 32; ++p) {
        spd[p] = limit[p] = 0;
        if (!(ports & (1u << p))) {
            continue;
        }
        spd[p] =
            (ahci_read32(ahci_port_off(p, AHCI_PxSCTL)) & AHCI_SCTL_SPD_MASK) >> AHCI_SPD_SHIFT;
        limit[p] = ahci_speeds(spd[p]);
    }

    pci_enable_bus_master(&ahci_pci);
    for (try = 0;; ++try) {
        linked |= ahci_links_try(ports, spd, &failed, &spent_us);
        if (failed == 0) {
            break;
        }
        if (try + 1u >= AHCI_RESET_TRIES) {
            for (p = 0; p < 32; ++p) {
                if (failed & (1u << p)) {
                    klog(KLOG_WARN, "ahci", "port %d: the link did not hold in %d resets; skipped",
                         p, (int)AHCI_RESET_TRIES);
                }
            }
            break;
        }
        if (spent_us < ahci_reset_wait_ms[try] * 1000u) {
            k_udelay(ahci_reset_wait_ms[try] * 1000u - spent_us);
        }
        for (p = 0; p < 32; ++p) {
            if (failed & (1u << p)) {
                uint32_t lower = ahci_link_slow(p, &limit[p], 0);

                if (lower != 0) {
                    spd[p] = lower;
                }
            }
        }
        ports = failed;
    }
    return linked;
}

/**
 * Take the controller from the firmware, in AHCI mode, and reset it. Returns
 * 0, or -1 with `ahci_err` set when the reset does not finish in a second.
 *
 * The reset (GHC.HR) puts the registers in a known state, which matters on a
 * machine whose firmware has been using the controller. It also leaves every
 * SATA link down, with a port that reports a device that is not ready (on
 * QEMU's ich9-ahci the port's TFD loses DRDY, 0x50 becoming 0x130), which the
 * COMRESET of each port (`ahci_links_reset`) brings back.
 *
 * The BIOS/OS handoff is requested when the controller has it (QEMU's does
 * not), and a request the firmware does not answer within a second is a
 * warning and not a failure: Linux never performs the handoff (BOHC appears
 * in its AHCI driver only as a capability bit's name), so firmware with a
 * broken handoff semaphore would fail only this kernel, on a controller Linux
 * takes. AHCI mode is set before the reset, since the specification defines
 * the registers, GHC.HR among them, only in AHCI mode. The controller's
 * interrupts stay off through bring-up, which polls; `ahci_start` turns them
 * on.
 *
 * Intel's Lynx Point and Wildcat Point controllers (device IDs 0x8Cxx and
 * 0x9Cxx), the families the board profiles cover, also have an enable bit
 * for each port in PCI configuration space (PCS, word 0x92), outside what
 * GHC.HR resets and what the AHCI specification names; a port whose bit is
 * clear has no PHY, and no COMRESET can wake it. Every implemented port's bit
 * is set, as Linux sets them after every controller reset
 * (`ahci_intel_pcs_quirk`, which its PCI table applies to the Lenovo's
 * controller, 8086:9c03). Newer Intel platforms moved the register, so the
 * write is held to those two families.
 */
static int ahci_hba_own(void)
{
    if (ahci_read32(AHCI_CAP2) & AHCI_CAP2_BOH) {
        ahci_write32(AHCI_BOHC, ahci_read32(AHCI_BOHC) | AHCI_BOHC_OOS);
        if (ahci_wait_clear(AHCI_BOHC, AHCI_BOHC_BOS) != 0) {
            klog(KLOG_WARN, "ahci", "handoff: the firmware did not answer; continuing");
        }
    }

    ahci_write32(AHCI_GHC, ahci_read32(AHCI_GHC) | AHCI_GHC_AE);
    ahci_write32(AHCI_GHC, ahci_read32(AHCI_GHC) | AHCI_GHC_HR);
    /* The HBA clears HR when it is done; the specification allows a second. */
    if (ahci_wait_clear(AHCI_GHC, AHCI_GHC_HR) != 0) {
        ahci_err = "the host reset never completed";
        return -1;
    }
    /* The reset clears AE. */
    ahci_write32(AHCI_GHC, (ahci_read32(AHCI_GHC) | AHCI_GHC_AE) & ~AHCI_GHC_IE);

    if (ahci_pci.vendor_id == 0x8086 &&
        ((ahci_pci.device_id & 0xFF00u) == 0x8C00u || (ahci_pci.device_id & 0xFF00u) == 0x9C00u)) {
        uint16_t pcs =
            pci_read_config16(ahci_pci.bus, ahci_pci.device, ahci_pci.function, AHCI_INTEL_PCS);
        uint16_t ports = (uint16_t)(ahci_read32(AHCI_PI) & 0xFFFFu);

        if ((pcs & ports) != ports) {
            pci_write_config16(ahci_pci.bus, ahci_pci.device, ahci_pci.function, AHCI_INTEL_PCS,
                               (uint16_t)(pcs | ports));
            klog(KLOG_DEBUG, "ahci", "pcs: enabled ports %X (was %X)", (unsigned)ports,
                 (unsigned)pcs);
        }
    }
    return 0;
}

/**
 * Stop a port's command engine and FIS receive, and wait for its PxCI and
 * PxSACT to clear. Returns 0, or -1 when one of them does not in a second.
 */
static int ahci_port_stop(int port)
{
    uint32_t cmd_off = ahci_port_off(port, AHCI_PxCMD);
    uint32_t cmd = ahci_read32(cmd_off);

    cmd &= ~AHCI_PxCMD_ST;
    ahci_write32(cmd_off, cmd);
    if (ahci_wait_clear(cmd_off, AHCI_PxCMD_CR) != 0) {
        return -1;
    }

    cmd = ahci_read32(cmd_off) & ~AHCI_PxCMD_FRE;
    ahci_write32(cmd_off, cmd);
    if (ahci_wait_clear(cmd_off, AHCI_PxCMD_FR) != 0) {
        return -1;
    }

    if (ahci_wait_clear(ahci_port_off(port, AHCI_PxCI), 0xFFFFFFFFu) != 0) {
        return -1;
    }
    if (ahci_wait_clear(ahci_port_off(port, AHCI_PxSACT), 0xFFFFFFFFu) != 0) {
        return -1;
    }
    return 0;
}

/**
 * Mask every implemented port's interrupts, stop it, and clear its error
 * and interrupt status. Returns 0, or -1 with `ahci_err` set when a port
 * does not stop.
 */
static int ahci_quiesce_ports(void)
{
    uint32_t pi = ahci_read32(AHCI_PI);
    int p;

    for (p = 0; p < 32; ++p) {
        if (!(pi & (1u << p))) {
            continue;
        }
        ahci_write32(ahci_port_off(p, AHCI_PxIE), 0);
        if (ahci_port_stop(p) != 0) {
            ahci_err = "a port would not stop";
            return -1;
        }
        ahci_write32(ahci_port_off(p, AHCI_PxSERR), 0xFFFFFFFFu);
        ahci_write32(ahci_port_off(p, AHCI_PxIS), 0xFFFFFFFFu);
    }
    return 0;
}

/**
 * Wait for a port's device to finish its reset. Returns 0 when it has, and
 * -1 after five seconds.
 *
 * After a COMRESET the device runs its own reset and then posts a D2H FIS
 * with its signature; until that has happened the task file reports busy
 * and the signature register has nothing worth reading. Bounded, because a
 * device that never becomes ready is a device this driver must move past,
 * not wait on.
 */
static int ahci_port_ready(int port)
{
    uint32_t tfd_off = ahci_port_off(port, AHCI_PxTFD);
    uint32_t spin;

    for (spin = 0; spin < AHCI_READY_STEPS; ++spin) {
        if (!(ahci_read32(tfd_off) & (AHCI_PxTFD_BSY | AHCI_PxTFD_DRQ))) {
            return 0;
        }
        k_udelay(AHCI_RESET_POLL_US);
    }
    return -1;
}

/**
 * Select the implemented ports carrying SATA disks, up to `AHCI_DISKS`.
 *
 * Every implemented port is COMRESET first, because a link that a warm reboot
 * left wedged reports a device that never becomes ready, and the scan would
 * otherwise select it and then fail on the identify. The ports are reset
 * together, unless the controller has staggered spin-up (CAP.SSS), when
 * Linux scans its ports one at a time, each port's device ready before the
 * next port is reset, so that their drives do not spin up at once
 * (`ATA_HOST_PARALLEL_SCAN`, drivers/ata/ahci.c:2131, and `async_port_probe`,
 * libata-core.c:5974). A port with no link, nothing there or a device that
 * did not negotiate one, is skipped, since most machines have some; the
 * reset itself logs a debug line for it. A link is up when DET reads 3,
 * whatever IPM says, as Linux's
 * `ata_phys_link_online` tests: a link that negotiated and then went to a
 * low-power interface state is live, and the ICC write in the reset brings it
 * back.
 *
 * The signature decides what the port has, and only a disk is taken. An
 * optical drive answers the ATAPI signature and would fail every command this
 * driver knows; a port multiplier and an enclosure service answer their own.
 * Taking the one signature this driver drives, instead of excluding the ones
 * it knows of, means an unfamiliar device is skipped rather than driven as if
 * it were a disk.
 *
 * A port that is skipped is stopped again before the scan moves on. The reset
 * had to enable that port's FIS receive engine, and a port left running with
 * no area of its own programmed would write wherever its base registers
 * point. The Lenovo has a SATA disk and a bay that may hold an optical drive,
 * which is two ports.
 *
 * Every port with a disk is kept, up to `AHCI_DISKS`, in port order; the
 * first is `ahci_port`. The function fails only when no port has a disk.
 */
static int ahci_select_port(void)
{
    uint32_t pi = ahci_read32(AHCI_PI), linked = 0;
    int serial = (ahci_read32(AHCI_CAP) & AHCI_CAP_SSS) != 0;
    int p;

    ahci_ndisks = 0;
    ahci_port = -1;
    if (!serial) {
        linked = ahci_links_reset(pi);
    }
    for (p = 0; p < 32; ++p) {
        uint32_t ssts, sig;

        if (!(pi & (1u << p))) {
            continue;
        }
        if (serial) {
            linked |= ahci_links_reset(1u << p);
        }
        if (!(linked & (1u << p))) {
            (void)ahci_port_stop(p);
            continue;
        }
        ssts = ahci_read32(ahci_port_off(p, AHCI_PxSSTS));
        if ((ssts & AHCI_DET_MASK) != AHCI_DET_PRESENT) {
            (void)ahci_port_stop(p);
            continue;
        }
        /* PxSIG reads all ones until the device's first FIS. */
        if (ahci_port_ready(p) != 0) {
            klog(KLOG_WARN, "ahci", "port %d: the device never became ready; skipped", p);
            (void)ahci_port_stop(p);
            continue;
        }
        sig = ahci_read32(ahci_port_off(p, AHCI_PxSIG));
        if (sig != AHCI_SIG_ATA) {
            klog(KLOG_DEBUG, "ahci", "port %d: signature %X is not a disk; skipped", p, sig);
            (void)ahci_port_stop(p);
            continue;
        }
        if (ahci_ndisks >= AHCI_DISKS) {
            klog(KLOG_WARN, "ahci", "port %d: a disk past the %d this driver publishes; skipped", p,
                 AHCI_DISKS);
            (void)ahci_port_stop(p);
            continue;
        }
        ahci_disks[ahci_ndisks].port = p;
        ahci_disks[ahci_ndisks].sectors = 0;
        ahci_ndisks++;
        if (ahci_port < 0) {
            ahci_port = p;
        }
    }
    if (ahci_ndisks == 0) {
        ahci_err = "no port has a disk";
        return -1;
    }
    return 0;
}

/**
 * Stop `d`'s port, program its command list and FIS area, clear its error
 * and interrupt status, turn on bus mastering, and start the port again, with
 * the speed limit its link came up with and no failure counted against its
 * disk. Returns 0, or -1 with `ahci_err` set when the port does not stop.
 */
static int ahci_port_start(struct ahci_disk *d)
{
    int port = d->port;
    uint32_t cmd_off = ahci_port_off(port, AHCI_PxCMD);

    if (ahci_port_stop(port) != 0) {
        ahci_err = "the selected port would not stop";
        return -1;
    }

    ahci_write32(ahci_port_off(port, AHCI_PxCLB), (uint32_t)virt_to_phys(d->cmdlist));
    ahci_write32(ahci_port_off(port, AHCI_PxCLBU), ahci_hi(virt_to_phys(d->cmdlist)));
    ahci_write32(ahci_port_off(port, AHCI_PxFB), (uint32_t)virt_to_phys(d->recv_fis));
    ahci_write32(ahci_port_off(port, AHCI_PxFBU), ahci_hi(virt_to_phys(d->recv_fis)));

    /* PxSERR and PxIS are write-1-to-clear. */
    ahci_write32(ahci_port_off(port, AHCI_PxSERR), 0xFFFFFFFFu);
    ahci_write32(ahci_port_off(port, AHCI_PxIS), 0xFFFFFFFFu);

    pci_enable_bus_master(&ahci_pci);

    /* Start: FRE first, then ST. */
    ahci_write32(cmd_off, ahci_read32(cmd_off) | AHCI_PxCMD_FRE);
    ahci_write32(cmd_off, ahci_read32(cmd_off) | AHCI_PxCMD_ST);

    d->failures = 0;
    d->proved = d->unread = d->lowered = 0;
    d->spd = (ahci_read32(ahci_port_off(port, AHCI_PxSCTL)) & AHCI_SCTL_SPD_MASK) >> AHCI_SPD_SHIFT;
    d->speed = ahci_link_speed(port);
    return 0;
}

/** Zero `n` bytes of a DMA region. */
static void ahci_zero(volatile uint8_t *p, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

/* Microseconds in a timer tick, which converts a polled bound in steps to
   a sleep's deadline in ticks and back. */
#define AHCI_TICK_US (1000000u / TICK_HZ)

/** Note the moment `m` for `d`'s port. */
static void ahci_mark(const struct ahci_disk *d, struct ahci_moment *m)
{
    m->tick = rtc_ticks_now();
    m->steps = d->waited;
}

/** The ticks since the moment `m` of `d`'s port: the clock's, or those of the
 * polled waits made since when they are more, as early in the start, where the
 * clock may stand while interrupts are off. */
static uint64_t ahci_age(const struct ahci_disk *d, const struct ahci_moment *m)
{
    uint64_t ticks = rtc_ticks_now() - m->tick;
    uint32_t polled = (d->waited - m->steps) / (AHCI_TICK_US / AHCI_CMD_POLL_US);

    return ticks > polled ? ticks : polled;
}

/** Clear the errors and the interrupt status `d`'s port has latched and start
 * its command engine, which is stopped. PxSERR.DIAG.X stays, since a COMINIT
 * that came meanwhile has yet to be answered (`ahci_restarted`). */
static void ahci_engine_start(const struct ahci_disk *d)
{
    uint32_t cmd_off = ahci_port_off(d->port, AHCI_PxCMD);

    ahci_write32(ahci_port_off(d->port, AHCI_PxSERR), ~AHCI_SERR_DIAG_X);
    ahci_write32(ahci_port_off(d->port, AHCI_PxIS), 0xFFFFFFFFu);
    ahci_write32(cmd_off, ahci_read32(cmd_off) | AHCI_PxCMD_ST);
}

/**
 * Begin the recovery of `d`'s port from a command that failed or had no answer,
 * or go on with one that runs: tell the command engine to stop, and leave the
 * rest to the looks (`ahci_port_up`), which wait for nothing, as Linux's error
 * handler sleeps where it waits (`ata_eh_recover`, drivers/ata/libata-eh.c).
 * `relink` says whether the link is reset then (AHCI_RELINK*), and `held` what
 * becomes of the requests in flight (AHCI_HELD_*).
 *
 * AHCI 6.2.2 error recovery: a fatal error stops the command engine and may
 * leave a command outstanding, so without recovery the next command would issue
 * on a stopped engine. Clearing `PxCMD.ST` resets `PxCI`; once `CR` is clear
 * the latched errors are cleared and the engine is started again. The requests
 * in flight stay the port's until then, since the controller may still move
 * their data. Under the port's lock or a polled claim, which has no request in
 * flight, also with interrupts off.
 */
static void ahci_recover(struct ahci_disk *d, int relink, int held)
{
    uint32_t cmd_off = ahci_port_off(d->port, AHCI_PxCMD);

    if (relink > d->relink) {
        d->relink = relink;
    }
    d->held = held;
    d->asked = 0;
    d->down = 1;
    if (!d->halting) {
        d->halting = AHCI_HALT_TOLD;
        ahci_mark(d, &d->halted_at);
        ahci_write32(cmd_off, ahci_read32(cmd_off) & ~AHCI_PxCMD_ST);
    }
}

/**
 * What the error of a command asks for (AHCI_ERROR_*), from its port's
 * interrupt status `is` and its status and error registers `tfd`, laid out as
 * PxTFD; `moves` says that the command reads or writes sectors. An error of the
 * link or the controller, or a device that still works on the command, says
 * nothing of the data. A sector the device cannot read stays so, and the device
 * has tried for seconds already. Any other error may pass, and Linux tries
 * every command of a file system again (`ata_eh_worth_retry`, drivers/ata/
 * libata-eh.c:1972, in 6.18.67), a flush too. A flush that the device itself
 * failed is not sent again here: a disk drops the sector that it could not
 * write from its cache, and would answer the next flush well.
 */
static int ahci_error(uint32_t is, uint32_t tfd, int moves)
{
    uint32_t error = tfd & AHCI_PxTFD_ERR ? tfd : 0;

    if ((is & (AHCI_PxIS_FATAL & ~AHCI_PxIS_TFES)) || (tfd & (AHCI_PxTFD_BSY | AHCI_PxTFD_DRQ)) ||
        (error & AHCI_PxTFD_ICRC)) {
        return AHCI_ERROR_LINK;
    }
    if (error & (AHCI_PxTFD_UNC | AHCI_PxTFD_AMNF)) {
        return AHCI_ERROR_FINAL;
    }
    return moves ? AHCI_ERROR_AGAIN : AHCI_ERROR_FINAL;
}

/** Whether `command` reads or writes sectors. */
static int ahci_moves(uint8_t command)
{
    return command == ATA_READ_DMA_EXT || command == ATA_WRITE_DMA_EXT ||
           command == ATA_READ_FPDMA || command == ATA_WRITE_FPDMA;
}

/**
 * The kind (AHCI_KIND_*) of the failure of `command`, 0 for none in flight,
 * from `is` and `tfd` as for `ahci_error` and the port's PxSERR, `serr`. What
 * the disk refuses, or ends with a wrong status, counts only for a read, a
 * write and a flush: a disk may well refuse a question. An error of the link
 * counts whatever it met, and hides what the disk says beside it.
 */
static int ahci_kind(uint32_t is, uint32_t tfd, uint32_t serr, uint8_t command)
{
    uint32_t error = tfd & AHCI_PxTFD_ERR ? tfd : 0;

    if ((is & AHCI_PxIS_IFS) || (serr & (AHCI_SERR_DATA | AHCI_SERR_PERSISTENT))) {
        return AHCI_KIND_LINK;
    }
    if ((serr & AHCI_SERR_PROTOCOL) ||
        (tfd & (AHCI_PxTFD_BSY | AHCI_PxTFD_DRQ | AHCI_PxTFD_DRDY)) != AHCI_PxTFD_DRDY) {
        return ahci_moves(command) || command == ATA_FLUSH_EXT ? AHCI_KIND_SILENT : AHCI_KIND_NONE;
    }
    if (error & AHCI_PxTFD_ICRC) {
        return AHCI_KIND_LINK;
    }
    if ((!ahci_moves(command) && command != ATA_FLUSH_EXT) ||
        (error & (AHCI_PxTFD_UNC | AHCI_PxTFD_AMNF | AHCI_PxTFD_IDNF))) {
        return AHCI_KIND_NONE;
    }
    return (is & AHCI_PxIS_TFES) || (tfd & (AHCI_PxTFD_ERR | AHCI_PxTFD_DF)) ? AHCI_KIND_DEVICE
                                                                             : AHCI_KIND_NONE;
}

/** Count into `n`, by kind, `d`'s failures of the last `ticks`: at the kind
 * those before which the port's setting had brought data over, or after which
 * a failure came that it had, and AHCI_KINDS further on the others, the newest,
 * as Linux's `speed_down_verdict_cb` counts them. */
static void ahci_failures(const struct ahci_disk *d, uint32_t ticks, uint32_t *n)
{
    uint64_t now = rtc_ticks_now();
    uint32_t i;
    int proved = 0;

    for (i = 0; i < 2u * AHCI_KINDS; i++) {
        n[i] = 0;
    }
    for (i = 1; i <= d->failures && i <= AHCI_FAILURES; i++) {
        const struct ahci_failure *f = &d->failure[(d->failures - i) % AHCI_FAILURES];

        if (now - f->tick > ticks) {
            break;
        }
        proved |= f->proved;
        n[f->kind + (proved ? 0u : AHCI_KINDS)]++;
    }
}

/**
 * What the failures of `d`'s port ask for (AHCI_LOWER_*), by the rules of
 * Linux's `ata_eh_speed_down_verdict`. Of a setting that has brought data over,
 * within ten minutes, more than three without an answer or with an error the
 * disk does not explain ask for one command at a time; more than three of the
 * link or without an answer, or more than six unexplained, for a lower speed.
 * One that has not is doubted sooner: two failures within five minutes, of the
 * first two sorts or of the link and without an answer, ask for the same, and
 * are counted on after it.
 */
static int ahci_too_many(const struct ahci_disk *d)
{
    uint32_t n[2 * AHCI_KINDS];
    const uint32_t *unproved = n + AHCI_KINDS;
    int lower = 0;

    ahci_failures(d, AHCI_UNPROVED_TICKS, n);
    if (unproved[AHCI_KIND_LINK] + unproved[AHCI_KIND_SILENT] > 1u) {
        lower |= AHCI_LOWER_SPEED | AHCI_LOWER_KEEP;
    }
    if (unproved[AHCI_KIND_SILENT] + unproved[AHCI_KIND_DEVICE] > 1u) {
        lower |= AHCI_LOWER_QUEUE | AHCI_LOWER_KEEP;
    }
    ahci_failures(d, AHCI_FAILURE_TICKS, n);
    if (n[AHCI_KIND_SILENT] + n[AHCI_KIND_DEVICE] > 3u) {
        lower |= AHCI_LOWER_QUEUE;
    }
    if (n[AHCI_KIND_LINK] + n[AHCI_KIND_SILENT] > 3u || n[AHCI_KIND_DEVICE] > 6u) {
        lower |= AHCI_LOWER_SPEED;
    }
    return lower;
}

/** Lower the speed that the link of `d`'s port may take, by a step, from its
 * next reset on (`ahci_link_slow`). Returns whether it could be. */
static int ahci_slower(struct ahci_disk *d)
{
    uint32_t limit = ahci_speeds(d->spd), spd = ahci_link_slow(d->port, &limit, d->speed);

    if (spd != 0) {
        d->spd = spd;
    }
    return spd != 0;
}

/**
 * Count a failure of `d`'s port, `kind`, and lower the port's setting when
 * there were too many (`ahci_too_many`), as Linux's `ata_eh_speed_down` does:
 * a step for each failure at most, the queue before the speed of the link, so
 * that a disk behind a bad cable goes on. Linux lowers the disk's transfer mode
 * last, which a SATA link does not use. The steps last until the next start,
 * and what was counted is forgotten with each, but for AHCI_LOWER_KEEP. The
 * request that failed has all its tries again at the new setting, where Linux
 * counts on, and the port its resets. Returns whether the link is to be reset
 * for a lower speed. A recovery counts one failure, the one that began it.
 * Under the port's lock or a polled claim, before the engine is started again,
 * which clears PxSERR.
 */
static int ahci_count_failure(struct ahci_disk *d, int kind)
{
    struct ahci_failure *f = &d->failure[d->failures % AHCI_FAILURES];
    int lower, slower = 0;

    d->unread = AHCI_KIND_NONE;
    if (kind == AHCI_KIND_NONE) {
        return 0;
    }
    f->tick = rtc_ticks_now();
    f->kind = (uint8_t)kind;
    f->proved = d->proved != 0;
    d->failures++;
    lower = ahci_too_many(d);
    if ((lower & AHCI_LOWER_QUEUE) && d->depth > 0) {
        d->depth = 0;
        d->dev.one_at_a_time = 1;
        d->proved = 0;
        klog(KLOG_WARN, "ahci", "port %d: too many errors: NCQ off, one command at a time",
             d->port);
    } else {
        slower = (lower & AHCI_LOWER_SPEED) && ahci_slower(d);
        if (!slower) {
            return 0;
        }
    }
    if (!(lower & AHCI_LOWER_KEEP)) {
        d->failures = 0;
    }
    d->tries = d->polled_tries = d->resets = 0;
    d->lowered = 1;
    return slower;
}

/** `d`'s PxTFD. */
static uint32_t ahci_tfd(const struct ahci_disk *d)
{
    return ahci_read32(ahci_port_off(d->port, AHCI_PxTFD));
}

/** `d`'s PxSERR. */
static uint32_t ahci_serr(const struct ahci_disk *d)
{
    return ahci_read32(ahci_port_off(d->port, AHCI_PxSERR));
}

/** The command of `d` that runs alone, 0 for none. */
static uint8_t ahci_alone_command(const struct ahci_disk *d)
{
    if (!d->active) {
        return 0;
    }
    return d->flushing ? ATA_FLUSH_EXT : d->active->write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT;
}

/**
 * Recover `d`'s port from the failure of `command`, 0 for none in flight or for
 * a polled one that had too little time to say anything, `is` and `tfd` as for
 * `ahci_error`, PxTFD itself being read here, its requests in flight to end as
 * `held` says; one that is not worth another try ends with `EIO` in place of
 * AHCI_HELD_TRY. The engine's stop and start are enough for a command the
 * device has ended. While PxTFD has BSY or DRQ the device still works on the
 * one given up, and AHCI 1.3.1, 6.2.2.1, has software reset the link before it
 * sets ST again: the device could else take the next command's data for the old
 * one. A command still in its slot with no error in PxTFD is taken for such a
 * one too, since nothing says that the device has ended it. An error that the
 * device or the controller tells of is logged, since a try that ends well hides
 * it. The failure is counted (`ahci_count_failure`), a queued command's once
 * the device's log was asked for, and the link is reset for a lower speed too.
 * Returns whether another try is worth it.
 */
static int ahci_failed(struct ahci_disk *d, uint32_t is, uint32_t tfd, uint8_t command, int held)
{
    int error, kind, relink;

    tfd |= ahci_tfd(d);
    error = ahci_error(is, tfd, ahci_moves(command));
    kind = ahci_kind(is, tfd, ahci_serr(d), command);
    if ((is & AHCI_PxIS_FATAL) || (tfd & (AHCI_PxTFD_ERR | AHCI_PxTFD_DF))) {
        klog(KLOG_WARN, "ahci",
             "port %d: a command failed: interrupts 0x%X, status 0x%X, error 0x%X", d->port,
             (unsigned)is, (unsigned)tfd & 0xFFu, (unsigned)tfd >> 8 & 0xFFu);
    }
    if (ahci_read32(ahci_port_off(d->port, AHCI_PxCI)) != 0 &&
        !(tfd & (AHCI_PxTFD_ERR | AHCI_PxTFD_DF))) {
        error = AHCI_ERROR_LINK;
        if (kind == AHCI_KIND_NONE && command != 0 && !(is & AHCI_PxIS_FATAL)) {
            kind = AHCI_KIND_SILENT;
        }
    }
    if (error == AHCI_ERROR_FINAL && held == AHCI_HELD_TRY) {
        held = AHCI_HELD_FAIL;
    }
    relink = error == AHCI_ERROR_LINK;
    if (relink || held != AHCI_HELD_LOG) {
        relink |= ahci_count_failure(d, kind);
    } else {
        d->unread = kind;
    }
    ahci_recover(d, relink ? AHCI_RELINK : 0, held);
    return error != AHCI_ERROR_FINAL;
}

/**
 * The address entry `n` of the table gives the controller for the `len`
 * bytes at `va`, whose physical address is `*phys`: that address itself,
 * or, on a controller without 64-bit addressing and for a piece that ends
 * above 4 GiB, the address of the entry's page of the DMA pool `b`, with a
 * write's bytes copied into it. Returns 0, or -1 when no page could be had;
 * `b` is NULL for a queued command, which a port runs only where no piece
 * needs a page (`ahci_start`).
 */
static int ahci_piece(struct ahci_bounce *b, uint32_t n, volatile uint8_t *va, uint32_t len,
                      int write, uint64_t *phys)
{
    uint32_t i;

    if (ahci_dma64 || *phys + len <= AHCI_FOUR_GIB) {
        if (b) {
            b->to[n] = 0;
        }
        return 0;
    }
    if (!b || (!b->page[n] && !(b->page[n] = (uint8_t *)alloc_kernel_frame()))) {
        return -1;
    }
    if (write) {
        for (i = 0; i < len; i++) {
            b->page[n][i] = va[i];
        }
    }
    b->to[n] = write ? 0 : va;
    b->len[n] = len;
    *phys = virt_to_phys(b->page[n]);
    return 0;
}

/** Copy a read's pieces back from the pages they moved through. */
static void ahci_unbounce(struct ahci_disk *d)
{
    struct ahci_bounce *b = d->bounce;
    uint32_t n, i;

    for (n = 0; b && n < b->count; n++) {
        for (i = 0; b->to[n] && i < b->len[n]; i++) {
            b->to[n][i] = b->page[n][i];
        }
    }
}

/**
 * Build the command in `d`'s slot `slot`: the command-list header, a
 * Register H2D FIS, and the PRDT over the disk's DMA regions, synced for the
 * HBA.
 *
 * A `buf` below HARD_MEMORY_LIMIT, which only i686's identity window has, is
 * physically contiguous and goes in one PRDT entry; any other is a buffer
 * whose pages may lie anywhere, and gets an entry per page with the page's
 * physical address, both halves, up to the AHCI_PRDT_MAX entries of the
 * table, a piece above 4 GiB moving through the DMA pool `b` on a controller
 * without 64-bit addressing (`ahci_piece`). A read into page frames has
 * its table from `ahci_frames_table` after this.
 *
 * A queued read or write, READ or WRITE FPDMA QUEUED, carries its sector
 * count in the features and its tag, the slot, in bits 3-7 of the count,
 * as libata's `ata_build_rw_tf` builds one (drivers/ata/libata-core.c:
 * 735-761).
 *
 * Returns 0, or -1 when the disk policy does not allow the command or the
 * table cannot describe the buffer. Every command this driver sends is built
 * here, so this is the one place the policy is applied.
 */
static int ahci_build_slot(struct ahci_disk *d, uint32_t slot, struct ahci_bounce *b,
                           uint8_t command, uint64_t lba, uint32_t count, volatile uint8_t *buf,
                           uint32_t bytes, int write)
{
    volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)d->cmdlist + slot;
    volatile uint8_t *table = d->cmdtable[slot];
    volatile ahci_h2d_fis_t *fis = (volatile ahci_h2d_fis_t *)table;
    volatile ahci_prdt_t *prdt = (volatile ahci_prdt_t *)(table + AHCI_PRDT_OFFSET);
    int queued = command == ATA_READ_FPDMA || command == ATA_WRITE_FPDMA;
    uint32_t prdtl = 0;

    if (!diskcmd_allowed(command)) {
        klog(KLOG_WARN, "ahci", "refused: command 0x%X: %s", (unsigned)command,
             diskcmd_policy_banner);
        return -1;
    }

    ahci_zero(table, AHCI_CMDTABLE_SIZE);
    if (b) {
        b->count = 0;
    }

    fis->fis_type = AHCI_FIS_H2D;
    fis->pmport_c = AHCI_FIS_H2D_C;
    fis->command = command;
    fis->featurel = 0;
    fis->lba0 = (uint8_t)lba;
    fis->lba1 = (uint8_t)(lba >> 8);
    fis->lba2 = (uint8_t)(lba >> 16);
    fis->device = ATA_DEV_LBA;
    fis->lba3 = (uint8_t)(lba >> 24);
    fis->lba4 = (uint8_t)(lba >> 32);
    fis->lba5 = (uint8_t)(lba >> 40);
    fis->featureh = 0;
    fis->countl = (uint8_t)count;
    fis->counth = (uint8_t)(count >> 8);
    if (queued) {
        fis->featurel = (uint8_t)count;
        fis->featureh = (uint8_t)(count >> 8);
        fis->countl = (uint8_t)(slot << 3);
        fis->counth = 0;
    }
    if (command == ATA_SMART) {
        fis->featurel = ATA_SMART_READ_DATA;
    }
    fis->icc = 0;
    fis->control = 0;
    fis->aux = 0;

    if (bytes > 0 && (uintptr_t)buf < HARD_MEMORY_LIMIT) {
        prdt->dba = (uint32_t)virt_to_phys(buf);
        prdt->dbau = 0;
        prdt->reserved = 0;
        prdt->dbc = (bytes - 1) & AHCI_DBC_MASK;
        prdtl = AHCI_PRDTL_ONE;
    } else if (bytes > 0) {
        uint32_t off = 0, n = 0;

        while (off < bytes) {
            uintptr_t va = (uintptr_t)buf + off;
            uint64_t phys = paging_virt_to_phys(va);
            uint32_t chunk = PAGE_SIZE - (uint32_t)(va & (PAGE_SIZE - 1));

            if (chunk > bytes - off) {
                chunk = bytes - off;
            }
            if (phys == 0 || n >= AHCI_PRDT_MAX ||
                ahci_piece(b, n, (volatile uint8_t *)va, chunk, write, &phys) != 0) {
                klog(KLOG_WARN, "ahci", "refused: a buffer the command table cannot describe");
                return -1;
            }
            prdt[n].dba = (uint32_t)phys;
            prdt[n].dbau = ahci_hi(phys);
            prdt[n].reserved = 0;
            prdt[n].dbc = (chunk - 1) & AHCI_DBC_MASK;
            n++;
            off += chunk;
        }
        if (b) {
            b->count = n;
        }
        prdtl = n << 16;
    }

    hdr->dw0 = AHCI_CFL_DWORDS | (write ? AHCI_CMD_W : 0u) | prdtl;
    hdr->prdbc = 0;
    hdr->ctba = (uint32_t)virt_to_phys(table);
    hdr->ctbau = ahci_hi(virt_to_phys(table));
    return 0;
}

/** Build a command that runs alone, in slot 0, with the port's bounce
 * pages (`ahci_build_slot`). */
static int ahci_build_command(struct ahci_disk *d, uint8_t command, uint64_t lba, uint32_t count,
                              volatile uint8_t *buf, uint32_t bytes, int write)
{
    return ahci_build_slot(d, AHCI_SLOT, d->bounce, command, lba, count, buf, bytes, write);
}

/**
 * Judge the command that has left the slot from its port's interrupt status
 * `is` and its status and error registers `tfd`, laid out as PxTFD: 0 when it
 * completed and moved `bytes`, `-EIO` otherwise, for the caller to recover the
 * port from. The HBA counts the bytes it moved into `prdbc`; a completion that
 * moved fewer than requested without raising an error would otherwise pass, and
 * a short write that pc_sync then marks clean is silent data loss. A fatal PxIS
 * error can clear PxCI without setting the status's ERR, so both are tested. A
 * read's bytes in a bounce page are copied back to `buf`. Neither the
 * descriptors nor the buffer need the cache written back or evicted: x86
 * bus-master DMA snoops the caches, and Linux's DMA sync does nothing for a
 * coherent device (kernel/dma/direct.h:56-75,
 * include/linux/dma-map-ops.h:244-247).
 */
static int ahci_judge(struct ahci_disk *d, uint32_t is, uint32_t tfd, uint32_t bytes, int write)
{
    volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)d->cmdlist;

    if ((is & AHCI_PxIS_FATAL) || (tfd & (AHCI_PxTFD_ERR | AHCI_PxTFD_DF))) {
        return -EIO; /* which `ahci_failed` logs */
    }
    if (bytes > 0 && hdr->prdbc != bytes) {
        klog(KLOG_WARN, "ahci", "port %d: a command failed: it moved %d of %d bytes", d->port,
             (unsigned)hdr->prdbc, (unsigned)bytes);
        return -EIO;
    }
    if (!write && bytes > 0) {
        ahci_unbounce(d);
    }
    return 0;
}

/** Keep in `asked` that `d`'s device refused what it was asked, when `is`, a
 * port interrupt status about to be lost, has a fatal error, since the command
 * stays in its slot then and nothing else tells. After a COMINIT the device
 * that is there was asked nothing, and is asked first which it is, after a
 * reset of the link when it was asked for a log with none before. */
static void ahci_note_refusal(struct ahci_disk *d, uint32_t is)
{
    if (d->asked && (is & AHCI_PxIS_PCS)) {
        d->asked = AHCI_ASK_OUT | AHCI_ASK_REFUSED;
        if (!d->relinked) {
            d->relink = AHCI_RELINK;
        }
    } else if (d->asked && (is & AHCI_PxIS_FATAL)) {
        d->asked |= AHCI_ASK_REFUSED;
    }
}

/**
 * Clear `d`'s port interrupt status before another command is issued, and
 * its bit alone of the controller's, so another port's completion remains
 * pending.
 */
static void ahci_acknowledge(struct ahci_disk *d)
{
    uint32_t is_off = ahci_port_off(d->port, AHCI_PxIS);
    uint32_t is = ahci_read32(is_off);

    ahci_note_refusal(d, is);
    ahci_write32(is_off, is);
    ahci_write32(AHCI_IS, 1u << d->port);
}

static int ahci_drain(struct ahci_disk *d);
static int ahci_let_go(struct ahci_disk *d);
static void ahci_log_judge(struct ahci_disk *d, int said);
static void ahci_restarted(struct ahci_disk *d);
static void ahci_start_over(struct ahci_disk *d);
static void ahci_start_next(struct ahci_disk *d);
static int ahci_flush(struct ahci_disk *d);

/** The polled wait's bound in steps: `AHCI_CMD_STEPS` with interrupts on, and
 * `AHCI_CMD_STEPS_MASKED` with them off, as the budgets above say. */
static uint32_t ahci_cmd_steps(void)
{
    return kirq_enabled() ? AHCI_CMD_STEPS : AHCI_CMD_STEPS_MASKED;
}

/**
 * One step of a polled wait: with interrupts off, answer the requests other
 * processors left this one (`smp_service`), as a spinlock's waiter does
 * (lib/spinlock.c), since a processor dropping a translation everywhere
 * waits for this one's answer and no interrupt brings it; then the delay.
 * Any context, the port's lock held or not.
 */
static void ahci_poll_step(void)
{
    if (!kirq_enabled()) {
        smp_service();
    }
    k_udelay(AHCI_CMD_POLL_US);
}

/**
 * Whether `d`'s link is up after a COMRESET (SStatus DET 3) and its device has
 * posted its signature (PxTFD with BSY and DRQ clear). PxSERR.DIAG.X is
 * cleared at each look with the link up, since the signature may wait for that
 * (`AHCI_SERR_DIAG_X`), as Linux's `sata_link_resume` clears SError before
 * anything waits for the device (libata-sata.c:343-345). 1 or 0.
 */
static int ahci_port_back(const struct ahci_disk *d)
{
    uint32_t serr_off = ahci_port_off(d->port, AHCI_PxSERR);

    if ((ahci_read32(ahci_port_off(d->port, AHCI_PxSSTS)) & AHCI_DET_MASK) != AHCI_DET_PRESENT) {
        return 0;
    }
    if (ahci_read32(serr_off) & AHCI_SERR_DIAG_X) {
        ahci_write32(serr_off, AHCI_SERR_DIAG_X);
    }
    return !(ahci_read32(ahci_port_off(d->port, AHCI_PxTFD)) & (AHCI_PxTFD_BSY | AHCI_PxTFD_DRQ));
}

/** Word `i` of the `AHCI_IDENT_WORDS` that name a disk, in its IDENTIFY answer
 * `w`: the serial number's ten, then the model's twenty. */
static uint16_t ahci_ident_word(const volatile uint16_t *w, uint32_t i)
{
    return i < 10u ? w[AHCI_IDENT_SERIAL + i] : w[AHCI_IDENT_SERIAL + 7u + i];
}

/** Whether a COMINIT came to `d`'s port since PxSERR.DIAG.X was cleared. */
static int ahci_cominit(const struct ahci_disk *d)
{
    return (ahci_read32(ahci_port_off(d->port, AHCI_PxSERR)) & AHCI_SERR_DIAG_X) != 0;
}

/** Put the question `command`, whose answer is a sector, to the device of `d`'s
 * port, whose engine runs with nothing in flight: its answer goes to `logbuf`,
 * and it stays out as `asked` says. One that cannot be built counts as
 * refused. */
static void ahci_question(struct ahci_disk *d, uint8_t command, uint64_t lba, uint32_t count,
                          int asked)
{
    d->asked = asked | AHCI_ASK_REFUSED;
    if (ahci_build_command(d, command, lba, count, d->logbuf, BLOCK_SECTOR_SIZE, 0) == 0) {
        d->asked = asked;
        block_count_command();
        ahci_write32(ahci_port_off(d->port, AHCI_PxCI), 1u << AHCI_SLOT);
    }
}

/** Ask the device of `d`'s port, whose engine has just started, which disk it
 * is: send IDENTIFY. */
static void ahci_ask(struct ahci_disk *d)
{
    if (!d->questioned) {
        d->questioned = 1;
        ahci_mark(d, &d->asked_at);
    }
    ahci_question(d, ATA_IDENTIFY, 0, 0, AHCI_ASK_OUT);
}

/** Ask the disk of `d`'s port, which has just said that it is the port's, how
 * often it was powered on, where it says so (`counts`). */
static void ahci_ask_count(struct ahci_disk *d)
{
    ahci_acknowledge(d);
    if (d->counts == AHCI_COUNT_LOG) {
        ahci_question(d, ATA_READ_LOG_EXT, ATA_LOG_GENERAL, 1, AHCI_ASK_COUNT);
    } else {
        ahci_question(d, ATA_SMART, ATA_SMART_KEY, 1, AHCI_ASK_COUNT);
    }
}

/**
 * What became of the question put to `d`'s device last (`ahci_question`). A
 * fatal error leaves the command in its slot, and ends it. So does a COMINIT
 * since the question, which PxSERR.DIAG.X tells: the device that is there now
 * was not asked, though the one before may have answered. Returns 1 with the
 * answer in `logbuf`, -1 for a refusal, no good answer or a device that is to
 * be asked anew, and 0 for no answer yet.
 */
static int ahci_answer(const struct ahci_disk *d)
{
    const volatile ahci_cmd_header_t *hdr = (const volatile ahci_cmd_header_t *)d->cmdlist;

    if ((d->asked & AHCI_ASK_REFUSED) || ahci_cominit(d)) {
        return -1;
    }
    if (ahci_read32(ahci_port_off(d->port, AHCI_PxCI)) & (1u << AHCI_SLOT)) {
        return (ahci_read32(ahci_port_off(d->port, AHCI_PxIS)) & AHCI_PxIS_FATAL) ? -1 : 0;
    }
    if ((ahci_read32(ahci_port_off(d->port, AHCI_PxTFD)) & (AHCI_PxTFD_ERR | AHCI_PxTFD_DF)) ||
        hdr->prdbc != BLOCK_SECTOR_SIZE) {
        return -1;
    }
    return 1;
}

/** Whether the serial number and model that `d`'s device answered to `ahci_ask`
 * are those the port was brought up with, as Linux's `ata_dev_same_device` asks
 * after a reset (drivers/ata/libata-core.c), since another disk may be on the
 * cable by then. Any is the same while bring-up has identified none. */
static int ahci_same_disk(const struct ahci_disk *d)
{
    /* `logbuf` is aligned to four bytes. */
    const volatile uint16_t *w = (const volatile uint16_t *)(const volatile void *)d->logbuf;
    uint32_t i;

    for (i = 0; i < AHCI_IDENT_WORDS && d->sectors != 0; i++) {
        if (ahci_ident_word(w, i) != d->ident[i]) {
            return 0;
        }
    }
    return 1;
}

/** The 32-bit little-endian number at `p`. */
static uint32_t ahci_le32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/** Take from the sector `p`, which a disk gave from where `counts` says, how
 * often it was powered on, into `*count`. Returns 0, or -1 when the sector does
 * not say. */
static int ahci_count_read(int counts, const volatile uint8_t *p, uint32_t *count)
{
    uint32_t i;
    uint8_t sum = 0;

    if (counts == AHCI_COUNT_LOG) {
        *count = ahci_le32(p + 8);
        return p[2] == ATA_LOG_GENERAL >> 8 && (p[15] & ATA_STATISTIC_VALID) == ATA_STATISTIC_VALID
                   ? 0
                   : -1;
    }
    for (i = 0; i < BLOCK_SECTOR_SIZE; i++) {
        sum = (uint8_t)(sum + p[i]);
    }
    for (i = 0; i < ATA_SMART_ATTRIBUTES && sum == 0; i++) {
        const volatile uint8_t *a = p + 2 + i * 12u;

        if (a[0] == ATA_SMART_POWER_ON) {
            *count = ahci_le32(a + 5);
            return 0;
        }
    }
    return -1;
}

/** The disk of `d`'s port was powered on again since the driver last asked: say
 * so, and when it had answered writes that no flush had followed, count that
 * for whoever wrote them (`restarts` in block.h), since they are gone from its
 * cache and the next flush would answer for them. Under the port's lock or a
 * polled claim. */
static void ahci_powered(struct ahci_disk *d)
{
    klog(KLOG_WARN, "ahci", "port %d: the disk lost its power and started again", d->port);
    if (d->dev.unflushed) {
        d->dev.unflushed = 0;
        d->dev.restarts++;
        klog(KLOG_ERR, "ahci", "port %d: the writes in the disk's cache are lost", d->port);
    }
}

/**
 * Judge the answer of `d`'s disk to `ahci_ask_count`, `said` as `ahci_answer`
 * returns it: a count other than the last one tells of a loss of power. A disk
 * that says which it is and refuses its count `AHCI_COUNT_TRIES` times is taken
 * for one that lost its power too, since it gave the count at bring-up. Returns
 * 1 when that is settled, and 0 when the disk is to be asked again.
 */
static int ahci_count_judge(struct ahci_disk *d, int said)
{
    uint32_t count = d->powered;

    if (said > 0 && ahci_count_read(d->counts, d->logbuf, &count) != 0) {
        said = -1;
    }
    if (said < 0 && ++d->uncounted < AHCI_COUNT_TRIES) {
        return 0;
    }
    d->uncounted = 0;
    if (said < 0 || count != d->powered) {
        d->powered = count;
        ahci_powered(d);
    }
    return 1;
}

/** Give up `d`'s port until the next boot (`dead`), `why` saying to the log for
 * what: its interrupts are off, its engine is told to stop, and no command goes
 * to it. */
static void ahci_port_end(struct ahci_disk *d, const char *why)
{
    uint32_t cmd_off = ahci_port_off(d->port, AHCI_PxCMD);

    ahci_write32(ahci_port_off(d->port, AHCI_PxIE), 0);
    ahci_write32(cmd_off, ahci_read32(cmd_off) & ~AHCI_PxCMD_ST);
    d->down = d->halting = d->relink = d->relinked = 0;
    d->asked = 0;
    d->dead = 1;
    klog(KLOG_ERR, "ahci", "port %d: not used until the next start: %s", d->port, why);
}

/**
 * Give up `d`'s port with its command engine running (`stuck`). The controller
 * may still read and write the memory of every command that was out, so the
 * requests in flight end with `-EIO` for their callers and stay, with their
 * buffers, the controller's (`block_request_lost`). Under the port's lock or a
 * polled claim, which has no request in flight.
 */
static void ahci_port_lost(struct ahci_disk *d)
{
    struct block_request *r = d->active;
    uint32_t t;

    d->stuck = 1;
    ahci_port_end(d, "its command engine did not stop");
    d->active = 0;
    if (r) {
        block_request_lost(r, d->active_generation);
    }
    for (t = 0; t < AHCI_TAGS; t++) {
        if (d->sactive & (1u << t)) {
            r = d->tag_req[t];
            d->tag_req[t] = 0;
            block_request_lost(r, d->tag_generation[t]);
        }
    }
    d->sactive = 0;
}

/**
 * Take the link of `d`'s port down and up again at run time, at the speed `spd`
 * allows: COMRESET for 2 ms, which has the device drop every command. The port
 * is `down` from here on, and the device has not been asked which disk it is. A
 * queued command's failure whose log is now not read is counted first, since it
 * may lower the speed.
 */
static void ahci_link_comreset(struct ahci_disk *d)
{
    uint32_t sctl_off = ahci_port_off(d->port, AHCI_PxSCTL);
    uint32_t sctl = ahci_read32(sctl_off) & ~AHCI_SCTL_DET_MASK;
    uint32_t spin;

    (void)ahci_count_failure(d, d->unread);
    d->down = d->relinked = 1;
    d->asked = d->questioned = 0;
    d->pace = 0;
    sctl = ahci_sctl_limit(sctl_off, sctl, d->spd);
    ahci_write32(sctl_off, sctl | AHCI_SCTL_DET_INIT);
    /* COMRESET is held for at least a millisecond. */
    for (spin = 0; spin < 200u; spin++) {
        ahci_poll_step();
    }
    ahci_write32(sctl_off, sctl | AHCI_SCTL_DET_NONE);
    ahci_mark(d, &d->reset_at);
}

/**
 * Look whether the command engine of `d`'s port, told to stop, has. One that
 * still runs after a second has the link reset under it, which AHCI 1.3.1,
 * 10.4.2, allows for a hung port, and a second more to stop. Linux's
 * `ahci_do_hardreset` resets the link whatever its stop answered, and starts
 * the engine after it without a look (drivers/ata/libahci.c:1609, in 6.12.115);
 * here an engine that runs on gives the port up (`ahci_port_lost`), since it
 * may still use the memory of the commands that were out. Once it has stopped,
 * the link is reset when `relink` says so or a COMINIT came meanwhile, and only
 * then are the requests in flight let go: QEMU runs each queued command apart
 * and goes on with the others when one fails; stopping the engine does not end
 * them, and only this reset does, waiting for each (`ahci_reset_port`,
 * hw/ide/ahci.c). A port that needs no reset has its engine started, and is up,
 * or its device is asked for the log of the queued command that failed. When
 * `AHCI_RESETS` counted resets have ended no command, the port is given up with
 * the next; one that lowers the port's setting is not counted. Returns 0 while
 * the engine is waited for, and else 1.
 */
static int ahci_halt_look(struct ahci_disk *d)
{
    int counted, lowered;

    if (ahci_read32(ahci_port_off(d->port, AHCI_PxCMD)) & AHCI_PxCMD_CR) {
        if (ahci_age(d, &d->halted_at) < AHCI_ENGINE_TICKS) {
            return 0;
        }
        if (d->halting == AHCI_HALT_LINK) {
            ahci_port_lost(d);
            return 1;
        }
        if (d->relinked) {
            d->relink = AHCI_RELINK_COUNTED; /* a question it refused hung it */
        }
        ahci_link_comreset(d);
        d->halting = AHCI_HALT_LINK;
        ahci_mark(d, &d->halted_at);
        return 1;
    }
    if (d->halting == AHCI_HALT_LINK) {
        klog(KLOG_WARN, "ahci", "port %d: the command engine stopped only with a reset of the link",
             d->port);
    } else if (d->relink || (!d->relinked && ahci_cominit(d))) {
        ahci_link_comreset(d);
    }
    counted = d->relink == AHCI_RELINK_COUNTED;
    d->halting = d->relink = 0;
    if (d->relinked || d->held != AHCI_HELD_LOG) {
        int n = ahci_let_go(d);

        if (d->relinked && n > 0) {
            klog(KLOG_WARN, "ahci", "port %d: the link was reset; %d commands to run again",
                 d->port, n);
        }
    }
    lowered = d->lowered;
    d->lowered = 0;
    if (counted && !lowered && ++d->resets > AHCI_RESETS) {
        ahci_port_end(d, "the resets did not help");
    } else if (!d->relinked) {
        ahci_engine_start(d);
        if (d->sactive) {
            ahci_mark(d, &d->asked_at);
            ahci_question(d, ATA_READ_LOG_EXT, ATA_LOG_NCQ, 1, AHCI_ASK_LOG);
        } else {
            d->down = 0;
        }
    }
    return 1;
}

/** The device of `d`'s port refused a question or is to be asked anew: stop the
 * engine, and ask again `pace` ticks from now. */
static void ahci_refused(struct ahci_disk *d, uint32_t pace)
{
    ahci_recover(d, 0, d->held);
    d->pace = pace;
    ahci_mark(d, &d->refused_at);
}

/**
 * Look whether the device of `d`'s port, whose link was reset, has had its time
 * since then: `ahci_away_ticks` to come back, or once it is back
 * `ahci_name_ticks` from the first question on to say which disk it is. The
 * link is then reset again, or the port given up after the last of
 * `AHCI_AWAY_TRIES` resets or of `AHCI_NAME_TRIES` without an answer. Every
 * look at such a port ends here, those of a polled caller too, so that a device
 * is reset again with no timer and no request's period to do it. The link is
 * given a lower speed first where Linux's error handler does so
 * (`ata_eh_reset`, `ata_eh_handle_dev_fail`): when it did not come up, when the
 * device was there and answered no question after two resets, and before the
 * last. Returns 0 while the device has time left, and else 1.
 */
static int ahci_away_long(struct ahci_disk *d)
{
    if (d->questioned ? ahci_age(d, &d->asked_at) < ahci_name_ticks[d->unnamed]
                      : ahci_age(d, &d->reset_at) < ahci_away_ticks[d->away]) {
        return 0;
    }
    d->unnamed += d->questioned != 0;
    if (d->unnamed == AHCI_NAME_TRIES || d->away + 1u == AHCI_AWAY_TRIES) {
        ahci_port_end(d, "the device did not come back");
        return 1;
    }
    klog(KLOG_WARN, "ahci", "port %d: the device is not back: the link is reset again", d->port);
    if (ahci_link_speed(d->port) == 0 || (d->questioned && d->away > 0) ||
        d->away + 2u == AHCI_AWAY_TRIES) {
        (void)ahci_slower(d);
    }
    d->away++;
    ahci_recover(d, AHCI_RELINK, d->held);
    return 1;
}

/** Look whether the device of `d`'s port, whose link was reset, is there
 * (`ahci_port_back`), and ask it which disk it is. Returns 0 while it is waited
 * for, and else 1. */
static int ahci_away_look(struct ahci_disk *d)
{
    if ((d->pace && ahci_age(d, &d->refused_at) < d->pace) || !ahci_port_back(d)) {
        return ahci_away_long(d);
    }
    d->pace = 0;
    ahci_engine_start(d);
    ahci_ask(d);
    return 1;
}

/**
 * Look what the device of `d`'s port answered to the question that is out.
 * After a reset it must be the disk the port was brought up with
 * (`ahci_same_disk`): a port with another on it is `dead`, so that nothing
 * meant for the first is written to the second. That disk is asked how often it
 * was powered on, where it says so, and the writes it lost with its power are
 * counted (`ahci_count_judge`). Returns 0 while the answer is waited for, and
 * else 1.
 */
static int ahci_asked_look(struct ahci_disk *d)
{
    int said = ahci_answer(d);

    if (d->asked & AHCI_ASK_LOG) {
        if (said == 0 && ahci_age(d, &d->asked_at) < AHCI_ASK_TICKS) {
            return 0;
        }
        ahci_log_judge(d, said);
        return 1;
    }
    if (said == 0) {
        return ahci_away_long(d);
    }
    if (d->asked & AHCI_ASK_COUNT) {
        if (ahci_cominit(d) || !ahci_count_judge(d, said)) {
            ahci_refused(d, 1);
            return 1;
        }
    } else if (said < 0) {
        ahci_refused(d, ahci_cominit(d) ? 1 : AHCI_LOOK_TICKS);
        return 1;
    } else if (!ahci_same_disk(d)) {
        ahci_port_end(d, "another disk is on it");
        return 1;
    } else if (d->counts) {
        ahci_ask_count(d);
        return 1;
    }
    d->relinked = 0;
    d->away = d->unnamed = 0;
    d->speed = ahci_link_speed(d->port);
    klog(KLOG_INFO, "ahci", "port %d: the device is back after %d ms", d->port,
         (int)(ahci_age(d, &d->reset_at) * (1000u / TICK_HZ)));
    if (said < 0) {
        ahci_recover(d, 0, d->held); /* the refusal has stopped the engine */
        return 1;
    }
    ahci_acknowledge(d);
    d->asked = 0;
    d->down = 0;
    return 1;
}

/**
 * Whether `d`'s port takes commands, looked for now when it recovers (`down`):
 * the recovery goes on as far as it does without a wait, and the rest is left
 * to a later look. Returns 0 while the port is `down`, and else 1, which a
 * `dead` port is given too. Under the port's lock or a polled claim, also with
 * interrupts off.
 */
static int ahci_port_up(struct ahci_disk *d)
{
    while (d->down) {
        int on = d->halting ? ahci_halt_look(d) : d->asked ? ahci_asked_look(d) : ahci_away_look(d);

        if (!on) {
            return 0;
        }
    }
    return 1;
}

/** Wait for `d`'s port to take commands, a look at each step (`ahci_port_up`):
 * to the end of its recovery, which comes by itself (`ahci_away_long`), as a
 * command of Linux's waits for the error handler, or with interrupts off for
 * `*steps` at most, of which at least one is left. Returns 0, or `-EIO` with
 * the port still `down`, or `dead`. A polled claim. */
static int ahci_port_wait(struct ahci_disk *d, uint32_t *steps)
{
    int bound = !kirq_enabled();

    while (!ahci_port_up(d)) {
        if (bound && *steps <= 1u) {
            return -EIO;
        }
        *steps -= (uint32_t)bound;
        d->waited++;
        ahci_poll_step();
    }
    return d->dead ? -EIO : 0;
}

/**
 * Whether a wait for another caller's claim may sleep: interrupts on, inside
 * a system call, and the scheduler running, as the ATA driver's waits ask
 * (`ata_can_sleep`). Such a caller sleeps for the port in the queued path
 * too, so it holds nothing that a sleep may not let go.
 */
static int ahci_can_sleep(void)
{
    return kirq_enabled() && proc_in_syscall() && sched_is_enabled();
}

/** A sleep for the port: the port, and the tick at which the caller's bound
 * ends. */
struct ahci_claim_wait {
    struct ahci_disk *d;
    uint64_t due;
};

/** The condition a caller sleeping for the port waits on: no claim, or the
 * end of its bound. */
static int ahci_unclaimed(void *arg)
{
    const struct ahci_claim_wait *w = (const struct ahci_claim_wait *)arg;

    return !w->d->polling || rtc_ticks_now() >= w->due;
}

/**
 * Sleep once for another caller's claim on `d`, within the bound the
 * caller's command shares with its waits, as libata's internal command
 * waits with `wait_for_completion_timeout` (drivers/ata/libata-core.c:1616).
 * The first sleep turns `*steps` into a deadline in ticks, `*due`, which
 * every later sleep of the same command keeps: a claim another caller takes
 * before this one runs sends it to sleep again with only what is left. After
 * each sleep `*steps` is cut to what is left, so the command that follows
 * runs within the same bound. The process's timer is armed for the deadline
 * and restored after. Returns 0, or -1 when the bound has run out.
 * Process context, with the port's lock let go. May sleep.
 */
static int ahci_claim_sleep(struct ahci_disk *d, uint64_t *due, uint32_t *steps)
{
    struct ahci_claim_wait w;
    uint64_t now = rtc_ticks_now();
    uint64_t saved;
    uint32_t ticks = (*steps * AHCI_CMD_POLL_US + AHCI_TICK_US - 1u) / AHCI_TICK_US;

    if (*due == 0) {
        /* A tick more, so that a sleep begun late in a tick is never short. */
        *due = now + ticks + 1u;
    }
    if (now >= *due) {
        return -1;
    }
    w.d = d;
    w.due = *due;
    saved = current_proc->wakeup_tick;
    current_proc->wakeup_tick = *due;
    (void)wq_wait_event_nointr(&d->claim_wq, ahci_unclaimed, &w);
    current_proc->wakeup_tick = saved;
    current_proc->disk_waits++;

    now = rtc_ticks_now();
    if (now >= *due) {
        return -1;
    }
    if (*due - now < ticks) {
        *steps = (uint32_t)(*due - now) * (AHCI_TICK_US / AHCI_CMD_POLL_US);
    }
    return 0;
}

/**
 * Claim `d`'s slot for polled command `command`, as libata's internal
 * command takes the port from its queue under `ap->lock` and runs with the
 * lock let go (drivers/ata/libata-core.c:1546-1597, 1663). Under the port's
 * lock, a claim another polled caller holds is waited out with the lock let
 * go, the active queued command is finished by polling and its request
 * completed (`ahci_drain`), and `polling` is set. The lock is then let go:
 * the claim keeps the interrupt off the port and the queue stopped until
 * `ahci_release`, so the command runs with interrupts as the caller had
 * them.
 *
 * The wait takes from `*steps`, the caller's bound for the whole command,
 * as libata bounds an internal command by one timeout (libata-core.c:1616).
 * A caller that can sleep (`ahci_can_sleep`) sleeps for another caller's
 * claim on the port's queue, which the claim's release wakes, until a
 * deadline that its retries share (`ahci_claim_sleep`), as libata gives
 * back the port's lock and the error handler's mutex before its internal
 * command waits (libata-core.c:1596, 1607-1616). Any other caller spins, a
 * step at a time (`ahci_poll_step`): a caller with interrupts off, whose
 * bound is five seconds, cannot spin for the thirty seconds and more of a
 * holder's with them on. A command in flight that the drain may not take back
 * is waited for within the same bound, five seconds at a time, and a recovery
 * that has yet to let its requests go a step at a time. The bound begins again
 * while the holder waits for the port to recover, which ends by itself
 * (`ahci_away_long`), but for a caller with interrupts off. Returns 0 with
 * the port claimed and `*steps` what is left, or `-EIO`, logged, with nothing
 * claimed and the port untouched, since its state is the holder's or that
 * command's.
 */
static int ahci_claim(struct ahci_disk *d, uint8_t command, uint32_t *steps)
{
    uint32_t flags = spin_lock_irqsave(&d->lock);
    uint64_t due = 0;

    for (;;) {
        int expired, held = d->polling, busy = held ? 0 : ahci_drain(d);

        if (!held && !busy) {
            break;
        }
        spin_unlock_irqrestore(&d->lock, flags);
        if (busy == AHCI_BUSY_OUT) {
            expired = *steps <= AHCI_CMD_STEPS_MASKED;
            *steps -= expired ? 0 : AHCI_CMD_STEPS_MASKED;
        } else if (held && ahci_can_sleep()) {
            expired = ahci_claim_sleep(d, &due, steps) != 0;
        } else {
            expired = --*steps == 0;
            if (!expired) {
                ahci_poll_step();
            }
        }
        if (expired && held && d->down && kirq_enabled()) {
            *steps = AHCI_CMD_STEPS; /* the holder's recovery ends by itself */
            due = 0;
            expired = 0;
        }
        if (expired) {
            klog(KLOG_WARN, "ahci", "port %d: command 0x%X failed: %s", d->port, (unsigned)command,
                 held ? "another polled command held the port"
                      : "a command in flight had no answer");
            return -EIO;
        }
        flags = spin_lock_irqsave(&d->lock);
    }
    d->polling = 1;
    d->polled_tries = 0;
    spin_unlock_irqrestore(&d->lock, flags);
    return 0;
}

/** End `d`'s polled claim and start its queue again, under the port's lock,
 * and wake the callers that sleep for the port; a command that could not be
 * built ends here too, or the queue would wait for a command that never
 * comes to advance it. */
static void ahci_release(struct ahci_disk *d)
{
    uint32_t flags = spin_lock_irqsave(&d->lock);

    d->polling = 0;
    ahci_start_next(d);
    spin_unlock_irqrestore(&d->lock, flags);
    sched_mb(); /* the release before the read of the queue (`wq_wait`) */
    if (wq_active(&d->claim_wq)) {
        wq_wake_all(&d->claim_wq);
    }
}

/**
 * End a polled command that failed, `why` saying how, or NULL when that was
 * logged: begin the port's recovery and log the failure, since the caller sees
 * only `-EIO`. The claim's release starts the queue behind it again, or every
 * request in it would wait out its deadline and the disk be declared stalled
 * with nothing wrong. `had` is what the command was given of its caller's bound
 * and `steps` what is left of it, both in steps: a command that ran out of
 * fewer than AHCI_CMD_STEPS_MASKED, since its caller had waited for the port,
 * says nothing against the disk. Returns `-EAGAIN` for a command to send again,
 * whose caller has some of its bound left, and else `-EIO`.
 */
static int ahci_polled_failed(struct ahci_disk *d, uint8_t command, const char *why, uint32_t had,
                              uint32_t steps)
{
    uint32_t is = ahci_read32(ahci_port_off(d->port, AHCI_PxIS));
    int told = steps != 0 || had >= AHCI_CMD_STEPS_MASKED;
    int again = ahci_failed(d, is, 0, told ? command : 0, AHCI_HELD_FAIL);

    if (why) {
        klog(KLOG_WARN, "ahci", "port %d: command 0x%X failed: %s", d->port, (unsigned)command,
             why);
    }
    ahci_acknowledge(d);
    (void)ahci_port_up(d);
    return again && steps != 0 && ++d->polled_tries <= AHCI_TRIES ? -EAGAIN : -EIO;
}

/**
 * Issue one polled command on `d`'s port, which the caller has claimed
 * (`ahci_claim`) and found ready (`ahci_port_wait`), and spin to completion
 * within `steps`, what is left of the caller's bound: the wait for the task
 * file to go idle and the wait for the slot take from it in turn.
 *
 * Builds the command through ahci_build_command, waits for the task file to go
 * idle, sets the slot's `PxCI` bit, and busy-polls it clear, watching the fatal
 * `PxIS` bits for failure every `AHCI_FATAL_EVERY` steps, then judges the task
 * file's ERR and DF and the byte count the HBA reports (`ahci_judge`), so a
 * short transfer fails instead of passing. The HBA performs the DMA; the
 * processor only spins on memory-mapped status, in bounded steps. It never
 * sleeps, and allocates only a page of the DMA pool for an entry that needs one
 * (`ahci_piece`), so it may be called with interrupts off, which the page-cache
 * window's fault needs.
 *
 * A COMINIT that came before the command or beside it says that the device may
 * have started again and be another one: the link is reset, and the device is
 * asked before the next command (`ahci_restarted`).
 *
 * Returns 0 on success, `-EAGAIN` after such a COMINIT, whatever the command's
 * own end, and after an error that is worth another try (`ahci_polled_failed`),
 * `-EIO` on any other and an expiry, `*steps` left at what is not used, and -1
 * when the command could not be built: a command the disk policy does not
 * allow, or a buffer the table cannot describe.
 */
static int ahci_command_claimed(struct ahci_disk *d, uint8_t command, uint64_t lba, uint32_t count,
                                volatile uint8_t *buf, uint32_t bytes, int write, uint32_t *steps)
{
    uint32_t ci_off = ahci_port_off(d->port, AHCI_PxCI);
    uint32_t tfd_off = ahci_port_off(d->port, AHCI_PxTFD);
    uint32_t is_off = ahci_port_off(d->port, AHCI_PxIS);
    uint32_t polls = 0, had = *steps;

    if (ahci_build_command(d, command, lba, count, buf, bytes, write) != 0) {
        return -1;
    }

    /* The task file must be idle before a command issues (AHCI 5.5.1). */
    while (ahci_read32(tfd_off) & (AHCI_PxTFD_BSY | AHCI_PxTFD_DRQ)) {
        block_count_poll();
        if (ahci_cominit(d)) {
            break;
        }
        if (--*steps == 0) {
            return ahci_polled_failed(d, command, "the device stayed busy", had, 0);
        }
        ahci_poll_step();
    }

    if (ahci_cominit(d)) {
        ahci_restarted(d);
        return -EAGAIN;
    }
    ahci_write32(is_off, 0xFFFFFFFFu); /* clear stale status (write 1) */
    block_count_command();
    if (command == ATA_FLUSH_EXT) {
        block_count_flush();
    }
    ahci_write32(ci_off, 1u << AHCI_SLOT);

    while (ahci_read32(ci_off) & (1u << AHCI_SLOT)) {
        block_count_poll();
        if (++polls % AHCI_FATAL_EVERY == 0) {
            uint32_t is = ahci_read32(is_off);

            block_count_poll();
            if (is & AHCI_PxIS_PCS) {
                break;
            }
            if (is & AHCI_PxIS_FATAL) {
                return ahci_polled_failed(d, command, "the controller reported an error", had,
                                          *steps);
            }
        }
        if (--*steps == 0) {
            return ahci_polled_failed(d, command,
                                      kirq_enabled()
                                          ? "no answer in thirty seconds"
                                          : "no answer in five seconds with interrupts off",
                                      had, 0);
        }
        ahci_poll_step();
    }
    if (ahci_cominit(d)) {
        ahci_restarted(d);
        return -EAGAIN;
    }
    d->resets = 0;
    if (ahci_judge(d, ahci_read32(is_off), ahci_read32(tfd_off), bytes, write) != 0) {
        return ahci_polled_failed(d, command, NULL, had, *steps);
    }
    if (ahci_moves(command)) {
        d->proved = 1;
    }
    ahci_acknowledge(d);
    return 0;
}

/**
 * Run a polled command that moves the `bytes` at `buf`, at most what
 * `polled_pages` hold, as `ahci_command_claimed` does, through the port's own
 * pages, and again while a COMINIT came beside it, whose resets bound that
 * (`ahci_halt_look`), or an error that may pass, for `AHCI_TRIES` tries: a
 * write's bytes are copied into them before the command and a read's out of
 * them once it ended well. The controller is so never given the caller's
 * buffer, which the caller has back when the command failed, whatever a
 * controller whose engine does not stop does then. The copy of a page costs a
 * small part of the time its command takes.
 */
static int ahci_transfer_claimed(struct ahci_disk *d, uint8_t command, uint64_t lba, uint32_t count,
                                 volatile uint8_t *buf, uint32_t bytes, int write, uint32_t *steps)
{
    int rc;

    if (bytes > d->polled_pages * PAGE_SIZE) {
        return -EIO;
    }
    do {
        if (ahci_port_wait(d, steps) != 0) {
            return -EIO;
        }
        if (write) {
            k_memcpy(d->polled, (const void *)(uintptr_t)buf, bytes);
        }
        rc = ahci_command_claimed(d, command, lba, count, d->polled, bytes, write, steps);
    } while (rc == -EAGAIN);
    if (rc == 0 && !write) {
        k_memcpy((void *)(uintptr_t)buf, d->polled, bytes);
    }
    return rc;
}

/**
 * Issue one polled command on `d`'s port and spin to completion, from any
 * context: claim the port, run the command (`ahci_transfer_claimed`), and
 * release it. On a port with a queued command active, the claim finishes
 * that command first by polling and completes its request, and the release
 * starts the queue again after this command, or after one that could not
 * be built. The bound is the caller's, thirty seconds with interrupts on
 * and five with them off, and covers the wait for another polled caller's
 * claim as well as the command. Returns as `ahci_transfer_claimed` does, and
 * `-EIO` when the other claim outlasts the bound.
 */
static int ahci_run_command(struct ahci_disk *d, uint8_t command, uint64_t lba, uint32_t count,
                            volatile uint8_t *buf, uint32_t bytes, int write)
{
    uint32_t steps = ahci_cmd_steps();
    int rc;

    if (ahci_claim(d, command, &steps) != 0) {
        return -EIO;
    }
    rc = ahci_transfer_claimed(d, command, lba, count, buf, bytes, write, &steps);
    ahci_release(d);
    return rc;
}

/**
 * Describe `bytes` in the page frames `frames` in the table of the command
 * `ahci_build_slot` built in `d`'s slot `slot` without a buffer: an entry per
 * frame with its address, as Linux's `ahci_fill_sg` writes an entry per
 * segment of the request's pages (drivers/ata/libahci.c).
 * `ahci_start` offers such reads only where every frame is in the
 * controller's reach (`BLOCK_FRAMES`). Returns 0, or -1 for more pages
 * than the table holds.
 */
static int ahci_frames_table(struct ahci_disk *d, uint32_t slot, const uintptr_t *frames,
                             uint32_t bytes)
{
    volatile ahci_cmd_header_t *hdr = (volatile ahci_cmd_header_t *)d->cmdlist + slot;
    volatile ahci_prdt_t *prdt = (volatile ahci_prdt_t *)(d->cmdtable[slot] + AHCI_PRDT_OFFSET);
    uint32_t n;

    if (bytes == 0 || bytes > AHCI_PRDT_MAX * PAGE_SIZE) {
        klog(KLOG_WARN, "ahci", "refused: a buffer the command table cannot describe");
        return -1;
    }
    for (n = 0; n * PAGE_SIZE < bytes; n++) {
        uint32_t chunk = bytes - n * PAGE_SIZE < PAGE_SIZE ? bytes - n * PAGE_SIZE : PAGE_SIZE;

        prdt[n].dba = (uint32_t)frames[n];
        prdt[n].dbau = ahci_hi((uint64_t)frames[n]);
        prdt[n].reserved = 0;
        prdt[n].dbc = (chunk - 1) & AHCI_DBC_MASK;
    }
    hdr->dw0 |= n << 16;
    return 0;
}

/*
 * The interrupt-driven path.
 *
 * A request's buffer is described as the polled path describes any buffer:
 * one PRDT entry for a buffer in i686's identity window, an entry per page
 * otherwise. Requests wait in the port's queue and start in its order. On a
 * disk with native command queuing a read, and a write that owes no flush,
 * starts as a queued command in a free slot while others run, up to the
 * port's `depth`; a flush, a write that ends with one, and every request of
 * a disk without queuing runs alone in slot 0, once the queued commands have
 * ended, as libata defers a command that is not queued until the link is
 * idle (`ata_std_qc_defer`, drivers/ata/libata-core.c:4704-4717). The
 * port's interrupt completes the requests that ended and starts the next,
 * so the processor runs another process during a transfer and two disks
 * progress independently. A write that runs alone is the transfer and then
 * a flush, unless its request has `BLOCK_REQ_NOFLUSH`, so a completed write
 * is on the medium as the polled path's is. Everything here runs under the
 * port's lock: `submit` takes it as libata's `ata_scsi_queuecmd` takes
 * `ap->lock` (drivers/ata/libata-scsi.c:4627-4648), and the interrupt as
 * `ahci_single_level_irq_intr` takes the host's (drivers/ata/
 * libahci.c:2023-2056).
 */

/** Issue the command of `d->active` built in slot 0 without waiting, by its
 * bit in PxCI alone, as Linux's `ahci_qc_issue`
 * (drivers/ata/libahci.c:2061-2084):
 * the interrupt or the polled path that ended the last command has cleared
 * the port's status already. The request's periods begin with it, those of a
 * write once more with its flush, so that a command the device does not answer
 * is sent again before the pool gives its request up. The port's lock is
 * held. */
static void ahci_issue(struct ahci_disk *d)
{
    block_request_sent(d->active);
    block_count_command();
    d->sent[AHCI_SLOT] = rtc_ticks_now();
    d->sent_periods[AHCI_SLOT] = d->active->periods;
    ahci_write32(ahci_port_off(d->port, AHCI_PxCI), 1u << AHCI_SLOT);
}

/**
 * Start the request `r` on `d`: a read, the transfer half of a write, or a
 * flush alone. Returns 0, or -1 when the command could not be built. The
 * port's lock is held and the port is idle.
 */
static int ahci_start_request(struct ahci_disk *d, struct block_request *r)
{
    uint32_t bytes = r->count * BLOCK_SECTOR_SIZE;

    if (r->flags & BLOCK_REQ_FLUSH) {
        if (ahci_build_command(d, ATA_FLUSH_EXT, 0, 0, 0, 0, 0) != 0) {
            return -1;
        }
        d->flushing = 1;
        block_count_flush();
    } else {
        if (ahci_build_command(d, r->write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT, r->lba, r->count,
                               (volatile uint8_t *)r->page, r->frames ? 0 : bytes, r->write) != 0 ||
            (r->frames && ahci_frames_table(d, AHCI_SLOT, r->frames, bytes) != 0)) {
            return -1;
        }
        d->flushing = 0;
    }
    d->active = r;
    d->active_generation = r->generation;
    ahci_issue(d);
    return 0;
}

/**
 * Whether request `r` may start on `d` as a queued command: the port queues,
 * no failed queued command's requests are left to run alone, and `r` is a
 * read or a write that owes no flush. A flush, and a write that ends with
 * one, run alone, so that the flush covers every write answered before it.
 */
static int ahci_may_queue(const struct ahci_disk *d, const struct block_request *r)
{
    return d->depth > 0 && d->alone == 0 && !(r->flags & BLOCK_REQ_FLUSH) &&
           (!r->write || (r->flags & BLOCK_REQ_NOFLUSH));
}

/**
 * Whether `r` shares a sector with a queued command in flight on `d`, one
 * of the two being a write. Such a request waits for that command to end:
 * a device may end its queued commands in any order, and two transfers of
 * the same sectors must reach the medium in the order they were submitted,
 * as they did with one command at a time. Under the port's lock.
 */
static int ahci_overlaps(const struct ahci_disk *d, const struct block_request *r)
{
    uint32_t t;

    for (t = 0; t < AHCI_TAGS; t++) {
        const struct block_request *q = d->tag_req[t];

        if ((d->sactive & (1u << t)) && (r->write || q->write) && r->lba < q->lba + q->count &&
            q->lba < r->lba + r->count) {
            return 1;
        }
    }
    return 0;
}

/** The lowest of `d`'s tags below its depth that no queued command holds,
 * or -1 when every one does. Under the port's lock. */
static int ahci_free_tag(const struct ahci_disk *d)
{
    int t;

    for (t = 0; t < d->depth; t++) {
        if (!(d->sactive & (1u << t))) {
            return t;
        }
    }
    return -1;
}

/**
 * Start request `r` on `d` as a queued command with tag `tag`: READ or WRITE
 * FPDMA QUEUED in the tag's slot, its bit set in PxSACT and then in PxCI, as
 * Linux's `ahci_qc_issue` sets them (drivers/ata/libahci.c:2061-2084).
 * Returns 0, or -1 when the command could not be built. The port's lock is
 * held and no command runs alone.
 */
static int ahci_start_queued(struct ahci_disk *d, struct block_request *r, uint32_t tag)
{
    uint32_t bytes = r->count * BLOCK_SECTOR_SIZE;
    uint32_t bit = 1u << tag;

    if (ahci_build_slot(d, tag, 0, r->write ? ATA_WRITE_FPDMA : ATA_READ_FPDMA, r->lba, r->count,
                        (volatile uint8_t *)r->page, r->frames ? 0 : bytes, r->write) != 0 ||
        (r->frames && ahci_frames_table(d, tag, r->frames, bytes) != 0)) {
        return -1;
    }
    block_request_sent(r);
    d->tag_req[tag] = r;
    d->tag_generation[tag] = r->generation;
    d->sent[tag] = rtc_ticks_now();
    d->sent_periods[tag] = r->periods;
    d->sactive |= bit;
    block_count_command();
    block_count_queued(d->sactive);
    ahci_write32(ahci_port_off(d->port, AHCI_PxSACT), bit);
    ahci_write32(ahci_port_off(d->port, AHCI_PxCI), bit);
    return 0;
}

/**
 * Complete each queued command of `d` whose tag has left PxSACT, `sact`,
 * as Linux's `ahci_qc_complete` completes the tags no longer in PxSACT
 * (drivers/ata/libahci.c:1879-1903) and takes each as ended well: a
 * command the device failed keeps its bit and raises a fatal error, which
 * `ahci_queued_failed` answers. A queued write owes a flush, so it marks
 * the disk `unflushed`. A queued command's byte count is not judged, since
 * QEMU's model leaves PRDBC unwritten for one and libata reads it for no
 * ATA command. Under the port's lock, inside which each request is
 * completed.
 */
static void ahci_finish_queued(struct ahci_disk *d, uint32_t sact)
{
    uint32_t done = d->sactive & ~sact, t;

    for (t = 0; done; t++) {
        struct block_request *r = d->tag_req[t];

        if (!(done & (1u << t))) {
            continue;
        }
        done &= ~(1u << t);
        d->sactive &= ~(1u << t);
        d->resets = 0;
        d->proved = 1;
        d->tag_req[t] = 0;
        if (r->write) {
            d->dev.unflushed = 1;
        }
        latency_span(LAT_DISK, r->taken_us, timer_now_us());
        block_request_complete(r, d->tag_generation[t], 0);
    }
}

/** Put `r`, whose command the device no longer holds, back at the head of `d`'s
 * queue, to run again alone. Its periods begin again, since it may wait for the
 * device to come back from a reset first, and none passes while one ahead of it
 * is out. Under the port's lock. */
static void ahci_put_back(struct ahci_disk *d, struct block_request *r)
{
    block_request_returned(r);
    r->queued = d->queue_head;
    d->queue_head = r;
    if (!d->queue_tail) {
        d->queue_tail = r;
    }
    d->alone++;
}

/** Put the requests of the queued commands of `d` in the mask `tags`, all that
 * are left in flight, back on the queue (`ahci_put_back`), the lowest tag at
 * its head. Returns how many. Under the port's lock. */
static int ahci_put_back_tags(struct ahci_disk *d, uint32_t tags)
{
    uint32_t t;
    int n = 0;

    for (t = AHCI_TAGS; t-- > 0;) {
        if (tags & (1u << t)) {
            ahci_put_back(d, d->tag_req[t]);
            d->tag_req[t] = 0;
            n++;
        }
    }
    d->sactive = 0;
    return n;
}

/**
 * Take the request `r`, of generation `generation`, back from `d`'s device,
 * which holds its command no more: it runs again at the head of the queue, or
 * ends with `EIO` when it was sent AHCI_SENDS times and the port's setting is
 * what it was. Returns 1 when it runs again. Under the port's lock.
 */
static int ahci_take_back(struct ahci_disk *d, struct block_request *r, uint32_t generation)
{
    if (r->again >= AHCI_SENDS - 1 && !d->lowered) {
        block_request_complete(r, generation, -EIO);
        return 0;
    }
    r->again++;
    ahci_put_back(d, r);
    return 1;
}

/**
 * Send the request `r`, of generation `generation`, whose command `d`'s device
 * failed, again: it runs at the head of the queue, or ends with `EIO` once it
 * was sent again `AHCI_TRIES` times. Returns 1 when it runs again. Under the
 * port's lock.
 */
static int ahci_try_again(struct ahci_disk *d, struct block_request *r, uint32_t generation)
{
    if (d->tried != generation) {
        d->tried = generation;
        d->tries = 0;
    }
    if (++d->tries > AHCI_TRIES) {
        klog(KLOG_WARN, "ahci",
             "port %d: a request ends with an error after %d tries at one setting", d->port,
             d->tries);
        block_request_complete(r, generation, -EIO);
        return 0;
    }
    ahci_put_back(d, r);
    return 1;
}

/**
 * Let go of the requests that were in flight on `d`, whose device holds their
 * commands no more, as `held` says: the one that ran alone, or the queued ones,
 * at the head of the queue with the lowest tag first. When the link was reset
 * before the device's log was read, all of them run again, and the one that has
 * failed fails alone. Returns how many run again. Under the port's lock.
 */
static int ahci_let_go(struct ahci_disk *d)
{
    struct block_request *r = d->active;
    uint32_t t;
    int n = 0;

    d->active = 0;
    if (r && d->held == AHCI_HELD_FAIL) {
        block_request_complete(r, d->active_generation, -EIO);
    } else if (r && d->held == AHCI_HELD_TRY) {
        n = ahci_try_again(d, r, d->active_generation);
    } else if (r && d->held == AHCI_HELD_AGAIN) {
        n = ahci_take_back(d, r, d->active_generation);
    } else if (r) {
        ahci_put_back(d, r);
        n = 1;
    }
    if (d->held != AHCI_HELD_AGAIN) {
        return n + ahci_put_back_tags(d, d->sactive);
    }
    for (t = AHCI_TAGS; t-- > 0;) {
        if (d->sactive & (1u << t)) {
            r = d->tag_req[t];
            d->tag_req[t] = 0;
            n += ahci_take_back(d, r, d->tag_generation[t]);
        }
    }
    d->sactive = 0;
    return n;
}

/**
 * Begin the recovery of `d` from a fatal error with queued commands in flight,
 * `is` its port's interrupt status, once the tags that ended well are
 * completed. A device that fails a queued command aborts the others and refuses
 * commands until its queued-command error log is read, as libata reads log page
 * 10h "to obtain NCQ error details and clear error condition"
 * (`ata_eh_read_log_10h`, drivers/ata/libata-sata.c:1468-1521), so it is asked
 * for it (`ahci_log_judge`). After an error of the link or the controller, or
 * with the device still at work, the link is reset, and all of them run again
 * alone. Under the port's lock with interrupts off.
 */
static void ahci_queued_failed(struct ahci_disk *d, uint32_t is)
{
    block_count_queued_error();
    (void)ahci_failed(d, is, 0, ATA_READ_FPDMA, AHCI_HELD_LOG);
}

/**
 * Judge what `d`'s device answered when it was asked for its queued-command
 * error log, `said` as `ahci_answer` returns it. When the log names a tag in
 * flight, that tag's request is sent again or ends with `EIO`, as the error in
 * the log asks for (`ahci_error`), and the others go back to the queue behind
 * it and run alone, one command at a time, each judged by its own answer; the
 * port is up, unless the link is to be reset. Otherwise nothing says which
 * command failed or that the others have ended, so the link is reset, and every
 * one runs again alone. The failure is counted for what the log tells, or for
 * what the port told (`unread`) when that was of the link or a wrong status,
 * and with no log, by the reset (`ahci_link_comreset`). Under the port's lock.
 */
static void ahci_log_judge(struct ahci_disk *d, int said)
{
    uint32_t tag = AHCI_TAGS, tfd;
    struct block_request *r;
    int n, error, relink, kind = d->unread;

    if (said > 0 && !(d->logbuf[0] & ATA_LOG_NCQ_NQ)) {
        tag = d->logbuf[0] & 0x1Fu;
    }
    if (tag >= AHCI_TAGS || !(d->sactive & (1u << tag))) {
        klog(KLOG_WARN, "ahci", "port %d: queued commands failed: %s", d->port,
             said > 0 ? "the log names no command in flight" : "no log");
        ahci_recover(d, AHCI_RELINK, AHCI_HELD_BACK);
        return;
    }
    r = d->tag_req[tag];
    d->tag_req[tag] = 0;
    n = ahci_put_back_tags(d, d->sactive & ~(1u << tag));
    klog(KLOG_WARN, "ahci",
         "port %d: a queued command failed: tag %d, status 0x%X, error 0x%X; "
         "%d others run again alone",
         d->port, (int)tag, (unsigned)d->logbuf[2], (unsigned)d->logbuf[3], n);
    tfd = d->logbuf[2] | (uint32_t)d->logbuf[3] << 8;
    error = ahci_error(0, tfd, 1);
    if (kind < AHCI_KIND_SILENT) {
        kind = ahci_kind(AHCI_PxIS_TFES, tfd, 0, ATA_READ_FPDMA);
    }
    relink = ahci_count_failure(d, kind) || error == AHCI_ERROR_LINK;
    if (error == AHCI_ERROR_FINAL) {
        block_request_complete(r, d->tag_generation[tag], -EIO);
    } else {
        (void)ahci_try_again(d, r, d->tag_generation[tag]);
    }
    if (relink) {
        ahci_recover(d, AHCI_RELINK, AHCI_HELD_BACK);
        return;
    }
    ahci_acknowledge(d);
    d->asked = d->lowered = 0;
    d->down = 0;
}

/**
 * Answer a COMINIT that the driver did not ask for. A device sends one when it
 * has its power again, when it lost the link for a moment, and when it was put
 * in another's place, so the link is reset, and the device is asked which disk
 * it is and how often it was powered on (`ahci_asked_look`), as Linux resets
 * the link and identifies the device (`ata_ehi_hotplugged`,
 * include/linux/libata.h:1629, in 6.18.67). It may have dropped the commands in
 * flight, and one that ended beside the COMINIT may have been answered by a
 * disk with nothing in its cache any more, so all of them run again. The reset
 * counts as one that did not help when a command met it, since that command
 * could meet one each time. The COMINIT itself counts as a failure of the link,
 * as on Linux. Under the port's lock or a polled claim, also with interrupts
 * off.
 */
static void ahci_restarted(struct ahci_disk *d)
{
    klog(KLOG_WARN, "ahci", "port %d: the device began the link anew", d->port);
    (void)ahci_count_failure(d, AHCI_KIND_LINK);
    ahci_recover(d, d->active || d->sactive || d->polling ? AHCI_RELINK_COUNTED : AHCI_RELINK,
                 AHCI_HELD_BACK);
}

/**
 * The active command has left the slot: judge it, acknowledge its interrupt,
 * then finish its request or start the flush half of a write. A write whose
 * request has `BLOCK_REQ_NOFLUSH` is finished at its transfer, and the disk is
 * marked `unflushed` until a flush, of a write or alone, has finished. Runs
 * from the interrupt, which has read and cleared the port's status into `is`
 * and passes `irq` nonzero, so that the command is judged by that status and
 * the received D2H FIS; and from the polled path draining the port, with `irq`
 * zero, which reads the registers and acknowledges here. The request of a
 * command that failed stays the port's until its recovery lets go of it, to run
 * again or with `EIO` (`ahci_failed`). Under the port's lock, inside which the
 * request is completed.
 */
static void ahci_finish_active(struct ahci_disk *d, int irq, uint32_t is)
{
    struct block_request *r = d->active;
    uint32_t bytes, tfd;
    int rc;

    if (!r) {
        return;
    }
    d->resets = 0;
    bytes = d->flushing ? 0 : r->count * BLOCK_SECTOR_SIZE;
    if (irq) {
        tfd = d->recv_fis[AHCI_RFIS_STATUS] | (uint32_t)d->recv_fis[AHCI_RFIS_STATUS + 1] << 8;
    } else {
        tfd = ahci_tfd(d);
        is = ahci_read32(ahci_port_off(d->port, AHCI_PxIS));
        ahci_acknowledge(d);
    }
    rc = ahci_judge(d, is, tfd, bytes, r->write);
    if (rc != 0) {
        (void)ahci_failed(d, is, tfd, ahci_alone_command(d), AHCI_HELD_TRY);
        return;
    }
    d->proved |= !d->flushing;
    if (r->write && !d->flushing && (r->flags & BLOCK_REQ_NOFLUSH)) {
        d->dev.unflushed = 1;
    } else if (r->write && !d->flushing) {
        if (ahci_build_command(d, ATA_FLUSH_EXT, 0, 0, 0, 0, 0) == 0) {
            d->flushing = 1;
            block_count_flush();
            ahci_issue(d);
            return;
        }
        rc = -EIO;
    } else if (d->flushing) {
        d->dev.unflushed = 0;
    }
    d->active = 0;
    latency_span(LAT_DISK, r->taken_us, timer_now_us());
    block_request_complete(r, d->active_generation, rc);
}

/** Have `d`'s port, which is `down`, looked at again: at the next tick while
 * its engine stops, a question is out, which need not interrupt, or the link
 * was reset within `AHCI_LOOK_TICKS`, and else after as many. Under the port's
 * lock. */
static void ahci_look_again(const struct ahci_disk *d)
{
    uint32_t ticks = d->halting || d->asked || d->pace == 1u ||
                             (!d->pace && ahci_age(d, &d->reset_at) < AHCI_LOOK_TICKS)
                         ? 1u
                         : AHCI_LOOK_TICKS;
    uint32_t flags = spin_lock_irqsave(&ahci_look_lock);
    uint64_t due = rtc_ticks_now() + ticks;

    if (!ahci_look_due || due < ahci_look_due) {
        ahci_look_due = due;
        svc_timer_in(&ahci_look_timer, ticks);
    }
    spin_unlock_irqrestore(&ahci_look_lock, flags);
}

/**
 * Start queued requests, oldest first, while no polled command has claimed the
 * port: the head as a queued command while a tag is free and it shares no
 * sector with a write in flight (`ahci_overlaps`), or alone once nothing runs;
 * until the head must wait, or none is left. All of them wait while the port is
 * `down`, for which it is looked at first, and again a little later while a
 * request waits or the engine has yet to stop (`ahci_look_again`). A request
 * whose command cannot be built, and each one of a port that is `dead`, is
 * completed with `-EIO`.
 *
 * The port's lock is held across the whole of it. Taking a request off the
 * queue makes it the active one before its command is issued, and an
 * interrupt arriving in that window, on any processor, would find a request
 * whose command has not been sent and the slot's bit clear, and complete it
 * as though the disk had answered; the queue would then hold requests
 * nothing starts, each waiting out its deadline.
 */
static void ahci_start_next(struct ahci_disk *d)
{
    if (d->polling) {
        return;
    }
    if (!ahci_port_up(d)) {
        if (d->active || d->sactive || d->queue_head || d->halting) {
            ahci_look_again(d);
        }
        return;
    }
    while (!d->active && d->queue_head) {
        struct block_request *r = d->queue_head;
        int tag = -1, rc;

        if (ahci_may_queue(d, r)) {
            tag = ahci_free_tag(d);
            if (tag < 0 || ahci_overlaps(d, r)) {
                break;
            }
        } else if (d->sactive) {
            break;
        }
        d->queue_head = r->queued;
        if (!d->queue_head) {
            d->queue_tail = 0;
        }
        r->queued = 0;
        if (d->alone > 0) {
            d->alone--;
        }
        rc = d->dead   ? -1
             : tag < 0 ? ahci_start_request(d, r)
                       : ahci_start_queued(d, r, (uint32_t)tag);
        if (rc != 0) {
            block_request_complete(r, r->generation, -EIO);
        }
    }
}

/**
 * Finish the queued commands of `d` by polling, for `ahci_drain`: wait
 * until a tag leaves PxSACT or a fatal error shows, clear the status seen
 * and complete the tags that ended, as the interrupt does, until none is
 * left, or the port recovers: a fatal error or a COMINIT is answered as the
 * interrupt answers it. When none has ended for five seconds the link is reset
 * and all are taken back to run again (`ahci_start_over`): the disk may be a
 * healthy one that is slow, and its writes are not failed for a caller that
 * cannot wait. None has run twice before, since what is sent again runs alone.
 */
static void ahci_drain_queued(struct ahci_disk *d)
{
    uint32_t sact_off = ahci_port_off(d->port, AHCI_PxSACT);
    uint32_t is_off = ahci_port_off(d->port, AHCI_PxIS);

    while (d->sactive && !d->down) {
        uint32_t spin = AHCI_CMD_STEPS_MASKED, is;

        for (;;) {
            block_count_poll();
            if ((ahci_read32(sact_off) & d->sactive) != d->sactive) {
                break;
            }
            block_count_poll();
            if ((ahci_read32(is_off) & (AHCI_PxIS_FATAL | AHCI_PxIS_PCS)) || --spin == 0) {
                break;
            }
            ahci_poll_step();
        }
        is = ahci_read32(is_off);
        ahci_write32(is_off, is);
        ahci_write32(AHCI_IS, 1u << d->port);
        ahci_finish_queued(d, ahci_read32(sact_off));
        if (is & AHCI_PxIS_PCS) {
            ahci_restarted(d);
        } else if (is & AHCI_PxIS_FATAL) {
            ahci_queued_failed(d, is);
        } else if (spin == 0) {
            ahci_start_over(d);
        }
    }
}

/**
 * Finish every command in flight on `d` by polling, under the port's lock with
 * interrupts masked, for a polled caller that needs the port at once and may be
 * unable to take an interrupt: the fault path with interrupts off. Queued
 * commands are finished first (`ahci_drain_queued`); then the command that runs
 * alone, a write's flush half too. A command that does not leave the slot
 * within five seconds is taken back, once, to run again after the caller's
 * (`ahci_start_over`). One that runs again already is left to the device, since
 * each time it is taken back is one of its tries: its request's periods bound
 * it (`ahci_late`). The interrupt that would have completed a finished command
 * finds nothing active. Each drain that finds a command in flight is counted
 * for `disk-drains` (`block_count_drain`). Returns 0 with nothing in flight,
 * `AHCI_BUSY_OUT` with that command still out, or `AHCI_BUSY_RECOVER`, after
 * one look, with the port recovering and its requests not let go yet.
 */
static int ahci_drain(struct ahci_disk *d)
{
    uint32_t ci_off = ahci_port_off(d->port, AHCI_PxCI);
    uint32_t is_off = ahci_port_off(d->port, AHCI_PxIS);

    if ((d->active || d->sactive) && !d->down) {
        block_count_drain();
    }
    ahci_drain_queued(d);
    while (d->active && !d->down) {
        uint32_t spin = AHCI_CMD_STEPS_MASKED;

        for (;;) {
            uint32_t ci = ahci_read32(ci_off);
            uint32_t is;

            block_count_poll();
            if (!(ci & (1u << AHCI_SLOT))) {
                break;
            }
            is = ahci_read32(is_off);
            block_count_poll();
            if (is & (AHCI_PxIS_FATAL | AHCI_PxIS_PCS)) {
                break;
            }
            if (--spin == 0) {
                break;
            }
            ahci_poll_step();
        }
        if (ahci_cominit(d)) {
            ahci_restarted(d);
            break;
        }
        if (spin == 0 && d->active->again) {
            return AHCI_BUSY_OUT;
        }
        if (spin == 0) {
            ahci_start_over(d);
            break;
        }
        ahci_finish_active(d, 0, 0);
    }
    if (d->down && (d->active || d->sactive)) {
        d->waited++;
        (void)ahci_port_up(d);
    }
    return d->active || d->sactive ? AHCI_BUSY_RECOVER : 0;
}

/** The device's `submit`: queue `r`, and start it when the port is idle,
 * under the port's lock, which is held only for that. Returns 0, or `-EIO`
 * for a range past the disk. */
static int ahci_submit(block_device_t *device, struct block_request *r)
{
    struct ahci_disk *d = (struct ahci_disk *)device->drvdata;
    uint32_t flags;

    if (r->count == 0 || r->lba > device->sector_count ||
        r->count > device->sector_count - r->lba) {
        return -EIO;
    }
    r->queued = 0;
    flags = spin_lock_irqsave(&d->lock);
    if (d->queue_tail) {
        d->queue_tail->queued = r;
    } else {
        d->queue_head = r;
    }
    d->queue_tail = r;
    ahci_start_next(d);
    spin_unlock_irqrestore(&d->lock, flags);
    return 0;
}

/** The device's `flush`: queue `r`, a flush alone, as `submit` queues a
 * transfer, or with `r` NULL flush at once by polling, for a caller that
 * cannot sleep. */
static int ahci_flush_submit(block_device_t *device, struct block_request *r)
{
    if (!r) {
        return ahci_flush((struct ahci_disk *)device->drvdata);
    }
    r->flags |= BLOCK_REQ_FLUSH;
    return ahci_submit(device, r);
}

/**
 * One port's part of the interrupt, under its lock: the port's interrupt status
 * read and cleared first, as Linux's `ahci_port_intr`
 * (drivers/ata/libahci.c:1970-1979), then the commands that have ended finished
 * and the next started. With queued commands in flight, the tags that have left
 * PxSACT are completed before a fatal error is answered, as Linux's
 * `ahci_handle_port_interrupt` completes them first (libahci.c:1921-1932). A
 * COMINIT, whose bit of PxSERR is cleared first or PxIS would show it on, is
 * answered before the command that runs alone is taken for ended
 * (`ahci_restarted`), and is looked for once more after a flush's end was read,
 * since a disk that has just started answers a flush well. A fatal error with
 * the command that runs alone still in the slot recovers the port, and the
 * request runs again or fails (`ahci_failed`). A port that is `down` is looked
 * at, since its interrupt may be the device's signature or answer, and a
 * COMINIT while its engine stops has the link reset after it; the interrupt of
 * one that is `dead`, taken before it was, ends nothing. A port a polled
 * command has claimed is left to its caller. Returns 1 when the port was
 * handled, so that its bit of the controller's status is cleared, and 0 for one
 * left to its polled caller.
 */
static int ahci_port_interrupt(struct ahci_disk *d)
{
    uint32_t is_off = ahci_port_off(d->port, AHCI_PxIS);
    uint32_t is;
    int ended, queued = d->sactive != 0;

    if (d->polling) {
        return 0;
    }
    is = ahci_read32(is_off);
    if (is == 0) {
        return 1;
    }
    if (is & AHCI_PxIS_PCS) {
        ahci_write32(ahci_port_off(d->port, AHCI_PxSERR), AHCI_SERR_DIAG_X);
    }
    ahci_write32(is_off, is);
    if (d->down || d->dead) {
        if ((is & AHCI_PxIS_PCS) && d->halting && !d->relink) {
            d->relink = AHCI_RELINK;
        }
        ahci_note_refusal(d, is);
        ahci_start_next(d);
        return 1;
    }
    if (queued) {
        ahci_finish_queued(d, ahci_read32(ahci_port_off(d->port, AHCI_PxSACT)));
    }
    ended = d->active && !(ahci_read32(ahci_port_off(d->port, AHCI_PxCI)) & (1u << AHCI_SLOT));
    if ((is & AHCI_PxIS_PCS) || (ended && d->flushing && ahci_cominit(d))) {
        ahci_restarted(d);
        ahci_start_next(d);
        return 1;
    }
    if (queued) {
        if (is & AHCI_PxIS_FATAL) {
            ahci_queued_failed(d, is);
        }
        ahci_start_next(d);
        return 1;
    }
    if (ended) {
        ahci_finish_active(d, 1, is);
        ahci_start_next(d);
        return 1;
    }
    if (is & AHCI_PxIS_FATAL) { /* with nothing in flight too: the engine may have stopped */
        (void)ahci_failed(d, is, 0, ahci_alone_command(d), AHCI_HELD_TRY);
        ahci_start_next(d);
    }
    return 1;
}

/**
 * The controller's interrupt: each port with a disk whose bit the controller's
 * status has is handled under its own lock (`ahci_port_interrupt`), and the
 * bits of the ports handled are cleared after them, as Linux's
 * `ahci_single_level_irq_intr` reads HOST_IRQ_STAT once, handles the ports it
 * names and writes it back (drivers/ata/libahci.c:1997-2019, 2023-2056). A port
 * a polled command has claimed is left set for its caller, whose
 * acknowledgement clears it.
 */
static void ahci_handler(isr_params_t *params)
{
    uint32_t pending = ahci_read32(AHCI_IS), done = 0;
    int i;

    (void)params;
    for (i = 0; i < ahci_ndisks && pending; i++) {
        struct ahci_disk *d = &ahci_disks[i];
        uint32_t flags;

        if (!(pending & (1u << d->port))) {
            continue;
        }
        flags = spin_lock_irqsave(&d->lock);
        if (ahci_port_interrupt(d)) {
            done |= 1u << d->port;
        }
        spin_unlock_irqrestore(&d->lock, flags);
    }
    if (done) {
        ahci_write32(AHCI_IS, done);
    }
}

/** The periods that the command of `r` which is out on `d` has for its answer,
 * more each time it runs again (AHCI_LATE_MOST). */
static uint32_t ahci_patience(const struct ahci_disk *d, const struct block_request *r)
{
    uint32_t n = (r == d->active && d->flushing ? 2u : 1u) + (uint32_t)r->again;

    return n < AHCI_LATE_MOST ? n : AHCI_LATE_MOST;
}

/** Whether a command of `d`'s on the interrupt-driven path has been out for its
 * time (`ahci_patience`). Under the port's lock. */
static int ahci_out_long(const struct ahci_disk *d)
{
    uint32_t out = d->active ? 1u << AHCI_SLOT : d->sactive, t;
    uint64_t now = rtc_ticks_now();

    for (t = 0; t < AHCI_TAGS; t++) {
        const struct block_request *r = d->active ? d->active : d->tag_req[t];
        uint64_t age = now - d->sent[t];
        uint32_t n, ended;

        if (!(out & (1u << t))) {
            continue;
        }
        n = ahci_patience(d, r);
        ended = r->periods - d->sent_periods[t];
        if (n < AHCI_LATE_MOST && age >= (ended + 1u) * AHCI_PERIOD_TICKS) {
            n++;
        }
        if (age >= n * AHCI_PERIOD_TICKS - TICK_HZ && ended >= n) {
            return 1;
        }
    }
    return 0;
}

/**
 * Take back every command in flight on `d`, which the device has not answered
 * in time or for which a polled caller cannot wait: stop the engine and reset
 * the link, so that the device holds none of them, as libata's error handler
 * does at a command's timeout (`ata_eh_reset`, drivers/ata/libata-eh.c), and
 * put their requests at the head of the queue, the lowest tag first, to run
 * again one at a time (`ahci_take_back`). A write that the device had already
 * done is done again with the same bytes, and nothing newer is on its sectors,
 * since no request that shares one runs beside it and the request pool refuses
 * a write over one it gave up on. A flush covers what it covered, since it runs
 * again after the writes it waited for. The reset is one that counts
 * (`ahci_halt_look`). Under the port's lock with interrupts off.
 */
static void ahci_start_over(struct ahci_disk *d)
{
    klog(KLOG_WARN, "ahci", "port %d: no answer in time", d->port);
    ahci_recover(d, AHCI_RELINK_COUNTED, AHCI_HELD_AGAIN);
}

/**
 * The device's `late`: a request has waited a period. What an interrupt that
 * never came would have done is done first (`ahci_port_interrupt`), and only
 * then is the port reset, when a command has been out too long
 * (`ahci_out_long`), whichever of its requests the period is of. The silence
 * counts as a failure (`ahci_count_failure`); a command that `ahci_drain` takes
 * back after five seconds, for a polled caller, has not been silent long enough
 * to count. A port that a polled command has claimed is its caller's to
 * recover. Returns 0, since the periods of a request that runs again have begun
 * again (`ahci_put_back`).
 */
static int ahci_late(block_device_t *device)
{
    struct ahci_disk *d = (struct ahci_disk *)device->drvdata;
    uint32_t flags = spin_lock_irqsave(&d->lock);

    if (!d->polling && !d->dead) {
        if (!d->down) {
            (void)ahci_port_interrupt(d);
            ahci_write32(AHCI_IS, 1u << d->port);
        }
        if (ahci_port_up(d) && !d->dead && ahci_out_long(d)) {
            uint32_t serr = ahci_serr(d);

            (void)ahci_count_failure(d, ahci_kind(0, AHCI_PxTFD_BSY, serr, ATA_READ_DMA_EXT));
            ahci_start_over(d);
        }
        ahci_start_next(d);
    }
    spin_unlock_irqrestore(&d->lock, flags);
    return 0;
}

/** The look at each port that recovers while requests wait for it: they start
 * once it is up, and else the look comes again (`ahci_start_next`). The
 * function of `ahci_look_timer`, with interrupts off and no lock held. */
static void ahci_look_run(void)
{
    uint32_t flags = spin_lock_irqsave(&ahci_look_lock);
    int i;

    ahci_look_due = 0;
    spin_unlock_irqrestore(&ahci_look_lock, flags);
    for (i = 0; i < ahci_ndisks; i++) {
        struct ahci_disk *d = &ahci_disks[i];

        flags = spin_lock_irqsave(&d->lock);
        if (d->down) {
            ahci_start_next(d);
        }
        spin_unlock_irqrestore(&d->lock, flags);
    }
}

void ahci_start(void)
{
    int i;

    if (!ahci_base || ahci_ndisks == 0 || kcmdline_has("rach2.ahcipoll")) {
        return;
    }
    if (!isr_msi_ready() || (ahci_vector = isr_alloc_vector()) < 0) {
        klog(KLOG_INFO, "ahci", "polled: no vector for the controller's messages");
        return;
    }
    register_isr_handler((uint8_t)ahci_vector, ahci_handler, "ahci");
    if (pci_msi_enable(&ahci_pci, (uint8_t)ahci_vector) != 0) {
        klog(KLOG_INFO, "ahci", "polled: the controller has no message capability");
        isr_free_vector(ahci_vector);
        ahci_vector = -1;
        return;
    }
    for (i = 0; i < ahci_ndisks; i++) {
        struct ahci_disk *d = &ahci_disks[i];

        ahci_write32(ahci_port_off(d->port, AHCI_PxIS), 0xFFFFFFFFu);
        ahci_write32(ahci_port_off(d->port, AHCI_PxIE), AHCI_PxIE_WANTED);
        d->dev.flags &= ~BLOCK_FAULT_SAFE;
        /* A frame above 4 GiB needs the controller's 64-bit addressing. */
        if (ahci_dma64 || sizeof(uintptr_t) == 4) {
            d->dev.flags |= BLOCK_FRAMES;
        }
        d->dev.submit = ahci_submit;
        d->dev.flush = ahci_flush_submit;
        d->dev.late = ahci_late;
        d->dev.sender = d;
        /* A queued command has no bounce pages (`ahci_piece`). */
        if (!(d->dev.flags & BLOCK_FRAMES)) {
            d->depth = 0;
        }
        if (d->depth > 0) {
            klog(KLOG_INFO, "ahci", "port %d: NCQ, %d commands at once", d->port, d->depth);
        } else {
            d->dev.one_at_a_time = 1;
        }
    }
    ahci_write32(AHCI_IS, 0xFFFFFFFFu);
    ahci_write32(AHCI_GHC, ahci_read32(AHCI_GHC) | AHCI_GHC_IE);
    klog(KLOG_INFO, "ahci", "interrupts: messages on vector %d, %d disks queued", ahci_vector,
         ahci_ndisks);
}

/* The last IDENTIFY answer, which the registry reads the strings from. */
static volatile uint16_t ahci_idbuf[BLOCK_SECTOR_SIZE / 2];

/* A device whose queuing Linux does not use: its model and firmware
   revision as IDENTIFY gives them, patterns where `*` stands for any run of
   characters and `[...]` for one character of a set, the revision NULL for
   any; and whether only an ATI controller is avoided. */
struct ahci_noncq {
    const char *model;
    const char *rev;
    int ati;
};

/* Every entry of libata's quirk table with ATA_QUIRK_NONCQ or
   ATA_QUIRK_NO_NCQ_ON_ATI (drivers/ata/libata-core.c:4111-4157, 4264-4275,
   Linux 6.12.115), in its order. No entry before them in Linux's table
   matches a disk with queuing, so a device takes the same choice from these
   as from the whole table, whose first match decides. */
static const struct ahci_noncq ahci_noncq_table[] = {
    {"WDC WD740ADFD-00", 0, 0},         {"WDC WD740ADFD-00NLR1", 0, 0},
    {"FUJITSU MHT2060BH", 0, 0},        {"Maxtor *", "BANC*", 0},
    {"Maxtor 7V300F0", "VA111630", 0},  {"ST380817AS", "3.42", 0},
    {"ST3160023AS", "3.42", 0},         {"OCZ CORE_SSD", "02.10104", 0},
    {"ST31500341AS", "SD1[5-9]", 0},    {"ST31000333AS", "SD1[5-9]", 0},
    {"ST3640[36]23AS", "SD1[5-9]", 0},  {"ST3320[68]13AS", "SD1[5-9]", 0},
    {"HTS541060G9SA00", "MB3OC60D", 0}, {"HTS541080G9SA00", "MB4OC60D", 0},
    {"HTS541010G9SA00", "MBZOC60D", 0}, {"C300-CTFDDAC128MAG", "0001", 0},
    {"Samsung SSD 860*", 0, 1},         {"Samsung SSD 870*", 0, 1},
    {"SAMSUNG*MZ7LH*", 0, 1},
};

/* PCI vendor of ATI, now AMD, whose SATA controllers some disks' queuing
   fails on. */
#define AHCI_VENDOR_ATI 0x1002u

/**
 * Whether `s` matches the pattern `p`, in which `*` stands for any run of
 * characters and `[...]` for one of the characters or ranges it lists, as
 * Linux's `glob_match` (lib/glob.c) reads libata's quirk patterns.
 */
static int ahci_glob(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') {
            for (p++;; s++) {
                if (ahci_glob(p, s)) {
                    return 1;
                }
                if (!*s) {
                    return 0;
                }
            }
        }
        if (!*s) {
            return 0;
        }
        if (*p == '[') {
            int hit = 0;

            for (p++; *p && *p != ']'; p++) {
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    hit |= *s >= p[0] && *s <= p[2];
                    p += 2;
                } else {
                    hit |= *s == *p;
                }
            }
            if (!*p || !hit) {
                return 0;
            }
        } else if (*p != *s) {
            return 0;
        }
    }
    return !*s;
}

/**
 * The queued commands `d`'s device may have at once on this controller,
 * from its IDENTIFY answer in `ahci_idbuf`: the least of the device's queue
 * depth (word 75), the controller's command slots (CAP.NCS) and AHCI_TAGS,
 * as libata's `ata_dev_config_ncq` takes the least of the device's and the
 * host's (drivers/ata/libata-core.c:2365-2394); or 0, one command at a time,
 * when the controller lacks CAP.SNCQ, the device lacks NCQ (word 76 bit 8),
 * the depth would be 1, `rach2.noncq` is on the boot line, or the device is
 * one whose queuing Linux does not use (`ahci_noncq_table`). Logs the
 * choice.
 */
static int ahci_ncq_depth(const struct ahci_disk *d)
{
    char model[DISK_MODEL_CHARS + 1], rev[DISK_FIRMWARE_CHARS + 1];
    const volatile uint16_t *w = ahci_idbuf;
    uint32_t cap = ahci_read32(AHCI_CAP);
    int depth = (int)(w[ATA_ID_QUEUE_DEPTH] & 0x1Fu) + 1;
    int slots = (int)((cap >> AHCI_CAP_NCS_SHIFT) & AHCI_CAP_NCS_MASK) + 1;
    uint32_t i;

    if (!(cap & AHCI_CAP_SNCQ) || w[ATA_ID_SATA_CAP] == 0xFFFFu ||
        !(w[ATA_ID_SATA_CAP] & ATA_ID_SATA_NCQ)) {
        return 0;
    }
    diskinfo_ata_string(model, DISK_MODEL_CHARS, w, 27);
    diskinfo_ata_string(rev, DISK_FIRMWARE_CHARS, w, 23);
    for (i = 0; i < sizeof(ahci_noncq_table) / sizeof(ahci_noncq_table[0]); i++) {
        const struct ahci_noncq *q = &ahci_noncq_table[i];

        if (ahci_glob(q->model, model) && (!q->rev || ahci_glob(q->rev, rev))) {
            if (!q->ati || ahci_pci.vendor_id == AHCI_VENDOR_ATI) {
                klog(KLOG_INFO, "ahci", "port %d: NCQ not used: %s on this controller", d->port,
                     model);
                return 0;
            }
            break;
        }
    }
    if (kcmdline_has("rach2.noncq")) {
        klog(KLOG_INFO, "ahci", "port %d: NCQ not used: rach2.noncq", d->port);
        return 0;
    }
    depth = depth < slots ? depth : slots;
    depth = depth < AHCI_TAGS ? depth : AHCI_TAGS;
    return depth > 1 ? depth : 0;
}

/**
 * IDENTIFY `d` by polling, into `ahci_idbuf`, and record which disk it is
 * (`ident`) and its 48-bit sector count (words 100-103). Returns 0, or -1
 * with `ahci_err` set for a failed IDENTIFY, a device whose logical sector is
 * not 512 bytes (word 106 bit 14 valid and bit 12 set), which the block math
 * needs, or a capacity of none, past 48 bits, or of 48 one bits, which is a
 * device that did not answer.
 */
static int ahci_identify(struct ahci_disk *d)
{
    volatile uint16_t *w = ahci_idbuf;
    uint32_t i;

    if (ahci_run_command(d, ATA_IDENTIFY, 0, 0, (volatile uint8_t *)ahci_idbuf, BLOCK_SECTOR_SIZE,
                         0) != 0) {
        ahci_err = "the device did not answer IDENTIFY";
        return -1;
    }
    if ((w[106] & 0x4000u) != 0 && (w[106] & 0x1000u) != 0) {
        ahci_err = "the device's logical sector is not 512 bytes";
        return -1;
    }
    for (i = 0; i < AHCI_IDENT_WORDS; i++) {
        d->ident[i] = ahci_ident_word(w, i);
    }
    d->sectors = (uint64_t)w[100] | ((uint64_t)w[101] << 16) | ((uint64_t)w[102] << 32) |
                 ((uint64_t)w[103] << 48);
    if (d->sectors == 0) {
        ahci_err = "the device reported no sectors";
        return -1;
    }
    /* 48 one bits is a device that did not answer, not a disk of 144 PB. */
    if ((d->sectors >> 48) != 0 || d->sectors == 0xFFFFFFFFFFFFull) {
        ahci_err = "the device reported an impossible capacity";
        return -1;
    }
    return 0;
}

/** Read the sector that `command` with `lba` gives of `d`'s disk into `logbuf`
 * by polling, and into `*count` how often it says that the disk was powered on
 * (`ahci_count_read`). Returns 0, or -1 when it does not say. */
static int ahci_count_ask(struct ahci_disk *d, int counts, uint8_t command, uint64_t lba)
{
    if (ahci_run_command(d, command, lba, 1, d->logbuf, BLOCK_SECTOR_SIZE, 0) != 0) {
        return -1;
    }
    return ahci_count_read(counts, d->logbuf, &d->powered);
}

/** Whether `d`'s disk has the Device Statistics log, by its IDENTIFY answer in
 * `ahci_idbuf` and its log directory: IDENTIFY names general-purpose logs, word
 * 84 bit 5, and ACS-2, which has the log, or a later standard, word 80 from bit
 * 9 on. The one model whose directory Linux does not read, since that locks it
 * up (`ATA_QUIRK_NO_LOG_DIR`, libata-core.c), is not asked. */
static int ahci_has_statistics(struct ahci_disk *d)
{
    char model[DISK_MODEL_CHARS + 1];
    const volatile uint16_t *w = ahci_idbuf;

    diskinfo_ata_string(model, DISK_MODEL_CHARS, w, 27);
    if ((w[84] & 0xC020u) != 0x4020u || w[80] == 0xFFFFu || w[80] < 0x0200u ||
        ahci_glob("SATADOM-ML 3ME", model)) {
        return 0;
    }
    return ahci_run_command(d, ATA_READ_LOG_EXT, ATA_LOG_DIRECTORY, 1, d->logbuf, BLOCK_SECTOR_SIZE,
                            0) == 0 &&
           (d->logbuf[2 * ATA_LOG_STATISTICS] > 1 || d->logbuf[2 * ATA_LOG_STATISTICS + 1] != 0);
}

/**
 * Find where `d`'s disk says how often it was powered on, by its IDENTIFY
 * answer in `ahci_idbuf`, and ask it (`counts`, `powered`): its Device
 * Statistics log, or its SMART data when it has them, word 82 bit 0, and they
 * are on, word 85 bit 0. A reset of the link after a loss of power, and one
 * after an error of the link alone, are else the same to the driver. A disk
 * that says it nowhere is taken to have kept its cache, as Linux takes every
 * disk, and the log says so. By polling, at bring-up.
 */
static void ahci_count_find(struct ahci_disk *d)
{
    const volatile uint16_t *w = ahci_idbuf;

    if (ahci_has_statistics(d) &&
        ahci_count_ask(d, AHCI_COUNT_LOG, ATA_READ_LOG_EXT, ATA_LOG_GENERAL) == 0) {
        d->counts = AHCI_COUNT_LOG;
    } else if ((w[83] & 0xC000u) == 0x4000u && (w[82] & 1u) && (w[85] & 1u) &&
               diskcmd_allowed(ATA_SMART) &&
               ahci_count_ask(d, AHCI_COUNT_SMART, ATA_SMART, ATA_SMART_KEY) == 0) {
        d->counts = AHCI_COUNT_SMART;
    }
    if (d->counts) {
        klog(KLOG_INFO, "ahci", "port %d: powered on %u times, by its %s", d->port,
             (unsigned)d->powered,
             d->counts == AHCI_COUNT_LOG ? "device statistics" : "SMART attributes");
    } else {
        klog(KLOG_INFO, "ahci",
             "port %d: the disk does not count its starts, so a loss of its power is not told from "
             "an error of its link",
             d->port);
    }
}

/**
 * Flush the device's write cache by polling, so a completed write is on the
 * medium, as the buffer cache's dirty flags and `pc_sync` expect. Returns as
 * `ahci_run_command` does. The claim keeps the queue and the interrupt off
 * the port. Clear the `unflushed` mark only after the command succeeds, so
 * a concurrent `block_flush` still sees pending writes while it runs.
 */
static int ahci_flush(struct ahci_disk *d)
{
    uint32_t steps = ahci_cmd_steps();
    int rc;

    if (ahci_claim(d, ATA_FLUSH_EXT, &steps) != 0) {
        return -EIO; /* `unflushed` stays as it was */
    }
    do {
        rc = ahci_port_wait(d, &steps);
        if (rc == 0) {
            rc = ahci_command_claimed(d, ATA_FLUSH_EXT, 0, 0, 0, 0, 0, &steps);
        }
    } while (rc == -EAGAIN);
    d->dev.unflushed = rc != 0;
    ahci_release(d);
    return rc;
}

/** The device's `read`: a polled `READ DMA EXT` of `count` sectors from
 * `lba`, from any context. */
static int ahci_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer)
{
    struct ahci_disk *d = (struct ahci_disk *)device->drvdata;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba ||
        count > AHCI_REQ_SECTORS) {
        return -EIO;
    }
    return ahci_run_command(d, ATA_READ_DMA_EXT, lba, count, (volatile uint8_t *)buffer,
                            count * BLOCK_SECTOR_SIZE, 0);
}

/**
 * The device's `write_cached`: `ahci_write` without the flush, from any
 * context. The disk is marked `unflushed` under the claim, which keeps a
 * flush of the queue off the port until the mark is set, so that no flush
 * that began before the write ends by clearing it. Returns as
 * `ahci_run_command` does.
 */
static int ahci_write_cached(block_device_t *device, uint64_t lba, uint32_t count,
                             const void *buffer)
{
    struct ahci_disk *d = (struct ahci_disk *)device->drvdata;
    uint32_t steps = ahci_cmd_steps();
    int rc;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba ||
        count > AHCI_REQ_SECTORS) {
        return -EIO;
    }
    if (ahci_claim(d, ATA_WRITE_DMA_EXT, &steps) != 0) {
        return -EIO;
    }
    rc = ahci_transfer_claimed(d, ATA_WRITE_DMA_EXT, lba, count,
                               (volatile uint8_t *)(uintptr_t)buffer, count * BLOCK_SECTOR_SIZE, 1,
                               &steps);
    d->dev.unflushed = 1;
    ahci_release(d);
    return rc;
}

/**
 * The device's `write`: a polled `WRITE DMA EXT`, then `FLUSH CACHE EXT` for
 * durability, from any context. It fails when the disk lost its cache between
 * the two, which `restarts` tells, since the flush then put out nothing.
 */
static int ahci_write(block_device_t *device, uint64_t lba, uint32_t count, const void *buffer)
{
    uint32_t restarts = device->restarts;
    int rc = ahci_write_cached(device, lba, count, buffer);

    if (rc != 0) {
        return rc;
    }
    rc = ahci_flush((struct ahci_disk *)device->drvdata);
    return rc == 0 && device->restarts != restarts ? -EIO : rc;
}

/** The device's `flush_now`: a polled `FLUSH CACHE EXT` (`ahci_flush`), and
 * `-EIO` too when the disk lost writes from its cache since the last
 * (`block_restart_told`). */
static int ahci_flush_now(block_device_t *device)
{
    int rc = ahci_flush((struct ahci_disk *)device->drvdata);
    int told = block_restart_told(device);

    return rc != 0 ? rc : told;
}

/** The pages a port's polled commands get on a machine with `frames` frames of
 * memory. */
static uint32_t poll_pages(size_t frames)
{
    size_t n = frames / AHCI_POLL_SHARE;

    if (n < AHCI_POLL_LEAST) {
        return AHCI_POLL_LEAST;
    }
    return n < AHCI_POLL_PAGES ? (uint32_t)n : AHCI_POLL_PAGES;
}

/**
 * Bring the controller up and publish every disk on it.
 *
 * Each port the scan kept is started and identified in port order; one that
 * fails is stopped and left, with a record, and the rest go on. The first
 * that answers is `block0`. The whole probe fails only when no port ends up
 * with a disk, so a machine whose second bay holds a dead drive still boots
 * from its first.
 *
 * `block0` is cleared before anything else, so a failed probe leaves no
 * published device on a controller it has reset, whoever called it;
 * `ata_init` differs, and keeps a `block0` another driver has published. A
 * bring-up that fails dumps the registers to the console (`ahci_dump`), so
 * that one failed boot shows the state behind its failure.
 */
int ahci_init(void)
{
    int i, published = 0;

    block0 = 0;
    ahci_base = 0;
    ahci_port = -1;
    ahci_ndisks = 0;
    ahci_vector = -1;
    if (ahci_discover() != 0) {
        klog(KLOG_INFO, "ahci", "none: %s", ahci_err);
        return -1;
    }
    ahci_dma64 = (ahci_read32(AHCI_CAP) & AHCI_CAP_S64A) != 0 && !kcmdline_has("rach2.dma32");
    if (!ahci_dma64) {
        klog(KLOG_INFO, "ahci",
             "32-bit addresses: a buffer above 4 GiB moves through the DMA pool");
    }
    if (ahci_hba_own() != 0 || ahci_quiesce_ports() != 0 || ahci_select_port() != 0) {
        klog(KLOG_ERR, "ahci", "unusable: %s", ahci_err);
        if (ahci_base) {
            ahci_dump();
        }
        return -1;
    }

    for (i = 0; i < ahci_ndisks; i++) {
        struct ahci_disk *d = &ahci_disks[i];

        spin_lock_init(&d->lock, "ahci_port");
        d->polling = 0;
        d->dead = 0;
        d->stuck = 0; /* the controller's reset has stopped every engine */
        d->down = d->halting = d->relink = d->relinked = 0;
        d->asked = d->questioned = 0;
        d->away = d->unnamed = 0;
        d->pace = 0;
        d->counts = 0;
        d->uncounted = 0;
        d->resets = 0;
        d->active = 0;
        d->queue_head = d->queue_tail = 0;
        d->depth = 0;
        d->sactive = 0;
        d->alone = 0;
        if (!ahci_dma64 && !d->bounce) {
            d->bounce = kzalloc(sizeof(*d->bounce));
        }
        if (!ahci_dma64 && !d->bounce) {
            klog(KLOG_ERR, "ahci", "port %d: unusable: no memory for its bounce record", d->port);
            continue;
        }
        if (!d->polled) {
            d->polled_pages = poll_pages(frame_total_count());
            d->polled = kalloc_pages(d->polled_pages, 0);
        }
        if (!d->polled) {
            klog(KLOG_ERR, "ahci", "port %d: unusable: no memory for its polled commands", d->port);
            continue;
        }
        if (ahci_port_start(d) != 0 || ahci_identify(d) != 0) {
            klog(KLOG_ERR, "ahci", "port %d: unusable: %s", d->port, ahci_err);
            (void)ahci_port_stop(d->port);
            continue;
        }
        ahci_count_find(d);
        d->dev.sector_size = BLOCK_SECTOR_SIZE;
        d->dev.sector_count = d->sectors;
        d->dev.max_sectors = d->polled_pages * BLOCK_REQ_SECTORS;
        d->dev.flags = BLOCK_FAULT_SAFE | BLOCK_POLLABLE | BLOCK_WRITE_THROUGH |
                       (ahci_idbuf[ATA_ID_ROTATION] == ATA_ROTATION_NONE ? 0u : BLOCK_ROTATES);
        d->dev.unflushed = 0;
        d->dev.one_at_a_time = 0;
        d->dev.read = ahci_read;
        d->dev.write = ahci_write;
        d->dev.write_cached = ahci_write_cached;
        d->dev.flush_now = ahci_flush_now;
        d->dev.submit = 0;
        d->dev.flush = 0;
        d->dev.late = 0;
        d->dev.sender = 0;
        d->dev.backing = 0;
        d->dev.drvdata = d;
        d->depth = ahci_ncq_depth(d);
        if (!block0) {
            block0 = &d->dev;
            ahci_port = d->port;
        }
        disk_register(&d->dev, "ahci", d->port, ahci_idbuf);
        klog(KLOG_INFO, "ahci", "port %d: %d sectors, %d MiB", d->port, (uint32_t)d->sectors,
             (uint32_t)(d->sectors / 2048));
        published++;
    }
    if (published == 0) {
        klog(KLOG_ERR, "ahci", "unusable: no port's disk answered");
        ahci_dump();
        return -1;
    }
    return 0;
}

/**
 * CAP2 says whether a handoff exists, BOHC how it went, and PCS whether the
 * Intel port PHYs are enabled at all: each is a cause of a machine that finds
 * no disk, so the dump has all three.
 */
void ahci_dump(void)
{
    uint32_t cap, ghc, pi, vs;
    int port;

    if (!ahci_base) {
        console_printf("ahci: not initialized\n");
        return;
    }

    cap = ahci_read32(AHCI_CAP);
    ghc = ahci_read32(AHCI_GHC);
    pi = ahci_read32(AHCI_PI);
    vs = ahci_read32(AHCI_VS);
    console_printf("ahci: CAP=%X GHC=%X PI=%X VS=%X ports=%d active=%d\n", cap, ghc, pi, vs,
                   (int)((cap & AHCI_CAP_NP_MASK) + 1), ahci_port);
    console_printf("ahci: CAP2=%X BOHC=%X PCS=%X\n", ahci_read32(AHCI_CAP2), ahci_read32(AHCI_BOHC),
                   (unsigned)pci_read_config16(ahci_pci.bus, ahci_pci.device, ahci_pci.function,
                                               AHCI_INTEL_PCS));
    for (port = 0; port < ahci_ndisks; ++port) {
        console_printf("ahci: port %d dma cmdlist=%X fis=%X table=%X\n", ahci_disks[port].port,
                       (uint32_t)virt_to_phys(ahci_disks[port].cmdlist),
                       (uint32_t)virt_to_phys(ahci_disks[port].recv_fis),
                       (uint32_t)virt_to_phys(ahci_disks[port].cmdtable[0]));
    }

    for (port = 0; port < 32; ++port) {
        uint32_t ssts, sig, tfd, cmd, clb;

        if (!(pi & (1u << port))) {
            continue;
        }
        ssts = ahci_read32(ahci_port_off(port, AHCI_PxSSTS));
        sig = ahci_read32(ahci_port_off(port, AHCI_PxSIG));
        tfd = ahci_read32(ahci_port_off(port, AHCI_PxTFD));
        cmd = ahci_read32(ahci_port_off(port, AHCI_PxCMD));
        clb = ahci_read32(ahci_port_off(port, AHCI_PxCLB));
        console_printf("ahci:  port %d: SSTS=%X (DET=%d) "
                       "SIG=%X TFD=%X CMD=%X CLB=%X\n",
                       port, ssts, (int)(ssts & AHCI_DET_MASK), sig, tfd, cmd, clb);
        console_printf("ahci:  port %d: SCTL=%X SERR=%X\n", port,
                       ahci_read32(ahci_port_off(port, AHCI_PxSCTL)),
                       ahci_read32(ahci_port_off(port, AHCI_PxSERR)));
    }
}

void ahci_selftest(void)
{
    static uint8_t buf[BLOCK_SECTOR_SIZE] __attribute__((aligned(2)));

    if (!block0) {
        console_printf("ahci: selftest: not initialized\n");
        return;
    }
    if (block0->read(block0, 0, 1, buf) != 0) {
        console_printf("ahci: selftest: lba 0 read failed\n");
        return;
    }
    console_printf("ahci: lba 0 signature %X %X\n", (uint32_t)buf[510], (uint32_t)buf[511]);
    if (buf[510] == 0x55 && buf[511] == 0xAA) {
        console_printf("ahci: selftest: MBR signature OK\n");
    } else {
        console_printf("ahci: selftest: MBR signature mismatch\n");
    }
}

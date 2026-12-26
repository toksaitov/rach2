/*
 * ata.c: the legacy ATA driver: the two channels of an IDE controller, each
 * with a master and a slave, driven through the controller's bus master where
 * there is one and through the data port where there is not.
 *
 * A channel is a pair of port ranges, the command block and the control
 * block, at the legacy addresses or where a controller in native mode says
 * in its PCI base registers. A drive is selected by one bit of the drive
 * register, and every command is issued to the drive selected. Each drive
 * that answers IDENTIFY with the disk signature is published as a block
 * device and registered with the disk registry; the first found becomes
 * `block0`, unless another driver has already published one. Transfers are
 * `READ DMA` and `WRITE DMA` through the controller's bus master, one
 * command and one completion per 32 KiB, where the controller has a bus
 * master and the drive answers IDENTIFY with DMA; `READ SECTORS` and
 * `WRITE SECTORS` through the data port, a sector a time, where either is
 * missing. Both are in LBA28 when the sectors lie below 2^28 and in their
 * 48-bit forms above, on a drive that has them. A write of up to the block
 * layer's mebibyte ends with one cache flush, after its last command: under
 * an emulator each flush is a synchronous write of the disk's image file,
 * which on a loaded host takes tens of milliseconds, so a write has one
 * flush however many commands it takes.
 *
 * The bus master is the PIIX form: a physical region descriptor giving the
 * transfer's memory, its address in one register and its start bit in
 * another, and the drive's interrupt at the end. The memory is the channel's
 * own bounce buffer, one command's worth, aligned so it lies in one 64 KiB
 * region as the bus master requires, and static, in the kernel image, so it
 * is physically contiguous and below 4 GiB. A caller's buffer is copied into
 * it before a write and out of it after a read, in the caller's own context:
 * a fault-safe device's transfer may not let another process run against the
 * caller's memory, since the page cache's window may evict or remap that
 * memory meanwhile, and a sleeping transfer straight into it would move
 * whatever page is there when the engine runs. The processor's cache is
 * coherent with this DMA, so nothing is flushed. The data port costs a
 * completion a sector, each a round trip through the hypervisor when there
 * is one; the bus master costs one completion a request.
 *
 * A channel takes one command at a time. A caller that may sleep owns the
 * channel from its first register write to its last, sleeping on the
 * channel's queue while another owns it; two sleepers on one channel would
 * otherwise describe their buffers to one table and stop each other's
 * engine. A page fault, with interrupts off, cannot wait for an owner that
 * cannot run, so it waits for the drive alone and moves its sectors
 * through the data port, which touches no register of the bus master's:
 * the owner's command had ended before the drive went idle, and the owner
 * finds the drive idle again when it wakes.
 *
 * Each channel's registers and state are under its own spinlock, as libata's
 * port is under `ap->lock` (drivers/ata/libata-core.c:5567), taken with
 * interrupts off: the owner, the callers of every processor and the interrupt
 * and the tick meet there. A data port sequence waits for the idle drive
 * without it, checks the drive is idle again under it and holds it from there
 * to its last sector, as libata's PIO lets the lock go while BSY persists and
 * moves a sector under it (libata-sff.c:1210-1250), so no other caller's
 * command can land in its data phase; an owner holds it to program and start
 * its command (libata-core.c:5063, issued under the lock) and for each read of
 * the status, and sleeps without it.
 *
 * A wait for the drive sleeps when it can and polls when it must. From a
 * system call, with interrupts on, the caller reads the status register a
 * few times, or for a bus master command's or a flush's end not at all, and
 * then sleeps on the channel's queue, woken by the channel's interrupt,
 * which the drive raises when a sector is ready or a command is done, and
 * by the tick, which bounds a lost interrupt and ends a wait that has
 * lasted `ATA_WAIT_TICKS`. From a page fault, with interrupts off and no
 * timer to bound by, the wait polls and counts its reads. Under a
 * hypervisor every port read is an exit, which is why a wait that may sleep
 * reads the status only a few times first; the status reads and the ticks
 * waited are counted for `/proc/disk`.
 *
 * A command whose wait fails may still be in the drive, which then waits for
 * the rest of its data with DRQ set. The caller that issued it resets the
 * channel before anyone issues another (`ata_give_up`). A drive that is not
 * idle within a whole wait after that is `silent`: a command to it fails at the
 * first look, as those to a disk that libata has disabled do, until a look
 * finds it idle.
 *
 * A drive that lost its power and started again by itself is idle and ready,
 * with an empty cache, and raises no interrupt. It tells by its registers,
 * where a start leaves its signature. They are read before the next command
 * writes over them, while the drive has writes that no flush has put on the
 * medium (`ata_look_starts`), and at the end of each flush, which writes
 * something else there first. The write or the flush whose sectors were lost so
 * fails, where Linux sends the flush again, which then succeeds.
 */

#include "../idle_timer.h"
#include "../udelay.h"
#include "../arch/x86/portio.h"
#include "../cmdline.h"
#include "../klog.h"
#include "block.h"
#include "ata.h"
#include "diskcmd.h"
#include "disk.h"

#include "../kio.h"
#include "../irq.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../pci.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../serial.h"

#include "../lib/kerrno.h"
#include "../lib/kint.h"
#include "../timer.h"

/* The most one command moves: 32 KiB, which is also the bounce buffer's
 * size, and which PIO moves a sector at a time through the data port with
 * interrupts off. A request takes the block layer's whole limit, as the AHCI
 * disk's does, and is moved in commands of this size. */
#define ATA_CMD_SECTORS 64u

/* Command-block registers, as offsets from the channel's command base. */
#define ATA_REG_DATA     0 /* 16-bit data port */
#define ATA_REG_ERROR    1 /* error (read) */
#define ATA_REG_SECCOUNT 2 /* sector count (0 means 256) */
#define ATA_REG_LBA_LOW  3 /* LBA bits 0-7 */
#define ATA_REG_LBA_MID  4 /* LBA bits 8-15 */
#define ATA_REG_LBA_HIGH 5 /* LBA bits 16-23 */
#define ATA_REG_DRIVE    6 /* drive select + LBA bits 24-27 */
#define ATA_REG_STATUS   7 /* status (read) / command (write) */

/* Status register bits. */
#define ATA_SR_BSY 0x80 /* busy */
#define ATA_SR_RDY 0x40 /* the drive takes commands (DRDY) */
#define ATA_SR_DF  0x20 /* device fault */
#define ATA_SR_DRQ 0x08 /* data request ready */
#define ATA_SR_ERR 0x01 /* error */

/* The device control register's software reset, which both drives of the
   channel obey while it is set. */
#define ATA_CTRL_SRST 0x04

/* What a start or a reset leaves in a disk's registers, by the ATA standard: in
   the error register the code of a drive that passed its diagnostic, whose bit
   7 speaks of the other drive, and in the others the signature of a disk, 1 in
   the sector count and in the low byte of the LBA and 0 in the two above.
   libata reads the same registers after a reset (`ata_sff_dev_classify`,
   drivers/ata/libata-sff.c). */
#define ATA_START_PASSED(error) (((error) & 0x7Fu) == 0x01u)
#define ATA_START_COUNT         0x01u
#define ATA_START_LBA           0x000001u

/* The commands this driver issues. */
#define ATA_CMD_READ          0x20
#define ATA_CMD_READ_EXT      0x24
#define ATA_CMD_WRITE         0x30
#define ATA_CMD_WRITE_EXT     0x34
#define ATA_CMD_READ_DMA      0xC8
#define ATA_CMD_READ_DMA_EXT  0x25
#define ATA_CMD_WRITE_DMA     0xCA
#define ATA_CMD_WRITE_DMA_EXT 0x35

/* The bus master's registers, from its base in the controller's fifth
   base address register: the primary channel's at 0, the secondary's at 8. */
#define ATA_BM_CMD            0 /* start, and the direction: 1 reads the disk into memory */
#define ATA_BM_STATUS         2 /* active, error, interrupt; the last two clear when written */
#define ATA_BM_PRD            4 /* the descriptor table's physical address */
#define ATA_BM_START          0x01
#define ATA_BM_READ           0x08
#define ATA_BM_ERROR          0x02
#define ATA_BM_INTR           0x04
#define ATA_BM_SECONDARY      8
#define ATA_PROGIF_BUS_MASTER 0x80

/* IDENTIFY word 49 bit 8: the drive does DMA; and the word with its turns a
 * minute, 1 for a drive that has no platters and 0 for one that does not say
 * (ACS-3, 7.12.7.93). */
#define ATA_ID_CAP_DMA    0x0100u
#define ATA_ID_ROTATION   217
#define ATA_ROTATION_NONE 1u

/* A physical region descriptor: the bounce buffer's address, the byte
   count, 0 meaning 64 KiB, and the end flag. One describes a request. */
struct ata_prd {
    uint32_t phys;
    uint16_t bytes;
    uint16_t flags;
};
#define ATA_PRD_EOT      0x8000
#define ATA_BOUNCE_BYTES (ATA_CMD_SECTORS * BLOCK_SECTOR_SIZE)
/* The bounce buffer's alignment. Mach-O caps a segment's at 16 KiB, and a
   host build has no bus master to satisfy. */
#ifndef RACH2_HOSTTEST
#define ATA_BOUNCE_ALIGN ATA_BOUNCE_BYTES
#else
#define ATA_BOUNCE_ALIGN 16
#endif
#define ATA_CMD_FLUSH     0xE7
#define ATA_CMD_FLUSH_EXT 0xEA
#define ATA_CMD_IDENTIFY  0xEC

/* The drive register: bit 4 selects the slave, bit 6 LBA addressing, and
   in LBA28 the low four bits are LBA bits 24-27. */
#define ATA_DRIVE_SELECT 0xA0
#define ATA_DRIVE_LBA    0x40
#define ATA_DRIVE_SLAVE  0x10

/* The machine's ports, or what a test put in their place (`ata_set_io`). */
static const struct ata_io ata_port_io = {inb, outb, outd, insw, outsw};
static const struct ata_io *ata_io = &ata_port_io;

void ata_set_io(const struct ata_io *ops)
{
    ata_io = ops ? ops : &ata_port_io;
}

/* The most a 28-bit command moves: the count register is 8-bit, with 0
   meaning 256. This driver's commands are shorter (`ATA_CMD_SECTORS`). */
#define ATA_MAX_SECTORS_PER_CMD 256
#define ATA_WORDS_PER_SECTOR    (BLOCK_SECTOR_SIZE / 2)

/* The largest LBA the 28-bit commands address, plus one. */
#define ATA_LBA28_SECTORS 0x10000000ull

/* A polled wait reads the status this many times plainly, which is what
   the emulator's DMA needs, and then in rounds of a pause off the device
   and a read; the bound is the number of rounds. With interrupts off
   there is no timer to bound by, so the watchdog counts rounds instead of
   time: a round's pause is ten thousand `pause` instructions, a few tens
   of microseconds at the least on the processors this kernel runs on, so
   the bound is at least five seconds. The pause is what lets an emulator
   answer: under a hypervisor every status read is an exit that takes the
   emulator's lock, and a loop of nothing but reads can keep the emulator's
   own completion out for as long as the loop runs. */
#define ATA_POLL_PLAIN  256
#define ATA_PAUSE_LOOPS 10000
#define ATA_POLL_LIMIT  200000

/* How many times a wait that may sleep reads the status first: the
   first sector of a write is ready within these without an interrupt,
   and a DMA command is not, on the emulator or the hardware, so the rest
   of the wait is the sleep, and the wait for a DMA command's or a flush's
   end reads none (`ata_wait_irq`). Each read is an exit under a hypervisor. */
#define ATA_SPIN_BEFORE_SLEEP 8

/* How many times a data port sequence finds the drive idle without the
   channel's lock and busy again under it, a command issued between the
   two, before it waits under the lock, where none can come between
   (`ata_lock_idle`). */
#define ATA_IDLE_TRIES 16

/* A sleeping wait's bound in ticks, thirty seconds, the AHCI and
   NVMe drivers' bound with interrupts on and Linux's ATA command timeout:
   an emulator completes a write through its host's file, and on a loaded
   host one write can take longer than five seconds. */
#define ATA_WAIT_TICKS MS_TO_TICKS(30000)

/* The most that one look at the drive counts toward the bound, a second.
   The looks come with the ticks, but the clock of a guest that stood, or
   whose host slept, moves on by minutes at once, in which the drive could
   not answer. */
#define ATA_LOOK_TICKS MS_TO_TICKS(1000)

/* The channels' interrupt lines and the vectors the router gives them. */
#define ATA_IRQ_PRIMARY   14
#define ATA_IRQ_SECONDARY 15
#define ATA_VECTOR_BASE   32

/* The IDE controller class, and the prog-if bits that say a channel is in
   native mode, with its ports in the base address registers. */
#define PCI_CLASS_STORAGE           0x01
#define PCI_SUBCLASS_IDE            0x01
#define ATA_PROGIF_PRIMARY_NATIVE   0x01
#define ATA_PROGIF_SECONDARY_NATIVE 0x04

/*
 * `lock` covers the channel's registers, command and control block and bus
 * master alike, and `owner`, `sleepers`, `sleep_from`, `end`, `moving`,
 * `silent`, `marked`, `selected`, `flushing`, `ticks`, `seen`, `irqs` and each
 * drive's `cached`; the descriptor and the bounce buffer are the owner's. It
 * comes before any wait queue's lock, as proc/Readme.md's row 10 puts a
 * device's spinlock before row 11's, and is never taken under one: `wq_wait`
 * tests a sleeper's condition after it lets its queue's lock go
 * (proc/wait_queue.c), and a wake of `wq` comes after this lock is given back.
 * The drivers' counters' lock is taken under it.
 */
struct ata_channel {
    struct spinlock lock;
    uint16_t io;   /* the command block */
    uint16_t ctrl; /* the control block: alternate status and device control */
    const char *name;
    uint8_t irq;
    wait_queue_t wq;            /* sleepers waiting for the drive's status */
    volatile uint32_t ticks;    /* counted by ata_tick, the sleeping wait's clock */
    uint32_t seen;              /* `kernel_ticks` when `ata_tick` last counted `ticks` */
    uint32_t irqs;              /* interrupts that looked at the drive on this channel */
    int owner;                  /* 1 while a caller owns the channel */
    int sleepers;               /* callers asleep for a command, for the tick's count */
    uint32_t sleep_from;        /* `ata_clock` when `sleepers` last rose from 0 */
    int end;                    /* how the owner's last command ended (`ATA_END_`) */
    int moving;                 /* 1 from the bus master's start for it to its end */
    int silent;                 /* the drive was not idle for a whole wait after a reset,
                                   and no look has found it idle since */
    int marked;                 /* the registers show a start's signature by the driver's
                                   doing: a reset, or the last command's own values */
    struct ata_drive *selected; /* the drive the drive register last named */
    struct ata_drive *flushing; /* the drive whose flush is the owner's command, or NULL */
    uint16_t bm;                /* the bus master's first port, or 0 for none */
    /* The descriptor, aligned to its size, and the bounce buffer, aligned
       to its own so it lies in one 64 KiB region; both in the image's .bss,
       below 4 GiB, and the controller is given `virt_to_phys` of each. */
    struct ata_prd prd __attribute__((aligned(8)));
    uint8_t bounce[ATA_BOUNCE_BYTES] __attribute__((aligned(ATA_BOUNCE_ALIGN)));
};

/* What the first look at the idle drive after the owner's command found: none
   yet, or that it ended well, or with ERR, DF or the bus master's error. The
   bits a later look finds may be those of a command that a caller without the
   channel ran since. */
#define ATA_END_NONE   0
#define ATA_END_GOOD   1
#define ATA_END_FAILED 2

/* A sleeping wait: the channel, what the status must show (`ATA_WANT_`),
   the channel's clock (`ata_clock`) at the last look at the drive, or when
   the wait began, the ticks waited, of which a look counts `ATA_LOOK_TICKS`
   at most, and the answer, 0 or `-EIO`. */
struct ata_wait {
    struct ata_channel *ch;
    int want;
    uint32_t looked;
    uint32_t waited;
    int rc;
};

/* What a wait is for: the drive not busy; ready, at the end of the command of
   a caller that keeps the channel's lock; with a sector to move; idle, with no
   command in any phase; or at the end of the owner's command
   (`ata_status_done`). */
#define ATA_WANT_NOT_BUSY 0
#define ATA_WANT_READY    1
#define ATA_WANT_DATA     2
#define ATA_WANT_IDLE     3
#define ATA_WANT_END      4

struct ata_drive {
    struct ata_channel *channel;
    int slave;
    int lba48;
    int dma;    /* the drive does DMA and its channel has a bus master */
    int cached; /* it was given a write that no flush has put on the medium */
    uint64_t sectors;
    int present;
    block_device_t dev;
};

/* Zero until `ata_init` gives each channel its legacy ports, name and line:
   an initializer would put the bounce buffers in .data, and their 128 KiB of
   zeros, with the padding their alignment takes, in the kernel file. */
static struct ata_channel channels[2];
static const struct {
    uint16_t io, ctrl;
    const char *name;
    uint8_t irq;
} ata_legacy[2] = {{0x1F0, 0x3F6, "primary", ATA_IRQ_PRIMARY},
                   {0x170, 0x376, "secondary", ATA_IRQ_SECONDARY}};
static struct ata_drive drives[4];

static int ata_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer);
static int ata_write(block_device_t *device, uint64_t lba, uint32_t count, const void *buffer);

/**
 * Issue `command` to the drive selected on `ch` when the disk policy allows
 * it, and count it for `/proc/disk`. Returns 1 when it was issued, 0 when the
 * policy does not allow it. The channel's lock is held, but at the probe.
 */
static int ata_command(const struct ata_channel *ch, uint8_t command)
{
    if (!diskcmd_allowed(command)) {
        klog(KLOG_WARN, "ata", "refused: command 0x%X: %s", (unsigned)command,
             diskcmd_policy_banner);
        return 0;
    }
    block_count_command();
    if (command == ATA_CMD_FLUSH || command == ATA_CMD_FLUSH_EXT) {
        block_count_flush();
    }
    ata_io->out8(ch->io + ATA_REG_STATUS, command);
    return 1;
}

/** The 400 ns a drive needs after a select or a command before its status
 * means anything: one read of the alternate status register, which pushes
 * the writes before it to the drive, and a microsecond's wait, as libata's
 * `ata_sff_pause` reads it once and waits 400 ns (drivers/ata/
 * libata-sff.c). Four reads were the classic pause; under a hypervisor each
 * is an exit to the emulator, where the wait is none. */
static void ata_settle(const struct ata_channel *ch)
{
    ata_io->in8(ch->ctrl);
    k_udelay(1);
}

/**
 * Read the drive's status for one look at channel `ch`, and into `*bm` the bus
 * master's, ATA_BM_INTR when the look is not for the end of its transfer.
 *
 * A read of the status register takes back the drive's interrupt request. One
 * that came as the drive ended a transfer could take it before the bus master
 * has noted it, and the note would never come. So until it is there the status
 * is read from the control block, which leaves the request as it is, and the
 * register only after it, as `ata_bmdma_port_intr` does (drivers/ata/
 * libata-sff.c). The channel's lock is held, but at the probe.
 */
static uint8_t ata_look(const struct ata_channel *ch, uint8_t *bm)
{
    *bm = ATA_BM_INTR;
    if (ch->moving && ch->end == ATA_END_NONE) {
        uint8_t status = ata_io->in8(ch->ctrl);

        if (status & (ATA_SR_BSY | ATA_SR_DRQ)) {
            return status; /* not ended, or with an error, which needs no note */
        }
        *bm = ata_io->in8(ch->bm + ATA_BM_STATUS);
        if (!(*bm & ATA_BM_INTR)) {
            return status;
        }
    }
    return ata_io->in8(ch->io + ATA_REG_STATUS);
}

/** Whether the registers of the drive selected on `ch`, which is idle, show
 * that it has started since the driver last wrote them. The error register is
 * read first, and the others only when it has a start's code, which a command
 * that ended well does not leave. The channel's lock is held. */
static int ata_shows_start(const struct ata_channel *ch)
{
    return !ch->marked && ATA_START_PASSED(ata_io->in8(ch->io + ATA_REG_ERROR)) &&
           ata_io->in8(ch->io + ATA_REG_SECCOUNT) == ATA_START_COUNT &&
           ata_io->in8(ch->io + ATA_REG_LBA_LOW) == ATA_START_LBA &&
           ata_io->in8(ch->io + ATA_REG_LBA_MID) == 0 &&
           ata_io->in8(ch->io + ATA_REG_LBA_HIGH) == 0;
}

/** The drive `d` has started again by itself, and the writes in its cache are
 * gone: count that for whoever wrote them (`restarts` in block.h). The
 * channel's lock is held. */
static void ata_started_again(struct ata_drive *d)
{
    d->cached = 0;
    d->dev.restarts++;
    klog(KLOG_ERR, "ata", "%s %s: started again by itself: the writes in its cache are lost",
         d->channel->name, d->slave ? "slave" : "master");
}

/** Judge the end of a flush of `d` that its status calls a good one: 0 with
 * every write before it on the medium, or -EIO from a drive that started again
 * meanwhile. The channel's lock is held, and nothing was issued since. */
static int ata_flush_judge(struct ata_drive *d)
{
    if (ata_shows_start(d->channel)) {
        ata_started_again(d);
        return -EIO;
    }
    d->cached = 0;
    return 0;
}

/**
 * Read the status once and say whether a wait for `want` is over. Returns
 * 1 with `*rc` set, 0 or `-EIO`, when it is, and 0 while the drive is
 * still busy or, for a wait for data, has none yet.
 *
 * A wait for idle ends only with no command in any phase: a drive in a data
 * phase, PIO or DMA, shows DRQ with BSY clear, and a command written to it
 * then is ignored or, worse, answered with the other command's data. The
 * error bits an idle drive shows do not fail that wait: the first look after
 * the owner's command notes them in `end` for the owner, since the command
 * written next clears them and may leave its own. A wait for the owner's end
 * answers what that look noted, or is that look. A command has ended well only
 * with DRDY set, as libata's `ata_ok` asks (include/linux/ata.h): a drive
 * that has gone leaves a bus that can read as 0, with no error bit. A transfer
 * of the bus master's has ended well only with the interrupt noted there too,
 * as `ata_bmdma_port_intr` asks (drivers/ata/libata-sff.c): that bit says that
 * the drive ended it and that all of it is in memory, where a drive that
 * started again by itself is idle and ready with nothing moved. A flush has
 * ended well only when the drive has not started since (`ata_flush_judge`). The
 * channel's lock is held, but at the probe.
 */
static int ata_status_done(struct ata_channel *ch, int want, int *rc)
{
    uint8_t bm, status = ata_look(ch, &bm);
    int failed = (status & (ATA_SR_ERR | ATA_SR_DF)) != 0;
    int good = !failed && (status & ATA_SR_RDY);

    block_count_poll();
    if (status & ATA_SR_BSY) {
        return 0;
    }
    if (want == ATA_WANT_NOT_BUSY) {
        *rc = 0;
        return 1;
    }
    if (want == ATA_WANT_IDLE || want == ATA_WANT_END) {
        if ((status & ATA_SR_DRQ) && !(failed && want == ATA_WANT_END)) {
            return 0;
        }
        if (ch->end == ATA_END_NONE) {
            if (good && !(bm & (ATA_BM_INTR | ATA_BM_ERROR))) {
                return 0;
            }
            ch->end = good && !(bm & ATA_BM_ERROR) &&
                              (!ch->flushing || ata_flush_judge(ch->flushing) == 0)
                          ? ATA_END_GOOD
                          : ATA_END_FAILED;
        }
        *rc = want == ATA_WANT_END && ch->end == ATA_END_FAILED ? -EIO : 0;
        return 1;
    }
    if (failed) {
        *rc = -EIO;
        return 1;
    }
    if (want == ATA_WANT_DATA) {
        if (status & ATA_SR_DRQ) {
            *rc = 0;
            return 1;
        }
        return 0;
    }
    if (status & ATA_SR_DRQ) {
        return 0;
    }
    *rc = good ? 0 : -EIO;
    return 1;
}

/* Whether interrupts are on: the processor's answer, or a host test's,
   whose `kirq_save` is a stand-in that reads no register. */
#ifdef ATA_HOSTTEST
int ata_hosttest_interrupts_on(void);
#define ata_interrupts_on ata_hosttest_interrupts_on
#else
#define ata_interrupts_on kirq_enabled
#endif

/**
 * Whether a wait here may sleep: interrupts on, inside a system call, and
 * the scheduler running. A shutdown stops the scheduler before it flushes
 * the root, and a wait then for another process, the channel's owner or
 * the tick, would never end, since nothing runs it.
 */
static int ata_can_sleep(void)
{
    return ata_interrupts_on() && proc_in_syscall() && sched_is_enabled();
}

/** Count a sleep for the drive or the channel in the caller's `disk_waits`,
 * by which a sleeping lock held across it is recorded (fs/sleeplock.h). */
static void ata_count_wait(void)
{
    if (current_proc) {
        current_proc->disk_waits++;
    }
}

/** The condition a caller waiting for the channel waits on: no owner. */
static int ata_free(void *arg)
{
    return ((struct ata_channel *)arg)->owner == 0;
}

/** Take `ch`'s lock with interrupts off and return the state
 * `ata_unlock` puts back. */
static uint32_t ata_lock(struct ata_channel *ch)
{
    return spin_lock_irqsave(&ch->lock);
}

/** Give back `ch`'s lock, and wake its sleepers, whose test of the status
 * may have found the lock held (`ata_wait_cond`). */
static void ata_unlock(struct ata_channel *ch, uint32_t flags)
{
    spin_unlock_irqrestore(&ch->lock, flags);
    sched_mb(); /* the release before the read of the queue (`wq_wait`) */
    if (wq_active(&ch->wq)) {
        wq_wake_all(&ch->wq);
    }
}

/**
 * Take the channel for one command sequence. A caller that can sleep waits
 * on the channel's queue until no one owns it, which counts in its
 * `disk_waits` as a wait for the disk (proc/process.h), and tries again,
 * since a caller on another processor may take it first. Returns 1 with the
 * channel owned, or 0 when another owns it, as it may for a caller that
 * cannot sleep, who then waits for the drive alone and uses the data port.
 */
static int ata_acquire(struct ata_channel *ch)
{
    for (;;) {
        uint32_t flags = ata_lock(ch);

        if (!ch->owner) {
            ch->owner = 1;
            spin_unlock_irqrestore(&ch->lock, flags);
            return 1;
        }
        /* The owner's sleeping test may have found the lock held here. */
        ata_unlock(ch, flags);
        if (!ata_can_sleep()) {
            return 0;
        }
        wq_wait_event_nointr(&ch->wq, ata_free, ch);
        ata_count_wait();
    }
}

/** Give up the channel and wake the callers waiting for it. */
static void ata_release(struct ata_channel *ch)
{
    uint32_t flags = spin_lock_irqsave(&ch->lock);

    ch->owner = 0;
    spin_unlock_irqrestore(&ch->lock, flags);
    wq_wake_all(&ch->wq);
}

/**
 * The clock of channel `ch` as it stands now: its `ticks` and the ticks
 * `kernel_ticks` has counted since `ata_tick` last counted them, which a tick
 * that found this lock held left out. The channel's lock is held, which the
 * tick takes to change both.
 */
static uint32_t ata_clock(const struct ata_channel *ch)
{
    return ch->ticks + ((uint32_t)kernel_ticks - ch->seen);
}

/**
 * The channel's lock is held. Count toward `disk-wait-ticks` the ticks the last
 * sleeper of channel `ch`, waking now, slept since `ata_tick` last counted
 * them: from the later of `sleep_from` and that call to the clock now,
 * which the next call, finding no sleeper, would leave out.
 */
static void ata_count_rest(const struct ata_channel *ch)
{
    uint32_t from = (int32_t)(ch->sleep_from - ch->ticks) > 0 ? ch->sleep_from : ch->ticks;
    uint32_t now = ata_clock(ch);

    if ((int32_t)(now - from) > 0) {
        block_count_wait_ticks(now - from);
    }
}

/**
 * The sleeping wait's condition: the status says the wait is over, or the
 * clock says it has lasted long enough to be a drive that never answers.
 * Both are read under the channel's lock, taken only if it is free, since
 * the sleeper is marked blocked here: a data port sequence holding it wakes
 * the sleepers when it lets it go (`ata_unlock`), and the tick wakes them
 * too.
 */
static int ata_wait_cond(void *arg)
{
    struct ata_wait *w = arg;
    struct ata_channel *ch = w->ch;
    uint32_t flags = kirq_save();
    uint32_t now, passed;
    unsigned status, bm;
    int expired;

    if (!spin_trylock(&ch->lock)) {
        kirq_restore(flags);
        return 0;
    }
    if (ata_status_done(ch, w->want, &w->rc)) {
        spin_unlock(&ch->lock);
        kirq_restore(flags);
        return 1;
    }
    now = ata_clock(ch);
    passed = now - w->looked;
    w->looked = now;
    w->waited += passed < ATA_LOOK_TICKS ? passed : ATA_LOOK_TICKS;
    expired = w->waited > ATA_WAIT_TICKS;
    status = expired ? (unsigned)ata_io->in8(ch->io + ATA_REG_STATUS) : 0u;
    bm = expired && ch->bm ? (unsigned)ata_io->in8(ch->bm + ATA_BM_STATUS) : 0u;
    spin_unlock(&ch->lock);
    kirq_restore(flags);
    if (!expired) {
        return 0;
    }
    klog(KLOG_WARN, "ata", "%s: no answer in %d ticks: status 0x%X, bus master 0x%X, want %d",
         ch->name, (int)ATA_WAIT_TICKS, status, bm, w->want);
    w->rc = -EIO;
    return 1;
}

/** Read the status once for a wait for `want`, as `ata_status_done`, under
 * the channel's lock unless the caller holds it already (`held`). */
static int ata_status_poll(struct ata_channel *ch, int want, int *rc, int held)
{
    uint32_t flags;
    int done;

    if (held) {
        return ata_status_done(ch, want, rc);
    }
    flags = spin_lock_irqsave(&ch->lock);
    done = ata_status_done(ch, want, rc);
    spin_unlock_irqrestore(&ch->lock, flags);
    return done;
}

/**
 * Stay off the device for a while, without touching a timer either:
 * `ATA_PAUSE_LOOPS` `pause` instructions. A host test, whose host may not be
 * an x86, gives `ata_hosttest_paused` instead, its model of an emulator whose
 * completion arrives while the driver is off the device.
 */
static void ata_pause(void)
{
#ifdef ATA_HOSTTEST
    void ata_hosttest_paused(void);

    ata_hosttest_paused();
#else
    uint32_t n;

    for (n = 0; n < ATA_PAUSE_LOOPS; n++) {
        __asm__ __volatile__("pause");
    }
#endif
}

/**
 * Wait until the drive's status shows `want`; an error, or a drive that
 * never answers, is `-EIO`. `spins` polls first, then a sleep on the
 * channel's queue where sleeping is allowed, which counts in the caller's
 * `disk_waits` (proc/process.h), and a polled wait where it is not, whose
 * reads past the first few hundred are each preceded by a pause off the
 * device. A polled wait that gives up says so, since the caller's answer
 * to it may be a panic with no record of its own, with the status of the
 * control block, since another's DMA may be about to end. A caller that holds
 * the channel's lock (`held`), a data port sequence, polls under it with
 * interrupts off, for its own command's sectors and end, or for the idle drive
 * when `ata_lock_idle` has run out of tries; any other reads the status under
 * the lock, taken for each read, and sleeps without it.
 */
static int ata_wait_spun(struct ata_channel *ch, int want, int held, int spins)
{
    struct ata_wait w;
    uint32_t flags = 0;
    unsigned status, bm;
    int spin, rc;

    for (spin = 0; spin < spins; spin++) {
        if (ata_status_poll(ch, want, &rc, held)) {
            return rc;
        }
    }
    if (held || !ata_can_sleep()) {
        for (spin = 0; spin < ATA_POLL_PLAIN; spin++) {
            if (ata_status_poll(ch, want, &rc, held)) {
                return rc;
            }
        }
        for (spin = 0; spin < ATA_POLL_LIMIT; spin++) {
            ata_pause();
            if (ata_status_poll(ch, want, &rc, held)) {
                return rc;
            }
        }
        if (!held) {
            flags = spin_lock_irqsave(&ch->lock);
        }
        status = (unsigned)ata_io->in8(ch->ctrl);
        bm = ch->bm ? (unsigned)ata_io->in8(ch->bm + ATA_BM_STATUS) : 0u;
        if (!held) {
            spin_unlock_irqrestore(&ch->lock, flags);
        }
        klog(KLOG_ERR, "ata",
             "%s: no answer to a polled wait after %d reads: status 0x%X, bus master 0x%X, want %d",
             ch->name, ATA_POLL_PLAIN + ATA_POLL_LIMIT, status, bm, want);
        return -EIO;
    }
    w.ch = ch;
    w.want = want;
    w.rc = -EIO;
    flags = spin_lock_irqsave(&ch->lock);
    w.looked = ata_clock(ch);
    w.waited = 0;
    if (ch->sleepers++ == 0) {
        ch->sleep_from = w.looked;
    }
    spin_unlock_irqrestore(&ch->lock, flags);
    wq_wait_event_nointr(&ch->wq, ata_wait_cond, &w);
    flags = spin_lock_irqsave(&ch->lock);
    if (--ch->sleepers == 0) {
        ata_count_rest(ch);
    }
    spin_unlock_irqrestore(&ch->lock, flags);
    ata_count_wait();
    return w.rc;
}

/** Wait as `ata_wait_spun` does, after `ATA_SPIN_BEFORE_SLEEP` polls. */
static int ata_wait_for(struct ata_channel *ch, int want, int held)
{
    return ata_wait_spun(ch, want, held, ATA_SPIN_BEFORE_SLEEP);
}

/** Wait for the end of the owner's command that moves nothing through the
 * data port, a bus master transfer or a cache flush, with no poll before
 * the sleep: neither is over within a few reads of the status, and libata
 * reads the status for a DMA or a non-data command only in its interrupt
 * (`ata_bmdma_port_intr`, `__ata_sff_port_intr`, drivers/ata/
 * libata-sff.c). Under a hypervisor each read is an exit that holds the
 * emulator's lock against the completion it waits for. An error is
 * `-EIO`. */
static int ata_wait_irq(struct ata_channel *ch)
{
    return ata_wait_spun(ch, ATA_WANT_END, 0, 0);
}

/** Wait until the drive is not busy; only a drive that never answers is
 * `-EIO`. `held` as `ata_wait_for`. */
static int ata_wait_not_busy(struct ata_channel *ch, int held)
{
    return ata_wait_for(ch, ATA_WANT_NOT_BUSY, held);
}

/**
 * Wait until the drive has no command in any phase. A timeout is `-EIO`.
 * `held` as `ata_wait_for`.
 *
 * This is the wait before a command from a caller that does not own the
 * channel: the owner's command may be in flight, and its data phase, DRQ
 * with BSY clear, is where a second command is ignored or answered with
 * the first one's data. The owner's DMA is issued and started under the
 * channel's lock, so a caller here sees it either not yet issued or
 * running, never issued and waiting for its engine.
 *
 * An idle drive showing ERR or DF ends this wait with success: those bits
 * belong to the command before, and when that was the owner's they are
 * recorded for it (`end`) rather than answered here.
 */
static int ata_wait_idle(struct ata_channel *ch, int held)
{
    return ata_wait_for(ch, ATA_WANT_IDLE, held);
}

/** Wait for the end of the caller's own command, the drive idle with no data
 * pending; an error is `-EIO`, and so is a drive that is not ready, which has
 * gone. `held` as `ata_wait_for`. */
static int ata_wait_ready(struct ata_channel *ch, int held)
{
    return ata_wait_for(ch, ATA_WANT_READY, held);
}

/** Wait until the drive has a sector to move; an error is `-EIO`. The
 * caller holds the channel's lock: only a data port sequence waits for
 * data, but at the probe. */
static int ata_wait_data(struct ata_channel *ch, int held)
{
    return ata_wait_for(ch, ATA_WANT_DATA, held);
}

/**
 * End the caller's own command on `ch`, whose wait failed, and return
 * `-EIO`. `held` says that the caller holds the channel's lock.
 *
 * A drive that shows BSY or DRQ still has the command. In a write's data
 * phase it would ignore the next command and take that one's data for its
 * own sectors once the bus master started again, so the channel is reset, as
 * libata resets a port after a timeout (`ata_sff_error_handler`,
 * `ata_bus_softreset`, drivers/ata/libata-sff.c). The next command waits for
 * the drive to be idle, which ends the reset's own BSY. A drive that is idle,
 * as after a command it failed, is left alone.
 *
 * Only the caller that issued the command may call this, or the owner that
 * waited in vain for the idle drive: a caller without the channel that did
 * so would end the owner's command, which the owner would take for done. The
 * status is read from the control block, which leaves the drive's interrupt
 * request as it is.
 */
static int ata_give_up(struct ata_channel *ch, int held)
{
    uint32_t flags = 0;
    uint8_t status;

    if (!held) {
        flags = ata_lock(ch);
    }
    status = ata_io->in8(ch->ctrl);
    if (status & (ATA_SR_BSY | ATA_SR_DRQ)) {
        ata_io->out8(ch->ctrl, ATA_CTRL_SRST);
        k_udelay(20);
        ata_io->out8(ch->ctrl, 0x00);
        k_udelay(2000); /* the drive may not show BSY before */
        ch->marked = 1;
        klog(KLOG_WARN, "ata", "%s: reset: the drive kept a failed command: status 0x%X", ch->name,
             (unsigned)status);
    }
    if (!held) {
        ata_unlock(ch, flags);
    }
    return -EIO;
}

/**
 * Take `ch`'s lock with the drive idle, for the next command. Returns 0
 * with the lock held and the state `ata_unlock` puts back in `*flags`, or
 * `-EIO`, without the lock, for a drive that never goes idle. `owned` says that
 * the caller owns the channel: no command is in the drive then but one that was
 * given up, so the drive is reset once more and is `silent`, and until a look
 * finds it idle it is not waited for again. The sync of a KRFFS root goes on
 * after a write that failed (`pc_sync`), and would wait thirty seconds for a
 * dead drive at each run of its dirty pages otherwise.
 *
 * The status is read first under the lock, which an idle drive answers
 * at once. A busy one is waited for without the lock, sleeping where the
 * caller can, so a caller that cannot sleep does not keep the owner, back
 * from its DMA, or a caller on another processor spinning for the lock with
 * interrupts off for as long as it polls; the status is then read once more
 * under the lock, since the owner may have issued its next command between
 * the two, and the wait begins again if it did. This is
 * `ata_sff_pio_task`'s order, which busy-waits under the port lock only
 * briefly and lets it go to sleep while BSY persists
 * (drivers/ata/libata-sff.c:1239-1247). After `ATA_IDLE_TRIES` such misses
 * the wait polls under the lock, which bounds it as the polled wait's own
 * bound does.
 */
static int ata_lock_idle(struct ata_channel *ch, uint32_t *flags, int owned)
{
    int tries, rc, held = 0;

    *flags = ata_lock(ch);
    for (tries = 0; !held && !ata_status_done(ch, ATA_WANT_IDLE, &rc); tries++) {
        if (ch->silent) {
            ata_unlock(ch, *flags);
            return -EIO;
        }
        held = tries == ATA_IDLE_TRIES;
        if (!held) {
            ata_unlock(ch, *flags);
        }
        rc = ata_wait_idle(ch, held);
        if (!held) {
            *flags = ata_lock(ch);
        }
        if (rc != 0) {
            if (owned) {
                ch->silent = 1;
                (void)ata_give_up(ch, 1);
                klog(KLOG_ERR, "ata",
                     "%s: no answer: commands fail at once until the drive is idle", ch->name);
            }
            ata_unlock(ch, *flags);
            return -EIO;
        }
    }
    ch->silent = 0;
    return 0;
}

/** Name `d` in the drive register with the bits `more`, and give the drive its
 * 400 ns when it was not the one selected, as libata's `ata_sff_dev_select`
 * does. The channel's lock is held, but at the probe. */
static void ata_select(struct ata_drive *d, uint8_t more)
{
    struct ata_channel *ch = d->channel;

    ata_io->out8(ch->io + ATA_REG_DRIVE,
                 (uint8_t)(ATA_DRIVE_SELECT | (d->slave ? ATA_DRIVE_SLAVE : 0) | more));
    if (ch->selected != d) {
        ch->selected = d;
        ata_settle(ch);
    }
}

/**
 * Look whether a drive of `ch` with writes in its cache has started again by
 * itself (`ata_started_again`), before the next command's registers, which both
 * drives take, are written over what tells it. A drive that is still busy with
 * its start takes no register, and is found by the next look. The channel's
 * lock is held and the drive selected is idle; another may be selected after.
 */
static void ata_look_starts(struct ata_channel *ch)
{
    struct ata_drive *d = &drives[2 * (ch - channels)];
    int s;

    for (s = 0; s < 2; s++, d++) {
        if (!d->cached) {
            continue;
        }
        if (ch->selected != d) {
            ata_select(d, 0);
            if (ata_io->in8(ch->ctrl) & (ATA_SR_BSY | ATA_SR_DRQ)) {
                continue;
            }
        }
        if (ata_shows_start(ch)) {
            ata_started_again(d);
        }
    }
}

/** How often `d` has started again by itself with writes in its cache, by a
 * look now, for a write that is to tell its own loss from one before it. The
 * caller owns the channel when `owned`. */
static uint32_t ata_starts_now(struct ata_drive *d, int owned)
{
    uint32_t flags, starts;

    if (!d->cached || ata_lock_idle(d->channel, &flags, owned) != 0) {
        return d->dev.restarts;
    }
    ata_look_starts(d->channel);
    starts = d->dev.restarts;
    ata_unlock(d->channel, flags);
    return starts;
}

/**
 * The channel's interrupt, which runs as libata's `__ata_sff_interrupt` runs
 * under the host's lock alone (drivers/ata/libata-sff.c:1461-1471): reading the
 * status register clears the drive's interrupt request, and the sleepers
 * re-read it themselves. The interrupt may be an older command's, held while
 * interrupts were off, so during a DMA the register is left alone until the bus
 * master has noted the end (`ata_look`). The status is read only when the
 * channel's lock is free: a holder is reading it already, in a data port
 * sequence that may last seconds, and the interrupt does not wait for that.
 */
static void ata_irq(isr_params_t *params)
{
    struct ata_channel *ch = &channels[params->vector == ATA_VECTOR_BASE + ATA_IRQ_PRIMARY ? 0 : 1];
    uint8_t bm;

    if (spin_trylock(&ch->lock)) {
        (void)ata_look(ch, &bm);
        ch->irqs++;
        spin_unlock(&ch->lock);
    }
    wq_wake_all(&ch->wq);
}

/**
 * A woken sleeper reads the status again, which ends a wait for an interrupt
 * the drive never raised, the first sector of a write among them. A channel
 * with sleepers counts toward `disk-wait-ticks` of `/proc/disk` here, since
 * this driver's transfers take no request of the block layer, which counts
 * the ticks its requests wait. Both count the ticks since the channel's
 * last count (`seen`), since the boot processor's tick calls this only while
 * a transfer waits (`timer_own_work`, kernel.c) and leaves a channel whose
 * lock is held to the next call, but no more than have passed since the
 * channel's sleepers began (`sleep_from`); the last sleeper to wake counts
 * the ticks since that count (`ata_count_rest`).
 */
void ata_tick(void)
{
    uint32_t now = (uint32_t)kernel_ticks;
    int c;

    for (c = 0; c < 2; c++) {
        struct ata_channel *ch = &channels[c];
        uint32_t flags = kirq_save(), passed;
        int32_t slept;

        if (!spin_trylock(&ch->lock)) {
            kirq_restore(flags);
            continue;
        }
        passed = now - ch->seen;
        ch->ticks += passed;
        ch->seen = now;
        slept = (int32_t)(ch->ticks - ch->sleep_from);
        if (ch->sleepers > 0 && slept > 0) {
            block_count_wait_ticks((uint32_t)slept < passed ? (uint32_t)slept : passed);
        }
        spin_unlock(&ch->lock);
        kirq_restore(flags);
    }
    for (c = 0; c < 2; c++) {
        struct ata_channel *ch = &channels[c];

        if (wq_active(&ch->wq)) {
            wq_wake_all(&ch->wq);
        }
    }
}

/**
 * Judge the end of the owner's command, whose wait answered `rc`, with the
 * channel's lock held since the owner woke: 0, or `-EIO`, with a command that
 * failed ended (`ata_give_up`). A caller without the channel may have run a
 * command of its own while the owner slept, which cleared the error bits of
 * this one or left its own, so the wait goes by the first look since this
 * command was issued (`end`), whoever made it.
 */
static int ata_owner_end(struct ata_channel *ch, int rc)
{
    return rc != 0 ? ata_give_up(ch, 1) : 0;
}

/**
 * Select `d` and program `count` sectors from `lba`, in the 28-bit form
 * when the range lies below 2^28 and the 48-bit form otherwise. Returns
 * the read or write command to issue for that form, 0 or 1 for `write`,
 * through the data port or, for `dma`, through the bus master. The 48-bit
 * form puts no address bits in the drive register. What the registers tell of a
 * start is read first (`ata_look_starts`). A command of one sector at an
 * address that ends in 1 leaves in them what a start leaves, which then tells
 * nothing until the next one (`marked`).
 */
static uint8_t ata_program(struct ata_drive *d, uint64_t lba, uint32_t count, int write, int dma)
{
    struct ata_channel *ch = d->channel;

    ata_look_starts(ch);
    ch->marked = (uint8_t)count == ATA_START_COUNT && (lba & 0xFFFFFFu) == ATA_START_LBA;
    if (write) {
        d->cached = 1;
    }
    if (lba + count <= ATA_LBA28_SECTORS) {
        ata_select(d, (uint8_t)(ATA_DRIVE_LBA | ((lba >> 24) & 0x0F)));
        ata_io->out8(ch->io + ATA_REG_SECCOUNT,
                     count == ATA_MAX_SECTORS_PER_CMD ? 0 : (uint8_t)count);
        ata_io->out8(ch->io + ATA_REG_LBA_LOW, (uint8_t)lba);
        ata_io->out8(ch->io + ATA_REG_LBA_MID, (uint8_t)(lba >> 8));
        ata_io->out8(ch->io + ATA_REG_LBA_HIGH, (uint8_t)(lba >> 16));
        if (dma) {
            return write ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA;
        }
        return write ? ATA_CMD_WRITE : ATA_CMD_READ;
    }
    /* The 48-bit form writes each register twice, the high byte first. */
    ata_select(d, ATA_DRIVE_LBA);
    ata_io->out8(ch->io + ATA_REG_SECCOUNT, (uint8_t)(count >> 8));
    ata_io->out8(ch->io + ATA_REG_LBA_LOW, (uint8_t)(lba >> 24));
    ata_io->out8(ch->io + ATA_REG_LBA_MID, (uint8_t)(lba >> 32));
    ata_io->out8(ch->io + ATA_REG_LBA_HIGH, (uint8_t)(lba >> 40));
    ata_io->out8(ch->io + ATA_REG_SECCOUNT, (uint8_t)count);
    ata_io->out8(ch->io + ATA_REG_LBA_LOW, (uint8_t)lba);
    ata_io->out8(ch->io + ATA_REG_LBA_MID, (uint8_t)(lba >> 8));
    ata_io->out8(ch->io + ATA_REG_LBA_HIGH, (uint8_t)(lba >> 16));
    if (dma) {
        return write ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT;
    }
    return write ? ATA_CMD_WRITE_EXT : ATA_CMD_READ_EXT;
}

/**
 * Move `count` sectors at `lba` through the bus master, one command and
 * one completion: a write's bytes from `src` copied into the bounce buffer
 * first, the descriptor written, the direction set, the command issued, the
 * engine started, the drive waited for, and a read's bytes copied out to
 * `dst` after. `count` is at most ATA_CMD_SECTORS, the bounce's size, and the
 * caller owns the channel. Returns 0, `-EIO` for a transfer the drive or the
 * bus master reported failed, or for a read the disk policy does not allow,
 * and `-EPERM` for a write it does not allow.
 *
 * The bus master is programmed, the command issued and the engine started
 * under the channel's lock: a drive that has the command and not the engine
 * shows DRQ and waits, and a caller that cannot sleep, arriving between the
 * two, on this processor or another, would wait for that DRQ to clear until
 * its bound and then fail. The drive is found idle in the same hold, DRQ clear
 * as well as BSY (`ata_lock_idle`), and a command that failed is ended before
 * the lock is given back (`ata_owner_end`), since a drive still in an older
 * command's data phase would move this one's bytes to that one's sectors.
 */
static int ata_dma_transfer(struct ata_drive *d, uint64_t lba, uint32_t count, const void *src,
                            void *dst)
{
    int write = src != NULL;
    struct ata_channel *ch = d->channel;
    uint32_t bytes = count * BLOCK_SECTOR_SIZE;
    uint32_t flags;
    int rc;

    if (count > ATA_CMD_SECTORS) {
        return -EIO;
    }
    if (write) {
        k_memcpy(ch->bounce, src, bytes);
    }
    ch->prd.phys = (uint32_t)virt_to_phys(ch->bounce);
    ch->prd.bytes = (uint16_t)bytes;
    ch->prd.flags = ATA_PRD_EOT;
    if (ata_lock_idle(ch, &flags, 1) != 0) {
        return -EIO;
    }
    ata_io->out8(ch->bm + ATA_BM_CMD, 0);
    ata_io->out8(ch->bm + ATA_BM_STATUS, ATA_BM_ERROR | ATA_BM_INTR);
    ata_io->out32(ch->bm + ATA_BM_PRD, (uint32_t)virt_to_phys(&ch->prd));
    ata_io->out8(ch->bm + ATA_BM_CMD, write ? 0 : ATA_BM_READ);
    ch->end = ATA_END_NONE;
    if (!ata_command(ch, ata_program(d, lba, count, write, 1))) {
        spin_unlock_irqrestore(&ch->lock, flags);
        return write ? -EPERM : -EIO;
    }
    ata_settle(ch);
    ata_io->out8(ch->bm + ATA_BM_CMD, (uint8_t)((write ? 0 : ATA_BM_READ) | ATA_BM_START));
    ch->moving = 1;
    spin_unlock_irqrestore(&ch->lock, flags);
    rc = ata_wait_irq(ch);
    flags = spin_lock_irqsave(&ch->lock);
    ch->moving = 0;
    ata_io->out8(ch->bm + ATA_BM_CMD, 0);
    ata_io->out8(ch->bm + ATA_BM_STATUS, ATA_BM_ERROR | ATA_BM_INTR);
    rc = ata_owner_end(ch, rc);
    spin_unlock_irqrestore(&ch->lock, flags);
    if (rc != 0) {
        return rc;
    }
    if (!write) {
        k_memcpy(dst, ch->bounce, bytes);
    }
    return 0;
}

/**
 * Read `count` sectors at `lba` into `buffer`, in commands of at most
 * `ATA_CMD_SECTORS`: through the bus master when the drive does DMA and the
 * caller owns the channel (`owned`), and through the data port otherwise.
 * Returns 0 or `-EIO`.
 *
 * The data port's sequence runs under the channel's lock, whoever the
 * caller is, from the idle drive `ata_lock_idle` finds to its last sector:
 * a command left in its data phase while another caller ran, on this
 * processor or another, would hand that caller its sectors. After each sector
 * the drive has its 400 ns (`ata_settle`), as after a command: until then the
 * status may still show the DRQ of the sector just moved, and the next one
 * would be read, or written, before the drive has it ready. The status is read
 * once more after the last sector, as libata reads it at the end of every
 * command (`ata_sff_hsm_move`, drivers/ata/libata-sff.c), since a drive that
 * went while the sector was moved left the bus's own value in its place.
 */
static int ata_read_on(struct ata_drive *d, uint64_t lba, uint32_t count, void *buffer, int owned)
{
    struct ata_channel *ch = d->channel;
    uint8_t *out = (uint8_t *)buffer;
    uint32_t flags;

    while (count > 0) {
        uint32_t chunk = count > ATA_CMD_SECTORS ? ATA_CMD_SECTORS : count;
        uint32_t i;
        int rc = 0;

        if (d->dma && owned) {
            rc = ata_dma_transfer(d, lba, chunk, NULL, out);
            if (rc != 0) {
                return rc;
            }
            out += chunk * BLOCK_SECTOR_SIZE;
            lba += chunk;
            count -= chunk;
            continue;
        }
        if (ata_lock_idle(ch, &flags, owned) != 0) {
            return -EIO;
        }
        if (!ata_command(ch, ata_program(d, lba, chunk, 0, 0))) {
            ata_unlock(ch, flags);
            return -EIO;
        }
        ata_settle(ch);
        for (i = 0; i < chunk && rc == 0; ++i) {
            rc = ata_wait_data(ch, 1);
            if (rc == 0) {
                ata_io->ins16(ch->io + ATA_REG_DATA, out, ATA_WORDS_PER_SECTOR);
                ata_settle(ch);
                out += BLOCK_SECTOR_SIZE;
            }
        }
        if (rc == 0) {
            rc = ata_wait_ready(ch, 1);
        }
        if (rc != 0) {
            rc = ata_give_up(ch, 1);
        }
        ata_unlock(ch, flags);
        if (rc != 0) {
            return rc;
        }
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

/**
 * The device's `read`: whole sectors, from any context, owning the channel
 * where the caller can sleep for it. Returns 0, or `-EIO` for a range past
 * the disk or a failed transfer.
 */
static int ata_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer)
{
    struct ata_drive *d = (struct ata_drive *)device->drvdata;
    int owned, rc;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba) {
        return -EIO;
    }
    owned = ata_acquire(d->channel);
    rc = ata_read_on(d, lba, count, buffer, owned);
    if (owned) {
        ata_release(d->channel);
    }
    return rc;
}

/** Select `d` and issue the flush of its cache, with zeroes in the registers
 * that a start writes its signature in, which the command does not read, as
 * `ata_identify` leaves them. The channel's lock is held and the drive is idle.
 * Returns 0, or `-EPERM` when the disk policy does not allow the flush. */
static int ata_flush_issue(struct ata_drive *d)
{
    struct ata_channel *ch = d->channel;

    ata_look_starts(ch);
    ata_select(d, 0);
    ata_settle(ch);
    ata_io->out8(ch->io + ATA_REG_SECCOUNT, 0);
    ata_io->out8(ch->io + ATA_REG_LBA_LOW, 0);
    ata_io->out8(ch->io + ATA_REG_LBA_MID, 0);
    ata_io->out8(ch->io + ATA_REG_LBA_HIGH, 0);
    ch->marked = 0;
    if (!ata_command(ch, d->lba48 ? ATA_CMD_FLUSH_EXT : ATA_CMD_FLUSH)) {
        return -EPERM;
    }
    ata_settle(ch);
    return 0;
}

/**
 * Flush `d`'s cache, behind any command on its channel, once the drive is
 * found idle (`ata_lock_idle`): the owner (`owned`) lets the channel's lock go
 * for the wait and judges the end as a DMA command's (`ata_owner_end`); a
 * caller without the channel holds the lock to the flush's end. Returns 0,
 * `-EIO`, or `-EPERM` when the disk policy does not allow the flush. `starts`
 * is `d`'s count of restarts before the writes the flush is for: one since then
 * has lost some of them, and is `-EIO` too, whenever it was found.
 */
static int ata_flush_on(struct ata_drive *d, int owned, uint32_t starts)
{
    struct ata_channel *ch = d->channel;
    uint32_t flags;
    int rc;

    if (ata_lock_idle(ch, &flags, owned) != 0) {
        return -EIO;
    }
    if (owned) {
        ch->end = ATA_END_NONE;
        rc = ata_flush_issue(d);
        ch->flushing = rc == 0 ? d : NULL;
        ata_unlock(ch, flags);
        if (rc != 0) {
            return rc;
        }
        rc = ata_wait_irq(ch);
        flags = ata_lock(ch);
        ch->flushing = NULL;
        rc = ata_owner_end(ch, rc);
    } else {
        rc = ata_flush_issue(d);
        if (rc == 0) {
            rc = ata_wait_ready(ch, 1) != 0 ? ata_give_up(ch, 1) : ata_flush_judge(d);
        }
    }
    if (rc == 0 && d->dev.restarts != starts) {
        rc = -EIO;
    }
    ata_unlock(ch, flags);
    return rc;
}

/**
 * Write `count` sectors at `lba` from `buffer` as `ata_read_on` reads them,
 * and then, with `flush`, flush the drive's cache once, after the last
 * command. Returns 0, `-EIO`, or `-EPERM` when the disk policy does not
 * allow the write or the flush. A write that fails part way has had no
 * flush, and promises nothing of the sectors it did move. A drive that starts
 * again by itself between the first command and the flush's end fails it.
 *
 * The flush waits for the drive to be idle first, so a caller without the
 * channel flushes behind the owner's command and not into it; and it selects
 * its drive again, since that caller may have selected the other one. The
 * owner issues it under the channel's lock and sleeps for it without; a
 * caller without the channel holds the lock from the idle drive to the
 * flush's end, as it does for the data port.
 */
static int ata_write_on(struct ata_drive *d, uint64_t lba, uint32_t count, const void *buffer,
                        int owned, int flush)
{
    struct ata_channel *ch = d->channel;
    const uint8_t *in = (const uint8_t *)buffer;
    uint32_t flags, starts = flush ? ata_starts_now(d, owned) : 0;

    while (count > 0) {
        uint32_t chunk = count > ATA_CMD_SECTORS ? ATA_CMD_SECTORS : count;
        uint32_t i;

        if (d->dma && owned) {
            int rc = ata_dma_transfer(d, lba, chunk, in, NULL);

            if (rc != 0) {
                return rc;
            }
            in += chunk * BLOCK_SECTOR_SIZE;
        } else {
            if (ata_lock_idle(ch, &flags, owned) != 0) {
                return -EIO;
            }
            if (!ata_command(ch, ata_program(d, lba, chunk, 1, 0))) {
                ata_unlock(ch, flags);
                return -EPERM;
            }
            ata_settle(ch);
            for (i = 0; i < chunk; ++i) {
                if (ata_wait_data(ch, 1) != 0) {
                    (void)ata_give_up(ch, 1);
                    ata_unlock(ch, flags);
                    return -EIO;
                }
                ata_io->outs16(ch->io + ATA_REG_DATA, in, ATA_WORDS_PER_SECTOR);
                ata_settle(ch);
                in += BLOCK_SECTOR_SIZE;
            }
            if (ata_wait_ready(ch, 1) != 0) {
                (void)ata_give_up(ch, 1);
                ata_unlock(ch, flags);
                return -EIO;
            }
            ata_unlock(ch, flags);
        }
        lba += chunk;
        count -= chunk;
    }
    return flush ? ata_flush_on(d, owned, starts) : 0;
}

/**
 * The device's `write`: whole sectors, then a flush of the drive's cache, so
 * a returned write is on the medium; the flush is the 48-bit form on a drive
 * that has it. Returns as `ata_write_on` does, and `-EIO` for a range past
 * the disk.
 */
static int ata_write(block_device_t *device, uint64_t lba, uint32_t count, const void *buffer)
{
    struct ata_drive *d = (struct ata_drive *)device->drvdata;
    int owned, rc;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba) {
        return -EIO;
    }
    owned = ata_acquire(d->channel);
    rc = ata_write_on(d, lba, count, buffer, owned, 1);
    if (owned) {
        ata_release(d->channel);
    }
    return rc;
}

/**
 * The device's `write_cached`: `ata_write` without the flush, so that the
 * sectors may wait in the drive's cache until `ata_flush_now`. Returns as
 * `ata_write` does.
 */
static int ata_write_cached(block_device_t *device, uint64_t lba, uint32_t count,
                            const void *buffer)
{
    struct ata_drive *d = (struct ata_drive *)device->drvdata;
    int owned, rc;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba) {
        return -EIO;
    }
    owned = ata_acquire(d->channel);
    rc = ata_write_on(d, lba, count, buffer, owned, 0);
    if (owned) {
        ata_release(d->channel);
    }
    return rc;
}

/**
 * The device's `flush_now`: flush the drive's cache in the call, behind any
 * command on its channel, as `ata_write` ends. Returns as `ata_flush_on`
 * does, with `-EIO` for a restart of the drive found since the last call.
 */
static int ata_flush_now(block_device_t *device)
{
    struct ata_drive *d = (struct ata_drive *)device->drvdata;
    int owned = ata_acquire(d->channel);
    int rc = ata_flush_on(d, owned, device->restarts_told);

    device->restarts_told = device->restarts;
    if (owned) {
        ata_release(d->channel);
    }
    return rc;
}

/**
 * IDENTIFY the drive `d`, with its 256 words in `identify`, and fill its
 * record. Returns 0 for a disk, -1 for an absent drive, a packet device, a
 * drive that did not answer, or one the block layer cannot use.
 *
 * A channel with no drive leaves the bus floating, which reads as 0 on
 * emulators and 0xFF on most real hardware; 0xFF has BSY set, so without
 * that check an absent drive would wait out the whole polled bound. A packet
 * device answers IDENTIFY with the ATAPI signature in the LBA registers and
 * is passed over. A drive whose logical sector is not 512 bytes (word 106
 * bit 14 valid and bit 12 set), which the block math needs, is rejected with
 * a record, as the AHCI driver rejects one, and so is a capacity past what
 * LBA48 addresses. The 48-bit sector count is words 100-103 when word 83
 * says the drive has the 48-bit commands, else the 28-bit count in words
 * 60-61; a 28-bit drive is capped at what its commands address.
 */
static int ata_identify(struct ata_drive *d, uint16_t *identify)
{
    struct ata_channel *ch = d->channel;
    uint8_t status;

    ata_select(d, 0);
    ata_settle(ch);
    ata_io->out8(ch->io + ATA_REG_SECCOUNT, 0);
    ata_io->out8(ch->io + ATA_REG_LBA_LOW, 0);
    ata_io->out8(ch->io + ATA_REG_LBA_MID, 0);
    ata_io->out8(ch->io + ATA_REG_LBA_HIGH, 0);
    if (!ata_command(ch, ATA_CMD_IDENTIFY)) {
        return -1;
    }
    ata_settle(ch);
    status = ata_io->in8(ch->io + ATA_REG_STATUS);
    if (status == 0 || status == 0xFF) {
        return -1;
    }
    if (ata_wait_not_busy(ch, 0) != 0) {
        return -1;
    }
    if (ata_io->in8(ch->io + ATA_REG_LBA_MID) != 0 || ata_io->in8(ch->io + ATA_REG_LBA_HIGH) != 0) {
        return -1;
    }
    if (ata_wait_data(ch, 0) != 0) {
        return -1;
    }
    ata_io->ins16(ch->io + ATA_REG_DATA, identify, ATA_WORDS_PER_SECTOR);
    if ((identify[106] & 0x4000u) != 0 && (identify[106] & 0x1000u) != 0) {
        klog(KLOG_ERR, "ata", "%s %s: refused: the logical sector is not 512 bytes", ch->name,
             d->slave ? "slave" : "master");
        return -1;
    }
    d->lba48 = (identify[83] & 0x0400u) != 0;
    if (d->lba48) {
        d->sectors = (uint64_t)identify[100] | ((uint64_t)identify[101] << 16) |
                     ((uint64_t)identify[102] << 32) | ((uint64_t)identify[103] << 48);
        if ((d->sectors >> 48) != 0) {
            klog(KLOG_ERR, "ata", "%s %s: refused: the capacity is past what LBA48 addresses",
                 ch->name, d->slave ? "slave" : "master");
            return -1;
        }
    }
    if (!d->lba48 || d->sectors == 0) {
        d->lba48 = 0;
        d->sectors = (uint64_t)identify[60] | ((uint64_t)identify[61] << 16);
        if (d->sectors > ATA_LBA28_SECTORS) {
            d->sectors = ATA_LBA28_SECTORS;
        }
    }
    return d->sectors == 0 ? -1 : 0;
}

/**
 * Take a channel's ports from the IDE controller's base registers when its
 * prog-if says the channel is in native mode, and leave the legacy ports
 * otherwise; and take the bus master's ports from the fifth base register,
 * and turn on bus mastering, when the prog-if says it has one. With no IDE
 * controller on the bus the legacy ports stay and there is no bus master.
 */
static void ata_native_ports(void)
{
    pci_device_t ide;
    uint8_t progif;

    if (!pci_find_device(PCI_CLASS_STORAGE, PCI_SUBCLASS_IDE, &ide)) {
        return;
    }
    progif = pci_read_config8(ide.bus, ide.device, ide.function, 0x09);
    if (progif & ATA_PROGIF_BUS_MASTER) {
        uint32_t bar4 = pci_read_config32(ide.bus, ide.device, ide.function, 0x20);

        if ((bar4 & 1u) && (bar4 & ~3u) != 0) {
            channels[0].bm = (uint16_t)(bar4 & ~3u);
            channels[1].bm = (uint16_t)((bar4 & ~3u) + ATA_BM_SECONDARY);
            pci_enable_bus_master(&ide);
        }
    }
    if (progif & ATA_PROGIF_PRIMARY_NATIVE) {
        channels[0].io =
            (uint16_t)(pci_read_config32(ide.bus, ide.device, ide.function, 0x10) & ~3u);
        channels[0].ctrl =
            (uint16_t)((pci_read_config32(ide.bus, ide.device, ide.function, 0x14) & ~3u) + 2);
    }
    if (progif & ATA_PROGIF_SECONDARY_NATIVE) {
        channels[1].io =
            (uint16_t)(pci_read_config32(ide.bus, ide.device, ide.function, 0x18) & ~3u);
        channels[1].ctrl =
            (uint16_t)((pci_read_config32(ide.bus, ide.device, ide.function, 0x1C) & ~3u) + 2);
    }
}

/**
 * Whether two IDENTIFY answers name one drive: words 10 through 46 equal,
 * which covers the serial number, the firmware revision and the model.
 */
static int same_drive(const uint16_t *a, const uint16_t *b)
{
    int w;

    for (w = 10; w < 47; w++) {
        if (a[w] != b[w]) {
            return 0;
        }
    }
    return 1;
}

/**
 * Give each channel its ports, name and interrupt line, legacy or native,
 * and register the drives that answer IDENTIFY. Returns 0 when one was
 * found, -1 otherwise. Nothing reads a channel's ports before this.
 *
 * `rach2.atapio` keeps a drive on the data port, so its transfers move with
 * interrupts off rather than through the bus master. A caller can still
 * sleep then, for the channel and for the cache flush that follows a write.
 */
int ata_init(void)
{
    static uint16_t identify[4][ATA_WORDS_PER_SECTOR];
    int c, s, found = 0;

    for (c = 0; c < 2; c++) {
        channels[c].io = ata_legacy[c].io;
        channels[c].ctrl = ata_legacy[c].ctrl;
        channels[c].name = ata_legacy[c].name;
        channels[c].irq = ata_legacy[c].irq;
    }
    ata_native_ports();
    for (c = 0; c < 2; c++) {
        struct ata_channel *ch = &channels[c];

        spin_lock_init(&ch->lock, "ata_port_lock");
        wait_queue_init(&ch->wq);
        register_isr_handler((uint8_t)(ATA_VECTOR_BASE + ch->irq), ata_irq, "ata");
        /* Device control with nIEN clear: the channel raises its interrupt. */
        ata_io->out8(ch->ctrl, 0x00);
        for (s = 0; s < 2; s++) {
            struct ata_drive *d = &drives[c * 2 + s];

            d->channel = ch;
            d->slave = s;
            d->present = 0;
            if (ata_identify(d, identify[c * 2 + s]) != 0) {
                continue;
            }
            /* Some controllers answer for an absent slave with the master. */
            if (s == 1 && drives[c * 2].present &&
                same_drive(identify[c * 2], identify[c * 2 + 1])) {
                continue;
            }
            d->present = 1;
            d->dma = ch->bm != 0 && (identify[c * 2 + s][49] & ATA_ID_CAP_DMA) != 0 &&
                     !kcmdline_has("rach2.atapio");
            d->dev.sector_size = BLOCK_SECTOR_SIZE;
            d->dev.sector_count = d->sectors;
            d->dev.flags =
                BLOCK_FAULT_SAFE |
                (identify[c * 2 + s][ATA_ID_ROTATION] == ATA_ROTATION_NONE ? 0u : BLOCK_ROTATES);
            d->dev.max_sectors = BLOCK_REQ_MAX_SECTORS;
            d->dev.read = ata_read;
            d->dev.write = ata_write;
            d->dev.write_cached = ata_write_cached;
            d->dev.flush_now = ata_flush_now;
            d->dev.drvdata = d;
            if (!block0) {
                block0 = &d->dev;
            }
            disk_register(&d->dev, "ata", c * 2 + s, identify[c * 2 + s]);
            klog(KLOG_INFO, "ata", "%s %s: %d sectors, %d MiB%s, %s", ch->name,
                 s ? "slave" : "master", (uint32_t)d->sectors, (uint32_t)(d->sectors / 2048),
                 d->lba48 ? ", LBA48" : "", d->dma ? "bus master DMA" : "data port PIO");
            found++;
        }
    }
    return found > 0 ? 0 : -1;
}

/** Return the next service deadline for the stopped idle tick. */
uint32_t ata_idle_ticks(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (wq_active(&channels[i].wq)) {
            return 1;
        }
    }
    return TICK_HZ;
}

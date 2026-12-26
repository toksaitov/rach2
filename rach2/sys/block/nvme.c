/*
 * nvme.c: the NVMe driver: bring-up of the controllers, their admin and I/O
 * queues, the polled and the interrupt-driven transfer, and the reset, each
 * controller under its I/O queue's locks. `sys/block/Readme.md` describes the
 * design.
 */

#include "nvme.h"
#include "block.h"
#include "disk.h"
#include "diskcmd.h"

#include "../klog.h"
#include "../cmdline.h"
#include "../latency.h"
#include "../mm/paging.h"
#include "../pci.h"
#include "../proc/smp.h"
#include "../rtc.h"
#include "../svctimer.h"
#include "../irq.h"
#include "../timer.h"
#include "../udelay.h"

#include "../lib/kerrno.h"
#include "../lib/kint.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"

/* PCI class 01 (mass storage), subclass 08 (non-volatile memory), interface
   02 (NVM Express). */
#define NVME_PCI_SUBCLASS 0x08
#define NVME_PCI_PROGIF   0x02

/* The controller registers, as offsets into BAR0. CAP, ASQ and ACQ are 64
   bits wide and are reached as two halves, low first. */
#define NVME_CAP       0x00
#define NVME_VS        0x08
#define NVME_CC        0x14
#define NVME_CSTS      0x1C
#define NVME_AQA       0x24
#define NVME_ASQ       0x28
#define NVME_ACQ       0x30
#define NVME_DOORBELLS 0x1000

/* The fields of CAP, from its low half and its high half. */
#define NVME_CAP_MQES(lo)    ((lo) & 0xFFFFu)
#define NVME_CAP_TO(lo)      (((lo) >> 24) & 0xFFu)
#define NVME_CAP_DSTRD(hi)   ((hi) & 0xFu)
#define NVME_CAP_CSS_NVM(hi) (((hi) >> 5) & 1u)
#define NVME_CAP_MPSMIN(hi)  (((hi) >> 16) & 0xFu)

/* CC with 64-byte submission entries and 16-byte completion entries; the
   command set, the page size and the arbitration are left at zero: NVM,
   4 KiB and round robin. */
#define NVME_CC_EN      0x1u
#define NVME_CC_ENTRIES ((6u << 16) | (4u << 20))
#define NVME_CSTS_RDY   0x1u
#define NVME_CSTS_CFS   0x2u

/* Admin commands, the NVM commands, and the arguments this driver gives
   them. */
#define NVME_ADMIN_CREATE_SQ    0x01
#define NVME_ADMIN_CREATE_CQ    0x05
#define NVME_ADMIN_IDENTIFY     0x06
#define NVME_ADMIN_SET_FEATURES 0x09
#define NVME_FEATURE_QUEUES     0x07
#define NVME_CNS_NAMESPACE      0x00
#define NVME_CNS_CONTROLLER     0x01
#define NVME_CNS_ACTIVE         0x02
#define NVME_QUEUE_CONTIGUOUS   0x1u
#define NVME_QUEUE_INTERRUPTS   0x2u
#define NVME_CMD_FLUSH          0x00
#define NVME_CMD_WRITE          0x01
#define NVME_CMD_READ           0x02
#define NVME_RW_FUA             (1u << 30)

/* The sizes this driver chooses. A queue is one page or less, so it is
   physically contiguous whatever frame it is given; each command slot has a
   page of its own for its PRP list, which has room for the 256 entries a
   transfer of the block layer's 1 MiB limit needs past its first page. The
   low three bits of a command identifier are its slot. */
#define NVME_ADMIN_DEPTH 8u
#define NVME_IO_DEPTH    16u
#define NVME_SLOTS       8u
#define NVME_SLOT_MASK   (NVME_SLOTS - 1u)
#define NVME_NAMESPACES  4
#define NVME_CONTROLLERS 4
#define NVME_LIST_MAX    16
#define NVME_EXAMINE_MAX 1024u
#define NVME_PRP_ENTRIES (PAGE_SIZE / 8u)
#define NVME_MAP_SIZE    0x2000u

/* The waits. A command is polled every 10 us for thirty seconds with
   interrupts on and five with them off, AHCI's bounds and for its reasons;
   CSTS is polled every millisecond for as long as CAP.TO allows, in its
   units of 500 ms. */
#define NVME_POLL_US          10u
#define NVME_CMD_STEPS        3000000u
#define NVME_CMD_STEPS_MASKED 500000u
#define NVME_READY_POLL_US    1000u
#define NVME_READY_STEPS_PER  500u

/* The status a polled command is given when a reset took it from the
   controller, not a value `nvme_status` returns, which is eleven bits; and what
   `nvme_polled_once` answers for it. */
#define NVME_STATUS_RESET 0xFFFFu
#define NVME_TAKEN_BACK   1

/* The ticks after which a command of the interrupt-driven path is taken for
   one that the controller will not answer, when a period of its request ends
   (`nvme_late`): a second less than two of the request pool's periods, since a
   command is issued a little after its request was taken. Linux aborts a
   command after 30 s and resets the controller when 30 s more have not brought
   it back (`nvme_timeout`, drivers/nvme/host/pci.c). NVME_LATE_PERIODS of the
   request must have ended meanwhile too, since the clock of a guest that stood
   moves on by minutes in which the disk could not answer. A controller that has
   answered no command for as long after a reset is given up. */
#define NVME_LATE_TICKS   (59u * TICK_HZ)
#define NVME_LATE_PERIODS 2u

/* The steps of a reset, in `resetting`, where 0 is none: a controller still on
   its way up is let finish, the controller stops, it starts, and the commands
   that make its I/O queues are answered one by one. */
#define NVME_RESET_RISE   1
#define NVME_RESET_STOP   2
#define NVME_RESET_START  3
#define NVME_RESET_QUEUES 4

/* The microseconds an admin command of a reset is waited for, the bound of any
   command, and the most that one look at a reset counts, so that a guest whose
   host slept does not give its controller up. */
#define NVME_RESET_ADMIN_US 30000000u
#define NVME_RESET_LOOK_US  1000000u

/* The admin commands that make the I/O queues, in order. */
#define NVME_QUEUE_COMMANDS 3

/** A submission queue entry, as the controller reads it. */
struct nvme_sqe {
    uint32_t cdw0; /* opcode in 7:0, command identifier in 31:16 */
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};

/** A completion queue entry, as the controller writes it. */
struct nvme_cqe {
    uint32_t result;
    uint32_t reserved;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status; /* the phase in bit 0, the status in 15:1 */
};

typedef char nvme_sqe_is_64_bytes[sizeof(struct nvme_sqe) == 64 ? 1 : -1];
typedef char nvme_cqe_is_16_bytes[sizeof(struct nvme_cqe) == 16 ? 1 : -1];

/** One queue pair: the admin pair, or the I/O pair. */
struct nvme_queue {
    volatile struct nvme_sqe *sq;
    volatile struct nvme_cqe *cq;
    uint64_t sq_phys, cq_phys;
    uint16_t qid;
    uint16_t depth;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t phase; /* the phase bit of a completion not yet taken */
};

struct nvme_ctrl;

/** A namespace, published as a disk. */
struct nvme_ns {
    struct nvme_ctrl *ctrl;
    uint32_t nsid;
    block_device_t dev;
    struct block_request *queue_head, *queue_tail;
    /* The writes answered without a flush, counted, so that a flush clears
     * the disk's `unflushed` mark only when none was answered after it was
     * issued (`nvme_flushed`). */
    uint32_t wseq;
};

/**
 * A command in flight on the controller: a request of the interrupt-driven
 * path, or, with `request` NULL, a polled command whose caller reads `done`
 * and `status`.
 */
struct nvme_slot {
    int busy;
    int flushing;  /* the flush half of a durable write */
    uint32_t fseq; /* the namespace's `wseq` when this flush was issued */
    uint16_t cid;  /* the slot's index in the low three bits */
    uint8_t opcode;
    struct nvme_ns *ns;
    struct block_request *request;
    uint32_t generation;   /* the request's, which its completion gives back */
    uint64_t sent;         /* `rtc_ticks_now` when the request's command was issued */
    uint32_t sent_periods; /* the request's `periods` then */
    volatile int done;
    volatile uint16_t status;
    volatile uint64_t *prp_list;
    uint64_t prp_phys;
};

/**
 * One controller on the bus.
 *
 * Two spinlocks of the I/O queue serialize the controller, as Linux's
 * `nvmeq->sq_lock` and `nvmeq->cq_poll_lock` do a queue's two halves
 * (drivers/nvme/host/pci.c:192-197). `sq_lock` covers the submission queue's
 * tail and its doorbell (`nvme_push`, as `nvme_queue_rq` and `nvme_submit_cmds`
 * at pci.c:981-984, 995-1002), the slots, `seq`, `next_ns`, each namespace's
 * queue, `wseq` and `unflushed`, and `resetting` and `dead`. `cq_poll_lock`
 * covers the completion queue's head and phase and the right to take its
 * entries, which the interrupt and a polled caller both do, as Linux's poll
 * paths take it (pci.c:1210-1227); an entry taken is acted on under `sq_lock`
 * inside it. The order is `cq_poll_lock`, `sq_lock`, then the request pool's
 * lock, which a completion takes, and the drivers' counters' last; both are
 * taken with interrupts off. `resetting` and `dead` are written under both, so
 * either lock reads them; while `resetting` is set the steps of the reset alone
 * touch the controller and its queues, each under both locks
 * (`nvme_reset_step`). The admin queue is the bring-up's and the reset's alone,
 * and the identify page the bring-up's.
 * `bounce_lock` keeps the bounce page for one polled transfer at a time and is
 * taken before the other two.
 */
struct nvme_ctrl {
    struct spinlock sq_lock;
    struct spinlock cq_poll_lock;
    struct spinlock bounce_lock;
    int number;
    pci_device_t pci;
    uint64_t bar_phys;
    uintptr_t base;
    int up;               /* brought up, its namespaces taken */
    int dead;             /* out of use; every command answers EIO */
    int resetting;        /* the step of the reset that runs, NVME_RESET_*, or 0 */
    uint32_t reset_us;    /* `timer_now_us` at the last look at the reset */
    uint32_t reset_left;  /* the microseconds its step has left */
    int reset_queue;      /* the admin command of NVME_QUEUE_COMMANDS under way */
    uint16_t reset_cid;   /* and its identifier */
    int silent;           /* no I/O command was answered since a reset */
    uint64_t silent_at;   /* `rtc_ticks_now` at the first such reset */
    int vector;           /* -1 while polled */
    uint32_t stride;      /* bytes from one doorbell to the next */
    uint32_t ready_steps; /* polls of CSTS that CAP.TO allows */
    uint32_t max_sectors;
    uint32_t nslots;
    uint16_t admin_cid; /* the next admin command's identifier */
    uint16_t seq;       /* the count the I/O command identifiers are made from */
    struct nvme_queue admin, io;
    struct nvme_slot slots[NVME_SLOTS];
    volatile uint8_t *identify;
    uint64_t identify_phys;
    uint8_t *bounce;
    uint64_t bounce_phys;
    uint8_t strings[72]; /* Identify Controller's bytes 0-71: SN, MN, FR */
    uint32_t nn;         /* the namespace count Identify gave */
    int nns;             /* the namespaces taken, in `ns` */
    int next_ns;         /* the namespace whose turn to issue is next */
    struct nvme_ns ns[NVME_NAMESPACES];
};

static struct nvme_ctrl nvme_ctrls[NVME_CONTROLLERS];
static int nvme_nctrls;
/* Messages the handler has taken, under `nvme_messages_lock`, since the handler
 * runs on any processor. */
static struct spinlock nvme_messages_lock = SPINLOCK_INIT_NAMED("nvme_messages_lock");
static uint32_t nvme_messages;

/* Why the last bring-up step failed, for the line that reports it. */
static const char *nvme_why = "";

/** The machine's register read, through the BAR0 mapped at `base`. */
static uint32_t nvme_mmio_r32(uintptr_t base, uint32_t offset)
{
    return mmio_read32(base + offset);
}

/** The machine's register write, through the BAR0 mapped at `base`. */
static void nvme_mmio_w32(uintptr_t base, uint32_t offset, uint32_t value)
{
    mmio_write32(base + offset, value);
}

/* The machine's table, and the table in use, which `nvme_set_io` changes. */
static const struct nvme_io nvme_mmio_io = {nvme_mmio_r32, nvme_mmio_w32, k_udelay};

static const struct nvme_io *nvme_io = &nvme_mmio_io;

void nvme_set_io(const struct nvme_io *ops)
{
    nvme_io = ops ? ops : &nvme_mmio_io;
}

uint32_t nvme_interrupts(void)
{
    uint32_t flags = spin_lock_irqsave(&nvme_messages_lock);
    uint32_t n = nvme_messages;

    spin_unlock_irqrestore(&nvme_messages_lock, flags);
    return n;
}

/** Read `c`'s register at `offset`. */
static uint32_t nvme_r32(const struct nvme_ctrl *c, uint32_t offset)
{
    return nvme_io->r32(c->base, offset);
}

/** Write `value` to `c`'s register at `offset`. */
static void nvme_w32(const struct nvme_ctrl *c, uint32_t offset, uint32_t value)
{
    nvme_io->w32(c->base, offset, value);
}

/** Write a 64-bit register as two halves, low first. */
static void nvme_w64(const struct nvme_ctrl *c, uint32_t offset, uint64_t value)
{
    nvme_w32(c, offset, (uint32_t)value);
    nvme_w32(c, offset + 4u, (uint32_t)(value >> 32));
}

/** The bus address of the byte at `p`, or 0 when nothing is mapped there. */
static uint64_t nvme_phys(const volatile void *p)
{
    return (uint64_t)paging_virt_to_phys((uintptr_t)p);
}

/** A little-endian 32-bit field of a page the controller wrote. */
static uint32_t nvme_le32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** A little-endian 64-bit field of a page the controller wrote. */
static uint64_t nvme_le64(const volatile uint8_t *p)
{
    return (uint64_t)nvme_le32(p) | ((uint64_t)nvme_le32(p + 4) << 32);
}

/** The status field of a completion: its type and code, without the
 * phase. Zero is success. */
static uint16_t nvme_status(uint16_t raw)
{
    return (uint16_t)((raw >> 1) & 0x7FFu);
}

/** The polled wait's bound in steps, by whether interrupts are on. */
static uint32_t nvme_cmd_steps(void)
{
    return kirq_enabled() ? NVME_CMD_STEPS : NVME_CMD_STEPS_MASKED;
}

/**
 * One step of a polled wait, `us` long: with interrupts off, answer the
 * requests other processors left this one (`smp_service`), as AHCI's
 * `ahci_poll_step` does, since a processor dropping a translation
 * everywhere waits under `ipi_lock` for this one's answer and no interrupt
 * brings it; then the delay. Linux never spins here with interrupts off:
 * its ready wait sleeps (drivers/nvme/host/core.c:2467) on the reset
 * workqueue (core.c:169,211), so its processor takes the request as an
 * interrupt. Any context; no caller holds the controller's locks.
 */
static void nvme_poll_step(uint32_t us)
{
    if (!kirq_enabled()) {
        smp_service();
    }
    nvme_io->udelay(us);
}

/** Zero every field of `cmd`. */
static void nvme_cmd_clear(struct nvme_sqe *cmd)
{
    cmd->cdw0 = cmd->nsid = cmd->cdw2 = cmd->cdw3 = 0;
    cmd->mptr = cmd->prp1 = cmd->prp2 = 0;
    cmd->cdw10 = cmd->cdw11 = cmd->cdw12 = cmd->cdw13 = cmd->cdw14 = cmd->cdw15 = 0;
}

/** Copy `cmd` into `q`'s next submission entry, count it for `/proc/disk`,
 * and ring the queue's doorbell. */
static void nvme_push(const struct nvme_ctrl *c, struct nvme_queue *q, const struct nvme_sqe *cmd)
{
    volatile struct nvme_sqe *e = &q->sq[q->sq_tail];

    e->cdw0 = cmd->cdw0;
    e->nsid = cmd->nsid;
    e->cdw2 = cmd->cdw2;
    e->cdw3 = cmd->cdw3;
    e->mptr = cmd->mptr;
    e->prp1 = cmd->prp1;
    e->prp2 = cmd->prp2;
    e->cdw10 = cmd->cdw10;
    e->cdw11 = cmd->cdw11;
    e->cdw12 = cmd->cdw12;
    e->cdw13 = cmd->cdw13;
    e->cdw14 = cmd->cdw14;
    e->cdw15 = cmd->cdw15;
    q->sq_tail = (uint16_t)((q->sq_tail + 1u) % q->depth);
    block_count_command();
    nvme_w32(c, NVME_DOORBELLS + 2u * q->qid * c->stride, q->sq_tail);
}

/**
 * Take `q`'s next completion into `out` and tell the controller its entry
 * is free. Returns 0 when the controller has posted nothing new: the entry
 * at the head still has the phase of the last pass.
 */
static int nvme_pop(const struct nvme_ctrl *c, struct nvme_queue *q, struct nvme_cqe *out)
{
    volatile struct nvme_cqe *e = &q->cq[q->cq_head];
    uint16_t status = e->status;

    if ((status & 1u) != q->phase) {
        return 0;
    }
    out->result = e->result;
    out->reserved = e->reserved;
    out->sq_head = e->sq_head;
    out->sq_id = e->sq_id;
    out->cid = e->cid;
    out->status = status;
    q->cq_head = (uint16_t)(q->cq_head + 1u);
    if (q->cq_head == q->depth) {
        q->cq_head = 0;
        q->phase ^= 1u;
    }
    nvme_w32(c, NVME_DOORBELLS + (2u * q->qid + 1u) * c->stride, q->cq_head);
    return 1;
}

/** Empty `q` for a controller that has just been enabled: both indexes at
 * zero, and every completion entry zero, so the first pass's phase of one
 * tells a posted entry from an old one. */
static void nvme_queue_reset(struct nvme_queue *q)
{
    uint32_t i;

    q->sq_tail = 0;
    q->cq_head = 0;
    q->phase = 1;
    for (i = 0; i < q->depth; i++) {
        q->cq[i].status = 0;
    }
}

static int nvme_disable(struct nvme_ctrl *c);

/** Send the admin command `cmd` under an identifier of its own, which is
 * returned. */
static uint16_t nvme_admin_send(struct nvme_ctrl *c, struct nvme_sqe *cmd)
{
    uint16_t cid = c->admin_cid++;

    cmd->cdw0 = (cmd->cdw0 & 0xFFFFu) | ((uint32_t)cid << 16);
    nvme_push(c, &c->admin, cmd);
    return cid;
}

/** Whether the controller has answered the admin command `cid`, with its status
 * in `*status`. Admin commands run one at a time, so a completion for another
 * identifier is an old one and is passed over. */
static int nvme_admin_answered(struct nvme_ctrl *c, uint16_t cid, uint16_t *status)
{
    struct nvme_cqe e;

    while (nvme_pop(c, &c->admin, &e)) {
        if (e.cid == cid) {
            *status = nvme_status(e.status);
            return 1;
        }
    }
    return 0;
}

/**
 * Run one admin command of the bring-up by polling.
 *
 * Returns 0, the status the controller answered when it is not success, or -1
 * when it did not answer within the wait, which leaves the controller stopped
 * and out of use, or when it was out of use already. A command not answered may
 * still write into the page it was given, the identify page among them, so the
 * controller is stopped and kept out of use, and no later command reads a page
 * it may still write.
 */
static int nvme_admin(struct nvme_ctrl *c, struct nvme_sqe *cmd)
{
    uint32_t steps = nvme_cmd_steps();
    uint16_t cid, status;

    if (c->dead) {
        return -1;
    }
    cid = nvme_admin_send(c, cmd);
    while (steps-- > 0) {
        block_count_poll();
        if (nvme_admin_answered(c, cid, &status)) {
            return status;
        }
        nvme_poll_step(NVME_POLL_US);
    }
    klog(KLOG_WARN, "nvme", "%d: an admin command was not answered; the controller is out of use",
         c->number);
    c->dead = 1;
    (void)nvme_disable(c);
    return -1;
}

/**
 * Ask the controller to identify itself (`cns` 1), namespace `nsid` (0), or
 * its active namespaces above `nsid` (2), into the identify page. Returns
 * what `nvme_admin` does, or -1 when the disk policy does not allow
 * IDENTIFY.
 */
static int nvme_identify(struct nvme_ctrl *c, uint32_t cns, uint32_t nsid)
{
    struct nvme_sqe cmd;
    uint32_t i;

    if (!diskcmd_allowed(DISKCMD_IDENTIFY)) {
        return -1;
    }
    for (i = 0; i < PAGE_SIZE; i++) {
        c->identify[i] = 0;
    }
    nvme_cmd_clear(&cmd);
    cmd.cdw0 = NVME_ADMIN_IDENTIFY;
    cmd.nsid = nsid;
    cmd.prp1 = c->identify_phys;
    cmd.cdw10 = cns;
    return nvme_admin(c, &cmd);
}

/**
 * Wait for CSTS.RDY to read `want`, for as long as CAP.TO allows. A
 * register that reads all ones is a controller that has gone from the bus,
 * and a fatal status while it is being enabled is one that does not come
 * up; both end the wait at once. Returns 0, or -1 with `nvme_why` set.
 */
static int nvme_wait_ready(struct nvme_ctrl *c, uint32_t want)
{
    uint32_t steps;

    for (steps = 0; steps < c->ready_steps; steps++) {
        uint32_t csts = nvme_r32(c, NVME_CSTS);

        if (csts == 0xFFFFFFFFu) {
            nvme_why = "the controller does not answer";
            return -1;
        }
        if ((csts & NVME_CSTS_RDY) == want) {
            return 0;
        }
        if (want && (csts & NVME_CSTS_CFS)) {
            nvme_why = "the controller reported a fatal status";
            return -1;
        }
        nvme_poll_step(NVME_READY_POLL_US);
    }
    nvme_why = want ? "the controller did not become ready" : "the controller did not stop";
    return -1;
}

/**
 * Turn the controller's bus mastering off, so that it writes into no memory
 * more whatever it does, as Linux's `nvme_dev_disable` turns the PCI function
 * off before it gives the requests back (drivers/nvme/host/pci.c:2815, in
 * 6.12.115); the command register is then read, whose answer comes after every
 * write the controller had sent. Only a start turns it on again.
 */
static void nvme_cut_off(struct nvme_ctrl *c)
{
    pci_disable_bus_master(&c->pci);
    (void)pci_read_config16(c->pci.bus, c->pci.device, c->pci.function, PCI_COMMAND);
}

/**
 * Disable the controller and wait until CSTS.RDY reads 0. A controller
 * still on its way up is let finish first, since changing EN before RDY
 * has followed it is undefined. One that does not stop, or does not answer,
 * is cut off from memory (`nvme_cut_off`). Returns as `nvme_wait_ready` does.
 */
static int nvme_disable(struct nvme_ctrl *c)
{
    uint32_t cc = nvme_r32(c, NVME_CC);

    if ((cc & NVME_CC_EN) && !(nvme_r32(c, NVME_CSTS) & NVME_CSTS_RDY)) {
        (void)nvme_wait_ready(c, 1);
    }
    nvme_w32(c, NVME_CC, cc & ~NVME_CC_EN);
    if (nvme_wait_ready(c, 0) == 0) {
        return 0;
    }
    nvme_cut_off(c);
    return -1;
}

/** Program the admin queue and enable the controller, whose CSTS.RDY then
 * follows. */
static void nvme_enable(struct nvme_ctrl *c)
{
    nvme_queue_reset(&c->admin);
    nvme_w32(c, NVME_AQA, ((NVME_ADMIN_DEPTH - 1u) << 16) | (NVME_ADMIN_DEPTH - 1u));
    nvme_w64(c, NVME_ASQ, c->admin.sq_phys);
    nvme_w64(c, NVME_ACQ, c->admin.cq_phys);
    nvme_w32(c, NVME_CC, NVME_CC_ENTRIES);
    nvme_w32(c, NVME_CC, NVME_CC_ENTRIES | NVME_CC_EN);
}

/* What it means that the controller refused each command of
   `nvme_queue_command`. */
static const char *const nvme_queue_refused[NVME_QUEUE_COMMANDS] = {
    "the controller gave no I/O queue", "the I/O completion queue was refused",
    "the I/O submission queue was refused"};

/**
 * Build in `cmd` the `n`th of the commands that make one I/O queue pair: ask
 * for the pair, then create the completion queue, with its interrupts on vector
 * 0, and then the submission queue on it. The messages reach the processor only
 * once `nvme_start` enables them.
 */
static void nvme_queue_command(const struct nvme_ctrl *c, int n, struct nvme_sqe *cmd)
{
    nvme_cmd_clear(cmd);
    if (n == 0) {
        cmd->cdw0 = NVME_ADMIN_SET_FEATURES;
        cmd->cdw10 = NVME_FEATURE_QUEUES;
        return;
    }
    cmd->cdw0 = n == 1 ? NVME_ADMIN_CREATE_CQ : NVME_ADMIN_CREATE_SQ;
    cmd->prp1 = n == 1 ? c->io.cq_phys : c->io.sq_phys;
    cmd->cdw10 = ((uint32_t)(c->io.depth - 1u) << 16) | c->io.qid;
    cmd->cdw11 =
        NVME_QUEUE_CONTIGUOUS | (n == 1 ? NVME_QUEUE_INTERRUPTS : (uint32_t)c->io.qid << 16);
}

/** Make the I/O queue pair by polling (`nvme_queue_command`). Returns 0, or -1
 * with `nvme_why` set. */
static int nvme_create_io_queues(struct nvme_ctrl *c)
{
    struct nvme_sqe cmd;
    int n;

    nvme_queue_reset(&c->io);
    for (n = 0; n < NVME_QUEUE_COMMANDS; n++) {
        nvme_queue_command(c, n, &cmd);
        if (nvme_admin(c, &cmd) != 0) {
            nvme_why = nvme_queue_refused[n];
            return -1;
        }
    }
    return 0;
}

/**
 * Map BAR0 and make the controller decode it and master the bus, with its
 * INTx line off and its MSI-X held, enabled with every vector masked: the
 * queues are created with interrupts enabled, and until `nvme_start` enables
 * messages they must reach no line. MSI-X is on before the queues are made
 * because a controller may tie a queue's vector only then; QEMU's does, and
 * one whose queue was made with MSI-X off never sends its messages. Returns
 * 0, or -1 with `nvme_why` set for a BAR0 the kernel cannot map, one above
 * its addresses on i686 among them. A mapping made by an earlier call is
 * kept while BAR0 has not moved.
 */
static int nvme_map(struct nvme_ctrl *c)
{
    uint64_t phys = pci_bar_address64(&c->pci, 0);
    uintptr_t mapped;
    uint16_t command;

    if (phys == 0) {
        nvme_why = "BAR0 is not a programmed memory window";
        return -1;
    }
    if ((uint64_t)(uintptr_t)phys != phys) {
        nvme_why = "BAR0 lies above the addresses this kernel maps";
        return -1;
    }
    if (!c->base || c->bar_phys != phys) {
        mapped = map_mmio((uintptr_t)phys, NVME_MAP_SIZE);
        if (!mapped) {
            nvme_why = "BAR0 could not be mapped";
            return -1;
        }
        c->base = mapped;
        c->bar_phys = phys;
    }
    pci_enable_memory_space(&c->pci);
    command = pci_read_config16(c->pci.bus, c->pci.device, c->pci.function, PCI_COMMAND);
    pci_write_config16(c->pci.bus, c->pci.device, c->pci.function, PCI_COMMAND,
                       (uint16_t)(command | PCI_CMD_INTERRUPT_DIS));
    pci_enable_bus_master(&c->pci);
    (void)pci_msix_hold(&c->pci);
    return 0;
}

/** A zeroed page from the kernel's allocator, with its bus address in
 * `*phys`, or NULL. */
static void *nvme_page(uint64_t *phys)
{
    void *frame = alloc_kernel_frame();
    volatile uint8_t *p = (volatile uint8_t *)frame;
    uint32_t i;

    if (!frame) {
        return 0;
    }
    for (i = 0; i < PAGE_SIZE; i++) {
        p[i] = 0;
    }
    *phys = nvme_phys(frame);
    return frame;
}

/**
 * The pages `c` needs, each taken once and kept for the life of the
 * kernel: the four queues, the identify page, the bounce page and a PRP
 * list for each slot. A controller that failed may still write into what
 * it was given, so nothing given to one is freed. Returns 0, or -1 with
 * `nvme_why` set when a page cannot be had.
 */
static int nvme_alloc(struct nvme_ctrl *c)
{
    uint32_t i;

    if (!c->admin.sq) {
        c->admin.sq = nvme_page(&c->admin.sq_phys);
    }
    if (!c->admin.cq) {
        c->admin.cq = nvme_page(&c->admin.cq_phys);
    }
    if (!c->io.sq) {
        c->io.sq = nvme_page(&c->io.sq_phys);
    }
    if (!c->io.cq) {
        c->io.cq = nvme_page(&c->io.cq_phys);
    }
    if (!c->identify) {
        c->identify = nvme_page(&c->identify_phys);
    }
    if (!c->bounce) {
        c->bounce = nvme_page(&c->bounce_phys);
    }
    for (i = 0; i < NVME_SLOTS; i++) {
        if (!c->slots[i].prp_list) {
            c->slots[i].prp_list = nvme_page(&c->slots[i].prp_phys);
        }
        if (!c->slots[i].prp_list) {
            break;
        }
    }
    if (!c->admin.sq || !c->admin.cq || !c->io.sq || !c->io.cq || !c->identify || !c->bounce ||
        i < NVME_SLOTS) {
        nvme_why = "no memory for the queues";
        return -1;
    }
    return 0;
}

/** The most sectors one command may move, from MDTS: a power of two of the
 * smallest page, 4 KiB here, with 0 for no limit, held to the block
 * layer's. */
static uint32_t nvme_max_sectors(uint8_t mdts)
{
    if (mdts == 0 || mdts >= 8) {
        return BLOCK_REQ_MAX_SECTORS;
    }
    return 8u << mdts;
}

/**
 * Read CAP and size the driver's use of the controller: the doorbell
 * stride, the ready timeout, the I/O queue's depth and the slots. Returns
 * 0, or -1 with `nvme_why` set for a controller that does not answer, has no
 * NVM command set, has a smallest page larger than the 4 KiB this driver
 * uses, or has doorbells or queues this driver cannot use.
 */
static int nvme_read_cap(struct nvme_ctrl *c)
{
    uint32_t lo = nvme_r32(c, NVME_CAP);
    uint32_t hi = nvme_r32(c, NVME_CAP + 4u);
    uint32_t to = NVME_CAP_TO(lo);
    uint32_t entries = NVME_CAP_MQES(lo) + 1u;

    if (lo == 0xFFFFFFFFu && hi == 0xFFFFFFFFu) {
        nvme_why = "the controller does not answer";
        return -1;
    }
    if (!NVME_CAP_CSS_NVM(hi)) {
        nvme_why = "the controller has no NVM command set";
        return -1;
    }
    if (NVME_CAP_MPSMIN(hi) != 0) {
        nvme_why = "the controller's smallest page is larger than 4 KiB";
        return -1;
    }
    c->stride = 4u << NVME_CAP_DSTRD(hi);
    if (NVME_DOORBELLS + 4u * c->stride > NVME_MAP_SIZE) {
        nvme_why = "the doorbells lie past the registers this driver maps";
        return -1;
    }
    if (entries < 2u) {
        nvme_why = "the controller's queues hold a single entry";
        return -1;
    }
    c->ready_steps = (to ? to : 1u) * NVME_READY_STEPS_PER;
    c->admin.qid = 0;
    c->admin.depth = (uint16_t)NVME_ADMIN_DEPTH;
    c->io.qid = 1;
    c->io.depth = (uint16_t)(entries < NVME_IO_DEPTH ? entries : NVME_IO_DEPTH);
    c->nslots = c->io.depth - 1u < NVME_SLOTS ? c->io.depth - 1u : NVME_SLOTS;
    return 0;
}

/** Identify the controller and keep what the driver uses of the answer:
 * the strings, MDTS and the number of namespaces. Returns 0, or -1 with
 * `nvme_why` set. */
static int nvme_identify_controller(struct nvme_ctrl *c)
{
    uint32_t i;

    if (nvme_identify(c, NVME_CNS_CONTROLLER, 0) != 0) {
        nvme_why = "the controller did not answer Identify";
        return -1;
    }
    for (i = 0; i < sizeof(c->strings); i++) {
        c->strings[i] = c->identify[i];
    }
    c->max_sectors = nvme_max_sectors(c->identify[77]);
    c->nn = nvme_le32(c->identify + 516);
    return 0;
}

/**
 * Bring `c` up from whatever state firmware left it in: disabled, its
 * admin queue programmed, enabled, identified, and its I/O queue pair
 * created. A controller that fails after it was enabled is disabled again,
 * so it does nothing with the pages it was given. Returns 0, or -1 with
 * `nvme_why` set.
 */
static int nvme_bring_up(struct nvme_ctrl *c)
{
    uint32_t vs;
    uint32_t i;

    if (nvme_read_cap(c) != 0 || nvme_disable(c) != 0) {
        return -1;
    }
    for (i = 0; i < NVME_SLOTS; i++) {
        c->slots[i].busy = 0;
    }
    nvme_enable(c);
    if (nvme_wait_ready(c, 1) != 0) {
        (void)nvme_disable(c);
        return -1;
    }
    if (nvme_identify_controller(c) != 0 || nvme_create_io_queues(c) != 0) {
        (void)nvme_disable(c);
        return -1;
    }
    vs = nvme_r32(c, NVME_VS);
    klog(KLOG_INFO, "nvme", "%d: ready: version %d.%d, %d slots, %d KiB a command", c->number,
         (int)(vs >> 16), (int)((vs >> 8) & 0xFFu), (int)c->nslots, (int)(c->max_sectors / 2u));
    return 0;
}

/** The block size of the namespace the identify page describes, as a power
 * of two, with its bytes of metadata in `*ms`; 0 when FLBAS selects a
 * format past those the namespace lists. */
static uint32_t nvme_lba_shift(const volatile uint8_t *id, uint32_t *ms)
{
    uint32_t nlbaf = id[25];
    uint32_t flbas = id[26];
    uint32_t format = flbas & 0xFu;
    uint32_t lbaf;

    if (nlbaf >= 16u) {
        format |= ((flbas >> 5) & 0x3u) << 4;
    }
    if (format > nlbaf) {
        return 0;
    }
    lbaf = nvme_le32(id + 128u + 4u * format);
    *ms = lbaf & 0xFFFFu;
    return (lbaf >> 16) & 0xFFu;
}

static int nvme_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer);
static int nvme_write(block_device_t *device, uint64_t lba, uint32_t count, const void *buffer);
static int nvme_write_cached(block_device_t *device, uint64_t lba, uint32_t count,
                             const void *buffer);
static int nvme_flush_now(block_device_t *device);

/**
 * Identify namespace `nsid` and take it as a disk when the block layer can
 * drive it: blocks of 512 bytes and no metadata; any other, and one past
 * the `NVME_NAMESPACES` a controller publishes, is passed over with a record.
 * A namespace of 4096-byte blocks is not taken because the partition tables
 * on it and the firmware that reads them count in its own blocks, and the
 * block layer counts in 512-byte sectors, so a table written here would be
 * at the wrong place for anyone else. An inactive namespace, of no size, is
 * passed over in silence.
 */
static void nvme_take_namespace(struct nvme_ctrl *c, uint32_t nsid)
{
    struct nvme_ns *ns;
    uint64_t nsze;
    uint32_t shift, ms = 0;

    if (nvme_identify(c, NVME_CNS_NAMESPACE, nsid) != 0) {
        klog(KLOG_WARN, "nvme", "%d: namespace %d: refused: it did not answer Identify", c->number,
             (int)nsid);
        return;
    }
    nsze = nvme_le64(c->identify);
    if (nsze == 0) {
        return;
    }
    shift = nvme_lba_shift(c->identify, &ms);
    if (shift == 0) {
        klog(KLOG_WARN, "nvme", "%d: namespace %d: refused: its format is not one it lists",
             c->number, (int)nsid);
        return;
    }
    if (ms != 0) {
        klog(KLOG_WARN, "nvme", "%d: namespace %d: refused: a format with %d bytes of metadata",
             c->number, (int)nsid, (int)ms);
        return;
    }
    if (shift != 9u) {
        klog(KLOG_WARN, "nvme",
             "%d: namespace %d: refused: blocks of %d bytes; the block layer counts in "
             "512-byte sectors",
             c->number, (int)nsid, shift < 31u ? (int)(1u << shift) : -1);
        return;
    }
    if (c->nns >= NVME_NAMESPACES) {
        klog(KLOG_WARN, "nvme", "%d: namespace %d: a namespace past the %d this driver publishes",
             c->number, (int)nsid, NVME_NAMESPACES);
        return;
    }
    ns = &c->ns[c->nns++];
    ns->ctrl = c;
    ns->nsid = nsid;
    ns->queue_head = ns->queue_tail = 0;
    ns->dev.sector_size = BLOCK_SECTOR_SIZE;
    ns->dev.sector_count = nsze;
    ns->dev.max_sectors = c->max_sectors;
    ns->dev.flags = BLOCK_FAULT_SAFE | BLOCK_POLLABLE | BLOCK_WRITE_THROUGH;
    ns->dev.unflushed = 0;
    ns->dev.read = nvme_read;
    ns->dev.write = nvme_write;
    ns->dev.write_cached = nvme_write_cached;
    ns->dev.flush_now = nvme_flush_now;
    ns->dev.submit = 0;
    ns->dev.flush = 0;
    ns->dev.backing = 0;
    ns->dev.drvdata = ns;
    klog(KLOG_INFO, "nvme", "%d: namespace %d: %d MiB", c->number, (int)nsid,
         (int)(uint32_t)(nsze >> 11));
}

/**
 * Take the controller's namespaces: those in its active list, or, from a
 * controller that has no such list, every identifier up to its count, the
 * inactive ones answering a size of zero. They are taken sixteen at a time,
 * the list asked again for the identifiers past the last of them, since
 * each Identify after the list writes the same page, until the list or the
 * count ends, NVME_EXAMINE_MAX have been examined, or the controller is
 * out of use.
 */
static void nvme_scan_namespaces(struct nvme_ctrl *c)
{
    uint32_t ids[NVME_LIST_MAX];
    uint32_t n, i, examined = 0, after = 0;
    int list = 1;

    c->nns = 0;
    while (examined < NVME_EXAMINE_MAX && !c->dead) {
        n = 0;
        if (list && nvme_identify(c, NVME_CNS_ACTIVE, after) == 0) {
            while (n < NVME_LIST_MAX && (ids[n] = nvme_le32(c->identify + 4u * n)) != 0) {
                n++;
            }
        } else if (!c->dead) {
            list = 0;
            while (n < NVME_LIST_MAX && after + n < c->nn) {
                ids[n] = after + n + 1u;
                n++;
            }
        }
        if (n == 0) {
            break;
        }
        for (i = 0; i < n && !c->dead; i++) {
            nvme_take_namespace(c, ids[i]);
        }
        examined += n;
        after = ids[n - 1];
    }
    if (c->nns == 0) {
        klog(KLOG_WARN, "nvme", "%d: no namespace this driver can use", c->number);
    }
}

/* The controller's strings laid out as ATA IDENTIFY words, first character
   in the high byte, which is what the disk registry reads a model, a serial
   and a firmware revision from. */
static uint16_t nvme_ata_id[256];

/** Lay `chars` characters of `from` into `nvme_ata_id`, two to a word, from
 * word `first_word`. */
static void nvme_ata_field(const uint8_t *from, uint32_t chars, uint32_t first_word)
{
    uint32_t i;

    for (i = 0; i < chars; i += 2u) {
        nvme_ata_id[first_word + i / 2u] = (uint16_t)(((uint32_t)from[i] << 8) | from[i + 1u]);
    }
}

/**
 * Register `c`'s namespaces with the disk registry, the first as `block0`
 * when no other driver has published one. The location is the controller's
 * number times four and the namespace's place among those it published.
 * Returns how many namespaces it registered.
 */
static int nvme_publish(struct nvme_ctrl *c)
{
    int i;

    for (i = 0; i < 256; i++) {
        nvme_ata_id[i] = 0;
    }
    nvme_ata_field(c->strings + 4, 20, 10);
    nvme_ata_field(c->strings + 64, 8, 23);
    nvme_ata_field(c->strings + 24, 40, 27);
    for (i = 0; i < c->nns; i++) {
        if (!block0) {
            block0 = &c->ns[i].dev;
        }
        disk_register(&c->ns[i].dev, "nvme", c->number * NVME_NAMESPACES + i, nvme_ata_id);
    }
    return c->nns;
}

/**
 * Record the NVMe controllers on the bus, up to `NVME_CONTROLLERS`, in the
 * order the bus lists them. A controller an earlier call recorded keeps its
 * record, and so its state and its pages.
 */
static void nvme_discover(void)
{
    pci_device_t dev, skip;
    pci_device_t *after = 0;
    int i;

    while (pci_find_device_skip(PCI_CLASS_MASS_STORAGE, NVME_PCI_SUBCLASS, after, &dev)) {
        skip = dev;
        after = &skip;
        if (dev.prog_if != NVME_PCI_PROGIF) {
            continue;
        }
        for (i = 0; i < nvme_nctrls; i++) {
            if (nvme_ctrls[i].pci.bus == dev.bus && nvme_ctrls[i].pci.device == dev.device &&
                nvme_ctrls[i].pci.function == dev.function) {
                break;
            }
        }
        if (i < nvme_nctrls) {
            continue;
        }
        if (nvme_nctrls >= NVME_CONTROLLERS) {
            klog(KLOG_WARN, "nvme",
                 "%X:%X at %d:%d.%d: a controller past the %d this driver drives",
                 (unsigned)dev.vendor_id, (unsigned)dev.device_id, (int)dev.bus, (int)dev.device,
                 (int)dev.function, NVME_CONTROLLERS);
            continue;
        }
        spin_lock_init(&nvme_ctrls[nvme_nctrls].sq_lock, "nvme_sq_lock");
        spin_lock_init(&nvme_ctrls[nvme_nctrls].cq_poll_lock, "nvme_cq_poll_lock");
        spin_lock_init(&nvme_ctrls[nvme_nctrls].bounce_lock, "nvme_bounce_lock");
        nvme_ctrls[nvme_nctrls].number = nvme_nctrls;
        nvme_ctrls[nvme_nctrls].pci = dev;
        nvme_ctrls[nvme_nctrls].vector = -1;
        klog(KLOG_DEBUG, "nvme", "%d: found: %X:%X at %d:%d.%d", nvme_nctrls,
             (unsigned)dev.vendor_id, (unsigned)dev.device_id, (int)dev.bus, (int)dev.device,
             (int)dev.function);
        nvme_nctrls++;
    }
}

int nvme_init(void)
{
    int i, published = 0;

    nvme_discover();
    if (nvme_nctrls == 0) {
        klog(KLOG_INFO, "nvme", "none: no NVMe controller on the bus");
        return -1;
    }
    for (i = 0; i < nvme_nctrls; i++) {
        struct nvme_ctrl *c = &nvme_ctrls[i];

        if (!c->up) {
            if (nvme_map(c) != 0 || nvme_alloc(c) != 0 || nvme_bring_up(c) != 0) {
                klog(KLOG_ERR, "nvme", "%d: unusable: %s", c->number, nvme_why);
                continue;
            }
            nvme_scan_namespaces(c);
            c->up = 1;
        }
        published += nvme_publish(c);
    }
    return published > 0 ? 0 : -1;
}

/*
 * Commands on the I/O queue, polled and interrupt-driven alike.
 */

/**
 * One transfer as the driver issues it: a read, a write or a flush. `buf`
 * is the memory the controller is given; `out` is the same memory for a
 * read, which the bounce path copies into, and NULL for a write. A read
 * into page frames names them in `frames`, with `buf` NULL; only a request
 * does (`BLOCK_FRAMES`).
 */
struct nvme_xfer {
    struct nvme_ns *ns;
    uint8_t opcode;
    uint64_t lba;
    uint32_t count;
    const uint8_t *buf;
    uint8_t *out;
    const uintptr_t *frames; /* the request's frames, or NULL */
    uint32_t control;        /* NVME_RW_FUA or 0 */
};

/** The ATA command the disk policy judges an NVMe command by: a read by a
 * read, a write by a write and a flush by a flush; any other opcode by 0,
 * which the read-only policy does not allow. */
static uint8_t nvme_policy_command(uint8_t opcode)
{
    switch (opcode) {
    case NVME_CMD_READ:
        return DISKCMD_READ_DMA_EXT;
    case NVME_CMD_WRITE:
        return DISKCMD_WRITE_DMA_EXT;
    case NVME_CMD_FLUSH:
        return DISKCMD_FLUSH_CACHE_EXT;
    default:
        return 0;
    }
}

/**
 * Describe `bytes` at `buf` in `cmd`'s two PRP entries: the first with its
 * offset into its page, and the second the next page or, past two pages,
 * `s`'s list of the rest, a page each. Returns 0, or -1 when a page has no
 * physical address or the buffer is not aligned to four bytes, which the
 * first entry requires.
 */
static int nvme_prps(struct nvme_slot *s, struct nvme_sqe *cmd, const uint8_t *buf, uint32_t bytes)
{
    uint32_t first = PAGE_SIZE - (uint32_t)((uintptr_t)buf & (PAGE_SIZE - 1u));
    uint32_t n = 0;

    cmd->prp1 = nvme_phys(buf);
    cmd->prp2 = 0;
    if (((uintptr_t)buf & 3u) != 0 || cmd->prp1 == 0) {
        return -1;
    }
    if (bytes <= first) {
        return 0;
    }
    buf += first;
    bytes -= first;
    if (bytes <= PAGE_SIZE) {
        cmd->prp2 = nvme_phys(buf);
        return cmd->prp2 ? 0 : -1;
    }
    while (bytes > 0) {
        uint64_t phys = nvme_phys(buf);

        if (phys == 0 || n >= NVME_PRP_ENTRIES) {
            return -1;
        }
        s->prp_list[n++] = phys;
        buf += bytes > PAGE_SIZE ? PAGE_SIZE : bytes;
        bytes -= bytes > PAGE_SIZE ? PAGE_SIZE : bytes;
    }
    cmd->prp2 = s->prp_phys;
    return 0;
}

/**
 * Describe `bytes` in the page frames `frames` in `cmd`'s two PRP entries,
 * as `nvme_prps` describes a buffer: the first frame, then the second or
 * `s`'s list of the rest. Returns 0, or -1 for more pages than the list
 * holds.
 */
static int nvme_frame_prps(struct nvme_slot *s, struct nvme_sqe *cmd, const uintptr_t *frames,
                           uint32_t bytes)
{
    uint32_t pages = (bytes + PAGE_SIZE - 1u) / PAGE_SIZE, n;

    cmd->prp1 = frames[0];
    cmd->prp2 = 0;
    if (pages <= 1) {
        return 0;
    }
    if (pages == 2) {
        cmd->prp2 = frames[1];
        return 0;
    }
    if (pages - 1u > NVME_PRP_ENTRIES) {
        return -1;
    }
    for (n = 1; n < pages; n++) {
        s->prp_list[n - 1u] = frames[n];
    }
    cmd->prp2 = s->prp_phys;
    return 0;
}

/** Build `xf` as the command in slot `s`. Returns 0, or -1 when the disk
 * policy does not allow it or its buffer cannot be described. */
static int nvme_build(const struct nvme_ctrl *c, struct nvme_slot *s, const struct nvme_xfer *xf,
                      struct nvme_sqe *cmd)
{
    if (!diskcmd_allowed(nvme_policy_command(xf->opcode))) {
        klog(KLOG_WARN, "nvme", "%d: refused: command 0x%X: %s", c->number, (unsigned)xf->opcode,
             diskcmd_policy_banner);
        return -1;
    }
    nvme_cmd_clear(cmd);
    cmd->cdw0 = (uint32_t)xf->opcode | ((uint32_t)s->cid << 16);
    cmd->nsid = xf->ns->nsid;
    if (xf->opcode != NVME_CMD_FLUSH) {
        if ((xf->frames ? nvme_frame_prps(s, cmd, xf->frames, xf->count * BLOCK_SECTOR_SIZE)
                        : nvme_prps(s, cmd, xf->buf, xf->count * BLOCK_SECTOR_SIZE)) != 0) {
            klog(KLOG_WARN, "nvme", "%d: refused: a buffer the PRP list cannot describe",
                 c->number);
            return -1;
        }
        cmd->cdw10 = (uint32_t)xf->lba;
        cmd->cdw11 = (uint32_t)(xf->lba >> 32);
        cmd->cdw12 = (xf->count - 1u) | xf->control;
    }
    s->opcode = xf->opcode;
    s->ns = xf->ns;
    return 0;
}

/** A free slot of `c`, marked busy under a fresh command identifier, or
 * NULL. `sq_lock` is held. */
static struct nvme_slot *nvme_slot_take(struct nvme_ctrl *c)
{
    uint32_t i;

    for (i = 0; i < c->nslots; i++) {
        struct nvme_slot *s = &c->slots[i];

        if (s->busy) {
            continue;
        }
        c->seq = (uint16_t)(c->seq + 1u);
        s->cid = (uint16_t)(((uint32_t)c->seq << 3) | i);
        if (s->cid == 0xFFFFu) {
            c->seq = 0;
            s->cid = (uint16_t)i;
        }
        s->busy = 1;
        s->done = 0;
        s->status = 0;
        s->request = 0;
        return s;
    }
    return 0;
}

/** A write of `ns` was answered without a flush: the disk is marked, and
 * the count of such writes moves on. `sq_lock` is held. */
static void nvme_unflushed(struct nvme_ns *ns)
{
    ns->wseq++;
    ns->dev.unflushed = 1;
}

/**
 * A flush of `ns` issued when its count of unflushed writes was `fseq` has
 * finished well. It covers every write answered before it was issued
 * (NVMe 1.4, 6.8), and so clears the mark unless a write was answered
 * unflushed while it ran. The mark is cleared here and not at the issue,
 * so that a second caller's flush finds it set until this one has finished
 * and waits on a flush of its own instead of reporting what is not yet on
 * the medium. `sq_lock` is held.
 */
static void nvme_flushed(struct nvme_ns *ns, uint32_t fseq)
{
    if (ns->wseq == fseq) {
        ns->dev.unflushed = 0;
    }
}

/** Note when the command of the request in `s` is issued (`nvme_out_long`). */
static void nvme_note_sent(struct nvme_slot *s)
{
    s->sent = rtc_ticks_now();
    s->sent_periods = s->request->periods;
}

/**
 * Issue a flush of `ns` as the second half of the write in slot `s`, which
 * the controller has answered: FUA made that write's own blocks durable and
 * no others (NVMe 1.4, Figure 406), and a durable write, one without
 * `BLOCK_REQ_NOFLUSH`, must leave every write answered before it on the
 * medium too, as the buffer cache's write after an unflushed one expects.
 * Returns 0, or -1 when the flush cannot be built. `sq_lock` is held.
 */
static int nvme_flush_half(struct nvme_ctrl *c, struct nvme_slot *s, struct nvme_ns *ns)
{
    struct nvme_xfer xf;
    struct nvme_sqe cmd;

    xf.ns = ns;
    xf.opcode = NVME_CMD_FLUSH;
    xf.lba = 0;
    xf.count = 0;
    xf.buf = 0;
    xf.out = 0;
    xf.frames = NULL;
    xf.control = 0;
    if (nvme_build(c, s, &xf, &cmd) != 0) {
        return -1;
    }
    s->flushing = 1;
    s->fseq = ns->wseq;
    nvme_note_sent(s);
    block_count_flush();
    nvme_push(c, &c->io, &cmd);
    return 0;
}

/**
 * The controller has answered the command `e` identifies. A request is
 * completed and its slot freed; a polled command is marked done for its
 * caller, who frees the slot. A write whose request has `BLOCK_REQ_NOFLUSH`
 * marks the disk; a durable write, answered while the disk is marked,
 * has a flush issued in its slot before it is completed; a flush that
 * finishes well clears the mark (`nvme_flushed`). A completion whose
 * identifier matches no command in flight is dropped with a record. Both
 * `cq_poll_lock` and `sq_lock` are held, and the request is completed under
 * them, the request pool's lock nesting inside.
 */
static void nvme_complete(struct nvme_ctrl *c, const struct nvme_cqe *e)
{
    struct nvme_slot *s = &c->slots[e->cid & NVME_SLOT_MASK];
    struct block_request *r = s->request;
    uint16_t status = nvme_status(e->status);
    int rc = status ? -EIO : 0;

    if (!s->busy || s->cid != e->cid) {
        klog(KLOG_WARN, "nvme", "%d: a completion for no command: cid 0x%X", c->number,
             (unsigned)e->cid);
        return;
    }
    if (status != 0) {
        klog(KLOG_WARN, "nvme", "%d: namespace %d: command 0x%X failed: status 0x%X", c->number,
             (int)s->ns->nsid, (unsigned)s->opcode, (unsigned)status);
    }
    c->silent = 0;
    if (!r) {
        s->status = status;
        s->done = 1;
        return;
    }
    if (rc == 0 && s->opcode == NVME_CMD_WRITE && (r->flags & BLOCK_REQ_NOFLUSH)) {
        nvme_unflushed(s->ns);
    } else if (rc == 0 && s->opcode == NVME_CMD_WRITE && s->ns->dev.unflushed) {
        if (nvme_flush_half(c, s, s->ns) == 0) {
            return;
        }
        rc = -EIO;
    } else if (rc == 0 && s->opcode == NVME_CMD_FLUSH) {
        nvme_flushed(s->ns, s->fseq);
    }
    s->flushing = 0;
    s->request = 0;
    s->busy = 0;
    latency_span(LAT_DISK, r->taken_us, timer_now_us());
    block_request_complete(r, s->generation, rc);
}

/**
 * Take every completion the I/O queue has, as Linux's `nvme_poll_cq`
 * (pci.c:1154-1173). `cq_poll_lock` is held, the controller is not being
 * reset, and each entry is acted on under `sq_lock`, taken for it alone.
 */
static void nvme_reap(struct nvme_ctrl *c)
{
    struct nvme_cqe e;

    while (nvme_pop(c, &c->io, &e)) {
        spin_lock(&c->sq_lock);
        nvme_complete(c, &e);
        spin_unlock(&c->sq_lock);
    }
}

/** The next namespace of `c` with a request waiting, taken in turn, or
 * NULL. `sq_lock` is held. */
static struct nvme_ns *nvme_next_waiting(struct nvme_ctrl *c)
{
    int i;

    for (i = 0; i < c->nns; i++) {
        struct nvme_ns *ns = &c->ns[(c->next_ns + i) % c->nns];

        if (ns->queue_head) {
            c->next_ns = (c->next_ns + i + 1) % c->nns;
            return ns;
        }
    }
    return 0;
}

/**
 * Issue request `r` of `ns` in slot `s`: a read, a write that is on the
 * medium when it is answered unless the request lets it stay in the disk's
 * cache, or a flush, which notes the count of unflushed writes it covers
 * (`nvme_flushed`). Returns 0, or -1 when the command cannot be built.
 * `sq_lock` is held.
 */
static int nvme_issue(struct nvme_ctrl *c, struct nvme_slot *s, struct nvme_ns *ns,
                      struct block_request *r)
{
    struct nvme_xfer xf;
    struct nvme_sqe cmd;

    xf.ns = ns;
    xf.lba = r->lba;
    xf.count = r->count;
    xf.buf = r->page;
    xf.out = r->page;
    xf.frames = r->frames;
    xf.control = 0;
    if (r->flags & BLOCK_REQ_FLUSH) {
        xf.opcode = NVME_CMD_FLUSH;
    } else if (r->write) {
        xf.opcode = NVME_CMD_WRITE;
        xf.control = (r->flags & BLOCK_REQ_NOFLUSH) ? 0 : NVME_RW_FUA;
    } else {
        xf.opcode = NVME_CMD_READ;
    }
    if (nvme_build(c, s, &xf, &cmd) != 0) {
        return -1;
    }
    s->flushing = 0;
    if (xf.opcode == NVME_CMD_FLUSH) {
        s->fseq = ns->wseq;
        block_count_flush();
    }
    s->request = r;
    s->generation = r->generation;
    nvme_note_sent(s);
    nvme_push(c, &c->io, &cmd);
    return 0;
}

/**
 * Issue waiting requests while slots are free, the namespaces taking turns.
 * A controller being reset is left alone, and a dead one answers each
 * waiting request with EIO. `sq_lock` is held.
 */
static void nvme_start_next(struct nvme_ctrl *c)
{
    while (!c->resetting) {
        struct nvme_ns *ns = nvme_next_waiting(c);
        struct nvme_slot *s = 0;
        struct block_request *r;

        if (!ns || (!c->dead && (s = nvme_slot_take(c)) == 0)) {
            break;
        }
        r = ns->queue_head;
        ns->queue_head = r->queued;
        if (!ns->queue_head) {
            ns->queue_tail = 0;
        }
        r->queued = 0;
        if (c->dead || nvme_issue(c, s, ns, r) != 0) {
            if (s) {
                s->busy = 0;
            }
            block_request_complete(r, r->generation, -EIO);
        }
    }
}

/** Take both of `c`'s locks, `cq_poll_lock` first, with interrupts off, and
 * return the state `nvme_unlock` puts back. */
static uint32_t nvme_lock(struct nvme_ctrl *c)
{
    uint32_t flags = spin_lock_irqsave(&c->cq_poll_lock);

    spin_lock(&c->sq_lock);
    return flags;
}

/** Give back what `nvme_lock` took. */
static void nvme_unlock(struct nvme_ctrl *c, uint32_t flags)
{
    spin_unlock(&c->sq_lock);
    spin_unlock_irqrestore(&c->cq_poll_lock, flags);
}

/** Go on to `step` of `c`'s reset, which has `us` microseconds. Both locks are
 * held. */
static void nvme_reset_to(struct nvme_ctrl *c, int step, uint32_t us)
{
    c->resetting = step;
    c->reset_left = us;
}

/** The microseconds CAP.TO allows for CSTS.RDY to follow CC.EN. */
static uint32_t nvme_ready_us(const struct nvme_ctrl *c)
{
    return c->ready_steps * NVME_READY_POLL_US;
}

/**
 * Take back every command in flight on `c`, which holds none of them any more:
 * it has stopped, or was cut off from memory. A request goes to the head of its
 * namespace's queue and is sent once more, and ends with `EIO` when it had been
 * sent twice, or when `c` is out of use. A write the disk had already done is
 * done again with the same bytes, and nothing newer is on its sectors, since no
 * request that shares one runs beside it and the request pool refuses a write
 * over one it gave up on. A flush covers what it covered, since it runs again
 * after the writes it was issued after. A polled command is marked done with
 * `NVME_STATUS_RESET`, and its slot stays busy until its caller has read that
 * and frees it, since a slot freed here could be taken by another command
 * before the caller looked. Both locks are held.
 */
static void nvme_take_back(struct nvme_ctrl *c)
{
    uint32_t i;

    for (i = NVME_SLOTS; i-- > 0;) {
        struct nvme_slot *s = &c->slots[i];
        struct block_request *r = s->request;

        if (!s->busy || s->done) {
            continue;
        }
        if (!r) {
            s->status = NVME_STATUS_RESET;
            s->done = 1;
            continue;
        }
        s->flushing = 0;
        s->request = 0;
        s->busy = 0;
        if (c->dead || r->again) {
            block_request_complete(r, s->generation, -EIO);
            continue;
        }
        r->again = 1;
        r->queued = s->ns->queue_head;
        s->ns->queue_head = r;
        if (!s->ns->queue_tail) {
            s->ns->queue_tail = r;
        }
    }
}

/** End `c`'s reset, or do without one, because of `why`: the controller is
 * stopped, cut off from memory and out of use until the next start, and every
 * command it had or is given ends with `EIO`. Both locks are held. */
static void nvme_give_up(struct nvme_ctrl *c, const char *why)
{
    nvme_w32(c, NVME_CC, NVME_CC_ENTRIES);
    nvme_cut_off(c);
    klog(KLOG_ERR, "nvme", "%d: recovery: failed: %s; the controller is out of use", c->number,
         why);
    c->dead = 1;
    c->resetting = 0;
    nvme_take_back(c);
    nvme_start_next(c);
}

/** `c` failed as a whole, or started again by itself, and may have lost what
 * was in its cache: count that for whoever wrote it (`restarts` in block.h),
 * since the flush that is sent again would answer for writes that are gone.
 * `sq_lock` is held. */
static void nvme_cache_lost(struct nvme_ctrl *c)
{
    int i;

    for (i = 0; i < c->nns; i++) {
        struct nvme_ns *ns = &c->ns[i];

        if (ns->dev.unflushed) {
            ns->dev.unflushed = 0;
            ns->dev.restarts++;
            klog(KLOG_ERR, "nvme", "%d: namespace %d: the writes in the disk's cache may be lost",
                 c->number, (int)ns->nsid);
        }
    }
}

static void nvme_reset_run(void);
static struct svc_timer nvme_reset_timer = SVC_TIMER_INIT(nvme_reset_run);

/**
 * Begin a reset of `c` because of `why`, as Linux's `nvme_timeout` and
 * `nvme_reset_work` do (drivers/nvme/host/pci.c).
 *
 * Disabling the controller is the way to be sure it writes into no buffer it
 * was given again: the reset aborts every command in flight, and none of them
 * completes after. Its register waits may take as long as CAP.TO says, up to
 * two minutes, so the reset is a row of steps and no processor waits it out:
 * `nvme_reset_step` looks once and moves it on, at each tick by
 * `nvme_reset_timer`, and more often while a polled caller waits. Meanwhile
 * `resetting` keeps the interrupt, the polled commands and the queues off the
 * controller. One that has answered no command since a reset NVME_LATE_TICKS
 * ago is given up instead. No reset runs, `c` is in use, and both locks are
 * held.
 */
static void nvme_reset_begin(struct nvme_ctrl *c, const char *why)
{
    uint32_t control = nvme_r32(c, NVME_CC), csts = nvme_r32(c, NVME_CSTS);
    uint64_t now = rtc_ticks_now();

    klog(KLOG_WARN, "nvme", "%d: recovery: %s; resetting the controller", c->number, why);
    if (!(control & NVME_CC_EN) || (csts & NVME_CSTS_CFS)) {
        nvme_cache_lost(c);
    }
    if (!c->silent) {
        c->silent = 1;
        c->silent_at = now;
    } else if (now - c->silent_at >= NVME_LATE_TICKS) {
        nvme_give_up(c, "no command was answered since the last reset");
        return;
    }
    c->reset_us = timer_now_us();
    if ((control & NVME_CC_EN) && !(csts & (NVME_CSTS_RDY | NVME_CSTS_CFS))) {
        nvme_reset_to(c, NVME_RESET_RISE, nvme_ready_us(c));
    } else {
        nvme_w32(c, NVME_CC, control & ~NVME_CC_EN);
        nvme_reset_to(c, NVME_RESET_STOP, nvme_ready_us(c));
    }
    svc_timer_in(&nvme_reset_timer, 1);
}

/** Send the admin command `n` of `c`'s reset, which makes the I/O queues. Both
 * locks are held. */
static void nvme_reset_queue(struct nvme_ctrl *c, int n)
{
    struct nvme_sqe cmd;

    nvme_queue_command(c, n, &cmd);
    c->reset_queue = n;
    c->reset_cid = nvme_admin_send(c, &cmd);
    nvme_reset_to(c, NVME_RESET_QUEUES, NVME_RESET_ADMIN_US);
}

/** A look at `c`'s reset while its I/O queues are made: send the next command
 * when the last was answered, and after the last end the reset, with the
 * commands it took back sent again. `over` says that the wait has run out. Both
 * locks are held. */
static void nvme_reset_queues(struct nvme_ctrl *c, int over)
{
    uint16_t status;

    if (!nvme_admin_answered(c, c->reset_cid, &status)) {
        if (over) {
            nvme_give_up(c, "an admin command was not answered");
        }
        return;
    }
    if (status != 0) {
        nvme_give_up(c, nvme_queue_refused[c->reset_queue]);
    } else if (c->reset_queue + 1 < NVME_QUEUE_COMMANDS) {
        nvme_reset_queue(c, c->reset_queue + 1);
    } else {
        klog(KLOG_WARN, "nvme", "%d: recovery: the controller answers again", c->number);
        c->resetting = 0;
        nvme_start_next(c);
    }
}

/**
 * Look once at the reset that runs on `c` and move it on: from a controller on
 * its way up to one told to stop; from one that has stopped, whose commands are
 * taken back, to one told to start; and from one that has started to its queues
 * (`nvme_reset_queues`). A controller that has gone from the bus, fails, or
 * does not get there in its time is given up (`nvme_give_up`). Both locks are
 * held.
 */
static void nvme_reset_step(struct nvme_ctrl *c)
{
    uint32_t now = timer_now_us(), passed = now - c->reset_us, csts = nvme_r32(c, NVME_CSTS);
    int over;

    passed = passed < NVME_RESET_LOOK_US ? passed : NVME_RESET_LOOK_US;
    over = passed >= c->reset_left;
    c->reset_left -= over ? c->reset_left : passed;
    c->reset_us = now;
    if (csts == 0xFFFFFFFFu) {
        nvme_give_up(c, "the controller does not answer");
    } else if (c->resetting == NVME_RESET_QUEUES) {
        nvme_reset_queues(c, over);
    } else if (c->resetting == NVME_RESET_RISE) {
        if (over || (csts & (NVME_CSTS_RDY | NVME_CSTS_CFS))) {
            nvme_w32(c, NVME_CC, nvme_r32(c, NVME_CC) & ~NVME_CC_EN);
            nvme_reset_to(c, NVME_RESET_STOP, nvme_ready_us(c));
        }
    } else if (c->resetting == NVME_RESET_STOP) {
        if (!(csts & NVME_CSTS_RDY)) {
            nvme_take_back(c);
            nvme_enable(c);
            nvme_reset_to(c, NVME_RESET_START, nvme_ready_us(c));
        } else if (over) {
            nvme_give_up(c, "the controller did not stop");
        }
    } else if (csts & NVME_CSTS_CFS) {
        nvme_give_up(c, "the controller reported a fatal status");
    } else if (csts & NVME_CSTS_RDY) {
        nvme_queue_reset(&c->io);
        nvme_reset_queue(c, 0);
    } else if (over) {
        nvme_give_up(c, "the controller did not become ready");
    }
}

/** Move on each reset that runs, and come again a tick later while one does.
 * The function of `nvme_reset_timer`, with interrupts off and no lock held. */
static void nvme_reset_run(void)
{
    int i, running = 0;

    for (i = 0; i < nvme_nctrls; i++) {
        struct nvme_ctrl *c = &nvme_ctrls[i];
        uint32_t flags = nvme_lock(c);

        if (c->resetting) {
            nvme_reset_step(c);
        }
        running |= c->resetting;
        nvme_unlock(c, flags);
    }
    if (running) {
        svc_timer_in(&nvme_reset_timer, 1);
    }
}

/** Take what the controller has answered, or, while a reset runs, move that on.
 * Returns with both locks held, for `nvme_unlock` of the state returned. */
static uint32_t nvme_look(struct nvme_ctrl *c)
{
    uint32_t flags = spin_lock_irqsave(&c->cq_poll_lock);

    if (!c->resetting) {
        nvme_reap(c);
    }
    spin_lock(&c->sq_lock);
    if (c->resetting) {
        nvme_reset_step(c);
    }
    return flags;
}

/**
 * A slot for a polled command, reaping completions while every slot is
 * busy. Slots that stay busy through the whole wait are a controller that
 * stopped answering, which is reset; a reset that runs is waited for. NULL when
 * the controller is out of use.
 */
static struct nvme_slot *nvme_slot_wait(struct nvme_ctrl *c)
{
    uint32_t steps = nvme_cmd_steps();

    for (;;) {
        uint32_t flags = nvme_look(c);
        struct nvme_slot *s = 0;
        int dead;

        if (!c->resetting && !c->dead) {
            s = nvme_slot_take(c);
            if (!s && --steps == 0) {
                nvme_reset_begin(c, "no command slot came free");
                steps = nvme_cmd_steps();
            }
        }
        dead = c->dead;
        nvme_unlock(c, flags);
        if (s || dead) {
            return s;
        }
        nvme_poll_step(NVME_POLL_US);
    }
}

/**
 * Issue `xf` and poll for its answer: 0 when the controller answered success,
 * `-EIO` when it answered an error or is out of use, -1 when the command could
 * not be built, and `NVME_TAKEN_BACK` when a reset took the command from the
 * controller, or ran before it was issued.
 *
 * The completion may be taken by this loop or by the interrupt handler,
 * on any processor, which marks the slot done either way under `sq_lock`.
 * The slot stays this caller's until it frees it, after the answer or after the
 * reset that took the command (`nvme_take_back`). The wait neither sleeps nor
 * allocates, so it serves a page fault with interrupts off.
 *
 * When the wait runs out, the command is still in flight at a look made under
 * both locks, and the controller is reset under the same hold of them, as
 * Linux's `nvme_timeout` polls for a missed completion first
 * (drivers/nvme/host/pci.c:1458-1471). A reset that another caller began is
 * waited for as this one is, and its time is not the command's.
 */
static int nvme_polled_once(struct nvme_ctrl *c, const struct nvme_xfer *xf)
{
    struct nvme_slot *s = nvme_slot_wait(c);
    struct nvme_sqe cmd;
    int masked = !kirq_enabled();
    uint32_t steps = nvme_cmd_steps();
    uint32_t flags;
    int rc;

    if (!s) {
        return -EIO;
    }
    flags = spin_lock_irqsave(&c->sq_lock);
    if (c->resetting || c->dead || s->done || nvme_build(c, s, xf, &cmd) != 0) {
        rc = c->dead ? -EIO : c->resetting || s->done ? NVME_TAKEN_BACK : -1;
        s->busy = 0;
        nvme_start_next(c);
        spin_unlock_irqrestore(&c->sq_lock, flags);
        return rc;
    }
    nvme_push(c, &c->io, &cmd);
    spin_unlock_irqrestore(&c->sq_lock, flags);
    for (;;) {
        flags = nvme_look(c);
        block_count_poll();
        if (s->done) {
            break;
        }
        if (!c->resetting && steps-- == 0) {
            klog(KLOG_WARN, "nvme", "%d: namespace %d: command 0x%X failed: %s", c->number,
                 (int)xf->ns->nsid, (unsigned)xf->opcode,
                 masked ? "no answer in five seconds with interrupts off"
                        : "no answer in thirty seconds");
            nvme_reset_begin(c, "a command was not answered");
        }
        nvme_unlock(c, flags);
        nvme_poll_step(NVME_POLL_US);
    }
    rc = s->status == 0 ? 0 : s->status == NVME_STATUS_RESET && !c->dead ? NVME_TAKEN_BACK : -EIO;
    s->busy = 0;
    nvme_start_next(c);
    nvme_unlock(c, flags);
    return rc;
}

/** Issue `xf` and poll for its answer, once more when a reset took it back, as
 * a queued request is sent twice (`nvme_take_back`). Returns as
 * `nvme_polled_once` does, with `-EIO` when a reset took both. */
static int nvme_polled(struct nvme_ctrl *c, const struct nvme_xfer *xf)
{
    int rc = nvme_polled_once(c, xf);

    if (rc == NVME_TAKEN_BACK) {
        rc = nvme_polled_once(c, xf);
    }
    return rc == NVME_TAKEN_BACK ? -EIO : rc;
}

/**
 * A polled transfer of at most a page through the controller's bounce
 * page, for a buffer the PRP entries cannot describe because it is not
 * aligned to four bytes. The bounce page is one per controller, so
 * `bounce_lock` is held throughout, with interrupts masked.
 */
static int nvme_bounced(struct nvme_ctrl *c, const struct nvme_xfer *xf)
{
    struct nvme_xfer b = *xf;
    uint32_t bytes = xf->count * BLOCK_SECTOR_SIZE, i;
    uint32_t flags = spin_lock_irqsave(&c->bounce_lock);
    int rc;

    b.buf = c->bounce;
    b.out = c->bounce;
    if (xf->opcode == NVME_CMD_WRITE) {
        for (i = 0; i < bytes; i++) {
            c->bounce[i] = xf->buf[i];
        }
    }
    rc = nvme_polled(c, &b);
    if (rc == 0 && xf->opcode == NVME_CMD_READ) {
        for (i = 0; i < bytes; i++) {
            xf->out[i] = c->bounce[i];
        }
    }
    spin_unlock_irqrestore(&c->bounce_lock, flags);
    return rc;
}

/**
 * Carry out `xf` by polling, in commands of at most the controller's limit,
 * or of a page through the bounce page for a buffer that is not aligned to
 * four bytes. `xf` is advanced past what each command moved.
 */
static int nvme_polled_rw(struct nvme_xfer *xf)
{
    struct nvme_ctrl *c = xf->ns->ctrl;
    uint32_t count = xf->count;
    int odd = ((uintptr_t)xf->buf & 3u) != 0;
    uint32_t most = odd ? PAGE_SIZE / BLOCK_SECTOR_SIZE : c->max_sectors;

    while (count > 0) {
        uint32_t bytes;
        int rc;

        xf->count = count > most ? most : count;
        rc = odd ? nvme_bounced(c, xf) : nvme_polled(c, xf);
        if (rc != 0) {
            return rc;
        }
        bytes = xf->count * BLOCK_SECTOR_SIZE;
        xf->lba += xf->count;
        xf->buf += bytes;
        if (xf->out) {
            xf->out += bytes;
        }
        count -= xf->count;
    }
    return 0;
}

static int nvme_flush_polled(struct nvme_ns *ns);

/** A polled transfer of `count` sectors at `lba` of the device's namespace,
 * from `src` for a write or into `dst` for a read. A write is on the medium
 * when it is answered: it is sent with FUA, and followed by a flush while
 * the disk has writes answered unflushed, which FUA does not cover. */
static int nvme_rw(block_device_t *device, uint64_t lba, uint32_t count, const void *src, void *dst)
{
    struct nvme_xfer xf;
    uint32_t flags;
    int rc, unflushed;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba) {
        return -EIO;
    }
    xf.ns = (struct nvme_ns *)device->drvdata;
    xf.opcode = dst ? NVME_CMD_READ : NVME_CMD_WRITE;
    xf.lba = lba;
    xf.count = count;
    xf.buf = dst ? (const uint8_t *)dst : (const uint8_t *)src;
    xf.out = (uint8_t *)dst;
    xf.frames = NULL;
    xf.control = dst ? 0 : NVME_RW_FUA;
    rc = nvme_polled_rw(&xf);
    if (rc != 0 || dst) {
        return rc;
    }
    flags = spin_lock_irqsave(&xf.ns->ctrl->sq_lock);
    unflushed = device->unflushed;
    spin_unlock_irqrestore(&xf.ns->ctrl->sq_lock, flags);
    return unflushed ? nvme_flush_polled(xf.ns) : 0;
}

/** The device's read, polled. */
static int nvme_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer)
{
    return nvme_rw(device, lba, count, 0, buffer);
}

/** The device's write, polled and on the medium when it returns. */
static int nvme_write(block_device_t *device, uint64_t lba, uint32_t count, const void *buffer)
{
    return nvme_rw(device, lba, count, buffer, 0);
}

/**
 * The device's `write_cached`: a polled write without FUA and without the
 * flush, so that it may wait in the disk's cache until `nvme_flush_now`.
 * The disk is marked unflushed once the controller has answered, or failed,
 * the write, as a queued write with `BLOCK_REQ_NOFLUSH` is
 * (`nvme_unflushed`): a flush issued before the answer may not cover it,
 * and one that ends after the mark leaves it set. Returns 0 or `-EIO`.
 */
static int nvme_write_cached(block_device_t *device, uint64_t lba, uint32_t count,
                             const void *buffer)
{
    struct nvme_xfer xf;
    uint32_t flags;
    int rc;

    if (count == 0 || lba > device->sector_count || count > device->sector_count - lba) {
        return -EIO;
    }
    xf.ns = (struct nvme_ns *)device->drvdata;
    xf.opcode = NVME_CMD_WRITE;
    xf.lba = lba;
    xf.count = count;
    xf.buf = (const uint8_t *)buffer;
    xf.out = 0;
    xf.frames = NULL;
    xf.control = 0;
    rc = nvme_polled_rw(&xf);
    flags = spin_lock_irqsave(&xf.ns->ctrl->sq_lock);
    nvme_unflushed(xf.ns);
    spin_unlock_irqrestore(&xf.ns->ctrl->sq_lock, flags);
    return rc;
}

/** The device's `flush_now`: a Flush by polling (`nvme_flush_polled`), and
 * `-EIO` too when writes were lost from the disk's cache since the last
 * (`block_restart_told`). */
static int nvme_flush_now(block_device_t *device)
{
    int rc = nvme_flush_polled((struct nvme_ns *)device->drvdata);
    int told = block_restart_told(device);

    return rc != 0 ? rc : told;
}

/** Flush the disk's cache by polling, clearing the unflushed mark as a
 * queued flush clears it (`nvme_flushed`). The count of unflushed writes is
 * read before the flush is issued, so the flush covers at least those. */
static int nvme_flush_polled(struct nvme_ns *ns)
{
    struct nvme_xfer xf;
    uint32_t flags = spin_lock_irqsave(&ns->ctrl->sq_lock);
    uint32_t fseq = ns->wseq;
    int rc;

    spin_unlock_irqrestore(&ns->ctrl->sq_lock, flags);
    xf.ns = ns;
    xf.opcode = NVME_CMD_FLUSH;
    xf.lba = 0;
    xf.count = 0;
    xf.buf = 0;
    xf.out = 0;
    xf.frames = NULL;
    xf.control = 0;
    block_count_flush();
    rc = nvme_polled(ns->ctrl, &xf);
    if (rc == 0) {
        flags = spin_lock_irqsave(&ns->ctrl->sq_lock);
        nvme_flushed(ns, fseq);
        spin_unlock_irqrestore(&ns->ctrl->sq_lock, flags);
    }
    return rc;
}

/** The device's `submit`: queue `r` on its namespace and issue what the
 * free slots allow, under `sq_lock`, as Linux's `nvme_queue_rq` copies the
 * command in under it (pci.c:959-986). Returns 0, or `-EIO` for a range
 * past the disk. */
static int nvme_submit(block_device_t *device, struct block_request *r)
{
    struct nvme_ns *ns = (struct nvme_ns *)device->drvdata;
    uint32_t flags;

    if (r->count == 0 || r->lba > device->sector_count ||
        r->count > device->sector_count - r->lba) {
        return -EIO;
    }
    r->queued = 0;
    flags = spin_lock_irqsave(&ns->ctrl->sq_lock);
    if (ns->queue_tail) {
        ns->queue_tail->queued = r;
    } else {
        ns->queue_head = r;
    }
    ns->queue_tail = r;
    nvme_start_next(ns->ctrl);
    spin_unlock_irqrestore(&ns->ctrl->sq_lock, flags);
    return 0;
}

/** The device's `flush`: `r` queued as a flush request, or, with `r` NULL,
 * a flush by polling for a caller that cannot sleep. */
static int nvme_flush_submit(block_device_t *device, struct block_request *r)
{
    if (!r) {
        return nvme_flush_polled((struct nvme_ns *)device->drvdata);
    }
    r->flags |= BLOCK_REQ_FLUSH;
    return nvme_submit(device, r);
}

/** Whether a request's command has been out on `c` for `NVME_LATE_TICKS` and
 * `NVME_LATE_PERIODS`. A polled command is its caller's to wait for. `sq_lock`
 * is held. */
static int nvme_out_long(const struct nvme_ctrl *c)
{
    uint64_t now = rtc_ticks_now();
    uint32_t i;

    for (i = 0; i < NVME_SLOTS; i++) {
        const struct nvme_slot *s = &c->slots[i];

        if (s->busy && s->request && now - s->sent >= NVME_LATE_TICKS &&
            s->request->periods - s->sent_periods >= NVME_LATE_PERIODS) {
            return 1;
        }
    }
    return 0;
}

/** Why `c` has to be reset when a request on it has waited a period, or NULL:
 * it has failed or was switched off, which Linux resets for at the first
 * timeout too (`nvme_should_reset`, drivers/nvme/host/pci.c), or a command has
 * been out too long. `sq_lock` is held. */
static const char *nvme_reset_why(const struct nvme_ctrl *c)
{
    uint32_t csts = nvme_r32(c, NVME_CSTS);

    if (csts == 0xFFFFFFFFu) {
        return "the controller does not answer";
    }
    if (csts & NVME_CSTS_CFS) {
        return "the controller reported a fatal status";
    }
    if (!(nvme_r32(c, NVME_CC) & NVME_CC_EN)) {
        return "the controller started again by itself";
    }
    return nvme_out_long(c) ? "a command was not answered in a minute" : NULL;
}

/** Whether a request of `ns` was taken back by a reset and has not had its
 * periods again. `sq_lock` is held. */
static int nvme_wants_periods(const struct nvme_ns *ns)
{
    const struct block_request *r;
    uint32_t i;

    for (r = ns->queue_head; r; r = r->queued) {
        if (r->again && !r->renewed) {
            return 1;
        }
    }
    for (i = 0; i < NVME_SLOTS; i++) {
        const struct nvme_slot *s = &ns->ctrl->slots[i];

        if (s->busy && s->request && s->ns == ns && s->request->again && !s->request->renewed) {
            return 1;
        }
    }
    return 0;
}

/**
 * The device's `late`: a request has waited a period. The completions whose
 * message never came are taken first, and only then is the controller reset,
 * when it has to be (`nvme_reset_why`), with every namespace on it. Returns
 * whether the requests of this namespace are to have their periods again: a
 * reset runs, now begun or for another caller, or one that has ended took back
 * a request that has not had them.
 */
static int nvme_late(block_device_t *device)
{
    struct nvme_ns *ns = (struct nvme_ns *)device->drvdata;
    struct nvme_ctrl *c = ns->ctrl;
    uint32_t flags = nvme_look(c);
    int again;

    if (!c->resetting && !c->dead) {
        const char *why = nvme_reset_why(c);

        if (why) {
            nvme_reset_begin(c, why);
        } else {
            nvme_start_next(c);
        }
    }
    again = !c->dead && (c->resetting || nvme_wants_periods(ns));
    nvme_unlock(c, flags);
    return again;
}

/**
 * The controllers' message: every controller moved to messages, unless it is
 * being reset, has its completions taken under `cq_poll_lock` and its waiting
 * requests issued under `sq_lock`, as Linux's `nvme_irq` polls its queue's
 * completions (pci.c:1175-1186). The vectors of all the controllers share this
 * handler, so it looks at each.
 */
static void nvme_handler(isr_params_t *params)
{
    uint32_t flags = spin_lock_irqsave(&nvme_messages_lock);
    int i;

    (void)params;
    nvme_messages++;
    spin_unlock_irqrestore(&nvme_messages_lock, flags);
    for (i = 0; i < nvme_nctrls; i++) {
        struct nvme_ctrl *c = &nvme_ctrls[i];

        if (c->vector < 0) {
            continue;
        }
        flags = spin_lock_irqsave(&c->cq_poll_lock);
        if (!c->resetting) {
            nvme_reap(c);
            spin_lock(&c->sq_lock);
            nvme_start_next(c);
            spin_unlock(&c->sq_lock);
        }
        spin_unlock_irqrestore(&c->cq_poll_lock, flags);
    }
}

/**
 * Point entry 0 of `c`'s MSI-X table at `vector` and enable MSI-X. The
 * table is in one of the controller's BARs, at an offset the capability
 * gives, and is mapped here. Returns 0, or -1 when the controller has no
 * MSI-X or its table cannot be mapped.
 */
static int nvme_msix(struct nvme_ctrl *c, uint8_t vector)
{
    uint8_t bir;
    uint32_t offset, entries;
    uint64_t phys;
    uintptr_t table;

    if (pci_msix_table(&c->pci, &bir, &offset, &entries) != 0 || entries == 0) {
        return -1;
    }
    phys = pci_bar_address64(&c->pci, (int)bir);
    if (phys == 0 || (uint64_t)(uintptr_t)(phys + offset) != phys + offset) {
        return -1;
    }
    table = map_mmio((uintptr_t)(phys + offset), 16);
    if (!table) {
        return -1;
    }
    return pci_msix_enable(&c->pci, table, vector);
}

/** Move `c`'s namespaces to its messages, or log why it keeps polling. */
static void nvme_start_one(struct nvme_ctrl *c)
{
    const char *kind = "msi-x";
    int vector = -1, i;

    if (kcmdline_has("rach2.nvmepoll")) {
        klog(KLOG_INFO, "nvme", "polled: rach2.nvmepoll");
        return;
    }
    if (!isr_msi_ready() || (vector = isr_alloc_vector()) < 0) {
        klog(KLOG_INFO, "nvme", "polled: no vector for the controller's messages");
        return;
    }
    register_isr_handler((uint8_t)vector, nvme_handler, "nvme");
    c->vector = vector;
    if (nvme_msix(c, (uint8_t)vector) != 0) {
        kind = "msi";
        if (pci_msi_enable(&c->pci, (uint8_t)vector) != 0) {
            isr_free_vector(vector);
            c->vector = -1;
            klog(KLOG_INFO, "nvme", "polled: the controller has no message capability");
            return;
        }
    }
    for (i = 0; i < c->nns; i++) {
        c->ns[i].dev.flags &= ~BLOCK_FAULT_SAFE;
        c->ns[i].dev.flags |= BLOCK_FRAMES;
        c->ns[i].dev.submit = nvme_submit;
        c->ns[i].dev.flush = nvme_flush_submit;
        c->ns[i].dev.late = nvme_late;
    }
    klog(KLOG_INFO, "nvme", "interrupts: messages on vector %d, %s, %d disks queued", vector, kind,
         c->nns);
}

void nvme_start(void)
{
    int i;

    for (i = 0; i < nvme_nctrls; i++) {
        struct nvme_ctrl *c = &nvme_ctrls[i];

        if (c->up && !c->dead && c->nns > 0 && c->vector < 0) {
            nvme_start_one(c);
        }
    }
}

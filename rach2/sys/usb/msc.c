/*
 * msc.c: a flash drive, driven over Bulk-Only Transport.
 *
 * The transport is three transfers per command: a command block wrapper out,
 * a data stage when the command has one, and a status wrapper in. This file
 * is a state machine over those three and over the recovery the class
 * defines when one of them goes wrong, stepped by the USB thread's passes.
 * One command is in flight per stick.
 *
 * Bringing a stick up is a sequence of such commands, and every step of it is
 * written from what real drives do rather than from the specification alone:
 * a drive answers `TEST UNIT READY` with a failure for a while after it is
 * plugged in, takes no next command after a failure until `REQUEST SENSE`
 * has been sent, reports the address of its last block rather than a count,
 * stalls `Get Max LUN` instead of answering it, hides its flash behind a
 * CD-ROM on a promotional drive, and crashes if it is reset at
 * initialization, which is why reset here is recovery and nothing else.
 *
 * What this driver passes over or refuses, by name and in the record: a unit
 * whose blocks are not 512 bytes is passed over, because the block layer's
 * sectors are 512 bytes; a capacity of all ones from `READ CAPACITY(16)`,
 * which is not a capacity, refuses the device, and so does a unit that does
 * not finish initialization within ten seconds. A unit too large for
 * `READ(10)` is driven with the sixteen-byte commands. A stick that offers
 * only UAS never reaches this file: the core finds no interface it has a
 * driver for.
 */

#include "msc.h"

#include "../block/block.h"
#include "../block/usbdisk.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"
#include "../lib/kstring.h"
#include "core.h"
#include "hcd.h"
#include "usb.h"
#include "xhci.h"

/* The two class requests, addressed to the interface. */
#define MSC_REQ_RESET         0xFF
#define MSC_REQ_MAX_LUN       0xFE
#define TYPE_CLASS_OUT        0x21
#define TYPE_CLASS_IN         0xA1
/* A standard request to an endpoint (USB 2.0, 9.3.1): CLEAR_FEATURE of
 * ENDPOINT_HALT clears the device's halt and resets its data toggle. */
#define TYPE_ENDPOINT_OUT     0x02
#define REQ_CLEAR_FEATURE     1
#define FEATURE_ENDPOINT_HALT 0

/* The wrappers. Both are little-endian on the wire, which is the byte order
 * this machine already has, so they are built and read field by field. */
#define CBW_SIGNATURE 0x43425355u /* "USBC" */
#define CSW_SIGNATURE 0x53425355u /* "USBS" */
#define CBW_BYTES     31
#define CSW_BYTES     13
#define CBW_IN        0x80

/* The status byte of a status wrapper. */
#define CSW_GOOD        0
#define CSW_FAILED      1
#define CSW_PHASE_ERROR 2

/* The commands this driver sends, and nothing else. */
#define SCSI_TEST_UNIT_READY 0x00
#define SCSI_REQUEST_SENSE   0x03
#define SCSI_INQUIRY         0x12
#define SCSI_MODE_SENSE_6    0x1A
#define SCSI_START_STOP      0x1B
#define SCSI_READ_CAPACITY   0x25
#define SCSI_READ_10         0x28
#define SCSI_WRITE_10        0x2A
#define SCSI_SYNCHRONIZE     0x35
#define SCSI_READ_16         0x88
#define SCSI_WRITE_16        0x8A
#define SCSI_SERVICE_IN      0x9E /* with the service action READ CAPACITY(16) */
#define SCSI_READ_CAPACITY16 0x10

/* The device type INQUIRY reports in the low five bits of its first byte. A
 * direct-access device is a disk; anything else on a LUN is passed over. */
#define SCSI_TYPE_DISK 0x00

/* The response codes of a sense (SPC-4, 4.5): in the fixed format and in that
 * of descriptors, each about the command it follows, or deferred, about an
 * earlier command: the one it follows was not carried out. */
#define SENSE_CURRENT             0x70
#define SENSE_DEFERRED            0x71
#define SENSE_CURRENT_DESCRIPTOR  0x72
#define SENSE_DEFERRED_DESCRIPTOR 0x73

/* The sense keys that this driver acts on. */
#define SENSE_NONE            0x00
#define SENSE_RECOVERED_ERROR 0x01
#define SENSE_NOT_READY       0x02
#define SENSE_MEDIUM_ERROR    0x03
#define SENSE_HARDWARE_ERROR  0x04
#define SENSE_ILLEGAL_REQUEST 0x05
#define SENSE_UNIT_ATTENTION  0x06
#define SENSE_ABORTED_COMMAND 0x0B

/* The lengths of INQUIRY's standard answer and of READ CAPACITY(10)'s. */
#define INQUIRY_BYTES  36
#define CAPACITY_BYTES 8

/* The bit of the second byte of INQUIRY's standard answer that a unit whose
 * medium can be taken out sets (SPC-4, 6.4.2). */
#define INQUIRY_REMOVABLE 0x80

/* The additional sense codes that this driver acts on (SPC-4, table 56): two of
 * a UNIT ATTENTION, and two of NOT READY, the first of them with the qualifier
 * that asks for START STOP UNIT. */
#define ASC_MEDIUM_CHANGED  0x28 /* another medium may be in the unit */
#define ASC_RESET           0x29 /* a power on or a reset, which empties a cache */
#define ASC_NOT_READY       0x04
#define ASC_NO_MEDIUM       0x3A
#define ASCQ_START_REQUIRED 0x02

/* Those of a MEDIUM ERROR that another try does not mend: a sector that cannot
 * be read, one without its address mark, and one that was not found. */
#define ASC_UNREADABLE 0x11
#define ASC_NO_MARK    0x13
#define ASC_NOT_FOUND  0x14

/* The stages of one command. */
#define STAGE_IDLE    0
#define STAGE_CBW     1
#define STAGE_DATA    2
#define STAGE_CSW     3
#define STAGE_DONE    4
/* A class request on the control endpoint, which is one transfer and not a
 * wrapper: `Get Max LUN` and the reset are the two. */
#define STAGE_CLASS   5
#define STAGE_FINISH  6 /* the request's transfer retired before it is completed */
#define STAGE_QUIESCE 7 /* a transfer never answered: the endpoints stopped first */
#define STAGE_MEMORY  8 /* the data stage waits for memory; the stick waits for the data */

/* What the driver is doing with the stick as a whole. */
#define MSC_STATE_FREE       0
#define MSC_STATE_MAX_LUN    1
#define MSC_STATE_INQUIRY    2
#define MSC_STATE_TEST       3
#define MSC_STATE_SENSE      4
#define MSC_STATE_CAPACITY   5
#define MSC_STATE_MODE       6
#define MSC_STATE_READY      7
#define MSC_STATE_REFUSED    8
#define MSC_STATE_GONE       9
#define MSC_STATE_CAPACITY16 10 /* the ten-byte answer was all ones */
#define MSC_STATE_SERIAL     11 /* INQUIRY's unit serial page, asked once */
#define MSC_STATE_START      12 /* a unit that waits to be told to start */
#define MSC_STATE_MODE_SENSE 13 /* the sense of a MODE SENSE that failed */
#define MSC_STATE_AWAY       14 /* its port is being reset, its requests kept (`port_reset`) */

/*
 * Recovery, which the class defines as three things in this order: the reset
 * request, the halt cleared on the inward endpoint, then on the outward one
 * (Bulk-Only Transport 1.0, 5.3.4).
 *
 * The controller's half of each clear is a command, and the controller takes
 * one command at a time for the whole stack, so it goes through the core's
 * turn (`usb_core_clear_halt`) rather than being issued here.
 */
#define RECOVER_NONE          0
#define RECOVER_RESET         1
#define RECOVER_CLEAR_IN      2
#define RECOVER_CLEAR_OUT     3
/* The lighter recovery a stalled data or status stage takes: one endpoint
 * cleared, and then the status wrapper read. */
#define RECOVER_CLEAR_ONE     4
/* The control endpoint halted by a class request the stick stalled: it is
 * moved on, and the request's answer stands. */
#define RECOVER_CLEAR_CONTROL 5
/* Each clear is two halves: the controller's endpoint stopped and moved on
 * through the core, then the device's halt cleared with a standard
 * `CLEAR_FEATURE(ENDPOINT_HALT)` request, whose completion moves on. */
#define RECOVER_CLEAR_IN_DEV  6
#define RECOVER_CLEAR_OUT_DEV 7
#define RECOVER_CLEAR_ONE_DEV 8

/* How long one transfer of the bring-up, one recovery step or one stop of
 * the endpoints may take, in ms. */
#define MSC_STEP_MS       10000u
/* How long one transfer of a served command may take, in ms, and one of a
 * flush: Linux's limits for a disk's command (`SD_TIMEOUT` and
 * `SD_FLUSH_TIMEOUT_MULTIPLIER`, drivers/scsi/sd.h). A stick that moves its
 * flash blocks about, or writes out its cache, answers nothing for many
 * seconds, and a write given up makes the mount read-only. */
#define MSC_SERVE_MS      30000u
#define MSC_FLUSH_MS      60000u
/* How long each logical unit may take to initialize, in ms. */
#define MSC_READY_MS      10000u
/* The pause before TEST UNIT READY, or the command of a request that met a unit
 * not ready or an error of its hardware, or whose answer was lost, is sent
 * again, in ms. */
#define MSC_TEST_GAP_MS   100u
/* The pause before a data stage that found no memory is begun again, in ms. */
#define MSC_MEMORY_GAP_MS 10u
/* How many times a request's command is sent again, Linux's
 * `SD_MAX_RETRIES`. */
#define MSC_TRIES         5

/* The most this driver moves in one command: 512 KiB, whose 129 pieces at
 * most fit the endpoint ring beside the command's wrapper, where the block
 * layer's whole limit would not. */
#define MSC_REQ_SECTORS 1024u
#define MSC_SECTOR_SIZE 512u

/* How many requests may wait for one stick. The block layer has at most
 * sixteen requests live (`REQ_LIMIT`), so a queue of sixteen cannot
 * overflow. */
#define MSC_QUEUE 16

/* What a unit whose medium can be taken out still has to answer before a
 * command whose answer was lost is sent to it again: whether it is ready, which
 * tells of an attention that it has not given yet, and then how large it is,
 * since the recovery may have made it forget one that it had given. */
#define PROOF_NONE  0
#define PROOF_READY 1
#define PROOF_SIZE  2

struct msc_device;

/** One logical unit of a stick: what it is and the device it is served as. */
struct msc_lun {
    int present;
    int index; /* its logical unit number */
    struct msc_device *owner;
    uint64_t blocks; /* 512-byte blocks */
    uint32_t block_size;
    int write_protect;
    int fixed;       /* its medium cannot be taken out, by INQUIRY's RMB bit */
    int lost;        /* its medium is no longer the one it was published with
                      * (`unit_lost`): every request for it fails */
    int absent;      /* it said that it has no medium, or may have said so
                      * (`sense_done`): the next request only asks whether one
                      * is in it */
    int write_lost;  /* a write answered as done has failed since
                      * (`deferred_noted`): the next flush fails */
    int prove;       /* the port was reset since it last showed its medium, which
                      * can be taken out: the next request asks for it first */
    char serial[64]; /* the unit's serial page, or empty when it has none */
    block_device_t block;
};

/* The longest serial taken from the page: what the record has room for less
 * the terminator, and what the 64-byte answer has after its header. */
#define MSC_SERIAL_MAX 60

struct msc_device {
    int used;
    struct xhci_ctrl *hc; /* the controller this stick is on */
    /* The stick has gone and its record is not free: something still holds
     * the block device, so neither the record nor anything in it may be
     * reused until the disk layer says the last hold is gone. */
    int closing;
    int device;             /* the controller's handle */
    struct usb_known known; /* what it was when its port was reset, MSC_STATE_AWAY */
    int port_resets;        /* its port's resets since a served command last ended well */
    int interface;          /* for the two class requests */
    int ep_in;
    int ep_out;

    /* What the driver is doing with the stick, one of the `MSC_STATE_`
     * values; the stage of the command in flight, one of the `STAGE_` values;
     * the unit the next command addresses; and the highest unit number, from
     * Get Max LUN. */
    int state;
    int stage;
    int lun;
    int max_lun;
    int recover;       /* one of the `RECOVER_` values */
    int after_recover; /* the one endpoint a single clear is for */
    /* The command wrapper's tag, which its status wrapper repeats, and the
     * milliseconds left for the transfer or step in flight. */
    uint32_t tag;
    uint32_t deadline;
    uint32_t ready_left; /* milliseconds left to initialize the current unit */
    uint32_t test_gap;   /* milliseconds until the next TEST UNIT READY, or
                          * until the request's command is sent again */

    /* The command in flight, its wrappers and its data. */
    uint8_t cbw[CBW_BYTES];
    uint8_t csw[CSW_BYTES];
    uint8_t scratch[64]; /* INQUIRY, REQUEST SENSE and MODE SENSE answers */
    uint8_t *data;
    const uintptr_t *frames; /* the page frames a request's data goes to in
                              * place of `data`, or NULL */
    uint32_t data_length;
    int data_in;
    uint32_t residue; /* bytes that did not move, by the wrapper; 0 once
                       * `miscounts` */
    int miscounts;    /* its wrappers count bytes that moved as not moved
                       * (`residue_take`): only what moved counts */
    int status;       /* the status byte of the wrapper that ended the command */
    int csw_retried;  /* the command in flight had its status wrapper cleared once */
    int sensing;      /* the command in flight is the REQUEST SENSE for the request */
    /* The request in flight: how often its command was sent again, of
     * `MSC_TRIES`; the milliseconds since it was first sent, but for those that
     * it waited for memory; that its unit is
     * to be told to start before it is sent again, or is being told; that the
     * last sense of its flush was a deferred refusal; that its answer was
     * lost, so that the sense says only whether it may be sent again; and what
     * its unit has to answer before that, one of the `PROOF_` values. */
    int tries;
    uint32_t spent;
    int starting;
    int refused;
    int unanswered;
    int proof;

    /* What the stick is, once it is up. INQUIRY's two strings are kept
     * because `scratch` is the next command's buffer as well. */
    char vendor[9];
    char product[17];
    uint32_t flushes; /* SYNCHRONIZE CACHE commands sent, for /proc/usb */

    /* What the unit being brought up answered; copied into its record. */
    uint64_t blocks;
    uint32_t block_size;
    int write_protect;

    /* The logical units that answered, each with the block device it is
     * published as, whose `drvdata` is the unit's record. */
    struct msc_lun luns[MSC_MAX_LUNS];
    int ready_luns; /* the units in service: those that answered, less the lost */
    /* The request in flight, and whether it is a flush. Two processes may
     * want one stick, since either can sleep inside a request while the
     * other runs, so the requests are admitted in the order they arrived,
     * wait in `queue`, and are served one at a time, the units sharing the
     * one pipe; a flush waits its turn like a read, which is what puts it
     * after every write before it. */
    struct block_request *request;
    int flushing;
    /* The controller's hold on the data stage's buffer, a request's pages or
     * `scratch`: set when the data transfer naming it is given to the
     * controller, cleared only when the controller driver says the transfer
     * is retired, which a terminal event, a stop or a reset with its
     * dequeue, or Disable Slot answered establishes. A request is completed
     * only after; a record is reclaimed only when the disk layer has let go
     * and the slot has been closed. */
    int owned;
    int slot_closed; /* and of a stick whose port is reset, until it is back */
    int disk_released;
    uint32_t data_gen;   /* the data transfer's generation, held in the controller driver */
    uint32_t expect_gen; /* the generation a completion must have */
    int expect_ep;       /* and the endpoint */
    uint32_t data_moved; /* bytes the data stage moved, kept apart from the wrapper's residue */
    int quiescing;       /* a timeout's stop: 1 bulk IN in progress, 2 bulk OUT */
    int finish_status;   /* the status the request is completed with once its transfer is retired */
    int finish_then;     /* 1: REQUEST SENSE follows the retirement, before the completion */
    int whole;           /* the request that its sense decides moved every byte, or has none */
    int finish_command;  /* 1: the command's end is acted on after the retirement */
    struct block_request *queue[MSC_QUEUE];
    int queue_flush[MSC_QUEUE];
    int queue_lun[MSC_QUEUE]; /* the unit each waiting request is for */
    int queue_head;
    int queue_count;
    /* Requests handed over by `msc_block_submit` and `msc_block_flush`, in
     * the order they came, and not yet admitted to `queue`, which only a
     * pass changes: under `msc_lock`, as Linux's
     * `queuecommand` hands its command to the control thread under the
     * host's lock (drivers/usb/storage/scsiglue.c:360-396). */
    struct block_request *intake[MSC_QUEUE];
    int intake_flush[MSC_QUEUE];
    int intake_lun[MSC_QUEUE];
    int intake_head;
    int intake_count;
};

/* The driver's table: an entry is a stick from `msc_attach` until the disk
 * layer has let go of it and its slot has been given back. */
static struct msc_device sticks[MSC_MAX_DEVICES];

/* What the passes and the disk layer both change, of every stick: its
 * `intake`, and by which of the two its record may go, `closing`,
 * `slot_closed` and `disk_released`, with the taking and the clearing of the
 * record itself; the rest of a record is the passes' alone. Taken with
 * interrupts off, and nothing is taken inside it. Outside the record, which
 * `k_memset` clears. */
static struct spinlock msc_lock = SPINLOCK_INIT_NAMED("msc_lock");

/* The tag of the last command sent to any stick. Tags go up across every
 * stick and every attach, so a completion left over from a stick that was
 * pulled cannot match a command of the stick plugged in after it on the
 * same controller handle. */
static uint32_t tag_seed;

/* The buffer each stick's control transfers have their setup packet built
 * in. One command is in flight per stick and the class requests are part of
 * that command, so one per stick is enough. */
static uint8_t setup_buffer[MSC_MAX_DEVICES][8];

static struct block_request *queue_take(struct msc_device *m, int *flush);
static int queue_put(struct msc_device *m, struct block_request *r, int flush, int lun);
static void msc_admit(struct msc_device *m);
static void msc_start_next(struct msc_device *m);
static int status_begin(struct msc_device *m);
static void command_end(struct msc_device *m, int status);
static void queue_drain(struct msc_device *m, int status);
static void publish(struct msc_device *m, int lun);
static void refuse(struct msc_device *m, const char *why);
static void refuse_to_core(struct msc_device *m, const char *why);
static void port_reset(struct msc_device *m, const char *why);

/**
 * The stick in use and not closing at slot `device` of `hc`, or NULL. Slot
 * numbers start at one on every controller, so a machine with two of them
 * has two sticks called slot one and the controller is half of the name.
 */
static struct msc_device *by_device(struct xhci_ctrl *hc, int device)
{
    int i;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        if (sticks[i].used && !sticks[i].closing && !sticks[i].slot_closed && sticks[i].hc == hc &&
            sticks[i].device == device) {
            return &sticks[i];
        }
    }
    return 0;
}

/**
 * As `by_device`, a closing record included until its slot has been given
 * back. The controller may then give the slot to another stick, while a mount
 * still holds the closed record, and the slot's completions are the new
 * stick's.
 */
static struct msc_device *by_device_any(struct xhci_ctrl *hc, int device)
{
    int i;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        if (sticks[i].used && !sticks[i].slot_closed && sticks[i].hc == hc &&
            sticks[i].device == device) {
            return &sticks[i];
        }
    }
    return 0;
}

/** Whether the slot of `m` is being given back: the stick has gone, or its port
 * is being reset. */
static int slot_closing(const struct msc_device *m)
{
    return m->closing || m->state == MSC_STATE_AWAY;
}

/**
 * Give the controller a transfer under a generation of its own, and keep
 * the generation and the endpoint a completion must have to be this
 * transfer's: a completion for an earlier stage of the same command, on the
 * same endpoint, is told apart by it. `frames` are the page frames that take
 * the bytes in place of the transfer's buffer, or NULL. Returns 0, -ENOMEM when
 * no memory was free for the pages the controller cannot reach, or -1.
 */
static int submit_frames_expected(struct msc_device *m, int endpoint, struct usb_transfer *transfer,
                                  const uintptr_t *frames)
{
    int rc;

    transfer->generation = ++tag_seed;
    rc = frames ? xhci_submit_frames(m->hc, m->device, endpoint, transfer, frames)
                : xhci_submit(m->hc, m->device, endpoint, transfer);
    if (rc != 0) {
        return rc;
    }
    m->expect_gen = transfer->generation;
    m->expect_ep = endpoint;
    return 0;
}

/** `submit_frames_expected` of a transfer with a buffer. */
static int submit_expected(struct msc_device *m, int endpoint, struct usb_transfer *transfer)
{
    return submit_frames_expected(m, endpoint, transfer, 0);
}

/**
 * Copy a fixed-width SCSI string out, trimmed of its trailing spaces.
 *
 * INQUIRY pads its two names with spaces to their full width, and a name
 * printed with the padding lines up with nothing. `out` has room for
 * `width` characters and the terminator. A byte that cannot be printed
 * becomes a space, since a stick may put anything in these bytes and they
 * reach a reader of /proc/usb.
 */
static void take_string(char *out, const uint8_t *in, int width)
{
    int i;
    int end = 0;

    for (i = 0; i < width; i++) {
        char c = (char)in[i];

        if (c < 0x20 || c > 0x7E) {
            c = ' ';
        }
        out[i] = c;
        if (c != ' ') {
            end = i + 1;
        }
    }
    out[end] = '\0';
}

/** Build a setup packet in the stick's own buffer. */
static void setup_fill(struct msc_device *m, int type, int request, int value, int index,
                       int length)
{
    uint8_t *p = setup_buffer[m - sticks];

    p[0] = (uint8_t)type;
    p[1] = (uint8_t)request;
    p[2] = (uint8_t)(value & 0xFF);
    p[3] = (uint8_t)((value >> 8) & 0xFF);
    p[4] = (uint8_t)(index & 0xFF);
    p[5] = (uint8_t)((index >> 8) & 0xFF);
    p[6] = (uint8_t)(length & 0xFF);
    p[7] = (uint8_t)((length >> 8) & 0xFF);
}

/** The 32-bit value at `p`, little-endian as the wrappers have it. */
static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** Store `v` at `p`, little-endian. */
static void write32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/** The 32-bit value at `p`, big-endian as SCSI has it. */
static uint32_t read32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/** Store `v` at `p`, big-endian. */
static void write32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** How long the next transfer of the command in flight may take, in ms: by
 * whether it belongs to the bring-up, to a served request or to a flush. */
static uint32_t transfer_ms(const struct msc_device *m)
{
    if (m->state != MSC_STATE_READY) {
        return MSC_STEP_MS;
    }
    return m->flushing && !m->starting && !m->sensing ? MSC_FLUSH_MS : MSC_SERVE_MS;
}

/** Give the request being served, if there is one, all of the block layer's
 * periods from now: the driver bounds its tries itself (`out_of_time`). */
static void time_begins(struct msc_device *m)
{
    if ((m->state == MSC_STATE_READY || m->state == MSC_STATE_AWAY) && m->request != 0) {
        block_request_sent(m->request);
    }
}

/**
 * Start one SCSI command to unit `m->lun`: build its wrapper under a new tag
 * and submit it. The block layer's time for the request it serves begins again.
 *
 * `cdb` is the command block, 1 to 16 bytes, `data` the buffer for its data
 * stage, `length` how many bytes that stage moves, zero for a command with
 * none, and `data_in` whether they come in. Returns 0 when the wrapper was
 * submitted, -1 otherwise.
 */
static int command_begin(struct msc_device *m, const uint8_t *cdb, int cdb_length, uint8_t *data,
                         uint32_t length, int data_in)
{
    struct usb_transfer transfer;
    int i;

    m->csw_retried = 0;
    if (cdb_length < 1 || cdb_length > 16) {
        return -1;
    }
    m->tag = ++tag_seed;
    for (i = 0; i < CBW_BYTES; i++) {
        m->cbw[i] = 0;
    }
    write32(&m->cbw[0], CBW_SIGNATURE);
    write32(&m->cbw[4], m->tag);
    write32(&m->cbw[8], length);
    m->cbw[12] = (uint8_t)((length != 0 && data_in) ? CBW_IN : 0);
    m->cbw[13] = (uint8_t)m->lun;
    m->cbw[14] = (uint8_t)cdb_length;
    for (i = 0; i < cdb_length; i++) {
        m->cbw[15 + i] = cdb[i];
    }

    m->data = data;
    m->frames = 0;
    m->data_moved = 0;
    m->data_length = length;
    m->data_in = data_in;
    m->residue = 0;
    m->status = -1;
    time_begins(m);

    transfer.setup = 0;
    transfer.buffer = m->cbw;
    transfer.length = CBW_BYTES;
    transfer.direction = USB_DIR_OUT;
    if (submit_expected(m, m->ep_out, &transfer) != 0) {
        return -1;
    }
    m->stage = STAGE_CBW;
    m->deadline = transfer_ms(m);
    return 0;
}

/**
 * Submit the data stage of the command in flight; 0 when it was submitted, or
 * when it waits for memory (STAGE_MEMORY), in which case every pass calls this
 * again. The stick waits for the data meanwhile, without a limit.
 *
 * The buffer is the controller's from here, a request's pages and the
 * record's own scratch alike: the controller driver's record of the transfer
 * is held (`owned`) so the driver can ask when the transfer is retired, before
 * the buffer is used again.
 */
static int data_begin(struct msc_device *m)
{
    struct usb_transfer transfer;
    int rc;

    transfer.setup = 0;
    transfer.buffer = m->data;
    transfer.length = m->data_length;
    transfer.direction = m->data_in ? USB_DIR_IN : USB_DIR_OUT;
    rc = submit_frames_expected(m, m->data_in ? m->ep_in : m->ep_out, &transfer, m->frames);
    if (rc == -ENOMEM) {
        time_begins(m);
        m->stage = STAGE_MEMORY;
        m->test_gap = MSC_MEMORY_GAP_MS;
        return 0;
    }
    if (rc != 0) {
        return -1;
    }
    m->data_gen = transfer.generation;
    m->owned = xhci_td_hold(m->hc, m->device, m->data_gen) == 0;
    m->stage = STAGE_DATA;
    m->deadline = transfer_ms(m);
    return 0;
}

/** Submit the status wrapper of the command in flight; 0 when it was
 * submitted. */
static int status_begin(struct msc_device *m)
{
    struct usb_transfer transfer;
    int i;

    for (i = 0; i < CSW_BYTES; i++) {
        m->csw[i] = 0;
    }
    transfer.setup = 0;
    transfer.buffer = m->csw;
    transfer.length = CSW_BYTES;
    transfer.direction = USB_DIR_IN;
    if (submit_expected(m, m->ep_in, &transfer) != 0) {
        return -1;
    }
    m->stage = STAGE_CSW;
    m->deadline = transfer_ms(m);
    return 0;
}

/**
 * Ask the device to clear the halt on the endpoint with device context index
 * `dci`: the standard request, on the control endpoint, expected like any
 * other transfer. The endpoint address is the number with the direction bit.
 * Returns 0 when it was submitted.
 */
static int send_clear_halt(struct msc_device *m, int dci)
{
    struct usb_transfer transfer;
    int address = (dci / 2) | ((dci & 1) ? 0x80 : 0);

    setup_fill(m, TYPE_ENDPOINT_OUT, REQ_CLEAR_FEATURE, FEATURE_ENDPOINT_HALT, address, 0);
    transfer.setup = setup_buffer[m - sticks];
    transfer.buffer = 0;
    transfer.length = 0;
    transfer.direction = USB_DIR_OUT;
    if (submit_expected(m, 1, &transfer) != 0) {
        return -1;
    }
    m->deadline = MSC_STEP_MS;
    return 0;
}

static void recover_with_code(struct msc_device *m, const char *why, int code);

/**
 * Begin reset recovery, with `why` in the record: the class reset, the halt
 * cleared on the inward endpoint, then on the outward one, in the order the
 * specification gives, and then the command ends with a phase error, after
 * which `served_done` has it sent again.
 *
 * Only the reset is sent here; its completion and `step_recovery` take the
 * rest. A stick whose reset cannot be sent has its port reset (`port_reset`).
 */
static void recover_begin(struct msc_device *m, const char *why)
{
    klog(KLOG_WARN, "usbdisk", "recovery: device %d: %s", m->device, why);
    time_begins(m);
    setup_fill(m, TYPE_CLASS_OUT, MSC_REQ_RESET, 0, m->interface, 0);
    {
        struct usb_transfer transfer;

        transfer.setup = setup_buffer[m - sticks];
        transfer.buffer = 0;
        transfer.length = 0;
        transfer.direction = USB_DIR_OUT;
        if (submit_expected(m, 1, &transfer) != 0) {
            port_reset(m, "the class reset could not be sent");
            return;
        }
    }
    m->recover = RECOVER_RESET;
    m->deadline = MSC_STEP_MS;
}

/** As `recover_begin`, with the controller's completion `code` recorded
 * first. */
static void recover_with_code(struct msc_device *m, const char *why, int code)
{
    klog(KLOG_WARN, "usbdisk", "device %d: %s: completion code %d", m->device, why, code);
    recover_begin(m, why);
}

/**
 * Turn the recovery that is waiting on the controller's commands.
 *
 * Returns 1 while recovery is running, 0 when there is none.
 *
 * Each clear has the controller's half first, the endpoint stopped and moved
 * on through the core, then the device's half, a CLEAR_FEATURE(ENDPOINT_HALT)
 * request. A controller half that fails leaves an endpoint that moves nothing
 * again, so the stick's port is reset (`port_reset`). The class reset and the
 * device's half of each clear are requests, whose completions `msc_completion`
 * acts on; here they are only waited for.
 */
static int step_recovery(struct msc_device *m)
{
    int answer;

    switch (m->recover) {
    case RECOVER_NONE:
        return 0;

    case RECOVER_RESET:
        return 1;

    case RECOVER_CLEAR_IN:
    case RECOVER_CLEAR_OUT:
    case RECOVER_CLEAR_ONE: {
        int dci = m->recover == RECOVER_CLEAR_IN    ? m->ep_in
                  : m->recover == RECOVER_CLEAR_OUT ? m->ep_out
                                                    : m->after_recover;

        answer = usb_core_clear_halt(m->hc, m->device, dci);
        if (answer == 0) {
            return 1;
        }
        if (answer < 0) {
            port_reset(m, "an endpoint would not clear");
            return 1;
        }
        if (send_clear_halt(m, dci) != 0) {
            port_reset(m, "the clear of a halt could not be sent");
            return 1;
        }
        m->recover = m->recover == RECOVER_CLEAR_IN    ? RECOVER_CLEAR_IN_DEV
                     : m->recover == RECOVER_CLEAR_OUT ? RECOVER_CLEAR_OUT_DEV
                                                       : RECOVER_CLEAR_ONE_DEV;
        return 1;
    }

    case RECOVER_CLEAR_IN_DEV:
    case RECOVER_CLEAR_OUT_DEV:
    case RECOVER_CLEAR_ONE_DEV:
        return 1;

    case RECOVER_CLEAR_CONTROL:
        answer = usb_core_clear_halt(m->hc, m->device, 1);
        if (answer == 0) {
            return 1;
        }
        m->recover = RECOVER_NONE;
        if (answer < 0) {
            port_reset(m, "the control endpoint would not clear");
            return 1;
        }
        command_end(m, CSW_FAILED);
        return 1;

    default:
        m->recover = RECOVER_NONE;
        return 0;
    }
}

/** End the command in flight with `status`, a status wrapper's status byte;
 * `msc_step` acts on it by the stick's state. */
static void command_end(struct msc_device *m, int status)
{
    m->stage = STAGE_DONE;
    m->status = status;
}

static void serve_end(struct msc_device *m, int status);
static void sense_done(struct msc_device *m, int status);
static int send_request_sense(struct msc_device *m);
static void step_command_done(struct msc_device *m);

/**
 * Complete the request in flight with `status` once its data transfer is
 * retired, and first send REQUEST SENSE when `then_sense`.
 *
 * A transfer is retired when the controller driver says so: one that ended
 * well, short or whole, by its own event, and one that failed by a quiesce
 * of its endpoint, which `step_finish` runs. Until then nothing is completed
 * and no command starts, so the request's pages and the stick's record are
 * never reused while the controller can reach them. The stick's port is reset
 * when the controller driver has no record of the transfer.
 */
static void serve_finish(struct msc_device *m, int status, int then_sense)
{
    m->finish_status = status;
    m->finish_then = then_sense;
    m->stage = STAGE_FINISH;
    m->deadline = MSC_STEP_MS;
}

/**
 * Turn `serve_finish`'s wait: 1 while it goes on.
 *
 * A command of the bring-up, or one whose end is read by state, has its end
 * acted on once its transfer is retired and its buffer is the driver's
 * again. A served request's end asks for this finish once more, with nothing
 * left to retire, and goes on to the completion in the same pass.
 */
static int step_finish(struct msc_device *m)
{
    if (m->stage != STAGE_FINISH) {
        return 0;
    }
    if (m->owned) {
        int retired = xhci_td_retired(m->hc, m->device, m->data_gen);

        if (retired < 0) {
            port_reset(m, "the controller driver holds no record of its transfer");
            return 1;
        }
        if (retired == 0) {
            int q = usb_core_endpoint_quiesce(m->hc, m->device, m->data_in ? m->ep_in : m->ep_out);

            if (q == 0) {
                return 1;
            }
            if (q < 0) {
                port_reset(m, "its endpoint would not stop");
                return 1;
            }
        }
        xhci_td_release(m->hc, m->device, m->data_gen);
        m->owned = 0;
    }
    if (m->finish_command) {
        m->finish_command = 0;
        m->stage = STAGE_DONE;
        step_command_done(m);
        if (m->stage != STAGE_FINISH) {
            return 0;
        }
    }
    m->stage = STAGE_IDLE;
    if (m->finish_then) {
        m->finish_then = 0;
        m->sensing = 1;
        if (send_request_sense(m) != 0) {
            sense_done(m, CSW_PHASE_ERROR);
        }
        return 0;
    }
    serve_end(m, m->finish_status);
    return 0;
}

/**
 * Turn a timeout's stop of the two bulk endpoints: 1 while it goes on.
 *
 * Bulk IN first, then bulk OUT, each a stop and a dequeue answered with
 * success; only then is the request's transfer retired and the class reset
 * sent. A stop refused has the port reset with the request kept. A stop
 * answered at once goes on to the next endpoint in the same pass, so a pass
 * never charges its whole elapsed time to a deadline it has just set.
 */
static int step_quiesce(struct msc_device *m)
{
    int q;

    if (m->quiescing == 0) {
        return 0;
    }
    for (;;) {
        q = usb_core_endpoint_quiesce(m->hc, m->device, m->quiescing == 1 ? m->ep_in : m->ep_out);
        if (q == 0) {
            return 1;
        }
        if (q < 0) {
            port_reset(m, "its endpoint would not stop after a transfer never answered");
            return 1;
        }
        if (m->quiescing != 1) {
            break;
        }
        m->quiescing = 2;
        m->deadline = MSC_STEP_MS;
    }
    m->quiescing = 0;
    if (m->owned) {
        xhci_td_release(m->hc, m->device, m->data_gen);
        m->owned = 0;
    }
    m->stage = STAGE_IDLE;
    recover_begin(m, "a transfer never answered");
    return 0;
}

/** Complete the block request in flight, if there is one, with `status`. */
static void request_end(struct msc_device *m, int status)
{
    struct block_request *r = m->request;

    if (r == 0) {
        return;
    }
    m->request = 0;
    block_request_complete(r, r->generation, status);
}

/**
 * Take a stick up again whose port was reset (`port_reset`) and that the core
 * has enumerated as `device`: 1 when it is one of those. Its request goes on as
 * one whose answer was lost, so the unit is asked first whether it still has
 * its medium and its writes (`served_done`), and each other unit is asked for
 * its medium by the first request that comes to it (`prove`).
 */
static int came_back(struct xhci_ctrl *hc, int device, int interface, int ep_in, int ep_out)
{
    int i, lun;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        struct msc_device *m = &sticks[i];
        uint32_t flags;

        if (!m->used || m->state != MSC_STATE_AWAY || !m->slot_closed ||
            m->interface != interface || m->ep_in != ep_in || m->ep_out != ep_out ||
            !usb_core_again(&m->known, hc, device)) {
            continue;
        }
        flags = spin_lock_irqsave(&msc_lock);
        m->device = device;
        m->slot_closed = 0;
        m->state = MSC_STATE_READY;
        for (lun = 0; lun < MSC_MAX_LUNS; lun++) {
            m->luns[lun].prove = !m->luns[lun].fixed;
        }
        spin_unlock_irqrestore(&msc_lock, flags);
        klog(KLOG_INFO, "usbdisk", "back: device %d: its port was reset", device);
        if (m->request != 0) {
            command_end(m, CSW_PHASE_ERROR);
        }
        return 1;
    }
    return 0;
}

int msc_attach(struct xhci_ctrl *hc, int device, int interface, int ep_in, int ep_out)
{
    int i;
    struct msc_device *m = 0;
    uint32_t flags;

    if (came_back(hc, device, interface, ep_in, ep_out)) {
        return 0;
    }
    flags = spin_lock_irqsave(&msc_lock);
    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        if (!sticks[i].used) {
            m = &sticks[i];
            k_memset(m, 0, sizeof(*m));
            m->used = 1;
            break;
        }
    }
    spin_unlock_irqrestore(&msc_lock, flags);
    if (m == 0) {
        klog(KLOG_WARN, "usbdisk", "refused: device %d: this kernel drives %d sticks at once",
             device, MSC_MAX_DEVICES);
        return -1;
    }

    m->hc = hc;
    m->device = device;
    m->interface = interface;
    m->ep_in = ep_in;
    m->ep_out = ep_out;
    m->lun = 0;
    m->max_lun = 0;
    m->state = MSC_STATE_MAX_LUN;
    m->stage = STAGE_IDLE;
    m->ready_left = MSC_READY_MS;
    m->block_size = MSC_SECTOR_SIZE;
    klog(KLOG_INFO, "usbdisk", "found: device %d on endpoints %d and %d", device, ep_in, ep_out);
    return 0;
}

/**
 * The stick `m` has gone.
 *
 * A request whose pages the controller may still reach is kept until Disable
 * Slot is answered, which `msc_slot_closed` reports; the rest fail now. The
 * record line names the stage the kept request is in, which `tests/run usb`
 * reads: the pull it arranges lands in the data stage, or in the status
 * wrapper when the emulator's drain of the medium ends the data stage before
 * the device goes. The record stays taken: its block device is what a mount,
 * a description and a held buffer point at, and a second stick given this
 * record would be given their pointers with it. The disk layer frees it when
 * the last of those has gone (`msc_release`), and its own buffers are the
 * controller's until the slot has been given back.
 */
static void gone(struct msc_device *m)
{
    uint32_t flags;

    m->recover = RECOVER_NONE;
    m->quiescing = 0;
    if (!m->owned) {
        request_end(m, -EIO);
    } else if (m->request != 0) {
        klog(KLOG_INFO, "usbdisk", "device %d: its request is kept, its %s in flight", m->device,
             m->stage == STAGE_DATA ? "data stage" : "status wrapper");
    }
    queue_drain(m, -EIO);
    m->state = MSC_STATE_GONE;
    m->stage = STAGE_IDLE;
    flags = spin_lock_irqsave(&msc_lock);
    m->closing = 1;
    spin_unlock_irqrestore(&msc_lock, flags);
    klog(KLOG_INFO, "usbdisk", "gone: device %d", m->device);
    usbdisk_left((int)(m - sticks));
}

/** A stick whose port is to be reset stays: `msc_step` waits for it. */
void msc_detach(struct xhci_ctrl *hc, int device)
{
    struct msc_device *m = by_device(hc, device);

    if (m != 0 && m->state != MSC_STATE_AWAY) {
        gone(m);
    }
}

/**
 * The record line for the failed request is what `tests/run usb` reads: a
 * request kept through the pull is failed here and not at the pull. Found
 * by `by_device_any`, since the record is closing.
 */
void msc_slot_closed(struct xhci_ctrl *hc, int device)
{
    struct msc_device *m = by_device_any(hc, device);
    uint32_t flags;

    if (m == 0) {
        return;
    }
    m->owned = 0;
    if (m->request != 0 && m->state != MSC_STATE_AWAY) {
        klog(KLOG_INFO, "usbdisk", "device %d: its request is failed with the slot given back",
             device);
        request_end(m, -EIO);
    }
    flags = spin_lock_irqsave(&msc_lock);
    m->slot_closed = 1;
    if (m->closing && m->disk_released) {
        k_memset(m, 0, sizeof(*m));
    }
    spin_unlock_irqrestore(&msc_lock, flags);
}

/**
 * The disk layer is the one place that knows the teardown count reached
 * zero. The record goes once the controller has let go as well, which
 * Disable Slot's answer says; a slot never given back keeps the record, its
 * request and its pages, and the log says so.
 */
void msc_release(int index)
{
    struct msc_device *m;
    uint32_t flags;
    int device, waits;

    if (index < 0 || index >= MSC_MAX_DEVICES) {
        return;
    }
    m = &sticks[index];
    flags = spin_lock_irqsave(&msc_lock);
    device = m->device;
    waits = m->closing && !m->slot_closed;
    if (waits) {
        m->disk_released = 1;
    } else if (m->closing) {
        k_memset(m, 0, sizeof(*m));
    }
    spin_unlock_irqrestore(&msc_lock, flags);
    if (waits) {
        klog(KLOG_INFO, "usbdisk", "device %d: the record waits for its slot to be given back",
             device);
    }
}

int msc_lun_ident(int index, int lun, struct msc_ident *out)
{
    struct msc_device *m;
    struct msc_lun *u;
    uint32_t flags;
    int i;

    if (index < 0 || index >= MSC_MAX_DEVICES || lun < 0 || lun >= MSC_MAX_LUNS || out == 0) {
        return -1;
    }
    m = &sticks[index];
    u = &m->luns[lun];
    flags = spin_lock_irqsave(&msc_lock);
    if (!m->used || !u->present) {
        spin_unlock_irqrestore(&msc_lock, flags);
        return -1;
    }
    for (i = 0; i < (int)sizeof(out->vendor); i++) {
        out->vendor[i] = m->vendor[i];
    }
    for (i = 0; i < (int)sizeof(out->product); i++) {
        out->product[i] = m->product[i];
    }
    for (i = 0; i < (int)sizeof(out->serial); i++) {
        out->serial[i] = u->serial[i];
    }
    out->blocks = u->blocks;
    out->flushes = m->flushes;
    out->block_size = u->block_size;
    out->write_protect = u->write_protect;
    out->closing = m->closing;
    out->device = m->device;
    spin_unlock_irqrestore(&msc_lock, flags);
    return 0;
}

int msc_starting(void)
{
    int i;
    int starting = 0;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        int state = sticks[i].state;

        if (state != MSC_STATE_FREE && state != MSC_STATE_READY && state != MSC_STATE_REFUSED &&
            state != MSC_STATE_GONE) {
            starting++;
        }
    }
    return starting;
}

int msc_waiting(void)
{
    int i;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        const struct msc_device *m = &sticks[i];

        if (m->used && (m->intake_count != 0 || m->queue_count != 0 || m->request != 0 ||
                        m->stage != STAGE_IDLE || m->recover != RECOVER_NONE)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Take the residue of the status wrapper just read, and 0 for a stick that
 * counts wrongly. A stick that did an INQUIRY for 36 bytes or a READ
 * CAPACITY(10), whose answers have a fixed length, moved all of it and still
 * has a residue gives one that means nothing, here and for every later command,
 * as Linux learns of it (`usb_stor_Bulk_transport`,
 * drivers/usb/storage/transport.c). From then on a command is whole when its
 * bytes moved, which the controller counts.
 */
static void residue_take(struct msc_device *m)
{
    int inquiry = m->cbw[15] == SCSI_INQUIRY && m->data_length == INQUIRY_BYTES;
    int capacity = m->cbw[15] == SCSI_READ_CAPACITY && m->data_length == CAPACITY_BYTES;

    m->residue = read32(&m->csw[8]);
    if (!m->miscounts && m->residue != 0 && m->csw[12] == CSW_GOOD && (inquiry || capacity) &&
        m->data_moved == m->data_length) {
        klog(KLOG_INFO, "usbdisk", "device %d: it counts bytes that moved as not moved: %d of %d",
             m->device, (int)m->residue, (int)m->data_length);
        m->miscounts = 1;
    }
    if (m->miscounts) {
        m->residue = 0;
    }
}

/**
 * A gone stick's completions are taken and dropped until its slot is given
 * back; after that the controller can post nothing of its own, and a
 * completion naming the slot is a new device's. A completion for a submission
 * this driver is not waiting for, an earlier stage's or one of a command
 * given up on, is dropped and recorded: each submission's generation and
 * endpoint tell it apart.
 *
 * A class reset that fails leaves the control endpoint halted and the stick in
 * a state this driver cannot read, so its port is reset (`port_reset`); one
 * that succeeds is followed by the two clears, since an endpoint left halted
 * moves nothing again. The controller's half of each clear is a command,
 * which `msc_step` turns, so a completion that arrives during it is taken and
 * ignored. When the clears are done the command recovery was for is failed
 * and the device can take the next one.
 *
 * A class request is one transfer, and a stall is an answer of its own: a
 * drive that will not say how many logical units it has, has one. The stall
 * halts the control endpoint, which is moved on before the next transfer on
 * it (xHCI 1.2, 4.8.3). A halted data endpoint is cleared and the status
 * wrapper read, since the stick still has one to give and it says how much of
 * the transfer it did.
 */
int msc_completion(const struct usb_completion *completion)
{
    struct msc_device *m = by_device_any(completion->hc, completion->device);

    if (m == 0 || !m->used) {
        return 0;
    }
    if (completion->endpoint != m->ep_in && completion->endpoint != m->ep_out &&
        completion->endpoint != 1) {
        return 0;
    }
    if (slot_closing(m)) {
        return m->slot_closed ? 0 : 1;
    }
    if (completion->generation != m->expect_gen || completion->endpoint != m->expect_ep) {
        klog(KLOG_DEBUG, "usbdisk", "late: device %d: a completion for generation %d", m->device,
             (int)completion->generation);
        return 1;
    }

    if (m->recover == RECOVER_RESET) {
        if (completion->status != USB_XFER_OK) {
            port_reset(m, "the class reset was refused");
            return 1;
        }
        m->recover = RECOVER_CLEAR_IN;
        m->deadline = MSC_STEP_MS;
        return 1;
    }
    if (m->recover == RECOVER_CLEAR_IN_DEV || m->recover == RECOVER_CLEAR_OUT_DEV ||
        m->recover == RECOVER_CLEAR_ONE_DEV) {
        int which = m->recover;

        if (completion->status != USB_XFER_OK) {
            port_reset(m, "the device would not clear its halt");
            return 1;
        }
        if (which == RECOVER_CLEAR_IN_DEV) {
            m->recover = RECOVER_CLEAR_OUT;
            m->deadline = MSC_STEP_MS;
            return 1;
        }
        m->recover = RECOVER_NONE;
        if (which == RECOVER_CLEAR_ONE_DEV) {
            if (status_begin(m) != 0) {
                recover_begin(m, "the status wrapper could not be asked for");
            }
            return 1;
        }
        command_end(m, CSW_PHASE_ERROR);
        return 1;
    }
    if (m->recover != RECOVER_NONE) {
        return 1;
    }

    switch (m->stage) {
    case STAGE_CLASS:
        m->residue = completion->residual;
        if (completion->status == USB_XFER_STALLED) {
            m->recover = RECOVER_CLEAR_CONTROL;
            m->deadline = MSC_STEP_MS;
            return 1;
        }
        command_end(m, (completion->status == USB_XFER_OK || completion->status == USB_XFER_SHORT)
                           ? CSW_GOOD
                           : CSW_FAILED);
        return 1;

    case STAGE_CBW:
        if (completion->status == USB_XFER_STALLED) {
            recover_begin(m, "the command wrapper was refused");
            return 1;
        }
        if (completion->status != USB_XFER_OK) {
            recover_begin(m, "the command wrapper did not go out");
            return 1;
        }
        if (m->data_length != 0) {
            if (data_begin(m) != 0) {
                recover_begin(m, "the data stage could not be begun");
            }
            return 1;
        }
        if (status_begin(m) != 0) {
            recover_begin(m, "the status wrapper could not be asked for");
        }
        return 1;

    case STAGE_DATA:
        if (completion->status == USB_XFER_STALLED) {
            m->recover = RECOVER_CLEAR_ONE;
            m->after_recover = m->data_in ? m->ep_in : m->ep_out;
            m->deadline = MSC_STEP_MS;
            return 1;
        }
        if (completion->status != USB_XFER_OK && completion->status != USB_XFER_SHORT) {
            recover_with_code(m, "the data stage failed", completion->code);
            return 1;
        }
        m->residue = completion->residual;
        m->data_moved = completion->length > completion->residual
                            ? completion->length - completion->residual
                            : 0;
        if (status_begin(m) != 0) {
            recover_begin(m, "the status wrapper could not be asked for");
        }
        return 1;

    case STAGE_CSW:
        if (completion->status == USB_XFER_STALLED) {
            if (m->csw_retried) {
                recover_begin(m, "the status wrapper stalled twice");
                return 1;
            }
            m->csw_retried = 1;
            m->recover = RECOVER_CLEAR_ONE;
            m->after_recover = m->ep_in;
            m->deadline = MSC_STEP_MS;
            return 1;
        }
        if (completion->status != USB_XFER_OK && completion->status != USB_XFER_SHORT) {
            recover_begin(m, "the status wrapper did not arrive");
            return 1;
        }
        if (completion->length - completion->residual != CSW_BYTES) {
            recover_begin(m, "the status wrapper was short");
            return 1;
        }
        if (read32(&m->csw[0]) != CSW_SIGNATURE) {
            recover_begin(m, "the status wrapper had the wrong signature");
            return 1;
        }
        if (read32(&m->csw[4]) != m->tag) {
            recover_begin(m, "the status wrapper named another command");
            return 1;
        }
        if (m->csw[12] > CSW_PHASE_ERROR) {
            recover_begin(m, "the status wrapper had a status this class does not define");
            return 1;
        }
        if (m->csw[12] == CSW_PHASE_ERROR) {
            recover_begin(m, "the device reported a phase error");
            return 1;
        }
        residue_take(m);
        if (m->residue > m->data_length) {
            recover_begin(m, "the status wrapper claimed more residue than the transfer had");
            return 1;
        }
        command_end(m, m->csw[12]);
        return 1;

    default:
        return 1;
    }
}

/* bringing a stick up, and serving it */

/** Send one class request that reads `length` bytes into `data`: the one
 * sent is `Get Max LUN`. Returns 0 when it was submitted. */
static int class_request_in(struct msc_device *m, int request, uint8_t *data, int length)
{
    struct usb_transfer transfer;

    setup_fill(m, TYPE_CLASS_IN, request, 0, m->interface, length);
    transfer.setup = setup_buffer[m - sticks];
    transfer.buffer = data;
    transfer.length = (uint32_t)length;
    transfer.direction = USB_DIR_IN;
    m->tag = ++tag_seed;
    if (submit_expected(m, 1, &transfer) != 0) {
        return -1;
    }
    m->stage = STAGE_CLASS;
    m->data_length = 0;
    m->deadline = MSC_STEP_MS;
    return 0;
}

/** Zero a command block of `length` bytes; each is built by the function
 * that sends it. */
static void cdb_clear(uint8_t *cdb, int length)
{
    int i;

    for (i = 0; i < length; i++) {
        cdb[i] = 0;
    }
}

/** Send TEST UNIT READY, which has no data stage. The `send_` functions
 * return what `command_begin` returns. */
static int send_test_unit_ready(struct msc_device *m)
{
    uint8_t cdb[6];

    cdb_clear(cdb, 6);
    cdb[0] = SCSI_TEST_UNIT_READY;
    return command_begin(m, cdb, 6, 0, 0, 0);
}

/** Send REQUEST SENSE for 18 bytes of fixed-format sense into `scratch`. */
static int send_request_sense(struct msc_device *m)
{
    uint8_t cdb[6];

    cdb_clear(cdb, 6);
    cdb[0] = SCSI_REQUEST_SENSE;
    cdb[4] = 18;
    return command_begin(m, cdb, 6, m->scratch, 18, 1);
}

/** Send INQUIRY for its standard answer into `scratch`. */
static int send_inquiry(struct msc_device *m)
{
    uint8_t cdb[6];

    cdb_clear(cdb, 6);
    cdb[0] = SCSI_INQUIRY;
    cdb[4] = INQUIRY_BYTES;
    return command_begin(m, cdb, 6, m->scratch, INQUIRY_BYTES, 1);
}

/** INQUIRY's vital product data page 0x80, the unit serial number, which
 * is what a person names a stick by; a device without the page answers
 * with an error, and the serial is left empty. `scratch` is cleared first,
 * so a short answer leaves zeros and not the last command's bytes. */
static int send_inquiry_serial(struct msc_device *m)
{
    uint8_t cdb[6];

    int i;

    for (i = 0; i < (int)sizeof(m->scratch); i++) {
        m->scratch[i] = 0;
    }
    cdb_clear(cdb, 6);
    cdb[0] = SCSI_INQUIRY;
    cdb[1] = 1; /* EVPD */
    cdb[2] = 0x80;
    cdb[4] = 64;
    return command_begin(m, cdb, 6, m->scratch, 64, 1);
}

/** Send READ CAPACITY(10), whose answer is the last block's address
 * and the block size. */
static int send_read_capacity(struct msc_device *m)
{
    uint8_t cdb[10];

    cdb_clear(cdb, 10);
    cdb[0] = SCSI_READ_CAPACITY;
    return command_begin(m, cdb, 10, m->scratch, CAPACITY_BYTES, 1);
}

/** READ CAPACITY(16), for a unit whose ten-byte answer was all ones. */
static int send_read_capacity16(struct msc_device *m)
{
    uint8_t cdb[16];

    cdb_clear(cdb, 16);
    cdb[0] = SCSI_SERVICE_IN;
    cdb[1] = SCSI_READ_CAPACITY16;
    cdb[13] = 32; /* the allocation length, big-endian in bytes 10-13 */
    return command_begin(m, cdb, 16, m->scratch, 32, 1);
}

/** Send MODE SENSE(6) for the 4-byte header, whose byte 2 has the write
 * protect bit. */
static int send_mode_sense(struct msc_device *m)
{
    uint8_t cdb[6];

    cdb_clear(cdb, 6);
    cdb[0] = SCSI_MODE_SENSE_6;
    cdb[2] = 0x3F; /* every page, of which only the header is read */
    cdb[4] = 4;
    return command_begin(m, cdb, 6, m->scratch, 4, 1);
}

/**
 * READ(10) or WRITE(10), or their sixteen-byte forms on a unit with more
 * sectors than a ten-byte address names, to the unit `m->lun` addresses. The
 * data stage, which a later pass begins, reads into the request's page frames
 * when it has them and no buffer.
 */
static int send_read_write(struct msc_device *m, struct block_request *r)
{
    struct msc_lun *u = &m->luns[m->lun];
    uint8_t cdb[16];
    int length = 10, rc;

    block_count_command(); /* reported by /proc/disk: one per READ or WRITE */
    if (u->blocks > 0xFFFFFFFFull) {
        cdb_clear(cdb, 16);
        cdb[0] = r->write ? SCSI_WRITE_16 : SCSI_READ_16;
        write32_be(&cdb[2], (uint32_t)(r->lba >> 32));
        write32_be(&cdb[6], (uint32_t)r->lba);
        write32_be(&cdb[10], r->count);
        length = 16;
    } else {
        cdb_clear(cdb, 10);
        cdb[0] = r->write ? SCSI_WRITE_10 : SCSI_READ_10;
        write32_be(&cdb[2], (uint32_t)r->lba);
        cdb[7] = (uint8_t)((r->count >> 8) & 0xFF);
        cdb[8] = (uint8_t)(r->count & 0xFF);
    }
    rc = command_begin(m, cdb, length, r->page, r->count * MSC_SECTOR_SIZE, !r->write);
    m->frames = r->frames;
    return rc;
}

/** Send START STOP UNIT, which starts a unit that said it waits for that, and
 * returns before it is ready. */
static int send_start(struct msc_device *m)
{
    uint8_t cdb[6];

    cdb_clear(cdb, 6);
    cdb[0] = SCSI_START_STOP;
    cdb[1] = 1; /* IMMED */
    cdb[4] = 1; /* START */
    return command_begin(m, cdb, 6, 0, 0, 0);
}

/** Send SYNCHRONIZE CACHE(10) for the whole unit. */
static int send_synchronize(struct msc_device *m)
{
    uint8_t cdb[10];

    cdb_clear(cdb, 10);
    cdb[0] = SCSI_SYNCHRONIZE;
    return command_begin(m, cdb, 10, 0, 0, 0);
}

/** Send the command of the request being served, or, to a unit that had no
 * medium (`absent`), TEST UNIT READY in its place: the medium in it now may be
 * another, and nothing is written to that. A unit that has something to prove
 * first (`proof`) is asked for that. */
static int send_served(struct msc_device *m)
{
    struct msc_lun *u = &m->luns[m->lun];

    if (u->absent || m->proof == PROOF_READY) {
        return send_test_unit_ready(m);
    }
    if (m->proof == PROOF_SIZE) {
        return u->blocks > 0xFFFFFFFFull ? send_read_capacity16(m) : send_read_capacity(m);
    }
    return m->flushing ? send_synchronize(m) : send_read_write(m, m->request);
}

/**
 * Give up on this stick, with the reason in the record, and fail its waiting
 * requests. A request whose pages the controller may still reach is kept
 * until the slot is given back, which the core's close of the device, asked
 * for here, brings about; one it cannot reach fails now.
 */
static void refuse(struct msc_device *m, const char *why)
{
    klog(KLOG_WARN, "usbdisk", "refused: device %d: %s", m->device, why);
    m->state = MSC_STATE_REFUSED;
    m->stage = STAGE_IDLE;
    m->recover = RECOVER_NONE;
    m->quiescing = 0;
    if (m->owned && m->request != 0) {
        klog(KLOG_WARN, "usbdisk", "device %d: its request waits for the slot to be given back",
             m->device);
        usb_core_device_drop(m->hc, m->device, why);
    } else {
        request_end(m, -EIO);
    }
    queue_drain(m, -EIO);
}

/**
 * Refuse a stick that cannot go on as the disk it was, and hand it to the core,
 * whose port reset enumerates it again as a replug would. Its waiting requests
 * fail now. The request in flight is left to the core's close of the device:
 * `msc_detach`, reached through `usb_core_device_drop`, fails it at once when
 * the controller cannot reach its pages and otherwise keeps it until the slot
 * is given back.
 */
static void refuse_to_core(struct msc_device *m, const char *why)
{
    int device = m->device;
    struct xhci_ctrl *hc = m->hc;

    klog(KLOG_WARN, "usbdisk", "refused: device %d: %s", device, why);
    m->state = MSC_STATE_REFUSED;
    m->stage = STAGE_IDLE;
    m->recover = RECOVER_NONE;
    m->quiescing = 0;
    if (m->request != 0) {
        klog(KLOG_WARN, "usbdisk", "device %d: its request waits for the slot to be given back",
             device);
    }
    queue_drain(m, -EIO);
    usb_core_device_drop(hc, device, why);
}

/**
 * Have the core reset the port of the stick `m`, which its class reset did not
 * recover, or could not, with the reason in the record, and keep its requests
 * until the same stick is there again (`came_back`) or cannot come any more
 * (`msc_step`). So does Linux, which resets the port before anything else
 * (`usb_stor_invoke_transport`, drivers/usb/storage/transport.c). The core
 * closes the device and enumerates its port again, and the disk layer hears of
 * nothing. A stick that is being brought up has no holder yet and is refused,
 * and so is one whose port was reset MSC_TRIES times with no command done well
 * between them, as Linux takes a disk out of service that its resets do not
 * bring back (`scsi_eh_offline_sdevs`, drivers/scsi/scsi_error.c).
 */
static void port_reset(struct msc_device *m, const char *why)
{
    if (m->state != MSC_STATE_READY || m->port_resets == MSC_TRIES ||
        usb_core_known(m->hc, m->device, &m->known) != 0) {
        refuse_to_core(m, why);
        return;
    }
    m->port_resets++;
    klog(KLOG_WARN, "usbdisk", "device %d: %s: its port is reset", m->device, why);
    m->state = MSC_STATE_AWAY;
    m->stage = STAGE_IDLE;
    m->recover = RECOVER_NONE;
    m->quiescing = 0;
    m->finish_command = 0;
    m->finish_then = 0;
    usb_core_device_drop(m->hc, m->device, why);
}

static void ready(struct msc_device *m);

/**
 * Go on to the next logical unit, or, when there is none, serve the units
 * that answered; refuse the device when none did. `why` is what the unit
 * just left behind said, or NULL for one that answered.
 */
static void next_lun(struct msc_device *m, const char *why)
{
    if (why) {
        klog(KLOG_INFO, "usbdisk", "device %d: lun %d passed over: %s", m->device, m->lun, why);
    }
    if (m->lun >= m->max_lun || m->lun + 1 >= MSC_MAX_LUNS) {
        if (m->ready_luns == 0) {
            refuse(m, why ? why : "no unit answered");
            return;
        }
        ready(m);
        return;
    }
    m->lun++;
    m->ready_left = MSC_READY_MS;
    m->state = MSC_STATE_INQUIRY;
    m->stage = STAGE_IDLE;
}

/** The unit being brought up answered everything: keep its record. */
static void lun_ready(struct msc_device *m)
{
    struct msc_lun *u = &m->luns[m->lun];

    u->present = 1;
    u->index = m->lun;
    u->owner = m;
    u->blocks = m->blocks;
    u->block_size = m->block_size;
    u->write_protect = m->write_protect;
    m->ready_luns++;
    klog(KLOG_INFO, "usbdisk", "ready: device %d: lun %d, %d sectors of %d bytes%s", m->device,
         m->lun, (int)m->blocks, (int)m->block_size, m->write_protect ? ", write protected" : "");
    next_lun(m, 0);
}

/** Every unit has been asked: serve the ones that answered. */
static void ready(struct msc_device *m)
{
    int lun;

    m->state = MSC_STATE_READY;
    m->stage = STAGE_IDLE;
    for (lun = 0; lun < MSC_MAX_LUNS; lun++) {
        if (m->luns[lun].present) {
            publish(m, lun);
            usbdisk_arrived((int)(m - sticks), lun);
        }
    }
}

/**
 * Finish the request being served with `status`, count a flush that reached the
 * medium, and note whether the unit has writes that no flush has followed. A
 * flush after a write that the unit has lost fails, whatever its own end.
 */
static void serve_end(struct msc_device *m, int status)
{
    if (m->flushing && m->luns[m->lun].write_lost) {
        m->luns[m->lun].write_lost = 0;
        status = -EIO;
    }
    if (status == 0 && m->flushing) {
        m->flushes++;
        block_count_flush(); /* reported by /proc/disk beside the disk's own */
        m->luns[m->lun].block.unflushed = 0;
    } else if (status == 0 && m->request != 0 && m->request->write) {
        m->luns[m->lun].block.unflushed = 1;
    }
    m->flushing = 0;
    m->sensing = 0;
    m->starting = 0;
    request_end(m, status);
}

/* What a sense says, in either of its formats. */
struct msc_sense {
    int key;      /* the sense key, or -1 when it did not arrive */
    int asc;      /* the additional sense code, 0 when it did not arrive */
    int ascq;     /* and its qualifier */
    int coded;    /* the additional sense code arrived */
    int current;  /* it is about the command it follows */
    int deferred; /* it is about an earlier one */
};

/**
 * Read into `s` the answer to REQUEST SENSE, which ended with `status`. A stick
 * may give fewer bytes than were asked for, or fill the rest up and count it in
 * the wrapper's residue. Some count bytes there that they gave, after short
 * commands, for which Linux takes the length that the sense has in its byte 7
 * and not the residue (`usb_stor_invoke_transport`,
 * drivers/usb/storage/transport.c, and `scsi_normalize_sense`,
 * drivers/scsi/scsi_common.c). Here what either of the two says was given
 * counts, as far as it moved. The format of descriptors is taken too, which a
 * bridge may answer in though it was not asked for.
 */
static void sense_read(const struct msc_device *m, int status, struct msc_sense *s)
{
    uint32_t moved = status == CSW_GOOD ? m->data_moved : 0;
    uint32_t given = status == CSW_GOOD ? m->data_length - m->residue : 0;
    int code = m->scratch[0] & 0x7F;
    int descriptor = code == SENSE_CURRENT_DESCRIPTOR || code == SENSE_DEFERRED_DESCRIPTOR;
    uint32_t key = descriptor ? 1 : 2, asc = descriptor ? 2 : 12;

    if (moved > 7 && code >= SENSE_CURRENT && code <= SENSE_DEFERRED_DESCRIPTOR &&
        given < m->scratch[7] + 8u) {
        given = m->scratch[7] + 8u;
    }
    given = given < moved ? given : moved;
    s->key = given > key ? (m->scratch[key] & 0x0F) : -1;
    s->coded = given > asc;
    s->asc = s->coded ? m->scratch[asc] : 0;
    s->ascq = given > asc + 1 ? m->scratch[asc + 1] : 0;
    s->current = s->key >= 0 && (code == SENSE_CURRENT || code == SENSE_CURRENT_DESCRIPTOR);
    s->deferred = s->key >= 0 && (code == SENSE_DEFERRED || code == SENSE_DEFERRED_DESCRIPTOR);
}

/** Whether `s` says that the unit has no medium in it. */
static int sense_no_medium(const struct msc_sense *s)
{
    return s->key == SENSE_NOT_READY && s->asc == ASC_NO_MEDIUM;
}

/** Whether `s`, of the unit served, may have said that its medium is gone: it
 * is not ready, it did not come as far as the reason, and its medium can be
 * taken out. */
static int medium_may_be_gone(const struct msc_device *m, const struct msc_sense *s)
{
    return s->key == SENSE_NOT_READY && !s->coded && !m->luns[m->lun].fixed;
}

/** Whether `s` says that the unit does nothing before START STOP UNIT. */
static int sense_wants_start(const struct msc_sense *s)
{
    return s->key == SENSE_NOT_READY && s->asc == ASC_NOT_READY && s->ascq == ASCQ_START_REQUIRED;
}

/**
 * Whether a UNIT ATTENTION with the additional code `asc` says that the medium
 * of the unit served is no longer the one its holders wrote: another one may be
 * in it, or a reset has emptied a cache with writes that no flush had followed.
 * Of a unit whose medium can be taken out, every attention but that of a reset
 * is taken for a change, as Linux takes them all, and so is one without a code,
 * 0. A hard disk, whose medium cannot be taken out (`fixed`), gives the code of
 * a change after a reset too, so there each of the three says no more than
 * that.
 */
static int medium_lost(const struct msc_device *m, int asc)
{
    const struct msc_lun *u = &m->luns[m->lun];

    if (asc != ASC_RESET && !u->fixed) {
        return 1;
    }
    return (asc == 0 || asc == ASC_MEDIUM_CHANGED || asc == ASC_RESET) && u->block.unflushed;
}

/**
 * Fail the request being served and serve the unit no more, since its medium is
 * no longer the one that a mount, the buffer cache and the partition table know
 * (`medium_lost`): a write sent again would go over another volume. Linux
 * refuses a removable disk from then on in the same way, and sends the command
 * to a fixed one again (`changed`, scsi_io_completion_action,
 * drivers/scsi/scsi_lib.c). A device with no other unit in service is handed to
 * the core, whose port reset brings each medium back as a new disk; one with
 * others keeps them, and this unit returns once they are lost too or the device
 * is plugged in again.
 */
static void unit_lost(struct msc_device *m)
{
    klog(KLOG_WARN, "usbdisk", "device %d: lun %d: its medium changed, or lost writes in a reset",
         m->device, m->lun);
    m->luns[m->lun].lost = 1;
    serve_end(m, -EIO);
    m->ready_luns--;
    if (m->ready_luns == 0) {
        refuse_to_core(m, "its medium is not the one it was published with");
    }
}

/**
 * Note what a deferred sense with `key` says of an earlier command of the unit
 * served. That command was answered as done, so if it was a write that no flush
 * had followed, only the next flush can still tell its failure. No sense, a
 * recovered error and a unit attention are no failures, and an illegal command
 * is refused before it is answered.
 */
static void deferred_noted(struct msc_device *m, int key)
{
    struct msc_lun *u = &m->luns[m->lun];

    if (key <= SENSE_RECOVERED_ERROR || key == SENSE_ILLEGAL_REQUEST ||
        key == SENSE_UNIT_ATTENTION || !u->block.unflushed) {
        return;
    }
    klog(KLOG_WARN, "usbdisk", "device %d: lun %d: an earlier write failed: sense key %d",
         m->device, m->lun, key);
    u->write_lost = 1;
}

/**
 * Whether a unit that answered NOT READY with the qualifier `ascq` of
 * ASC_NOT_READY becomes ready by itself, or once it is told to start: the ones
 * for which Linux sends the command again later (`scsi_io_completion_action`,
 * drivers/scsi/scsi_lib.c, and `scsi_check_sense` with `allow_restart`, which
 * usb-storage sets, since some disks stop by themselves).
 */
static int becomes_ready(int ascq)
{
    static const uint8_t passing[] = {
        0x01, ASCQ_START_REQUIRED, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x11, 0x14, 0x1A, 0x1B,
        0x1D};
    unsigned i;

    for (i = 0; i < sizeof(passing); i++) {
        if (ascq == passing[i]) {
            return 1;
        }
    }
    return 0;
}

/** Whether the request being served has had the time that Linux gives a command
 * and its tries together, one transfer's for each (`scsi_cmd_runtime_exceeced`,
 * drivers/scsi/scsi_lib.c): three minutes, or six for a flush. */
static int out_of_time(const struct msc_device *m)
{
    return m->spent >= (MSC_TRIES + 1) * (m->flushing ? MSC_FLUSH_MS : MSC_SERVE_MS);
}

/** Count one more try of the request being served: 0, or -1 when it has had
 * them all, or its time. */
static int try_counted(struct msc_device *m)
{
    if (m->tries == MSC_TRIES || out_of_time(m)) {
        return -1;
    }
    m->tries++;
    return 0;
}

/**
 * Whether the sense `s` tells of an error that another try may mend: a sense
 * about an earlier command, or with nothing in it, or that did not arrive, an
 * attention that lost nothing, a command that the drive gave up, one that it
 * recovered but did not finish, and an error of the medium but for a sector
 * that cannot be read (`scsi_check_sense`, drivers/scsi/scsi_error.c, and
 * `usb_stor_invoke_transport`, drivers/usb/storage/transport.c).
 */
static int passes_by_itself(const struct msc_sense *s)
{
    if (s->key == SENSE_MEDIUM_ERROR) {
        return s->deferred ||
               (s->asc != ASC_UNREADABLE && s->asc != ASC_NO_MARK && s->asc != ASC_NOT_FOUND);
    }
    return s->deferred || s->key <= SENSE_RECOVERED_ERROR || s->key == SENSE_UNIT_ATTENTION ||
           s->key == SENSE_ABORTED_COMMAND;
}

/**
 * Send the command of the request being served once more when its sense `s`
 * leaves that open (`passes_by_itself`), or when its answer was lost
 * (`unanswered`) and the sense says nothing against it: 0 when it was sent, or
 * will be after a pause. It is sent `MSC_TRIES` times, as Linux has it. A unit
 * that is becoming ready, as a hard disk that starts its motor, and one with an
 * error of its hardware, by which a bridge to an ATA disk tells of every error
 * of the disk, are asked again until the request's time is over
 * (`out_of_time`); so does Linux (`scsi_io_completion_action`,
 * drivers/scsi/scsi_lib.c, and `retry_hwerror`,
 * drivers/usb/storage/scsiglue.c).
 *
 * After a lost answer a unit whose medium can be taken out first proves that it
 * has the one it had (`proof`).
 */
static int serve_again(struct msc_device *m, const struct msc_sense *s, int unanswered)
{
    int starting = s->key == SENSE_NOT_READY && s->asc == ASC_NOT_READY && becomes_ready(s->ascq);

    if ((unanswered || m->proof != PROOF_NONE) && !m->luns[m->lun].fixed) {
        m->proof = PROOF_READY;
    }
    if (starting || (s->key == SENSE_HARDWARE_ERROR && !s->deferred && !unanswered)) {
        if (out_of_time(m)) {
            return -1;
        }
        m->starting = sense_wants_start(s);
        m->test_gap = MSC_TEST_GAP_MS;
        return 0;
    }
    if ((!unanswered && !passes_by_itself(s)) || try_counted(m) != 0) {
        return -1;
    }
    if (unanswered) {
        m->test_gap = MSC_TEST_GAP_MS;
        return 0;
    }
    return send_served(m);
}

/** Whether the sense `s` of the request's own command says that it is done
 * after all: by a drive that recovered and moved every byte, or, for a flush,
 * by one that has no cache, which one that calls each sense deferred shows by
 * two such refusals in a row, `refused` being the first. */
static int done_by_sense(const struct msc_device *m, const struct msc_sense *s, int refused)
{
    if (s->key == SENSE_RECOVERED_ERROR && s->current && m->whole) {
        return 1;
    }
    return s->key == SENSE_ILLEGAL_REQUEST && m->flushing && (!s->deferred || refused);
}

/**
 * Act on the REQUEST SENSE that followed the check condition of the request
 * being served, which ended with `status`: end the request, or send its command
 * once more (`step_command_done`, `serve_again`). What follows START STOP UNIT
 * is about that command, so it says that nothing was done. A unit that has no
 * medium keeps its request's error and is asked by the next one whether a
 * medium is in it; whatever is there then may be another than the one its
 * holders know.
 *
 * After a lost answer (`unanswered`) the sense says only whether the unit still
 * has its medium and its writes, and the command is sent again if it has. The
 * unit gives a sense once, so what did not arrive of it is never told again and
 * is taken for the worst that it may have been: a sense without its key, which
 * was lost, refused or cut short, for an attention without a code
 * (`medium_lost`), and a unit not ready for a reason that did not arrive for
 * one without a medium (`medium_may_be_gone`). Linux resets the port after a
 * sense it could not get (`usb_stor_invoke_transport`,
 * drivers/usb/storage/transport.c) and learns of another medium from the
 * attention that follows.
 */
static void sense_done(struct msc_device *m, int status)
{
    struct msc_lun *u = &m->luns[m->lun];
    struct msc_sense s;
    int refused = m->refused, unanswered = m->unanswered;
    int own = !m->starting && !unanswered && m->proof == PROOF_NONE;

    sense_read(m, status, &s);
    m->sensing = 0;
    m->starting = 0;
    m->unanswered = 0;
    m->refused = own && s.key == SENSE_ILLEGAL_REQUEST && s.deferred;
    if (sense_no_medium(&s) || medium_may_be_gone(m, &s)) {
        if (!u->absent) {
            klog(KLOG_WARN, "usbdisk", "device %d: lun %d: its medium %s gone", m->device, m->lun,
                 s.coded ? "is" : "may be");
        }
        u->absent = 1;
        serve_end(m, -EIO);
        return;
    }
    if (u->absent) {
        if (s.key < 0 || s.key == SENSE_NOT_READY) {
            serve_end(m, -EIO);
        } else {
            unit_lost(m);
        }
        return;
    }
    if (own && done_by_sense(m, &s, refused)) {
        serve_end(m, 0);
        return;
    }
    if ((s.key == SENSE_UNIT_ATTENTION || s.key < 0) && medium_lost(m, s.asc)) {
        unit_lost(m);
        return;
    }
    if (s.deferred) {
        deferred_noted(m, s.key);
    }
    if (serve_again(m, &s, unanswered) != 0) {
        serve_end(m, -EIO);
    }
}

/** Whether READ CAPACITY, which has just ended well, gave the size with which
 * the unit served was published. */
static int same_size(const struct msc_device *m)
{
    const struct msc_lun *u = &m->luns[m->lun];
    int wide = u->blocks > 0xFFFFFFFFull;
    uint64_t last = read32_be(&m->scratch[0]);

    if (wide) {
        last = (last << 32) | read32_be(&m->scratch[4]);
    }
    return last + 1u == u->blocks && read32_be(&m->scratch[wide ? 8 : 4]) == u->block_size;
}

/**
 * Take the good end of the command by which a unit proves, after a lost answer
 * or a reset of the port, that it has the medium it had (`proof`), and go on to
 * the next one, or to the request's own command, which this pass or the next
 * one sends. A unit of another size has another medium. An answer that came in
 * part proves nothing and is asked for again, as one of the request's tries.
 */
static void proof_given(struct msc_device *m)
{
    if (m->proof == PROOF_READY) {
        m->proof = PROOF_SIZE;
    } else if (m->data_moved != m->data_length) {
        m->proof = PROOF_READY;
        if (try_counted(m) != 0) {
            serve_end(m, -EIO);
        }
    } else if (same_size(m)) {
        m->proof = PROOF_NONE;
        m->luns[m->lun].prove = 0;
    } else {
        unit_lost(m);
    }
}

/**
 * Act on a command of the request being served that has ended with `status`,
 * by the rules of `step_command_done`. One whose answer was lost, which ends
 * with CSW_PHASE_ERROR once the stick has recovered, may have been refused
 * because another card is in the reader. The stick keeps the sense of that
 * until its next command, so it is asked for before anything else is sent. A
 * unit already `absent` is asked about its medium by every request. A command
 * that ended well and moved a part of its bytes is sent again, as Linux sends
 * one with an `underflow` (drivers/usb/storage/transport.c).
 */
static void served_done(struct msc_device *m, int status)
{
    int whole;

    if (m->request == 0) {
        return;
    }
    if (status == CSW_GOOD) {
        m->port_resets = 0;
    }
    if (m->sensing) {
        sense_done(m, status);
        return;
    }
    if (status == CSW_GOOD && m->luns[m->lun].absent) {
        unit_lost(m);
        return;
    }
    if (status == CSW_GOOD && m->starting) {
        m->starting = 0;
        m->test_gap = MSC_TEST_GAP_MS;
        return;
    }
    if (status == CSW_GOOD && m->proof != PROOF_NONE) {
        proof_given(m);
        return;
    }
    if (status == CSW_PHASE_ERROR && !m->luns[m->lun].absent) {
        m->unanswered = 1;
        serve_finish(m, -EIO, 1);
        return;
    }
    whole = m->flushing || (m->residue == 0 && m->data_moved == m->data_length);
    if (status == CSW_FAILED) {
        m->whole = whole;
        serve_finish(m, -EIO, 1);
        return;
    }
    if (status == CSW_GOOD && !whole && try_counted(m) == 0) {
        return;
    }
    serve_finish(m, status == CSW_GOOD && whole ? 0 : -EIO, 0);
}

/**
 * Act on a command that has ended, by what it was for: one arm per state of
 * the stick, each setting the state whose command `step_idle` sends next.
 *
 * A drive that stalls `Get Max LUN` has one logical unit, which is what most
 * sticks do, and an answer above fifteen is taken as one unit too. A unit
 * that fails INQUIRY, is not a disk, or has blocks other than 512 bytes is
 * passed over; one that will not report its capacity refuses the stick. A
 * drive answers a failed TEST UNIT READY with a sense that says why, and
 * takes no next command until it has been asked for it; a unit with no
 * medium in it (NOT READY, additional sense code 0x3A) is passed over, one
 * that waits for START STOP UNIT is sent it, and any other sense has TEST UNIT
 * READY sent again after MSC_TEST_GAP_MS, until the unit's time runs out. A
 * unit without the serial page answers with a failure, whose sense is read in
 * the same way. A drive that refuses the MODE SENSE page has no write
 * protection to report, which is the ordinary answer and not a failure. Its
 * sense is asked for all the same, since the first flush would meet it
 * otherwise and be taken for refused; an attention there sends the unit back to
 * TEST UNIT READY, since its size may be another medium's.
 *
 * For a served request, a check condition is followed, once the request's
 * transfer is retired, by REQUEST SENSE, since the stick takes no next command
 * until it has been asked, and the outcome depends on the sense key
 * (`sense_done`): ILLEGAL REQUEST for a SYNCHRONIZE CACHE is a stick with no
 * cache and not a failure, RECOVERED ERROR says that the drive has done the
 * command after all, UNIT ATTENTION says the stick was reset and the command is
 * sent once more, unless its medium changed or lost writes (`unit_lost`), a
 * unit that is becoming ready is waited for, an error that may pass has it sent
 * once more too (`serve_again`), and anything else fails the request. A request
 * whose answer was lost is sent once more after the same question, once the
 * unit has shown that its medium is the same. A request is good only when the
 * wrapper or that sense says so and the data stage moved every byte, since a
 * wrapper claiming no residue over a short data stage is not a whole read. A
 * residue over a whole data stage has it sent again too, but on a stick known
 * to count wrongly (`residue_take`). A request fails once its tries or its time
 * are used up.
 */
static void step_command_done(struct msc_device *m)
{
    int status = m->status;
    struct msc_sense s;

    m->stage = STAGE_IDLE;

    switch (m->state) {
    case MSC_STATE_MAX_LUN:
        if (status == CSW_GOOD && m->residue == 0 && m->scratch[0] <= 15) {
            m->max_lun = m->scratch[0];
        } else {
            m->max_lun = 0;
        }
        m->lun = 0;
        m->state = MSC_STATE_INQUIRY;
        return;

    case MSC_STATE_INQUIRY:
        if (status != CSW_GOOD) {
            next_lun(m, "it would not say what it is");
            return;
        }
        if ((m->scratch[0] & 0x1F) != SCSI_TYPE_DISK) {
            next_lun(m, "it is not a disk");
            return;
        }
        m->luns[m->lun].fixed = (m->scratch[1] & INQUIRY_REMOVABLE) == 0;
        take_string(m->vendor, &m->scratch[8], 8);
        take_string(m->product, &m->scratch[16], 16);
        m->luns[m->lun].serial[0] = '\0';
        m->state = MSC_STATE_SERIAL;
        return;

    case MSC_STATE_SERIAL:
        if (status == CSW_GOOD && m->scratch[1] == 0x80) {
            int len = m->scratch[3];

            if (len > MSC_SERIAL_MAX) {
                klog(KLOG_INFO, "usbdisk",
                     "device %d: lun %d: a serial of %d characters is not taken", m->device, m->lun,
                     len);
            } else {
                take_string(m->luns[m->lun].serial, &m->scratch[4], len);
            }
            m->state = MSC_STATE_TEST;
            return;
        }
        m->state =
            status == CSW_GOOD ? MSC_STATE_TEST : MSC_STATE_SENSE; /* no page: its sense next */
        return;

    case MSC_STATE_TEST:
        if (status == CSW_GOOD) {
            m->state = MSC_STATE_CAPACITY;
            return;
        }
        m->state = MSC_STATE_SENSE;
        return;

    case MSC_STATE_SENSE:
        sense_read(m, status, &s);
        if (sense_no_medium(&s)) {
            next_lun(m, "there is no medium in it");
            return;
        }
        m->test_gap = MSC_TEST_GAP_MS;
        m->state = sense_wants_start(&s) ? MSC_STATE_START : MSC_STATE_TEST;
        return;

    case MSC_STATE_START:
        m->state = status == CSW_GOOD ? MSC_STATE_TEST : MSC_STATE_SENSE;
        return;

    case MSC_STATE_CAPACITY:
        if (status != CSW_GOOD) {
            refuse(m, "it would not say how large it is");
            return;
        }
        {
            uint32_t last = read32_be(&m->scratch[0]);
            uint32_t size = read32_be(&m->scratch[4]);

            if (last == 0xFFFFFFFFu) {
                /* All ones: READ CAPACITY(16) has the last block's address. */
                m->state = MSC_STATE_CAPACITY16;
                return;
            }
            if (size != MSC_SECTOR_SIZE) {
                next_lun(m, "its blocks are not 512 bytes");
                return;
            }
            /* The field is the last block's address; the count is one more. */
            m->blocks = (uint64_t)last + 1u;
            m->block_size = size;
        }
        m->state = MSC_STATE_MODE;
        return;

    case MSC_STATE_CAPACITY16:
        if (status != CSW_GOOD) {
            refuse(m, "it would not say how large it is");
            return;
        }
        {
            uint64_t last = ((uint64_t)read32_be(&m->scratch[0]) << 32) | read32_be(&m->scratch[4]);
            uint32_t size = read32_be(&m->scratch[8]);

            if (last == 0xFFFFFFFFFFFFFFFFull) {
                refuse(m, "it reported an impossible capacity");
                return;
            }
            if (size != MSC_SECTOR_SIZE) {
                next_lun(m, "its blocks are not 512 bytes");
                return;
            }
            m->blocks = last + 1u;
            m->block_size = size;
        }
        m->state = MSC_STATE_MODE;
        return;

    case MSC_STATE_MODE:
        m->write_protect = (status == CSW_GOOD) && (m->scratch[2] & 0x80) != 0;
        if (status != CSW_GOOD) {
            m->state = MSC_STATE_MODE_SENSE;
            return;
        }
        lun_ready(m);
        return;

    case MSC_STATE_MODE_SENSE:
        sense_read(m, status, &s);
        if (s.key == SENSE_UNIT_ATTENTION) {
            m->state = MSC_STATE_TEST;
            return;
        }
        lun_ready(m);
        return;

    case MSC_STATE_READY:
        served_done(m, status);
        return;

    default:
        return;
    }
}

/** Send the command this stick's state calls for; one of the bring-up that
 * cannot be sent is tried again on the next pass. */
static void step_idle(struct msc_device *m)
{
    switch (m->state) {
    case MSC_STATE_MAX_LUN:
        (void)class_request_in(m, MSC_REQ_MAX_LUN, m->scratch, 1);
        return;

    case MSC_STATE_INQUIRY:
        (void)send_inquiry(m);
        return;

    case MSC_STATE_SERIAL:
        (void)send_inquiry_serial(m);
        return;

    case MSC_STATE_TEST:
        if (m->test_gap != 0) {
            return;
        }
        (void)send_test_unit_ready(m);
        return;

    case MSC_STATE_SENSE:
    case MSC_STATE_MODE_SENSE:
        (void)send_request_sense(m);
        return;

    case MSC_STATE_START:
        (void)send_start(m);
        return;

    case MSC_STATE_CAPACITY:
        (void)send_read_capacity(m);
        return;

    case MSC_STATE_CAPACITY16:
        (void)send_read_capacity16(m);
        return;

    case MSC_STATE_MODE:
        (void)send_mode_sense(m);
        return;

    case MSC_STATE_READY:
        /* The request's command once more, after its pause (`serve_again`), or
         * the next one before it (`proof_given`). */
        if (m->request != 0 && m->test_gap == 0 &&
            (m->starting ? send_start(m) : send_served(m)) != 0) {
            serve_end(m, -EIO);
        }
        return;

    default:
        return;
    }
}

/**
 * A transfer of the command in flight never answered.
 *
 * The controller still owns the transfer and the page it points at, which is
 * the block layer's and goes to the next request the moment this one is
 * completed. So the request is not completed here. The two bulk endpoints are
 * stopped and their rings moved on first (`step_quiesce`), which takes the
 * transfer back from the controller, and then reset recovery runs, after which
 * the command is sent again or the request failed (`served_done`). A stick that
 * stops answering while it is being brought up is refused.
 */
static void step_timeout(struct msc_device *m)
{
    klog(KLOG_WARN, "usbdisk", "device %d: a transfer never answered", m->device);
    if (m->state != MSC_STATE_READY) {
        m->stage = STAGE_IDLE;
        refuse_to_core(m, "it stopped answering while it was being brought up");
        return;
    }
    m->quiescing = 1;
    m->stage = STAGE_QUIESCE;
    m->deadline = MSC_STEP_MS;
}

/**
 * Charge `elapsed_ms` to the unit being brought up, and refuse the stick
 * through the core when its MSC_READY_MS have run out: 1 when it was refused.
 *
 * Every stage of bring-up counts. Unit zero's time includes Get Max LUN;
 * each later unit's starts at its INQUIRY. The core's close of the device
 * keeps any buffer the controller can reach until the slot is given back.
 */
static int initialization_expired(struct msc_device *m, uint32_t elapsed_ms)
{
    if (m->state == MSC_STATE_FREE || m->state == MSC_STATE_READY ||
        m->state == MSC_STATE_REFUSED || m->state == MSC_STATE_GONE) {
        return 0;
    }
    m->ready_left = (m->ready_left > elapsed_ms) ? m->ready_left - elapsed_ms : 0;
    if (m->ready_left != 0) {
        return 0;
    }
    refuse_to_core(m, "its logical unit did not initialize within ten seconds");
    return 1;
}

/** Serve the oldest waiting request when the stick is ready, idle and not
 * recovering, or fail it when its unit is `lost`. Its time begins with each of
 * its commands, and not while it waited behind the others (`time_begins`). */
static void msc_start_next(struct msc_device *m)
{
    int flush = 0;
    struct block_request *next;

    if (m->stage != STAGE_IDLE || m->recover != RECOVER_NONE || m->request != 0 ||
        m->state != MSC_STATE_READY || m->queue_count == 0) {
        return;
    }
    next = queue_take(m, &flush);
    m->request = next;
    m->flushing = flush;
    m->tries = 0;
    m->spent = 0;
    m->refused = 0;
    m->unanswered = 0;
    m->proof = m->luns[m->lun].prove ? PROOF_READY : PROOF_NONE;
    if (m->luns[m->lun].lost || send_served(m) != 0) {
        serve_end(m, -EIO);
    }
}

/** Whether `m` takes requests: it is ready, or its port is being reset, when
 * they wait. */
static int served_or_away(const struct msc_device *m)
{
    return m->state == MSC_STATE_READY || m->state == MSC_STATE_AWAY;
}

/**
 * Move the requests handed over to `m` into its queue, in the order they
 * came, failing with `-EIO` each one for a stick or unit no longer served or
 * that the queue has no room for, and serve the oldest when the stick is
 * idle. Called in a pass, as everything else that touches the stick is, as
 * Linux's control thread takes its command under `us->dev_mutex`
 * (drivers/usb/storage/usb.c:380-403).
 */
static void msc_admit(struct msc_device *m)
{
    for (;;) {
        struct block_request *r = 0;
        int flush = 0, lun = 0;
        uint32_t flags = spin_lock_irqsave(&msc_lock);

        if (m->intake_count > 0) {
            r = m->intake[m->intake_head];
            flush = m->intake_flush[m->intake_head];
            lun = m->intake_lun[m->intake_head];
            m->intake_head = (m->intake_head + 1) % MSC_QUEUE;
            m->intake_count--;
        }
        spin_unlock_irqrestore(&msc_lock, flags);
        if (!r) {
            break;
        }
        if (!m->used || !served_or_away(m) || !m->luns[lun].present ||
            queue_put(m, r, flush, lun) != 0) {
            block_request_complete(r, r->generation, -EIO);
        }
    }
    msc_start_next(m);
}

/** Turn a stick that neither stops, finishes nor recovers: begin a data stage
 * that waited for memory, charge `elapsed_ms` to a stage under way, or send the
 * next command. */
static void step_stage(struct msc_device *m, uint32_t elapsed_ms)
{
    if (m->stage == STAGE_IDLE) {
        step_idle(m);
        return;
    }
    if (m->stage == STAGE_MEMORY) {
        if (m->test_gap == 0 && data_begin(m) != 0) {
            recover_begin(m, "the data stage could not be begun");
        }
        return;
    }
    m->deadline = (m->deadline > elapsed_ms) ? m->deadline - elapsed_ms : 0;
    if (m->deadline == 0) {
        step_timeout(m);
    }
}

/**
 * A command that ended with its data transfer still held has that transfer
 * retired and released before its end is acted on, so no buffer is reused
 * while the controller can reach it. The deadline runs through a stop, a
 * retirement and a recovery as well: past it the stick's port is reset
 * (`port_reset`), and the request in flight is kept meanwhile.
 * The next waiting request goes out once the stick is idle, after a command
 * ended and after a timeout alike, so nothing a process submitted meanwhile
 * goes out ahead of it. A stick whose port is being reset is waited for as long
 * as the core may bring it back, and that time is not its request's.
 */
void msc_step(uint32_t elapsed_ms)
{
    int i;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        struct msc_device *m = &sticks[i];

        if (!m->used) {
            continue;
        }
        msc_admit(m);
        if (m->state == MSC_STATE_AWAY) {
            time_begins(m);
            if (!usb_core_coming(&m->known)) {
                gone(m);
            }
            continue;
        }
        if (m->test_gap != 0) {
            m->test_gap = (m->test_gap > elapsed_ms) ? m->test_gap - elapsed_ms : 0;
        }
        m->spent += m->stage != STAGE_MEMORY ? elapsed_ms : 0;
        if (initialization_expired(m, elapsed_ms)) {
            continue;
        }
        if (m->stage == STAGE_DONE && m->owned) {
            m->finish_command = 1;
            m->stage = STAGE_FINISH;
            m->deadline = MSC_STEP_MS;
        } else if (m->stage == STAGE_DONE) {
            step_command_done(m);
        }
        if (step_quiesce(m) || step_finish(m)) {
            m->deadline = (m->deadline > elapsed_ms) ? m->deadline - elapsed_ms : 0;
            if (m->deadline == 0 && (m->stage == STAGE_QUIESCE || m->stage == STAGE_FINISH)) {
                klog(KLOG_WARN, "usbdisk", "device %d: its endpoint never stopped", m->device);
                m->quiescing = 0;
                port_reset(m, "its endpoint never stopped");
            }
        } else if (step_recovery(m)) {
            m->deadline = (m->deadline > elapsed_ms) ? m->deadline - elapsed_ms : 0;
            if (m->deadline == 0 && m->recover != RECOVER_NONE) {
                klog(KLOG_WARN, "usbdisk", "device %d: recovery never finished", m->device);
                m->recover = RECOVER_NONE;
                m->stage = STAGE_IDLE;
                port_reset(m, "its recovery never finished");
            }
        } else {
            step_stage(m, elapsed_ms);
        }
        msc_start_next(m);
    }
}

/* the stick as a block device */

/** Put request `r`, a flush or not, for unit `lun` at the end of this
 * stick's queue; -1 when the queue is full. */
static int queue_put(struct msc_device *m, struct block_request *r, int flush, int lun)
{
    int at;

    if (m->queue_count >= MSC_QUEUE) {
        return -1;
    }
    at = (m->queue_head + m->queue_count) % MSC_QUEUE;
    m->queue[at] = r;
    m->queue_flush[at] = flush;
    m->queue_lun[at] = lun;
    m->queue_count++;
    return 0;
}

/** Take the next request off the queue, or nothing; `m->lun` becomes its
 * unit. */
static struct block_request *queue_take(struct msc_device *m, int *flush)
{
    struct block_request *r;

    if (m->queue_count == 0) {
        return 0;
    }
    r = m->queue[m->queue_head];
    *flush = m->queue_flush[m->queue_head];
    m->lun = m->queue_lun[m->queue_head];
    m->queue_head = (m->queue_head + 1) % MSC_QUEUE;
    m->queue_count--;
    return r;
}

/** Complete every waiting request with `status`, as a stick that has gone or
 * been refused leaves them. */
static void queue_drain(struct msc_device *m, int status)
{
    int flush;
    struct block_request *r;

    while ((r = queue_take(m, &flush)) != 0) {
        block_request_complete(r, r->generation, status);
    }
}

/**
 * Hand request `r`, a flush or not, to the stick behind `device`, from any
 * processor: it goes into the stick's intake under `msc_lock`, and the USB
 * thread is woken, whose next pass admits it (`msc_admit`) and serves the
 * stick, as Linux's `queuecommand` only wakes the control thread that runs the
 * transport (drivers/usb/storage/scsiglue.c:388-391).
 *
 * The block layer has already put the write's bytes in the request's own
 * page and will take a read's out of it, so this only has to move them. A
 * request that arrives while the stick is busy waits its turn; one for a
 * stick that has gone is refused, because the alternative is a process
 * asleep on a device that will never answer: at once when the stick is seen
 * gone here, read without the stick's lock as Linux's `queuecommand` reads
 * its disconnect flag (scsiglue.c:372-377), and by the admission otherwise.
 * A write to a write-protected
 * unit fails with -EROFS, and a request past the unit's end, or one the full
 * intake has no room for, with -EIO; a unit's protection and size are fixed
 * once it is published.
 */
static int msc_take(block_device_t *device, struct block_request *r, int flush)
{
    struct msc_lun *u = (struct msc_lun *)device->drvdata;
    struct msc_device *m = u ? u->owner : 0;
    uint32_t flags;
    int rc = 0;

    if (m == 0 || !m->used || !served_or_away(m) || !u->present || u->lost) {
        return -EIO;
    }
    if (!flush && r->write && u->write_protect) {
        return -EROFS;
    }
    if (!flush && r->lba + r->count > u->blocks) {
        return -EIO;
    }
    flags = spin_lock_irqsave(&msc_lock);
    if (m->intake_count >= MSC_QUEUE) {
        rc = -EIO;
    } else {
        int at = (m->intake_head + m->intake_count) % MSC_QUEUE;

        m->intake[at] = r;
        m->intake_flush[at] = flush;
        m->intake_lun[at] = u->index;
        m->intake_count++;
    }
    spin_unlock_irqrestore(&msc_lock, flags);
    if (rc == 0) {
        usb_kick();
    }
    return rc;
}

/** The device's `submit`: hand `r` to the stick (`msc_take`). */
static int msc_block_submit(block_device_t *device, struct block_request *request)
{
    return msc_take(device, request, 0);
}

/**
 * The device's `flush`: hand the stick a request to put what it has in its
 * own cache on the medium (`msc_take`).
 *
 * A stick with nothing to flush answers `ILLEGAL REQUEST`, which is a stick
 * with no cache and not a failure; anything else is one, which the caller's
 * sync returns and an unmount logs.
 */
static int msc_block_flush(block_device_t *device, struct block_request *request)
{
    return msc_take(device, request, 1);
}

/** Fill in the block device that unit `lun` is published to the block layer
 * as. */
static void publish(struct msc_device *m, int lun)
{
    struct msc_lun *u = &m->luns[lun];

    u->block.sector_size = u->block_size;
    u->block.sector_count = u->blocks;
    /* A disk whose medium stays in it may be a hard disk in a case. A stick has
     * no head to move, and a long window of its slow bytes would hold up the
     * programs started from it. Linux asks neither and takes both for disks
     * that turn (sd_read_block_characteristics, drivers/scsi/sd.c). */
    u->block.flags =
        BLOCK_FRAMES | (u->write_protect ? BLOCK_READ_ONLY : 0u) | (u->fixed ? BLOCK_ROTATES : 0u);
    u->block.deadline_ticks = 0;            /* the default, past this driver's own limits */
    u->block.sender = m;                    /* its units share one queue */
    u->block.max_sectors = MSC_REQ_SECTORS; /* a 512 KiB request as one command */
    u->block.read = 0;
    u->block.write = 0;
    u->block.submit = msc_block_submit;
    u->block.flush = msc_block_flush;
    u->block.backing = 0;
    u->block.drvdata = u;
}

block_device_t *msc_lun_device(int index, int lun)
{
    uint32_t flags;
    int there;

    if (index < 0 || index >= MSC_MAX_DEVICES || lun < 0 || lun >= MSC_MAX_LUNS) {
        return 0;
    }
    flags = spin_lock_irqsave(&msc_lock);
    there = sticks[index].used && sticks[index].luns[lun].present;
    spin_unlock_irqrestore(&msc_lock, flags);
    return there ? &sticks[index].luns[lun].block : 0;
}

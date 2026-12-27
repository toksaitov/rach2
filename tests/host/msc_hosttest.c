/*
 * msc_hosttest.c: the mass-storage class driver against a model of a stick.
 *
 * `msc.c` is included rather than linked, so that the model can reach the
 * driver's own static state between rows and put it back.
 *
 * host-deps: tests/host/compat/spinlock_host.c
 *
 * A flash drive is the one device in this kernel that can be taken out of the
 * machine in the middle of a transfer, and the states that follow from that
 * cannot be produced on demand anywhere else: a drive that fails `TEST UNIT
 * READY` a dozen times, one that stalls `Get Max LUN`, one that hides its
 * flash behind a CD-ROM, one that reports the wrong tag in its status
 * wrapper, and one that is pulled between the command and its answer. So the
 * driver is compiled natively and given a model of a Bulk-Only device
 * through the two calls it reaches the controller by.
 *
 * The model is a SCSI target with a medium and a set of knobs, one per case
 * the driver must answer. It completes each transfer as the driver submits
 * it, and `pump` below hands the completion back the way the USB core's pump
 * does, so the model sees the stages in the order the driver puts them.
 */

extern int printf(const char *fmt, ...);

#include "../../rach2/sys/usb/msc.h"
#include "../../rach2/sys/usb/core.h"

#include "../../rach2/sys/block/block.h"
#include "../../rach2/sys/usb/hcd.h"

/* ---- the functions outside msc.c that it calls ---- */

/* Messages that a record waits for its slot to be given back. */
static int waits_logged;

/** Return 1 when `text` contains `words`. */
static int has_words(const char *text, const char *words)
{
    int i, j;

    for (i = 0; text[i] != 0; i++) {
        for (j = 0; words[j] != 0 && text[i + j] == words[j]; j++) {
        }
        if (words[j] == 0) {
            return 1;
        }
    }
    return 0;
}

/** Count the messages that a record waits for its slot. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    if (has_words(format, "waits for its slot")) {
        waits_logged++;
    }
}

#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/lib/kstring.h"

/** Fill `length` bytes at `dst` with `value`, as the kernel's `k_memset`. */
void *k_memset(void *dst, int value, size_t length)
{
    unsigned char *p = (unsigned char *)dst;
    size_t i;

    for (i = 0; i < length; i++) {
        p[i] = (unsigned char)value;
    }
    return dst;
}

/* ---- the model ---- */

#define MEDIUM_SECTORS 2048u
#define SECTOR         512u

/* A sense that a command is to meet: its response code, its key, and its
 * additional code with the qualifier. */
struct met {
    int code, key, asc, ascq;
};

/* What the model answers, one knob per case a row needs. */
static struct {
    int attached; /* the device is on the bus */
    int max_lun;  /* what Get Max LUN answers */
    /* Get Max LUN is stalled. */
    int stall_max_lun;
    int lun_type[4];           /* the SCSI device type of each logical unit */
    int fixed;                 /* no unit's medium can be taken out */
    const char *lun_serial[4]; /* each unit's serial page, NULL for the default */
    int no_serial_page;        /* INQUIRY of page 0x80 fails */
    int lun_ready_after[4];    /* how many TEST UNIT READY it fails first */
    int lun_no_medium[4];      /* its sense says the medium is absent */
    /* TEST UNIT READY commands seen, per unit. */
    int tests_seen[4];
    uint32_t last_block; /* what READ CAPACITY reports */
    /* The block size READ CAPACITY reports, and whether MODE SENSE reports
     * write protection. */
    uint32_t block_size;
    int write_protect;
    int sync_illegal;   /* SYNCHRONIZE CACHE answers ILLEGAL REQUEST */
    int sync_fails;     /* and this one fails outright */
    int sync_meets;     /* the next one meets the sense of an earlier command */
    int syncs;          /* SYNCHRONIZE CACHE commands carried out */
    int fail_next_data; /* the next data stage fails with a check condition */
    int stall_stage;    /* which stage stalls: 1 wrapper, 2 data, 3 status */
    int stall_times;    /* how many times it does */
    int bad_signature;  /* the next status wrapper has the wrong signature */
    int answers_lost;   /* and so have those of so many reads, writes and flushes */
    /* The next status wrapper has the wrong tag. */
    int bad_tag;
    int bad_status; /* a status byte outside 0 to 2 */
    /* The next status is 2, a phase error; the next status wrapper is 9 bytes
     * where 13 were asked for. */
    int phase_error;
    int short_status;
    int residue_over;   /* a residue larger than the transfer */
    int residue;        /* a residue this many bytes on the next command */
    int vanish_at;      /* the stage at which the device stops answering */
    int back_at_reset;  /* until its class reset */
    int sense_lost;     /* the wrapper after the next sense has the wrong signature */
    int sense_unsent;   /* the next REQUEST SENSE cannot be handed over */
    int data_unsent;    /* nor the next data stage */
    int reset_unsent;   /* nor a class reset */
    int no_memory;      /* so many data stages find no memory for their pages */
    int sense_refused;  /* the next REQUEST SENSE fails */
    int miscounts;      /* the residue of a command that moved every byte */
    int miscounts_from; /* and only from this command of the SCSI set on: 0 for
                         * each, 0x28 for a stick that counts INQUIRY and READ
                         * CAPACITY rightly */
    int sense_key;      /* what the next REQUEST SENSE answers with, or 0 */
    int sense_asc;      /* and its additional sense code */
    int sense_short;    /* how many of the 18 bytes it leaves out */
    int sense_padded;   /* it sends zeros for them, which the wrapper takes off */
    int sense_length;   /* the length in its byte 7, or 0; with one it sends all 18
                         * bytes, whatever the wrapper takes off */
    int sense_claimed;  /* the wrapper after a sense takes nothing off */
    int sense_deferred; /* the sense is about an earlier command */
    /* The senses that the next commands to read, write, flush, start, ask for
     * the unit's modes or ask whether it is ready meet, one each, and how many
     * there are and have been met. `met_always` has every command meet the
     * first. */
    struct met meets[8];
    int meet, met, met_always;
    int meeting;    /* the command in flight met one */
    int stopped;    /* the unit does nothing before START STOP UNIT */
    int starts;     /* START STOP UNIT commands carried out */
    int sent;       /* commands to read, write or flush seen */
    int mode_fails; /* MODE SENSE is refused */
    int modes;      /* and how often it was asked */
    /* A command after one whose sense nobody asked for meets that sense. */
    int strict, owed;
    int failed;          /* a command failed and its sense is owed */
    int senses;          /* REQUEST SENSE commands seen */
    uint32_t last_tag;   /* the tag of the last wrapper taken */
    int resets;          /* class resets seen */
    int reset_never;     /* the class reset is never answered */
    int reset_stalls;    /* the class reset is stalled */
    int dev_clears;      /* CLEAR_FEATURE(ENDPOINT_HALT) requests seen */
    int devclear_stalls; /* and they are stalled */
    /* The halts the core cleared on each endpoint, and the endpoints cleared,
     * in order, the first 8 of `clears`. */
    int cleared_in, cleared_out;
    int clear_order[8];
    int clears;
    int capacity_lun; /* the unit whose capacity was asked for */
    /* Once the stick has been reset, the medium is another one from the next
     * command `swap_at`, less 1, on, of `swap_blocks` sectors if that is not 0.
     * The command meets the sense `swap_key` and `swap_asc`, if it has a key;
     * and whether that has happened. */
    int swap_at, swap_key, swap_asc, swapped;
    uint32_t swap_blocks;
    unsigned char medium[MEDIUM_SECTORS * SECTOR];
} dev;

/* Whether a completion is owed to the driver, and the completion. */
static struct {
    int pending;
    struct usb_completion completion;
} wire;

/* The command the model is part way through: the fields of the command
 * block wrapper it read, the bytes its data stage left unmoved, and whether
 * the data stage is done. */
static struct {
    int have_cbw;
    uint32_t tag;
    uint32_t length;
    int data_in;
    int lun;
    unsigned char cdb[16];
    int status; /* what its status wrapper will say */
    uint32_t residue;
    int data_done;
} cmd;

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/** Read a little-endian 32-bit value, as the Bulk-Only wrappers have. */
static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** Write a little-endian 32-bit value. */
static void wr32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/** Read a big-endian 32-bit value, as SCSI command blocks have. */
static uint32_t rd32_be(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/** Write a big-endian 32-bit value. */
static void wr32_be(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

/* The endpoint DCIs this model answers on, as the core gives them: the
 * control endpoint is 1, and the bulk pair is 3 and 4. */
#define EP_CONTROL 1
#define EP_IN      3
#define EP_OUT     4

/* The controller driver's transfer records, as the stick driver asks about
 * them: a transfer is in flight from its submission until the wire answers it
 * whole, a stop retires every transfer of the endpoint, and a Disable Slot
 * retires them all. A record retired and not held by the driver is free. A
 * transfer or a completed request whose buffer an unretired record still
 * names counts in `pages_reused`. */
static struct {
    uint32_t gen;
    int endpoint;
    int used;
    int retired;
    int held;
    const unsigned char *buffer;
} tds[8];
/* The quiesces asked for, and their endpoints in order, the first 8. */
static int quiesces;
static int quiesce_order[8];
static int quiesce_answer = 1; /* what usb_core_endpoint_quiesce answers once it is asked */
static int quiesce_answer_for[8] = {1, 1, 1, 1, 1, 1, 1, 1}; /* per endpoint, 2 = the general one */
static int clear_answer = 1;                                 /* what usb_core_clear_halt answers */
static int keep_data_td;         /* the data stage is answered but its record stays in flight */
static int csw_residue_zero;     /* the next status wrapper claims no residue whatever moved */
static int pages_reused;         /* a buffer completed or submitted again with a record in flight */
static int completions_at_reset; /* how many requests had completed when the class reset went out */

/* The order of what the driver asked of the core and the wire, as codes:
 * ORDER_QUIESCE plus the endpoint, ORDER_CLEAR plus the endpoint, the class
 * reset, and a command wrapper; `orders` counts past the 32 recorded. */
#define ORDER_QUIESCE  10
#define ORDER_RESET    20
#define ORDER_CLEAR    30
#define ORDER_WRAPPER  40
#define ORDER_DEVCLEAR 50 /* the device's CLEAR_FEATURE(ENDPOINT_HALT), plus the endpoint */
static int order[32];
static int orders;

/** Record `code` as the next thing the driver asked for. */
static void order_note(int code)
{
    if (orders < 32) {
        order[orders] = code;
    }
    orders++;
}

/** Return 1 when the order recorded is exactly the `n` codes of `want`. */
static int order_is(const int *want, int n)
{
    int i;

    if (orders != n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (order[i] != want[i]) {
            return 0;
        }
    }
    return 1;
}

/** Return 1 when a record not yet retired names `buffer`. */
static int td_names(const unsigned char *buffer)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (tds[i].used && !tds[i].retired && tds[i].buffer == buffer) {
            return 1;
        }
    }
    return 0;
}

/** Take a free record for a transfer on `endpoint`; a retired record the
 * driver still holds stays the driver's until it releases it. */
static void td_track(int endpoint, uint32_t gen, const unsigned char *buffer)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (!tds[i].used || (tds[i].retired && !tds[i].held)) {
            tds[i].used = 1;
            tds[i].gen = gen;
            tds[i].endpoint = endpoint;
            tds[i].retired = 0;
            tds[i].held = 0;
            tds[i].buffer = buffer;
            return;
        }
    }
}
/** Retire every record, as a Disable Slot does. */
static void td_retire_all(void)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (tds[i].used) {
            tds[i].retired = 1;
        }
    }
}
/** Retire the record of the transfer numbered `gen`. */
static void td_retire_gen(uint32_t gen)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (tds[i].used && tds[i].gen == gen) {
            tds[i].retired = 1;
        }
    }
}
/** Retire every record on `endpoint`, as a stop and a dequeue do. */
static void td_retire_endpoint(int endpoint)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (tds[i].used && tds[i].endpoint == endpoint) {
            tds[i].retired = 1;
        }
    }
}
/** Return 1 when a record the driver holds is not yet retired. */
static int td_in_flight(void)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (tds[i].used && !tds[i].retired && tds[i].held) {
            return 1;
        }
    }
    return 0;
}
/** Mark the record of transfer `generation` held, or return -1 for none. */
int xhci_td_hold(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    int i;

    (void)hc;
    (void)device;
    for (i = 0; i < 8; i++) {
        if (tds[i].used && tds[i].gen == generation) {
            tds[i].held = 1;
            return 0;
        }
    }
    return -1;
}
/** Return whether the record of transfer `generation` is retired, or -1. */
int xhci_td_retired(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    int i;

    (void)hc;
    (void)device;
    for (i = 0; i < 8; i++) {
        if (tds[i].used && tds[i].gen == generation) {
            return tds[i].retired;
        }
    }
    return -1;
}
/** Release the driver's hold on a record, which frees it once retired. */
void xhci_td_release(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    int i;

    (void)hc;
    (void)device;
    for (i = 0; i < 8; i++) {
        if (tds[i].used && tds[i].gen == generation) {
            tds[i].held = 0;
            if (tds[i].retired) {
                tds[i].used = 0;
            }
        }
    }
}
/**
 * Record a quiesce of `endpoint` and answer it from `quiesce_answer_for`, or
 * from `quiesce_answer` where that holds 2. An answer of 1, done, retires
 * the endpoint's records.
 */
int usb_core_endpoint_quiesce(struct xhci_ctrl *hc, int device, int endpoint)
{
    int answer =
        quiesce_answer_for[endpoint & 7] == 2 ? quiesce_answer : quiesce_answer_for[endpoint & 7];

    (void)hc;
    (void)device;
    if (quiesces < 8) {
        quiesce_order[quiesces] = endpoint;
    }
    quiesces++;
    order_note(ORDER_QUIESCE + endpoint);
    if (answer == 1) {
        td_retire_endpoint(endpoint);
    }
    return answer;
}

static int stage_of_last;    /* the stage of the transfer being answered */
static int slot_of_last = 1; /* and the slot it was handed over for */

/* The block layer's side, recorded rather than driven: the completions, and
 * the status and request of the last. */
static struct {
    int completions;
    int last_status;
    struct block_request *last;
} block;

/**
 * Owe the driver the answer to the transfer it submitted. A transfer that
 * answered whole or short is retired by its event, unless `keep_data_td`
 * keeps a data stage's record; a stalled or failed one is the controller's
 * until its endpoint is reset and moved on, which `usb_core_clear_halt` does.
 */
static void answer(int endpoint, int status, uint32_t length, uint32_t residual,
                   uint32_t generation)
{
    wire.pending = 1;
    wire.completion.device = slot_of_last;
    wire.completion.endpoint = endpoint;
    wire.completion.status = status;
    wire.completion.length = length;
    wire.completion.residual = residual;
    wire.completion.generation = generation;
    if ((status == USB_XFER_OK || status == USB_XFER_SHORT) &&
        !(keep_data_td && endpoint != EP_CONTROL && stage_of_last == 2)) {
        td_retire_gen(generation);
    }
}

/** Return the stage a transfer on `endpoint` is: 0 control, 1 the command
 * wrapper, 2 data, 3 the status wrapper. */
static int stage_of(int endpoint, const struct usb_transfer *t)
{
    if (endpoint == EP_CONTROL) {
        return 0;
    }
    if (endpoint == EP_OUT && t->length == 31u) {
        return 1;
    }
    if (endpoint == EP_IN && t->length == 13u) {
        return 3;
    }
    return 2;
}

/* READ(10) counts that disagree with the transfer's length, which on a stick
 * would end with a residue. */
static int command_mismatches;

/** Write the sense that the last command met into `buffer`, in the format its
 * response code names, and go on to the next. */
static void sense_met(unsigned char *buffer)
{
    const struct met *m = &dev.meets[dev.met];

    buffer[0] = (unsigned char)m->code;
    if (m->code >= 0x72) {
        buffer[1] = (unsigned char)m->key;
        buffer[2] = (unsigned char)m->asc;
        buffer[3] = (unsigned char)m->ascq;
    } else {
        buffer[2] = (unsigned char)m->key;
        buffer[12] = (unsigned char)m->asc;
        buffer[13] = (unsigned char)m->ascq;
    }
    dev.meeting = 0;
    if (!dev.met_always) {
        dev.met++;
    }
}

/** Write into `buffer` the sense of the last command by how it failed: nothing
 * when no failure is `owed` a sense. */
static void sense_of_failure(unsigned char *buffer, int owed)
{
    if (dev.sync_illegal && dev.failed) {
        buffer[2] = 0x05; /* illegal request: no cache to synchronize */
        buffer[12] = 0x20;
    } else if (dev.failed) {
        buffer[2] = 0x03; /* medium error */
        buffer[12] = 0x11;
    } else if (owed) {
        buffer[2] = 0x02;
        buffer[12] = 0x04; /* not ready, becoming ready */
    }
}

/** Answer the data stage of the command in flight with `length` bytes into
 * `buffer`, as a SCSI target would. */
static void scsi_data_in(unsigned char *buffer, uint32_t length)
{
    int owed = dev.owed;
    uint32_t i;

    for (i = 0; i < length; i++) {
        buffer[i] = 0;
    }
    switch (cmd.cdb[0]) {
    case 0x12:                /* INQUIRY */
        if (cmd.cdb[1] & 1) { /* the unit serial page, 0x80 */
            const char *serial = dev.lun_serial[cmd.lun] ? dev.lun_serial[cmd.lun] : "MODEL01";
            uint32_t n = 0;

            while (serial[n]) {
                n++;
            }
            buffer[1] = 0x80;
            buffer[3] = (unsigned char)n;
            for (i = 0; i < n && 4 + i < length; i++) {
                buffer[4 + i] = (unsigned char)serial[i];
            }
            return;
        }
        buffer[0] = (unsigned char)dev.lun_type[cmd.lun];
        buffer[1] = dev.fixed ? 0 : 0x80;
        buffer[4] = 31;
        return;
    case 0x03: /* REQUEST SENSE */
        dev.senses++;
        dev.owed = 0;
        buffer[0] = dev.sense_deferred ? 0x71 : 0x70;
        if (dev.meeting) {
            sense_met(buffer);
        } else if (dev.stopped) {
            buffer[2] = 0x02;
            buffer[12] = 0x04; /* not ready, initializing command required */
            buffer[13] = 0x02;
        } else if (dev.lun_no_medium[cmd.lun]) {
            buffer[2] = 0x02;  /* not ready */
            buffer[12] = 0x3A; /* medium not present */
        } else if (dev.sense_key != 0) {
            buffer[2] = (unsigned char)dev.sense_key;
            buffer[12] = (unsigned char)dev.sense_asc;
        } else {
            sense_of_failure(buffer, owed);
        }
        for (i = length - cmd.residue; dev.sense_padded && i < length; i++) {
            buffer[i] = 0;
        }
        if (dev.sense_length != 0) {
            buffer[7] = (unsigned char)dev.sense_length;
        }
        csw_residue_zero |= dev.sense_claimed;
        dev.failed = 0;
        return;
    case 0x25:                      /* READ CAPACITY */
        dev.capacity_lun = cmd.lun; /* which unit the driver settled on */
        wr32_be(&buffer[0], dev.last_block);
        wr32_be(&buffer[4], dev.block_size);
        return;
    case 0x1A: /* MODE SENSE(6) */
        buffer[0] = 3;
        buffer[2] = (unsigned char)(dev.write_protect ? 0x80 : 0x00);
        return;
    case 0x28: { /* READ(10) */
        uint32_t lba = rd32_be(&cmd.cdb[2]);
        uint32_t n = length / SECTOR;

        if ((((uint32_t)cmd.cdb[7] << 8) | cmd.cdb[8]) != n) {
            command_mismatches++;
        }

        for (i = 0; i < n && lba + i < MEDIUM_SECTORS; i++) {
            unsigned int b;

            for (b = 0; b < SECTOR; b++) {
                buffer[i * SECTOR + b] = dev.medium[(lba + i) * SECTOR + b];
            }
        }
        return;
    }
    default:
        return;
    }
}

/** Take the data stage of the command in flight, `length` bytes, from
 * `buffer`: a WRITE(10) is written to the medium, unless its status will be a
 * failure. */
static void scsi_data_out(const unsigned char *buffer, uint32_t length)
{
    if (cmd.cdb[0] == 0x2A && dev.fail_next_data == 0 && dev.met >= dev.meet &&
        !dev.stopped) { /* WRITE(10) */
        uint32_t lba = rd32_be(&cmd.cdb[2]);
        uint32_t n = length / SECTOR;
        uint32_t i;

        for (i = 0; i < n && lba + i < MEDIUM_SECTORS; i++) {
            unsigned int b;

            for (b = 0; b < SECTOR; b++) {
                dev.medium[(lba + i) * SECTOR + b] = buffer[i * SECTOR + b];
            }
        }
    }
}

/** How many of the `length` bytes of the command in flight its data stage
 * moves, the rest being its residue: all but a residue set for one command, and
 * of REQUEST SENSE all but what the drive leaves out, unless it pads that or
 * counts it wrongly. */
static uint32_t data_moves(uint32_t length)
{
    uint32_t left = (uint32_t)dev.residue;

    if (left == 0 && cmd.cdb[0] == 0x03) {
        left = (uint32_t)dev.sense_short;
    }
    dev.residue = 0;
    if (left != 0) {
        cmd.residue = left;
    }
    if (cmd.cdb[0] == 0x03 && (dev.sense_padded || dev.sense_length != 0)) {
        left = 0;
    }
    return length > left ? length - left : 0;
}

/** Whether the command in flight fails for what the unit has to say, or, on a
 * strict one, for a sense that nobody asked for. */
static int command_meets(void)
{
    switch (cmd.cdb[0]) {
    case 0x28:
    case 0x2A:
    case 0x35:
        dev.sent++;
        break;
    case 0x00: /* TEST UNIT READY */
    case 0x1B: /* START STOP UNIT */
        break;
    case 0x1A: /* MODE SENSE(6) */
        dev.modes++;
        break;
    case 0x25: /* READ CAPACITY */
        if (!dev.swapped) {
            return 0;
        }
        break;
    default:
        return 0;
    }
    if (dev.strict && dev.owed) {
        return 1;
    }
    dev.meeting = dev.met < dev.meet;
    return dev.meeting || (dev.stopped && cmd.cdb[0] != 0x1B);
}

/** Return the status of the command in flight, which met nothing: 0 for
 * success, 1 for a failed command. */
static int scsi_carried_out(void)
{
    switch (cmd.cdb[0]) {
    case 0x1B: /* START STOP UNIT */
        dev.starts++;
        dev.stopped = 0;
        return 0;
    case 0x1A: /* MODE SENSE(6) */
        if (dev.mode_fails) {
            dev.sense_key = 0x05; /* illegal request */
            return 1;
        }
        return 0;
    case 0x03: /* REQUEST SENSE */
        if (dev.sense_refused) {
            dev.sense_refused = 0;
            return 1;
        }
        return 0;
    case 0x12: /* INQUIRY, whose serial page a stick may not have */
        if ((cmd.cdb[1] & 1) && dev.no_serial_page) {
            dev.sense_key = 0x05; /* illegal request */
            return 1;
        }
        return 0;
    case 0x00: /* TEST UNIT READY */
        dev.tests_seen[cmd.lun]++;
        if (dev.lun_no_medium[cmd.lun]) {
            return 1;
        }
        return dev.tests_seen[cmd.lun] > dev.lun_ready_after[cmd.lun] ? 0 : 1;
    case 0x35: /* SYNCHRONIZE CACHE */
        if (dev.sync_illegal || dev.sync_fails || dev.sync_meets) {
            dev.sync_meets = 0;
            dev.failed = 1;
            return 1;
        }
        dev.syncs++;
        return 0;
    case 0x28:
    case 0x2A:
        if (dev.fail_next_data > 0) {
            dev.fail_next_data--;
            dev.failed = 1;
            return 1;
        }
        return 0;
    default:
        return 0;
    }
}

/** Return the status the wrapper of the command in flight will give: 0 for
 * success, 1 for a failed command, whose sense is then owed. */
static int scsi_status(void)
{
    int status = command_meets() || scsi_carried_out();

    if (status != 0) {
        dev.owed = 1;
    }
    return status;
}

/* The one controller. The model stands for the driver, so its record is a
 * token that is never dereferenced. */
static struct xhci_ctrl *the_ctrl = (struct xhci_ctrl *)1;

/** Return 1: there is one controller. */
int xhci_controllers(void)
{
    return 1;
}

/** Return the one controller for `n` 0, else 0. */
struct xhci_ctrl *xhci_controller(int n)
{
    return n == 0 ? the_ctrl : 0;
}

/** Return 0 for the one controller, else -1. */
int xhci_number(const struct xhci_ctrl *hc)
{
    return hc == the_ctrl ? 0 : -1;
}

static uint32_t largest_length; /* the longest transfer submitted */

/* How often the driver has woken the USB thread. */
static int kicks;

/** Count the wake; the rows make the thread's passes (`pump`). */
void usb_kick(void)
{
    kicks++;
}

/** Take the class reset that `transfer` asks for, and answer it. */
static void class_reset(const struct usb_transfer *transfer)
{
    dev.resets++;
    order_note(ORDER_RESET);
    completions_at_reset = block.completions;
    if (dev.reset_never) {
        return; /* submitted, and nothing ever answers it */
    }
    if (dev.back_at_reset) {
        dev.vanish_at = 0;
    }
    answer(EP_CONTROL, dev.reset_stalls ? USB_XFER_STALLED : USB_XFER_OK, 0, 0,
           transfer->generation);
}

/** Return the residue of the command in flight: what its data stage left, or,
 * of one that left nothing, what a stick that counts wrongly gives. */
static uint32_t wrapper_residue(void)
{
    uint32_t wrong = (uint32_t)dev.miscounts;

    if (dev.residue_over) {
        return cmd.length + 512u;
    }
    if (csw_residue_zero) {
        return 0;
    }
    if (cmd.residue != 0 || !cmd.data_done || cmd.cdb[0] < dev.miscounts_from) {
        return cmd.residue;
    }
    return wrong;
}

/** Return the signature of the next status wrapper, a wrong one once for
 * `bad_signature`, once after a sense for `sense_lost`, and `answers_lost`
 * times after a read, a write or a flush. */
static uint32_t wrapper_signature(void)
{
    int bad = dev.bad_signature;

    dev.bad_signature = 0;
    if (dev.sense_lost && cmd.cdb[0] == 0x03) {
        dev.sense_lost = 0;
        bad = 1;
    }
    if (dev.answers_lost > 0 && (cmd.cdb[0] == 0x28 || cmd.cdb[0] == 0x2A || cmd.cdb[0] == 0x35)) {
        dev.answers_lost--;
        bad = 1;
    }
    return bad ? 0x55534253u : 0x53425355u;
}

static void meet(int code, int key, int asc, int ascq);

/** Put another medium, of 0xEE throughout, in the unit. */
static void other_medium(void)
{
    unsigned i;

    dev.swapped = 1;
    for (i = 0; i < sizeof(dev.medium); i++) {
        dev.medium[i] = 0xEE;
    }
}

/** Put another medium in the unit when the command in
 * flight is the one that `swap_at` waits for. */
static void swap_medium(void)
{
    if (dev.swap_at == 0 || dev.resets == 0 || cmd.cdb[0] != dev.swap_at - 1) {
        return;
    }
    dev.swap_at = 0;
    other_medium();
    if (dev.swap_blocks != 0) {
        dev.last_block = dev.swap_blocks - 1;
    }
    if (dev.swap_key != 0) {
        meet(0x70, dev.swap_key, dev.swap_asc, 0);
    }
}

/** What handing over a transfer of `stage`, whose wrapper, if it is one, is
 * `wrapper`, comes to by the knobs that refuse one: 0, -1 or -ENOMEM. */
static int transfer_refused(int stage, const unsigned char *setup, const unsigned char *wrapper)
{
    if (stage == 1 && dev.sense_unsent && wrapper[15] == 0x03) {
        dev.sense_unsent = 0;
        return -1;
    }
    if (stage == 2 && dev.data_unsent) {
        dev.data_unsent = 0;
        return -1;
    }
    if (stage == 2 && dev.no_memory > 0) {
        dev.no_memory--;
        return -ENOMEM;
    }
    return stage == 0 && dev.reset_unsent && setup != 0 && setup[1] == 0xFF ? -1 : 0;
}

/**
 * Take a transfer and answer it as the stick would, through the knobs of
 * `dev`; return -1 when the stick is not attached. A stick pulled at the
 * transfer's stage leaves it unanswered, which the driver's deadline is
 * for. The control endpoint answers Get Max LUN, the class reset and
 * CLEAR_FEATURE(ENDPOINT_HALT); the bulk pair carries the wrappers and the
 * data stage.
 */
int xhci_submit(struct xhci_ctrl *hc, int device, int endpoint, const struct usb_transfer *transfer)
{
    int stage = stage_of(endpoint, transfer);
    int refused = transfer_refused(stage, transfer->setup, transfer->buffer);

    slot_of_last = device;
    if (!dev.attached) {
        return -1;
    }
    if (refused != 0) {
        return refused;
    }
    if (td_names(transfer->buffer)) {
        pages_reused++;
    }
    if (transfer->length > largest_length) {
        largest_length = transfer->length;
    }
    td_track(endpoint, transfer->generation, transfer->buffer);
    stage_of_last = stage;
    if (stage == 1) {
        order_note(ORDER_WRAPPER);
    }
    if (dev.vanish_at != 0 && dev.vanish_at == stage) {
        return 0;
    }
    if (dev.stall_times > 0 && dev.stall_stage == stage) {
        dev.stall_times--;
        answer(endpoint, USB_XFER_STALLED, transfer->length, transfer->length,
               transfer->generation);
        return 0;
    }

    if (endpoint == EP_CONTROL) {
        const unsigned char *setup = transfer->setup;

        if (setup != 0 && setup[1] == 0xFE) { /* Get Max LUN */
            if (dev.stall_max_lun) {
                answer(endpoint, USB_XFER_STALLED, transfer->length, transfer->length,
                       transfer->generation);
                return 0;
            }
            transfer->buffer[0] = (unsigned char)dev.max_lun;
            answer(endpoint, USB_XFER_OK, transfer->length, 0, transfer->generation);
            return 0;
        }
        if (setup != 0 && setup[1] == 0xFF) { /* the class reset */
            class_reset(transfer);
            return 0;
        }
        if (setup != 0 && setup[0] == 0x02 && setup[1] == 1) { /* CLEAR_FEATURE on an endpoint */
            int dci = (setup[4] & 0x0F) * 2 + ((setup[4] & 0x80) ? 1 : 0);

            dev.dev_clears++;
            order_note(ORDER_DEVCLEAR + dci);
            answer(endpoint, dev.devclear_stalls ? USB_XFER_STALLED : USB_XFER_OK, 0, 0,
                   transfer->generation);
            return 0;
        }
        answer(endpoint, USB_XFER_OK, transfer->length, 0, transfer->generation);
        return 0;
    }

    if (stage == 1) { /* the command block wrapper */
        const unsigned char *w = transfer->buffer;
        int i;

        if (rd32(&w[0]) != 0x43425355u) {
            answer(endpoint, USB_XFER_FAILED, transfer->length, 0, transfer->generation);
            return 0;
        }
        cmd.have_cbw = 1;
        cmd.tag = rd32(&w[4]);
        dev.last_tag = cmd.tag;
        cmd.length = rd32(&w[8]);
        cmd.data_in = (w[12] & 0x80) != 0;
        cmd.lun = w[13];
        for (i = 0; i < 16; i++) {
            cmd.cdb[i] = w[15 + i];
        }
        cmd.residue = 0;
        cmd.data_done = 0;
        swap_medium();
        answer(endpoint, USB_XFER_OK, transfer->length, 0, transfer->generation);
        return 0;
    }

    if (stage == 2) { /* the data stage */
        uint32_t moved = data_moves(transfer->length);

        if (cmd.data_in) {
            scsi_data_in(transfer->buffer, moved);
        } else {
            scsi_data_out(transfer->buffer, moved);
        }
        cmd.data_done = 1;
        answer(endpoint, moved == transfer->length ? USB_XFER_OK : USB_XFER_SHORT, transfer->length,
               transfer->length - moved, transfer->generation);
        return 0;
    }

    /* the status wrapper */
    {
        unsigned char *w = transfer->buffer;
        int status = scsi_status();

        wr32(&w[0], wrapper_signature());
        wr32(&w[4], dev.bad_tag ? cmd.tag + 1u : cmd.tag);
        wr32(&w[8], wrapper_residue());
        csw_residue_zero = 0;
        w[12] = (unsigned char)(dev.bad_status ? 9 : (dev.phase_error ? 2 : status));
        dev.bad_tag = 0;
        dev.bad_status = 0;
        dev.phase_error = 0;
        dev.residue_over = 0;
        answer(endpoint, USB_XFER_OK, 13u, dev.short_status ? 4u : 0u, transfer->generation);
        dev.short_status = 0;
        return 0;
    }
}

static const uintptr_t *frames_given; /* the list the last transfer into frames had */
static int frames_transfers;          /* and how many there were */

/** Take a transfer into the page frames `frames`, which here are the addresses
 * of pages: the stick answers into a buffer, whose bytes then go to each page
 * in turn, as the controller's do. */
int xhci_submit_frames(struct xhci_ctrl *hc, int device, int endpoint,
                       const struct usb_transfer *transfer, const uintptr_t *frames)
{
    static unsigned char bytes[16 * SECTOR];
    struct usb_transfer into = *transfer;
    uint32_t i;
    int rc;

    if (transfer->buffer != 0 || transfer->length > sizeof(bytes) ||
        transfer->direction != USB_DIR_IN) {
        return -1;
    }
    frames_given = frames;
    frames_transfers++;
    into.buffer = bytes;
    rc = xhci_submit(hc, device, endpoint, &into);
    for (i = 0; rc == 0 && cmd.data_done && i < transfer->length; i++) {
        ((unsigned char *)frames[i / 4096u])[i % 4096u] = bytes[i];
    }
    return rc;
}

static int drops; /* devices handed back to the core */

/* What comes up at the port of a stick that was handed back. */
#define PORT_SAME    0 /* the same stick */
#define PORT_ANOTHER 1 /* one that says it is another, with another medium */
#define PORT_EMPTY   2 /* none */

/* The core's side of a port reset, for the rows that turn it on: a stick that
 * is handed back has its slot closed after `close_in` passes and is enumerated
 * `arrive_in` passes later, in the other one of two slots. In the other rows
 * the core knows no stick, as one that is being brought up, so one that is
 * handed back is refused. */
static struct {
    int on;
    int returns; /* one of the three above */
    int broken;  /* the reset mends nothing of the stick */
    int passes;  /* what each of the two waits takes */
    int close_in, arrive_in;
    int device;         /* the slot of the stick handed back */
    int another;        /* another stick has come up */
    void (*back)(void); /* what the stick meets once it is back, or NULL */
} port;

/** Count a stick the driver handed back to the core, and begin its port's
 * reset. */
void usb_core_device_drop(struct xhci_ctrl *hc, int device, const char *why)
{
    (void)why;
    drops++;
    if (port.on) {
        port.device = device;
        port.close_in = port.passes;
        wire.pending = 0;
        msc_detach(hc, device);
    }
}

/** Fill in that the stick runs, or return -1 for a port that is not reset. */
int usb_core_known(struct xhci_ctrl *hc, int device, struct usb_known *out)
{
    (void)device;
    out->hc = hc;
    return port.on ? 0 : -1;
}

/** Return whether the stick that came up is the one that was handed back. */
int usb_core_again(const struct usb_known *was, struct xhci_ctrl *hc, int device)
{
    (void)was;
    (void)hc;
    (void)device;
    return !port.another;
}

/** Return whether the port's stick is being closed or enumerated. */
int usb_core_coming(const struct usb_known *was)
{
    (void)was;
    return port.close_in > 0 || port.arrive_in > 0;
}

/**
 * Clear a halt on `endpoint` and answer `clear_answer`, recording the
 * endpoint in order. The core clears a halt for the class driver, because
 * the controller takes one command at a time for the whole stack. The
 * Bulk-Only specification clears the inward endpoint first, and a driver that
 * cleared them the other way round leaves a device that answers nothing.
 */
int usb_core_clear_halt(struct xhci_ctrl *hc, int device, int endpoint)
{
    (void)hc;
    (void)device;
    if (dev.clears < 8) {
        dev.clear_order[dev.clears] = endpoint;
    }
    dev.clears++;
    order_note(ORDER_CLEAR + endpoint);
    if (endpoint == EP_IN) {
        dev.cleared_in++;
    } else {
        dev.cleared_out++;
    }
    if (clear_answer == 1) {
        td_retire_endpoint(endpoint); /* the reset and the dequeue retire them */
    }
    return clear_answer;
}

/*
 * The disk layer's side. The class driver tells it that a stick is up and
 * that one has gone; here the two are counted, because the rows check that
 * a stick that never became ready is never announced and that one that goes
 * is announced exactly once.
 */
static int arrivals;
static int departures;

/** Count a unit announced to the disk layer. */
void usbdisk_arrived(int slot, int lun)
{
    (void)slot;
    (void)lun;
    arrivals++;
}

/** Count a stick the disk layer is told has gone. */
void usbdisk_left(int slot)
{
    (void)slot;
    departures++;
}

/** Return 0: no interrupt comes in the middle of a row. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Do nothing, as `kirq_save` does. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/* The flushes the drivers count for /proc/disk; a stick's SYNCHRONIZE CACHE
 * is one of them. */
static int flushes_counted;

/** Count a flush. */
void block_count_flush(void)
{
    flushes_counted++;
}

/* The data commands the driver counts for /proc/disk, one per READ or
 * WRITE sent. */
static int commands_counted;

/** Count a data command. */
void block_count_command(void)
{
    commands_counted++;
}

/** Record a completed request, and mark it done with `status`. */
void block_request_complete(struct block_request *request, uint32_t generation, int status)
{
    (void)generation;
    block.completions++;
    block.last_status = status;
    block.last = request;
    if (request != 0 && td_names(request->page)) {
        pages_reused++;
    }
    if (request != 0) {
        request->status = status;
        request->state = BLOCK_REQ_DONE;
    }
}

/* The requests whose time the driver began, in order, and how many commands
 * the stick had been sent before each. */
static struct {
    struct block_request *request;
    int before;
} begun[8];
static int begins;

/** Note that the time of `request` begins. */
void block_request_sent(struct block_request *request)
{
    if (begins < 8) {
        begun[begins].request = request;
        begun[begins].before = commands_counted;
    }
    begins++;
}

#include "../../rach2/sys/usb/msc.c"

/* ---- the rows' view of the driver's table ---- */

/** How many sticks are ready to serve requests. */
static int msc_count(void)
{
    int i;
    int n = 0;

    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        if (sticks[i].used && sticks[i].state == MSC_STATE_READY) {
            n++;
        }
    }
    return n;
}

/** Whether entry `index` holds a stick that is serving requests. */
static int msc_ready(int index)
{
    return sticks[index].used && !sticks[index].closing && sticks[index].state == MSC_STATE_READY;
}

/** As `msc_lun_ident`, for logical unit 0. */
static int msc_ident(int index, struct msc_ident *out)
{
    return msc_lun_ident(index, 0, out);
}

/** As `msc_lun_device`, for logical unit 0. */
static block_device_t *msc_block_device(int index)
{
    return msc_lun_device(index, 0);
}

/* ---- the pump, and the rows ---- */

/** Answer the core's Disable Slot of `device`: retire every record and tell
 * the driver. */
static void close_slot(int device)
{
    td_retire_all();
    msc_slot_closed(0, device);
}

/** Take the port of a stick that was handed back one pass on: give its slot
 * back, then enumerate what is there. */
static void port_pass(void)
{
    if (port.close_in > 0 && --port.close_in == 0) {
        close_slot(port.device);
        port.arrive_in = port.returns == PORT_EMPTY ? 0 : port.passes;
        return;
    }
    if (port.arrive_in == 0 || --port.arrive_in != 0) {
        return;
    }
    if (!port.broken) {
        dev.reset_never = dev.reset_stalls = dev.reset_unsent = dev.devclear_stalls = 0;
        dev.vanish_at = dev.answers_lost = 0;
        clear_answer = quiesce_answer = 1;
        quiesce_answer_for[EP_IN] = quiesce_answer_for[EP_OUT] = 1;
        keep_data_td = 0;
    }
    if (port.returns == PORT_ANOTHER) {
        port.another = 1;
        other_medium();
    }
    CHECK("what is at the port is taken", msc_attach(0, 3 - port.device, 0, EP_IN, EP_OUT) == 0);
    if (port.back != 0) {
        port.back();
    }
}

/**
 * Turn the pump once: hand the driver the completion the model owes, then
 * step it by `elapsed_ms`.
 *
 * The USB core's pump does the same, in this order, which is what makes a
 * command's next stage go out in the same pass as the answer to the one
 * before it.
 */
static void pump(uint32_t elapsed_ms)
{
    if (wire.pending) {
        struct usb_completion c = wire.completion;

        wire.pending = 0;
        msc_completion(&c);
    }
    port_pass();
    msc_step(elapsed_ms);
}

/** Make `n` passes, a millisecond each. */
static void passes(int n)
{
    while (n-- > 0) {
        pump(1);
    }
}

/** Turn the pump, a millisecond a turn, until the stick is ready or the
 * turns run out; return 1 when it is ready. */
static int run_until_settled(int turns)
{
    int i;

    for (i = 0; i < turns; i++) {
        pump(1);
        if (msc_count() == 1) {
            return 1;
        }
    }
    return 0;
}

/**
 * Reset the model to a ready stick of one unit with 2048 sectors of 512 bytes
 * and no knob set, and reset the driver's own static state, which outlives a
 * row. A stick that goes keeps its slot until the disk layer says nothing
 * holds it, so the reset releases each slot as that layer would.
 */
static void model_reset(void)
{
    int i;

    for (i = 0; i < (int)sizeof(dev); i++) {
        ((unsigned char *)&dev)[i] = 0;
    }
    for (i = 0; i < (int)sizeof(cmd); i++) {
        ((unsigned char *)&cmd)[i] = 0;
    }
    dev.attached = 1;
    dev.max_lun = 0;
    dev.block_size = SECTOR;
    dev.last_block = MEDIUM_SECTORS - 1;
    for (i = 0; i < 4; i++) {
        dev.lun_type[i] = 0x00;
    }
    for (i = 0; i < (int)sizeof(dev.medium); i++) {
        dev.medium[i] = (unsigned char)(i & 0xFF);
    }
    dev.sense_key = 0;
    dev.sense_short = 0;
    dev.sense_padded = 0;
    dev.sense_deferred = 0;
    dev.sync_meets = 0;
    dev.syncs = 0;
    dev.failed = 0;
    dev.senses = 0;
    dev.last_tag = 0;
    wire.pending = 0;
    block.completions = 0;
    block.last_status = 0;
    block.last = 0;

    for (i = 0; i < (int)sizeof(port); i++) {
        ((unsigned char *)&port)[i] = 0;
    }
    port.passes = 3;
    msc_step(0); /* a stick waited for at its port cannot come back any more */
    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        msc_detach(0, 1 + i);
        close_slot(1 + i);
    }
    for (i = 0; i < MSC_MAX_DEVICES; i++) {
        msc_release(i);
    }
    for (i = 0; i < 8; i++) {
        tds[i].used = 0;
        quiesce_answer_for[i] = 1;
    }
    quiesces = 0;
    quiesce_answer = 1;
    clear_answer = 1;
    keep_data_td = 0;
    csw_residue_zero = 0;
    pages_reused = 0;
    completions_at_reset = 0;
    orders = 0;
    drops = 0;
    waits_logged = 0;
    arrivals = 0;
    departures = 0;
    flushes_counted = 0;
    commands_counted = 0;
}

/** Fill in and return the one static request: `count` sectors at `lba` into
 * or from `page`, generation 7, in flight. */
static struct block_request *make_request(int write, uint64_t lba, uint32_t count,
                                          unsigned char *page)
{
    static struct block_request r;

    r.device = 0;
    r.write = write;
    r.lba = lba;
    r.count = count;
    r.page = page;
    r.frames = 0;
    r.status = 0;
    r.state = BLOCK_REQ_IN_FLIGHT;
    r.generation = 7;
    r.deadline = 0;
    return &r;
}

/** A read handed over waits in the intake, unsent, and wakes the USB thread
 * once; the next pass admits it and sends it. */
static void handed_over(void)
{
    static unsigned char buf[8 * SECTOR];
    struct block_request *r = make_request(0, 2, 8, buf);
    int i;

    block.completions = 0;
    kicks = 0;
    CHECK("a read is taken from its caller",
          msc_block_device(0)->submit(msc_block_device(0), r) == 0);
    CHECK("and waits in the intake, unsent",
          sticks[0].intake_count == 1 && sticks[0].request == 0 && sticks[0].queue_count == 0);
    CHECK("and the USB thread is woken for it", kicks == 1);
    pump(1);
    CHECK("and the next pass admits it and sends it",
          sticks[0].intake_count == 0 && sticks[0].request == r);
    for (i = 0; i < 20 && block.completions == 0; i++) {
        pump(1);
    }
    CHECK("and it completes",
          block.completions == 1 && block.last_status == 0 && buf[0] == dev.medium[2 * SECTOR]);
}

/** A read handed over while the stick recovers is admitted to the queue and
 * waits there, unsent, until the recovery has ended. The stick is
 * put in recovery by hand, waiting for a class reset that never comes, so
 * that it is idle with no request of its own. */
static void submit_in_recovery(void)
{
    static unsigned char buf[8 * SECTOR];
    struct block_request *r = make_request(0, 2, 8, buf);
    int i;

    block.completions = 0;
    sticks[0].recover = RECOVER_RESET;
    sticks[0].deadline = MSC_STEP_MS;
    CHECK("a read while the stick recovers is taken",
          msc_block_device(0)->submit(msc_block_device(0), r) == 0);
    pump(1);
    CHECK("and a pass admits it to the queue and does not send it during the recovery",
          sticks[0].intake_count == 0 && sticks[0].queue_count == 1 && sticks[0].request == 0);
    sticks[0].recover = RECOVER_NONE;
    for (i = 0; i < 20 && block.completions == 0; i++) {
        pump(1);
    }
    CHECK("and it completes once the recovery has ended",
          block.completions == 1 && block.last_status == 0 && buf[0] == dev.medium[2 * SECTOR]);
}

/** The rows of a request's admission, on the ready stick. */
static void admission_rows(void)
{
    handed_over();
    submit_in_recovery();
}

/**
 * Check that a stick refused at its initialization deadline stops counting
 * as starting, and then bring up a stick that comes up at once, counted as
 * starting from its attach until it is ready, which `/proc/usb` reports as
 * the stack's being busy. The ready stick is left for the rows after.
 */
static void starting_count(void)
{
    int i;
    int early = 0;

    model_reset();
    dev.lun_ready_after[0] = 100000;
    CHECK("a unit that never gets ready attaches", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    for (i = 0; i < 100; i++) {
        pump(100);
    }
    CHECK("and is not starting once refused at its deadline", drops == 1 && msc_starting() == 0);

    model_reset();
    CHECK("no stick is starting before one is attached", msc_starting() == 0);
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and is starting once taken", msc_starting() == 1);
    for (i = 0; i < 100 && msc_count() == 0; i++) {
        pump(1);
        if (msc_count() == 0 && msc_starting() != 1) {
            early = 1;
        }
    }
    CHECK("and comes up, starting on every pass until it is ready", msc_count() == 1 && !early);
    CHECK("and not starting once it is", msc_starting() == 0);
}

/**
 * Check that the time of transfers, retries and recovery counts against each
 * unit's ten-second initialization deadline, in every state and stage, and
 * that a pump with no elapsed time counts nothing.
 */
static void initialization_deadline(void)
{
    int i;
    int states[] = {MSC_STATE_MAX_LUN, MSC_STATE_INQUIRY,  MSC_STATE_SERIAL,     MSC_STATE_TEST,
                    MSC_STATE_SENSE,   MSC_STATE_CAPACITY, MSC_STATE_CAPACITY16, MSC_STATE_MODE};
    int stages[] = {STAGE_IDLE, STAGE_CBW,   STAGE_DATA,  STAGE_CSW,
                    STAGE_DONE, STAGE_CLASS, STAGE_FINISH};
    unsigned int state;
    unsigned int stage;

    model_reset();
    dev.lun_ready_after[0] = 100000;
    CHECK("a slow unit attaches", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    for (i = 0; i < 99; i++) {
        pump(100);
    }
    CHECK("a slow unit retains the last 100 ms", drops == 0);
    pump(100);
    CHECK("initialization expires after ten elapsed seconds", drops == 1 && arrivals == 0);
    pump(0);
    CHECK("an expired unit is not dropped twice", drops == 1);

    for (state = 0; state < sizeof(states) / sizeof(states[0]); state++) {
        for (stage = 0; stage < sizeof(stages) / sizeof(stages[0]); stage++) {
            model_reset();
            CHECK("a deadline case attaches", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
            sticks[0].state = states[state];
            sticks[0].stage = stages[stage];
            sticks[0].owned = 1;
            sticks[0].ready_left = 10;
            sticks[0].deadline = MSC_STEP_MS;
            msc_step(10);
            CHECK("every initialization state and stage expires before it advances",
                  drops == 1 && sticks[0].state == MSC_STATE_REFUSED && sticks[0].owned &&
                      sticks[0].used && arrivals == 0 && pages_reused == 0);
        }
    }
    model_reset();
    CHECK("a recovering unit attaches", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    sticks[0].recover = RECOVER_CLEAR_IN;
    sticks[0].ready_left = 10;
    sticks[0].deadline = MSC_STEP_MS;
    msc_step(10);
    CHECK("recovery does not extend initialization", drops == 1);

    model_reset();
    dev.max_lun = 1;
    CHECK("two slow units attach", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    for (i = 0; i < 40 && !msc_ready(0); i++) {
        pump(500);
    }
    CHECK("each unit gets a separate elapsed deadline",
          msc_ready(0) && arrivals == 2 && drops == 0 && MSC_READY_MS < i * 500);
    msc_step(MSC_READY_MS);
    CHECK("a ready device has no initialization deadline", msc_ready(0) && drops == 0);

    model_reset();
    CHECK("zero elapsed time attaches", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    for (i = 0; i < 50; i++) {
        pump(0);
    }
    CHECK("interrupt pumps do not consume elapsed time", msc_ready(0) && drops == 0);
}

static int served_turns; /* the passes that the last `served` took */
static int pass_ms = 1;  /* and the milliseconds of each */

/** Give unit `lun` of the first stick the request `r`, a flush or not, and make
 * passes until it is answered: its status, or 1 when it never is. */
static int served(int lun, struct block_request *r, int flush)
{
    block_device_t *device = msc_lun_device(0, lun);
    int i, rc = flush ? device->flush(device, r) : device->submit(device, r);

    block.completions = 0;
    if (rc != 0) {
        return rc;
    }
    for (i = 0; i < 1000 && block.completions == 0; i++) {
        pump((uint32_t)pass_ms);
    }
    served_turns = i;
    return block.completions == 1 ? block.last_status : 1;
}

/** Write a sector of `fill` at `lba` of unit `lun`, whose first `fails` tries
 * end with the UNIT ATTENTION of additional code `asc`: the status. */
static int write_after(int lun, uint32_t lba, int fill, int fails, int asc)
{
    static unsigned char page[SECTOR];
    int i;

    for (i = 0; i < SECTOR; i++) {
        page[i] = (unsigned char)fill;
    }
    dev.fail_next_data = fails;
    dev.sense_key = 0x06;
    dev.sense_asc = asc;
    return served(lun, make_request(1, lba, 1, page), 0);
}

/** Attach a stick of `units` units and bring it up. */
static void attach_units(int units)
{
    model_reset();
    dev.max_lun = units - 1;
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
}

/**
 * A card changed in a reader, and a stick that restarts by itself. Each says so
 * once, by the UNIT ATTENTION of the next command. A write sent again would go
 * over the new card's volume, and a flush after the restart would answer for
 * writes that are gone, so the unit serves nothing more. With no write
 * unflushed a restart loses nothing, and the command is sent once more.
 */
static void changed_medium_rows(void)
{
    static unsigned char page[SECTOR];
    unsigned char was;

    attach_units(1);
    was = dev.medium[7 * SECTOR];
    CHECK("a write to a card that was changed fails",
          write_after(0, 7, was ^ 0xFF, 1, 0x28) == -EIO);
    CHECK("and does not reach the new card", dev.medium[7 * SECTOR] == was);
    CHECK("and the reader's port is enumerated again", drops == 1);
    CHECK("and nothing more is written", write_after(0, 7, was ^ 0xFF, 0, 0) == -EIO);
    CHECK("to the new card", dev.medium[7 * SECTOR] == was);

    attach_units(1);
    CHECK("a write to a stick that restarted, with none before it, is sent again",
          write_after(0, 3, 0x5A, 1, 0x29) == 0 && dev.medium[3 * SECTOR] == 0x5A);
    CHECK("and one after a write not flushed fails", write_after(0, 4, 0x5B, 1, 0x29) == -EIO);
    CHECK("and a flush does not answer for the write that was lost",
          served(0, make_request(0, 0, 0, page), 1) == -EIO && drops == 1);

    attach_units(1);
    CHECK("a stick that was only read has nothing to flush",
          served(0, make_request(0, 0, 1, page), 0) == 0 && !msc_block_device(0)->unflushed);
    CHECK("a write is answered, and is to be flushed",
          write_after(0, 3, 0x5A, 0, 0) == 0 && msc_block_device(0)->unflushed);
    CHECK("and flushed",
          served(0, make_request(0, 0, 0, page), 1) == 0 && !msc_block_device(0)->unflushed);
    CHECK("and a restart after the flush loses nothing",
          write_after(0, 4, 0x5B, 1, 0x29) == 0 && drops == 0);

    attach_units(2);
    CHECK("a write to the changed card of one unit of two fails",
          write_after(1, 7, 0x5A, 1, 0x28) == -EIO);
    CHECK("and so does the next to it", write_after(1, 7, 0x5A, 0, 0) == -EIO);
    CHECK("and the other unit goes on",
          write_after(0, 9, 0x5C, 0, 0) == 0 && dev.medium[9 * SECTOR] == 0x5C && drops == 0);
    CHECK("until its card is changed too", write_after(0, 7, 0x5A, 1, 0x28) == -EIO);
    CHECK("and the reader, with no unit left, is enumerated again", drops == 1);
}

/** A hard disk behind a USB bridge, which gives the code of a changed medium
 * after a reset: its medium is the one it had, so only writes that no flush had
 * followed are lost. */
static void fixed_disk_rows(void)
{
    model_reset();
    dev.fixed = 1;
    CHECK("a hard disk is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("as one that turns", (msc_block_device(0)->flags & BLOCK_ROTATES) != 0);
    CHECK("a write to it answered with a changed medium is sent again",
          write_after(0, 3, 0x5A, 1, 0x28) == 0 && dev.medium[3 * SECTOR] == 0x5A && drops == 0);
    CHECK("and one after a write not flushed fails",
          write_after(0, 4, 0x5B, 1, 0x28) == -EIO && drops == 1);
}

/** Write a sector of 0x5A at sector 3 of the stick, which moves all of it but
 * `lost` bytes and then fails the command with the sense `key` and `asc`, given
 * without its last `left` bytes: the status. */
static int write_answered(int lost, int key, int asc, int left)
{
    static unsigned char page[SECTOR];
    int i;

    for (i = 0; i < SECTOR; i++) {
        page[i] = 0x5A;
    }
    dev.fail_next_data = 1;
    dev.residue = lost;
    dev.sense_key = key;
    dev.sense_asc = asc;
    dev.sense_short = left;
    return served(0, make_request(1, 3, 1, page), 0);
}

/** The same with a new stick. */
static int write_sensed(int lost, int key, int asc, int left)
{
    attach_units(1);
    return write_answered(lost, key, asc, left);
}

/** Whether the write of `write_answered` is on the medium. */
static int write_arrived(void)
{
    return dev.medium[3 * SECTOR] == 0x5A;
}

/** The sense of an earlier command, a deferred one. The command that met it was
 * not carried out and is sent once more. An earlier write that has failed since
 * it was answered fails the next flush, whichever command met its sense. A
 * stick that calls each sense deferred may still have no cache. */
static void deferred_sense_rows(void)
{
    static unsigned char page[SECTOR];

    attach_units(1);
    dev.sense_deferred = 1;
    CHECK("a write that met the recovery of an earlier command is sent again",
          write_answered(0, 0x01, 0x17, 0) == 0 && write_arrived() && dev.senses == 1);
    dev.sense_key = 0x05;
    dev.sync_meets = 1;
    CHECK("and so is a flush that met the refusal of one",
          served(0, make_request(0, 0, 0, page), 1) == 0 && dev.syncs == 1);
    CHECK("a write is answered", write_after(0, 4, 0x5B, 0, 0) == 0);
    CHECK("and one that met its failure is sent again",
          write_answered(0, 0x03, 0x0C, 0) == 0 && write_arrived());
    CHECK("and the flush after them fails",
          served(0, make_request(0, 0, 0, page), 1) == -EIO && dev.syncs == 2);
    CHECK("but not the next", served(0, make_request(0, 0, 0, page), 1) == 0);
    dev.fail_next_data = 1;
    CHECK("a read that met one with every write flushed is sent again",
          served(0, make_request(0, 4, 1, page), 0) == 0 && page[0] == 0x5B);
    CHECK("and fails no flush", served(0, make_request(0, 0, 0, page), 1) == 0);
    dev.fail_next_data = 6;
    CHECK("a command that meets six fails",
          served(0, make_request(0, 4, 1, page), 0) == -EIO && drops == 0);

    attach_units(1);
    dev.sense_deferred = 1;
    dev.sync_illegal = 1;
    CHECK("a stick with no cache that calls each sense deferred takes a write",
          write_after(0, 3, 0x5A, 0, 0) == 0);
    dev.sense_key = 0;
    CHECK("and its flush, refused twice, is done",
          served(0, make_request(0, 0, 0, page), 1) == 0 && dev.senses == 2 && dev.syncs == 0);
}

/** A sense that says the drive has recovered, by which the command is done when
 * all its bytes moved, and one shorter than was asked for, whose bytes count as
 * far as they go. A unit attention that ends before its additional code could
 * be that of another card, so nothing is sent to the unit after it, but to a
 * disk that has none and no writes to lose. */
static void odd_sense_rows(void)
{
    static unsigned char nothing[SECTOR];

    CHECK("a write that the drive recovered is done",
          write_sensed(0, 0x01, 0x17, 0) == 0 && dev.senses == 1);
    CHECK("and is to be flushed", msc_block_device(0)->unflushed);
    dev.sync_fails = 1;
    CHECK("by a flush that may be recovered too",
          served(0, make_request(0, 0, 0, nothing), 1) == 0 && !msc_block_device(0)->unflushed);
    CHECK("one that moved a part of its bytes is sent again",
          write_sensed(100, 0x01, 0x17, 0) == 0 && write_arrived() && dev.sent == 2);
    CHECK("8 bytes of sense say that the drive recovered", write_sensed(0, 0x01, 0x17, 10) == 0);
    CHECK("13 bytes that it was reset, and the write is sent again",
          write_sensed(0, 0x06, 0x29, 5) == 0 && write_arrived());
    CHECK("8 bytes do not say what the attention is for", write_sensed(0, 0x06, 0x28, 10) == -EIO);
    CHECK("and nothing is sent again", dev.senses == 1 && drops == 1);
    CHECK("then or later", write_answered(0, 0, 0, 0) == -EIO && !write_arrived());
    attach_units(1);
    dev.sense_padded = 1;
    CHECK("nor do 8 bytes with zeros behind them",
          write_answered(0, 0x06, 0x28, 10) == -EIO && drops == 1 && !write_arrived());
    model_reset();
    dev.fixed = 1;
    CHECK("a hard disk comes up",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0 && run_until_settled(200));
    CHECK("and a write that met 8 bytes of its attention is sent again",
          write_answered(0, 0x06, 0x29, 10) == 0 && write_arrived() && drops == 0);
    CHECK("but not one after a write not flushed",
          write_answered(0, 0x06, 0x29, 10) == -EIO && drops == 1);
}

/** A stick whose wrapper says that none of a sense moved, though all of it did:
 * the sense counts by its own length. */
static void miscounted_sense_rows(void)
{
    static unsigned char nothing[SECTOR];

    model_reset();
    dev.max_lun = 1;
    dev.lun_no_medium[1] = 1;
    dev.sense_short = 18;
    dev.sense_length = 10;
    CHECK("a reader that counts its sense wrongly is taken",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    if (!run_until_settled(200) || drops != 0 || sticks[0].ready_luns != 1) {
        CHECK("and comes up with a card in one of its two units", 0);
        return;
    }
    CHECK("a write that met a reset is sent again",
          write_answered(0, 0x06, 0x29, 18) == 0 && write_arrived());
    dev.sense_key = 0;
    dev.sync_illegal = 1;
    CHECK("and a flush, which it has no cache for, is done",
          served(0, make_request(0, 0, 0, nothing), 1) == 0);
    CHECK("and nothing is sent to a card that was changed",
          write_answered(0, 0x06, 0x28, 18) == -EIO && drops == 1);

    attach_units(1);
    dev.sense_claimed = 1;
    CHECK("nor after 8 bytes that the wrapper gives for 18, by a code that did not move",
          write_answered(0, 0x06, 0x29, 10) == -EIO && drops == 1 && !write_arrived());

    attach_units(1);
    dev.sense_padded = 1;
    CHECK("and zeros that the wrapper takes off are no sense that has a write sent again",
          write_answered(0, 0x06, 0x28, 18) == -EIO && !write_arrived());
}

/** Hand the first stick a write, or a flush, hold back the answer to its
 * stage `stage` for `seconds`, and make passes until the request ends: its
 * status, or 1 when it never ends. */
static int served_late(int flush, int stage, int seconds)
{
    static unsigned char page[SECTOR];
    block_device_t *device = msc_block_device(0);
    struct block_request *r = make_request(1, 6, 1, page);
    int i;

    block.completions = 0;
    if ((flush ? device->flush(device, r) : device->submit(device, r)) != 0) {
        return 1;
    }
    for (i = 0; i < 20 && sticks[0].stage != stage; i++) {
        pump(1);
    }
    if (sticks[0].stage != stage || !wire.pending) {
        return 1;
    }
    for (i = 0; i < seconds; i++) {
        msc_step(1000);
    }
    for (i = 0; i < 400 && block.completions == 0; i++) {
        pump(1);
    }
    return block.completions == 1 ? block.last_status : 1;
}

/** A stick that answers late: a write's data or status after 29 seconds and a
 * flush's status after 59 are answers, with no recovery; past 30 and 60
 * seconds the stick is recovered and the command sent again. The block layer's
 * own deadline is its default, two minutes, which begins with each command. */
static void slow_stick_rows(void)
{
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("the block layer keeps its own deadline for it",
          msc_block_device(0)->deadline_ticks == 0);
    CHECK("a write whose data is taken after 29 seconds succeeds",
          served_late(0, STAGE_DATA, 29) == 0 && dev.resets == 0);
    CHECK("and one whose status comes after 29 seconds",
          served_late(0, STAGE_CSW, 29) == 0 && dev.resets == 0);
    CHECK("and a flush whose status comes after 59 seconds",
          served_late(1, STAGE_CSW, 59) == 0 && dev.resets == 0);
    CHECK("a write with no status in 31 seconds is sent again after a recovery",
          served_late(0, STAGE_CSW, 31) == 0 && dev.resets == 1);
    CHECK("and so is a flush with none in 61",
          served_late(1, STAGE_CSW, 61) == 0 && dev.resets == 2 && dev.syncs == 3 && msc_ready(0));
}

/** A read answered with the UNIT ATTENTION of a reset is sent once again, and
 * fails with the sixth in a row. */
static void unit_attention_rows(void)
{
    static unsigned char page[SECTOR];

    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 3, 1, page);
        int i;

        for (i = 0; i < SECTOR; i++) {
            page[i] = 0;
        }
        block.completions = 0;
        dev.fail_next_data = 1;
        dev.sense_key = 0x06; /* unit attention */
        dev.sense_asc = 0x29; /* reset */
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a read answered with a unit attention is sent again and succeeds",
              block.completions == 1 && block.last_status == 0);
        CHECK("with the sector from the second attempt",
              page[5] == dev.medium[3 * SECTOR + 5] && dev.senses == 1);
        block.completions = 0;
        dev.fail_next_data = 6;
        r = make_request(0, 0, 1, page);
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 100 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and a unit attention on the sixth attempt fails it",
              block.completions == 1 && block.last_status == -EIO && dev.senses == 7);
    }
}

/** Have the next command of the unit meet the sense `code`, `key`, `asc` and
 * `ascq`, after those it is to meet already. */
static void meet(int code, int key, int asc, int ascq)
{
    struct met *m = &dev.meets[dev.meet++];

    m->code = code;
    m->key = key;
    m->asc = asc;
    m->ascq = ascq;
}

/** Serve the first stick a read, a write or a flush, by `kind`, 0, 1 or 2, of
 * sector 9: the status. */
static int served_kind(int kind)
{
    static unsigned char page[SECTOR];
    int i;

    for (i = 0; i < SECTOR; i++) {
        page[i] = 0x5A;
    }
    return served(0, make_request(kind == 1, kind == 2 ? 0 : 9, kind == 2 ? 0 : 1, page),
                  kind == 2);
}

/**
 * What a command of `kind` that meets the sense `m`, without its last `left`
 * bytes, comes to on a new stick, a `fixed` one or not, that has a write to
 * flush when `dirty`:
 *
 *   d  done, by the sense     a  done, sent again at once
 *   f  failed                 w  done, sent again after a pause
 *   e  failed, sent again     s  done, sent again after START STOP UNIT
 *   l  failed, and the unit served no more
 *   n  failed, and the unit asked for its medium first from then on
 *
 * or ? for anything else, such as a write that is done and not on the medium,
 * or one that failed and is.
 */
static char outcome(const struct met *m, int left, int kind, int fixed, int dirty)
{
    int rc, wrote;

    model_reset();
    dev.fixed = fixed;
    if (msc_attach(0, 1, 0, EP_IN, EP_OUT) != 0 || !run_until_settled(200) ||
        (dirty && write_after(0, 4, 0x5B, 0, 0) != 0)) {
        return '?';
    }
    dev.sent = 0;
    dev.sense_short = left;
    meet(m->code, m->key, m->asc, m->ascq);
    rc = served_kind(kind);
    wrote = dev.medium[9 * SECTOR] == 0x5A;
    if (dev.senses != 1 || (rc != 0 && rc != -EIO) || (rc != 0 && dev.sent == 1 && wrote)) {
        return '?';
    }
    if (rc != 0) {
        return drops != 0 ? 'l' : sticks[0].luns[0].absent ? 'n' : dev.sent == 2 ? 'e' : 'f';
    }
    if (dev.sent == 1) {
        return 'd';
    }
    if (dev.sent != 2 || (kind == 1 && !wrote) || (kind == 2 && dev.syncs != 1)) {
        return '?';
    }
    return dev.starts != 0 ? 's' : served_turns >= 100 ? 'w' : 'a';
}

/**
 * Every kind of sense by every kind of command. Each group of three letters is
 * what a read, a write and a flush come to (`outcome`): of a stick with nothing
 * to flush, of one with a write to flush, and of a hard disk in either state.
 */
static void sense_table_rows(void)
{
    static const struct {
        const char *what;
        struct met met;
        int left;
        const char *want;
    } table[] = {
        {"no sense", {0x70, 0x00, 0x00, 0}, 0, "aaa aaa aaa aaa"},
        {"a sense that did not come", {0x70, 0x06, 0x28, 0}, 18, "lll lll aaa lll"},
        {"one cut short before its key", {0x70, 0x06, 0x28, 0}, 16, "lll lll aaa lll"},
        {"the same in descriptors", {0x72, 0x06, 0x28, 0}, 17, "lll lll aaa lll"},
        {"recovered", {0x70, 0x01, 0x17, 0}, 0, "ddd ddd ddd ddd"},
        {"recovered, in descriptors", {0x72, 0x01, 0x17, 0}, 0, "ddd ddd ddd ddd"},
        {"recovered, in no known format", {0x00, 0x01, 0x17, 0}, 0, "aaa aaa aaa aaa"},
        {"an attention of a reset", {0x70, 0x06, 0x29, 0}, 0, "aaa lll aaa lll"},
        {"of another medium", {0x70, 0x06, 0x28, 0}, 0, "lll lll aaa lll"},
        {"of changed parameters", {0x70, 0x06, 0x2A, 1}, 0, "lll lll aaa aaa"},
        {"of nothing", {0x70, 0x06, 0x00, 0}, 0, "lll lll aaa lll"},
        {"cut short", {0x70, 0x06, 0x29, 0}, 10, "lll lll aaa lll"},
        {"of a reset, in descriptors", {0x72, 0x06, 0x29, 0}, 0, "aaa lll aaa lll"},
        {"a deferred recovery", {0x71, 0x01, 0x17, 0}, 0, "aaa aaa aaa aaa"},
        {"a deferred write error", {0x71, 0x03, 0x0C, 0}, 0, "aaa aae aaa aae"},
        {"the same in descriptors", {0x73, 0x03, 0x0C, 0}, 0, "aaa aae aaa aae"},
        {"a deferred refusal", {0x71, 0x05, 0x20, 0}, 0, "aaa aaa aaa aaa"},
        {"a deferred reset", {0x71, 0x06, 0x29, 0}, 0, "aaa lll aaa lll"},
        {"becoming ready", {0x70, 0x02, 0x04, 1}, 0, "www www www www"},
        {"waiting for a start", {0x70, 0x02, 0x04, 2}, 0, "sss sss sss sss"},
        {"waiting for a person", {0x70, 0x02, 0x04, 3}, 0, "fff fff fff fff"},
        {"no medium", {0x70, 0x02, 0x3A, 0}, 0, "nnn nnn nnn nnn"},
        {"no medium, cut short before it", {0x70, 0x02, 0x3A, 0}, 6, "nnn nnn fff fff"},
        {"not ready, with no reason", {0x70, 0x02, 0x00, 0}, 0, "fff fff fff fff"},
        {"a sector that cannot be read", {0x70, 0x03, 0x11, 0}, 0, "fff fff fff fff"},
        {"one with no address mark", {0x70, 0x03, 0x13, 0}, 0, "fff fff fff fff"},
        {"one that is not found", {0x70, 0x03, 0x14, 1}, 0, "fff fff fff fff"},
        {"another medium error", {0x70, 0x03, 0x0C, 0}, 0, "aaa aaa aaa aaa"},
        {"a hardware error", {0x70, 0x04, 0x44, 0}, 0, "www www www www"},
        {"one with a code of 0x15, in descriptors", {0x72, 0x04, 0x15, 0}, 0, "www www www www"},
        {"a refusal", {0x70, 0x05, 0x20, 0}, 0, "ffd ffd ffd ffd"},
        {"write protection", {0x70, 0x07, 0x27, 0}, 0, "fff fff fff fff"},
        {"an aborted command", {0x70, 0x0B, 0x47, 3}, 0, "aaa aaa aaa aaa"},
    };
    unsigned r;
    int i;

    for (r = 0; r < sizeof(table) / sizeof(table[0]); r++) {
        for (i = 0; i < 15; i++) {
            char got = ' ';

            if (i % 4 != 3) {
                got = outcome(&table[r].met, table[r].left, i % 4, i / 4 >= 2, (i / 4) % 2);
            }
            if (got != table[r].want[i]) {
                printf("  FAIL: %s: command %d of group %d: %c in place of %c\n", table[r].what,
                       i % 4, i / 4, got, table[r].want[i]);
                fails++;
            }
        }
    }
}

/** Senses one after another, and those of START STOP UNIT, which say nothing
 * of the request's own command. */
static void sense_order_rows(void)
{
    int i;

    attach_units(1);
    for (i = 0; i < 5; i++) {
        meet(0x70, 0x06, 0x29, 0);
    }
    CHECK("a write that meets five attentions is done",
          served_kind(1) == 0 && dev.medium[9 * SECTOR] == 0x5A && dev.senses == 5);

    attach_units(1);
    meet(0x70, 0x0B, 0x47, 0);
    meet(0x71, 0x05, 0x20, 0);
    CHECK("a flush sent again that meets an earlier command's refusal is sent once more",
          served_kind(2) == 0 && dev.syncs == 1);

    attach_units(1);
    meet(0x71, 0x01, 0x17, 0);
    CHECK("a write that meets an earlier command's recovery is done", served_kind(1) == 0);
    meet(0x71, 0x01, 0x17, 0);
    dev.sense_short = 18;
    dev.sent = 0;
    CHECK("and one whose sense does not come is not judged by that one",
          served_kind(1) == -EIO && dev.sent == 1);

    attach_units(1);
    meet(0x70, 0x02, 0x04, 1);
    meet(0x70, 0x06, 0x28, 0);
    CHECK("a write to a card that became ready does not reach it",
          served_kind(1) == -EIO && dev.medium[9 * SECTOR] != 0x5A && drops == 1);

    attach_units(1);
    meet(0x70, 0x02, 0x04, 2);
    meet(0x70, 0x05, 0x20, 0);
    CHECK("a flush of a unit that refuses to start fails",
          served_kind(2) == -EIO && dev.syncs == 0 && dev.starts == 0);
    CHECK("and the next is carried out", served_kind(2) == 0 && dev.syncs == 1);

    attach_units(1);
    meet(0x70, 0x02, 0x04, 2);
    meet(0x70, 0x01, 0x17, 0);
    CHECK("a write to one that started with an error it mended is not taken as done",
          served_kind(1) == 0 && dev.medium[9 * SECTOR] == 0x5A && dev.sent == 2 && drops == 0);

    attach_units(1);
    meet(0x70, 0x02, 0x04, 2);
    meet(0x70, 0x06, 0x28, 0);
    CHECK("a write to one whose card was changed before it started does not reach the card",
          served_kind(1) == -EIO && dev.medium[9 * SECTOR] != 0x5A && drops == 1);
}

/** Pass the time a tenth of a second at a time, `tenths` of them, while the
 * stick's request is out; whether it is still out. */
static int still_out(int tenths)
{
    while (tenths-- > 0 && block.completions == 0) {
        pump(100);
    }
    return block.completions == 0;
}

/** A hard disk that starts its motor: a request waits for it three minutes, a
 * flush six, and its volume does not hear of it. One that has stopped is
 * started. A disk with an error of its hardware is asked as long. */
static void motor_rows(void)
{
    static unsigned char page[SECTOR];
    block_device_t *device;

    model_reset();
    dev.fixed = 1;
    dev.stopped = 1;
    CHECK("a disk that waits to be started is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    if (!run_until_settled(1000) || dev.starts != 1) {
        CHECK("and is started, and comes up", 0);
        return;
    }
    dev.stopped = 1;
    CHECK("and is started again for a write", served_kind(1) == 0 && dev.starts == 2);
    CHECK("which it has", dev.medium[9 * SECTOR] == 0x5A);

    device = msc_block_device(0);
    meet(0x70, 0x02, 0x04, 1);
    dev.met_always = 1;
    block.completions = 0;
    CHECK("a flush is taken", device->flush(device, make_request(0, 0, 0, page)) == 0);
    CHECK("and waits 350 seconds for a disk that becomes ready", still_out(3500));
    dev.met = dev.meet;
    CHECK("and is carried out", !still_out(50) && block.last_status == 0 && dev.syncs == 1);

    dev.met = dev.meet = 0;
    meet(0x70, 0x02, 0x04, 1);
    block.completions = 0;
    CHECK("a write is taken", device->submit(device, make_request(1, 7, 1, page)) == 0);
    CHECK("and fails when it does not become ready in three minutes",
          still_out(1700) && !still_out(200) && block.last_status == -EIO && drops == 0);
    dev.met = dev.meet;
    CHECK("and the next one is done", served_kind(1) == 0);

    dev.met = dev.meet = 0;
    meet(0x70, 0x04, 0x44, 0);
    block.completions = 0;
    CHECK("a write is taken", device->submit(device, make_request(1, 7, 1, page)) == 0);
    CHECK("and is still sent after two minutes of an error of the hardware", still_out(1200));
    dev.met = dev.meet;
    CHECK("and is done when that has passed", !still_out(50) && block.last_status == 0);
    dev.met = 0;
    block.completions = 0;
    CHECK("a write is taken", device->submit(device, make_request(1, 7, 1, page)) == 0);
    CHECK("and fails when that does not pass in three minutes",
          still_out(1700) && !still_out(200) && block.last_status == -EIO && drops == 0);
    dev.met = dev.meet;
}

/** A card taken out while something asked for it: what is in the reader when it
 * has a medium again may be another card, whether or not the reader says so. */
static void absent_medium_rows(void)
{
    attach_units(1);
    meet(0x70, 0x02, 0x3A, 0);
    meet(0x70, 0x02, 0x3A, 0);
    meet(0x70, 0x02, 0x04, 1);
    CHECK("a write to a reader with no card fails", served_kind(1) == -EIO && drops == 0);
    CHECK("and so does the next, unsent", served_kind(1) == -EIO && drops == 0 && dev.sent == 1);
    CHECK("and one while a card becomes ready",
          served_kind(1) == -EIO && drops == 0 && dev.sent == 1);
    CHECK("and one when it is ready", served_kind(1) == -EIO && dev.sent == 1);
    CHECK("and the reader's port is enumerated again", drops == 1);
    CHECK("and the card was not written", dev.medium[9 * SECTOR] != 0x5A);

    attach_units(1);
    meet(0x70, 0x02, 0x3A, 0);
    dev.sense_short = 8;
    CHECK("a write to a reader that may have no card fails", served_kind(1) == -EIO && drops == 0);
    dev.sense_short = 0;
    CHECK("and the next is not sent to the card that is in it by then",
          served_kind(1) == -EIO && dev.sent == 1 && dev.medium[9 * SECTOR] != 0x5A && drops == 1);

    attach_units(1);
    meet(0x70, 0x02, 0x3A, 0);
    meet(0x70, 0x06, 0x28, 0);
    CHECK("a flush with no card fails", served_kind(2) == -EIO && drops == 0);
    CHECK("and the next is told of the new one", served_kind(2) == -EIO && drops == 1);
}

/** Bring up a new stick, a `fixed` one or not, with a write to flush when
 * `dirty`: 1 when it is there. */
static int stick_up(int fixed, int dirty)
{
    int up;

    model_reset();
    dev.fixed = fixed;
    up = msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0 && run_until_settled(200) &&
         (!dirty || write_after(0, 4, 0x5B, 0, 0) == 0);
    dev.sense_key = 0;
    dev.sent = 0;
    return up;
}

/** Serve a write whose answer is lost, once it has met the sense `key`, `asc`
 * and `ascq`, by a new stick, a `fixed` one or not, with a write to flush when
 * `dirty`: its status, or 1 for a write that is done and not on the medium, or
 * that failed and is. */
static int answer_lost(int fixed, int dirty, int key, int asc, int ascq)
{
    int rc;

    if (!stick_up(fixed, dirty)) {
        return 1;
    }
    dev.bad_signature = 1;
    meet(0x70, key, asc, ascq);
    rc = served_kind(1);
    return (rc == 0) == (dev.medium[9 * SECTOR] == 0x5A) ? rc : 1;
}

/** A command whose answer is lost in the transfer may have been refused for
 * another card, which the stick tells no later command. It is asked before the
 * command is sent again, which it is only to a unit that has its medium and
 * its writes. */
static void lost_answer_rows(void)
{
    CHECK("a write to a changed card whose answer is lost fails",
          answer_lost(0, 0, 0x06, 0x28, 0) == -EIO && dev.sent == 1);
    CHECK("and the next does not reach the card",
          drops == 1 && dev.senses == 1 && served_kind(1) != 0 && dev.medium[9 * SECTOR] != 0x5A);
    CHECK("one that met a reset is sent again",
          answer_lost(0, 0, 0x06, 0x29, 0) == 0 && dev.sent == 2);
    CHECK("and flushed", served_kind(2) == 0);
    meet(0x70, 0x06, 0x29, 0);
    CHECK("and the next, which meets one too, is done", drops == 0 && served_kind(1) == 0);
    CHECK("one that met a reset with a write to flush fails",
          answer_lost(0, 1, 0x06, 0x29, 0) == -EIO && dev.sent == 1);
    CHECK("and the stick is served no more", drops == 1);
    CHECK("one with nothing to say of it is sent again",
          answer_lost(0, 1, 0x00, 0x00, 0) == 0 && dev.sent == 2);
    CHECK("and the next is done", drops == 0 && served_kind(1) == 0);
    CHECK("one to a disk that starts its motor is sent again once it has started",
          answer_lost(1, 0, 0x02, 0x04, 2) == 0 && dev.sent == 2 && dev.starts == 1);
    CHECK("one that was refused is sent again, since the refusal may be of another",
          answer_lost(0, 0, 0x05, 0x20, 0) == 0 && dev.sent == 2);
    CHECK("one to a reader with no card fails",
          answer_lost(0, 0, 0x02, 0x3A, 0) == -EIO && dev.sent == 1);
    dev.bad_signature = 1;
    CHECK("and the next, whose answer is lost too, is not sent",
          served_kind(1) == -EIO && drops == 0 && dev.sent == 1 && dev.senses == 1);
    CHECK("nor is the one after it", served_kind(1) == -EIO && drops == 1 && dev.sent == 1);

    attach_units(1);
    CHECK("a write is answered", write_after(0, 4, 0x5B, 0, 0) == 0);
    dev.bad_signature = 1;
    meet(0x71, 0x03, 0x0C, 0);
    CHECK("a read that met its failure, and whose answer is lost, is done", served_kind(0) == 0);
    CHECK("and the flush after it fails", served_kind(2) == -EIO && dev.syncs == 1);

    attach_units(1);
    dev.bad_signature = 1;
    meet(0x70, 0x05, 0x20, 0);
    CHECK("a flush that is refused, and whose answer is lost, is sent again",
          served_kind(2) == 0 && dev.syncs == 1);
}

#define LOST_WAYS 10

/** Lose a command of the stick by `way`, one of LOST_WAYS. */
static void lose(int way)
{
    dev.bad_signature = way == 0;
    dev.bad_tag = way == 1;
    dev.phase_error = way == 2;
    dev.short_status = way == 3;
    dev.stall_stage = way == 4 ? 3 : way == 5 ? 1 : 2; /* the status, the wrapper, the data */
    dev.stall_times = way == 4 ? 2 : way == 5 || way == 6;
    dev.vanish_at = way > 6 ? way - 6 : 0; /* at each stage, until it is reset */
    dev.back_at_reset = 1;
}

/** One command lost at each stage and in each way, to a stick and a hard disk,
 * with a write to flush and without: it is sent again, and is done. */
static void passing_error_rows(void)
{
    int way, kind, state;

    pass_ms = 100;
    for (way = 0; way < LOST_WAYS; way++) {
        for (kind = 0; kind < 3; kind++) {
            for (state = 0; state < 4; state++) {
                int tests, rc;

                if (kind == 2 && (way == 6 || way == 8)) {
                    continue; /* a flush has no data stage */
                }
                CHECK("a stick is there", stick_up(state & 1, state >> 1));
                tests = dev.tests_seen[0];
                lose(way);
                rc = served_kind(kind);
                if (rc != 0 || (kind == 1 && dev.medium[9 * SECTOR] != 0x5A) ||
                    (kind == 2 && dev.syncs == 0) || dev.resets != (way != 6) || drops != 0 ||
                    dev.tests_seen[0] - tests != (way != 6 && !(state & 1)) || pages_reused != 0) {
                    printf("  FAIL: command %d lost by way %d in state %d: status %d, %d resets, "
                           "%d tests, %d drops\n",
                           kind, way, state, rc, dev.resets, dev.tests_seen[0] - tests, drops);
                    fails++;
                }
            }
        }
    }
    pass_ms = 1;
}

/** How often a command is sent again: five times, and the stick goes on after
 * the sixth. */
static void tries_rows(void)
{
    int kind;

    pass_ms = 10;
    for (kind = 0; kind < 3; kind++) {
        CHECK("a stick is there", stick_up(0, 1));
        dev.answers_lost = 5;
        CHECK("a command whose answer is lost five times is done",
              served_kind(kind) == 0 && dev.sent == 6 && dev.resets == 5);
        dev.sent = 0;
        dev.answers_lost = 6;
        CHECK("and one whose answer is lost six times fails",
              served_kind(kind) == -EIO && dev.sent == 6 && dev.resets == 11);
        CHECK("and the next is done", drops == 0 && msc_ready(0) && served_kind(kind) == 0);
    }
    pass_ms = 1;
}

/** Whether nothing was written to the medium that was put in
 * (`swap_medium`). */
static int swapped_untouched(void)
{
    unsigned i;

    for (i = 0; i < sizeof(dev.medium); i++) {
        if (dev.medium[i] != 0xEE) {
            return 0;
        }
    }
    return dev.swapped;
}

/**
 * A card changed between a write whose answer was lost and its second try: at
 * each command that the stick is sent in between, and at the second try. The
 * reader says so by its attention, by the sense that asks for it, by having no
 * card, or, when it forgot the attention at the reset, by the size alone. The
 * write fails, and neither it nor a later one reaches the new card.
 */
static void swapped_card_rows(void)
{
    static const struct {
        const char *what;
        int command, key, asc;
        uint32_t blocks;
        int sent, drops;
    } swaps[] = {
        {"before the sense", 0x03, 0x06, 0x28, 0, 1, 1},
        {"before TEST UNIT READY", 0x00, 0x06, 0x28, 0, 1, 1},
        {"before READ CAPACITY", 0x25, 0x06, 0x28, 0, 1, 1},
        {"before the second try", 0x2A, 0x06, 0x28, 0, 2, 1},
        {"for none", 0x00, 0x02, 0x3A, 0, 1, 0},
        {"for none before READ CAPACITY", 0x25, 0x02, 0x3A, 0, 1, 0},
        {"for none before the second try", 0x2A, 0x02, 0x3A, 0, 2, 0},
        {"for a smaller one, without a word", 0x03, 0, 0, MEDIUM_SECTORS / 2, 1, 1},
        {"for a larger one, without a word", 0x25, 0, 0, MEDIUM_SECTORS * 2, 1, 1},
    };
    unsigned k;
    int way, dirty;

    pass_ms = 100;
    for (k = 0; k < sizeof(swaps) / sizeof(swaps[0]); k++) {
        for (way = 0; way < 2; way++) {
            for (dirty = 0; dirty < 2; dirty++) {
                int rc, sent, dropped;

                CHECK("a reader is there", stick_up(0, dirty));
                lose(way == 0 ? 0 : 9);
                dev.swap_at = swaps[k].command + 1;
                dev.swap_key = swaps[k].key;
                dev.swap_asc = swaps[k].asc;
                dev.swap_blocks = swaps[k].blocks;
                rc = served_kind(1);
                sent = dev.sent + (way != 0); /* the first was never answered */
                dropped = drops;
                if (rc != -EIO || sent != swaps[k].sent || dropped != swaps[k].drops ||
                    served_kind(1) == 0 || served_kind(1) == 0 || !swapped_untouched() ||
                    drops != 1) {
                    printf("  FAIL: a card changed %s, way %d, dirty %d: status %d, sent %d, "
                           "%d drops, the new card %s\n",
                           swaps[k].what, way, dirty, rc, sent, dropped,
                           swapped_untouched() ? "untouched" : "written or not there");
                    fails++;
                }
            }
        }
    }
    pass_ms = 1;
}

#define STUCK_WAYS 8

/** Lose a command of the stick by `way`, one of STUCK_WAYS, in such a way that
 * its class reset does not bring it back. */
static void stick_fast(int way)
{
    dev.phase_error = way < 5;
    dev.reset_stalls = way == 0;
    dev.reset_never = way == 1;
    dev.reset_unsent = way == 2;
    dev.devclear_stalls = way == 3;
    clear_answer = way == 4 ? -1 : 1;
    if (way >= 5) { /* a stage is never answered, nor its endpoint stopped */
        dev.vanish_at = way == 5 ? 1 : way == 6 ? 2 : 3;
        quiesce_answer_for[EP_IN] = -1;
    }
    port.on = 1;
}

/** Serve a command of `kind` that `stick_fast` loses by `way` to a new stick, a
 * `fixed` one or not, with a write to flush when `dirty`, whose port then has
 * `returns`: its status. */
static int served_stuck(int way, int kind, int fixed, int dirty, int returns)
{
    CHECK("a stick is there", stick_up(fixed, dirty));
    stick_fast(way);
    port.returns = returns;
    return served_kind(kind);
}

/** A command that is lost by `way` to a stick in `state`, a fixed one by its
 * first bit and with a write to flush by its second, and that comes back: it is
 * done, and the disk layer hears of nothing. */
static void stuck_and_back(int way, int kind, int state)
{
    int rc = served_stuck(way, kind, state & 1, state >> 1, PORT_SAME);
    int kept = drops == 1 && departures == 0 && arrivals == 1 && pages_reused == 0;

    if (rc != 0 || !kept || (kind == 1 && dev.medium[9 * SECTOR] != 0x5A) ||
        (kind == 2 && dev.syncs == 0) || served_kind(1) != 0 || served_kind(2) != 0) {
        printf("  FAIL: command %d of a stick stuck by way %d in state %d: status %d, "
               "%d port resets, %d departures\n",
               kind, way, state, rc, drops, departures);
        fails++;
    }
}

/** As `stuck_and_back` with another stick at the port, or none, by `returns`:
 * the command fails, and nothing reaches the other one's medium. */
static void stuck_and_gone(int way, int kind, int state, int returns)
{
    int rc = served_stuck(way, kind, state & 1, state >> 1, returns);

    passes(200);
    if (rc != -EIO || drops != 1 || departures != 1 || pages_reused != 0 || served_kind(1) == 0 ||
        (returns == PORT_ANOTHER && (!swapped_untouched() || !msc_ready(1)))) {
        printf("  FAIL: command %d of a stick stuck by way %d in state %d whose port has %s: "
               "status %d, %d port resets, %d departures\n",
               kind, way, state, returns == PORT_EMPTY ? "none" : "another", rc, drops, departures);
        fails++;
    }
}

/** A stick that its class reset does not bring back has its port reset, after
 * each command, in each way and in each state. */
static void port_reset_rows(void)
{
    int way, kind, state;

    pass_ms = 100;
    for (way = 0; way < STUCK_WAYS; way++) {
        for (kind = 0; kind < 3; kind++) {
            if (kind == 2 && way == 6) {
                continue; /* a flush has no data stage */
            }
            for (state = 0; state < 4; state++) {
                stuck_and_back(way, kind, state);
                stuck_and_gone(way, kind, state, PORT_ANOTHER);
                stuck_and_gone(way, kind, state, PORT_EMPTY);
            }
        }
    }
    pass_ms = 1;
}

/** The card is another one once the stick is back, which its attention
 * tells. */
static void back_changed(void)
{
    other_medium();
    meet(0x70, 0x06, 0x28, 0);
}

/** The card is another one, of another size, and nothing tells it. */
static void back_smaller(void)
{
    other_medium();
    dev.last_block = MEDIUM_SECTORS / 2 - 1;
}

/** The reader has no card. */
static void back_without(void)
{
    other_medium();
    dev.met_always = 1;
    meet(0x70, 0x02, 0x3A, 0);
}

/** The stick tells that it was reset. */
static void back_reset(void)
{
    meet(0x70, 0x06, 0x29, 0);
}

/** What a stick says once it is back decides as it does after a class reset: a
 * card that is another, or gone, is never written, and a reset loses the writes
 * that no flush had followed. */
static void port_medium_rows(void)
{
    static void (*const backs[])(void) = {back_changed, back_smaller, back_without};
    unsigned k;
    int kind, dirty;

    pass_ms = 100;
    for (k = 0; k < sizeof(backs) / sizeof(backs[0]); k++) {
        for (kind = 0; kind < 3; kind++) {
            for (dirty = 0; dirty < 2; dirty++) {
                CHECK("a reader is there", stick_up(0, dirty));
                stick_fast(0);
                port.back = backs[k];
                if (served_kind(kind) != -EIO || served_kind(1) == 0 || served_kind(1) == 0 ||
                    !swapped_untouched()) {
                    printf("  FAIL: command %d, card %u, dirty %d: the new card was written\n",
                           kind, k, dirty);
                    fails++;
                }
            }
        }
    }
    for (dirty = 0; dirty < 2; dirty++) {
        CHECK("a stick is there", stick_up(0, dirty));
        stick_fast(0);
        port.back = back_reset;
        CHECK("a stick that lost no write in its reset goes on, and one that did does not",
              served_kind(1) == (dirty ? -EIO : 0) && departures == dirty);
    }
    pass_ms = 1;
}

/** Requests that come before the port's reset and during it wait for the stick,
 * in their order, for as long as the core takes, and fail with it. */
static void port_queue_rows(void)
{
    static unsigned char pages[3][SECTOR];
    static struct block_request r[3];
    int returns, i;

    for (returns = PORT_SAME; returns <= PORT_EMPTY; returns++) {
        block_device_t *device;

        CHECK("a stick is there", stick_up(0, 1));
        device = msc_block_device(0);
        stick_fast(0);
        port.returns = returns;
        port.passes = 2000;
        block.completions = 0;
        for (i = 0; i < 3; i++) {
            r[i] = *make_request(1, 9 + (uint64_t)i, 1, pages[i]);
            pages[i][0] = (unsigned char)(0x60 + i);
        }
        CHECK("two writes are taken",
              device->submit(device, &r[0]) == 0 && device->submit(device, &r[1]) == 0);
        for (i = 0; i < 100 && drops == 0; i++) {
            pump(1);
        }
        CHECK("and a third while the port is reset",
              drops == 1 && device->submit(device, &r[2]) == 0);
        begins = 0;
        for (i = 0; i < 3000 && returns != PORT_EMPTY; i++) {
            pump(100);
        }
        CHECK("and wait five minutes",
              returns == PORT_EMPTY || (block.completions == 0 && departures == 0));
        CHECK("the time of the first begun again at each pass",
              returns == PORT_EMPTY || begins == 3000);
        for (i = 0; i < 3000; i++) {
            pump(1);
        }
        for (i = 0; i < 3; i++) {
            CHECK("and are done by the same stick and fail without it",
                  r[i].state == BLOCK_REQ_DONE && r[i].status == (returns ? -EIO : 0) &&
                      (returns || dev.medium[(9 + i) * SECTOR] == 0x60 + i));
        }
        CHECK("each once", block.completions == 3 && departures == (returns != PORT_SAME));
        CHECK("and nothing reaches another's medium",
              returns != PORT_ANOTHER || swapped_untouched());
    }
}

/** A stick that no reset mends: its port is reset for five tries at most, and
 * then it is given up. */
static void port_tries_rows(void)
{
    int kind, fixed;

    pass_ms = 1000;
    for (kind = 0; kind < 3; kind++) {
        for (fixed = 0; fixed < 2; fixed++) {
            CHECK("a stick is there", stick_up(fixed, 0));
            stick_fast(0);
            dev.phase_error = 0;
            dev.vanish_at = 1; /* it takes no command any more */
            port.broken = 1;
            CHECK("a command fails", served_kind(kind) == -EIO && drops <= 6);
            CHECK("and so does the next", served_kind(kind) == -EIO);
            CHECK("and the stick is given up", drops <= 6 && departures == 1);
        }
    }
    pass_ms = 1;
}

/** The other units of a reader whose port was reset are asked for their medium
 * once, before anything is written to them. */
static void port_unit_rows(void)
{
    static unsigned char page[SECTOR];
    int tests, smaller;

    for (smaller = 0; smaller < 2; smaller++) {
        attach_units(2);
        stick_fast(0);
        CHECK("a write to one unit is done", served_kind(1) == 0 && drops == 1);
        tests = dev.tests_seen[1];
        if (smaller) {
            back_smaller();
        }
        CHECK("and one to the other when its card is as large as it was",
              served(1, make_request(1, 9, 1, page), 0) == (smaller ? -EIO : 0) &&
                  dev.tests_seen[1] == tests + 1 && (!smaller || swapped_untouched()));
        CHECK("which is asked once", smaller || (served(1, make_request(1, 9, 1, page), 0) == 0 &&
                                                 dev.tests_seen[1] == tests + 1));
    }
}

/** A data stage that finds no memory waits for it without a limit, and one that
 * cannot be handed over, or a class reset. */
static void no_memory_rows(void)
{
    static unsigned char page[SECTOR];
    block_device_t *device;

    CHECK("a stick is there", stick_up(0, 1));
    device = msc_block_device(0);
    dev.no_memory = 1000000;
    begins = 0;
    block.completions = 0;
    CHECK("a write is taken", device->submit(device, make_request(1, 9, 1, page)) == 0);
    CHECK("and waits ten minutes for memory", still_out(6000) && dev.resets == 0);
    CHECK("its time begun again at each try", begins > 5000);
    dev.no_memory = 0;
    dev.bad_signature = 1;
    CHECK("and has all its tries when there is some",
          !still_out(50) && block.last_status == 0 && dev.sent == 2 && drops == 0);

    dev.no_memory = 1000000;
    block.completions = 0;
    CHECK("a write is taken", device->submit(device, make_request(1, 9, 1, page)) == 0);
    CHECK("and waits", still_out(10));
    msc_detach(0, 1);
    CHECK("and fails when the stick is pulled",
          block.completions == 1 && block.last_status == -EIO);

    CHECK("a stick is there", stick_up(0, 1));
    dev.no_memory = 3;
    CHECK("a write waits a moment for memory",
          served_kind(1) == 0 && dev.medium[9 * SECTOR] == 0x5A && dev.sent == 1);
    dev.data_unsent = 1;
    CHECK("and one whose data stage is refused is sent again after a recovery",
          served_kind(1) == 0 && dev.resets == 1 && drops == 0);
    dev.bad_signature = 1;
    dev.reset_unsent = 1;
    CHECK("and a stick whose reset cannot be sent is handed to the core",
          served_kind(1) == 1 && drops == 1);
}

/** A sense that is lost itself, after an answer and after none, or is never
 * asked for: the medium may be another one, and the writes not flushed may be
 * gone. */
static void lost_sense_rows(void)
{
    static unsigned char page[SECTOR];
    int kind, way;

    for (kind = 0; kind < 3; kind++) {
        for (way = 0; way < 3; way++) {
            model_reset();
            dev.fixed = kind != 0;
            CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
            CHECK("and comes up", run_until_settled(200));
            CHECK("a write is answered", kind != 2 || write_after(0, 4, 0x5B, 0, 0) == 0);
            dev.bad_signature = way == 1;
            dev.sense_lost = way != 2;
            dev.sense_unsent = way == 2;
            meet(0x70, 0x06, 0x28, 0);
            CHECK("a write whose sense is lost fails, but to a disk with none to flush",
                  served_kind(1) == (kind == 1 ? 0 : -EIO) &&
                      (dev.medium[9 * SECTOR] == 0x5A) == (kind == 1));
            CHECK("and a stick, or a disk with a write to flush, is served no more",
                  drops == (kind != 1));
        }
    }

    attach_units(1);
    dev.vanish_at = 3;
    block.completions = 0;
    CHECK("a flush is taken",
          msc_block_device(0)->flush(msc_block_device(0), make_request(0, 0, 0, page)) == 0);
    CHECK("and answered neither itself nor by its sense", still_out(900));
    CHECK("in 90 seconds hands the stick to the core", !still_out(50) && drops == 1);
}

/** A card changed in a reader whose answer to why it refused a write is cut
 * short, `left` of its 18 bytes missing, or, for -1, refused as well. The
 * attention is told once, so the write after it would meet nothing. */
static void partial_sense_rows(void)
{
    int left;

    for (left = -1; left <= 18; left++) {
        attach_units(1);
        dev.sense_refused = left < 0;
        dev.sense_short = left < 0 ? 0 : left;
        meet(0x70, 0x06, 0x28, 0);
        if (served_kind(1) != -EIO || served_kind(1) != -EIO || dev.sent != 1 ||
            dev.medium[9 * SECTOR] == 0x5A || drops != 1) {
            printf("  FAIL: a write reached the changed card with %d bytes of the sense gone\n",
                   left);
            fails++;
        }
    }
}

/**
 * A stick that gives a residue though every byte moved. Its answers to INQUIRY
 * and READ CAPACITY tell, and from then on what moved counts: a read, a write
 * and a flush are done, and after a data stage that came up short the command
 * is sent again. One that counts those two rightly has its residue believed.
 */
static void miscounting_stick_rows(void)
{
    static const int residues[] = {1, 13, 31, 36, 512, 100000};
    unsigned i;

    for (i = 0; i < sizeof(residues) / sizeof(residues[0]); i++) {
        model_reset();
        dev.miscounts = residues[i];
        CHECK("a stick that counts wrongly is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
        if (!run_until_settled(200) || dev.resets != 0) {
            CHECK("and comes up with no recovery", 0);
            continue;
        }
        CHECK("and is known by it", sticks[0].miscounts);
        CHECK("a write to it is done", served_kind(1) == 0 && dev.medium[9 * SECTOR] == 0x5A);
        CHECK("and a read", served_kind(0) == 0);
        CHECK("and a flush", served_kind(2) == 0 && dev.syncs == 1 && dev.resets == 0);
        dev.residue = 100;
        dev.sent = 0;
        CHECK("but a read that moved a part of its bytes is sent again",
              served_kind(0) == 0 && dev.sent == 2);
        meet(0x70, 0x06, 0x29, 0);
        CHECK("and a sense of it is read whole", served_kind(1) == 0 && drops == 0);
    }

    model_reset();
    dev.miscounts = 1;
    dev.miscounts_from = 0x28;
    CHECK("a stick that counts its first answers rightly is taken",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200) && !sticks[0].miscounts);
    CHECK("and a residue of its write is believed", served_kind(1) == -EIO);

    attach_units(1);
    CHECK("and a stick that counts rightly is not taken for one that does not",
          !sticks[0].miscounts);
}

/** The time of a request begins with each command sent for it, and not while it
 * waits behind another, of another unit too. */
static void queued_time_rows(void)
{
    static unsigned char page[3][SECTOR];
    static struct block_request r[3];
    int i;

    attach_units(2);
    CHECK("the units of a stick have one sender",
          msc_lun_device(0, 0)->sender != 0 &&
              msc_lun_device(0, 0)->sender == msc_lun_device(0, 1)->sender);
    meet(0x70, 0x06, 0x29, 0);
    begins = 0;
    commands_counted = 0;
    block.completions = 0;
    for (i = 0; i < 3; i++) {
        block_device_t *device = msc_lun_device(0, i & 1);

        r[i] = *make_request(1, (uint32_t)i, 1, page[i]);
        CHECK("a write is taken", device->submit(device, &r[i]) == 0);
    }
    CHECK("and the time of none has begun", begins == 0);
    pump(1);
    CHECK("the first is sent, and its time alone begins",
          begins == 1 && begun[0].request == &r[0] && commands_counted == 1);
    for (i = 0; i < 200 && block.completions == 0; i++) {
        pump(1);
    }
    CHECK("it is sent twice, with a sense between, and its time begins with each",
          block.completions == 1 && r[0].status == 0 && begins >= 3 && begun[1].request == &r[0] &&
              begun[2].request == &r[0]);
    for (i = 0; i < 200 && block.completions < 3; i++) {
        pump(1);
    }
    CHECK("each other's time began at its own command",
          block.completions == 3 && begins == 5 && begun[3].request == &r[1] &&
              begun[3].before == 3 && begun[4].request == &r[2] && begun[4].before == 4);
}

/** A stick that refuses MODE SENSE, and takes no next command until it has been
 * asked why, as many do; and one whose card is changed just then. */
static void mode_refused_rows(void)
{
    model_reset();
    dev.strict = 1;
    dev.mode_fails = 1;
    CHECK("a stick that refuses MODE SENSE is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("and its first flush is carried out", served_kind(2) == 0 && dev.syncs == 1);

    model_reset();
    dev.tests_seen[0] = 0;
    CHECK("a reader is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    while (sticks[0].state != MSC_STATE_CAPACITY) {
        pump(1);
    }
    meet(0x70, 0x06, 0x28, 0);
    pump(1);
    pump(1);
    pump(1);
    dev.last_block = MEDIUM_SECTORS / 2 - 1;
    CHECK("and comes up", run_until_settled(200) && dev.modes == 2);
    CHECK("with the size of the card that is in it now",
          msc_block_device(0)->sector_count == MEDIUM_SECTORS / 2);
}

/** Fill `r` with a read of 12 sectors at `lba` into the frames `frames`, of
 * generation `generation`, as `block_read_frames_async` hands one over. */
static void frames_request(struct block_request *r, uint64_t lba, uintptr_t *frames,
                           uint32_t generation)
{
    *r = *make_request(0, lba, 12, 0);
    r->frames = frames;
    r->generation = generation;
}

/** Return 1 when `page` and the half page `rest` hold the 12 sectors of the
 * medium from `lba`, and the rest of `rest` is as it was. */
static int frames_hold(uint64_t lba, const unsigned char *page, const unsigned char *rest)
{
    uint32_t i;

    for (i = 0; i < 12 * SECTOR; i++) {
        if ((i < 4096 ? page[i] : rest[i - 4096]) != dev.medium[lba * SECTOR + i]) {
            return 0;
        }
    }
    return rest[4095] == 0x5A;
}

/** Make passes until `want` requests have ended, or 60 have been made. */
static void pump_until(int want)
{
    int i;

    for (i = 0; i < 60 && block.completions < want; i++) {
        pump(1);
    }
}

/** Whether `n` requests have ended, the last of them `r` with `status`. */
static int ended(int n, const struct block_request *r, int status)
{
    return block.completions == n && block.last == r && block.last_status == status;
}

/** Reads into page frames, two at once as a window read ahead gives them: one
 * command is under way and the other waits, each lands in its own frames, and a
 * sense in between goes to the driver's own buffer. Then the data stage of the
 * first stalls, after which it is sent again, the stick answers the first with
 * a failure, and the stick is pulled with one under way and one waiting: each
 * read ends once. */
static void frames_rows(void)
{
    static unsigned char pages[4][4096];
    static uintptr_t list[2][2];
    static struct block_request r[2];
    block_device_t *device = msc_block_device(0);
    int i, k;

    model_reset();
    for (i = 0; i < (int)sizeof(dev.medium); i++) {
        dev.medium[i] = (unsigned char)(i * 7 + (i >> 9) * 31);
    }
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("it takes reads into page frames", (device->flags & BLOCK_FRAMES) != 0);
    for (k = 0; k < 4; k++) {
        list[k / 2][k % 2] = (uintptr_t)pages[k];
        for (i = 0; i < 4096; i++) {
            pages[k][i] = 0x5A;
        }
    }
    block.completions = 0;
    frames_transfers = 0;
    frames_request(&r[0], 1, list[0], 21);
    frames_request(&r[1], 14, list[1], 22);
    CHECK("two reads into frames are taken",
          device->submit(device, &r[0]) == 0 && device->submit(device, &r[1]) == 0);
    pump(1);
    CHECK("of which one is under way and one waits",
          sticks[0].request == &r[0] && sticks[0].queue_count == 1);
    pump_until(1);
    CHECK("the first ends well, its list the controller's",
          block.last == &r[0] && block.last_status == 0 && frames_given == list[0]);
    pump_until(2);
    CHECK("then the second, each with one data stage",
          block.completions == 2 && block.last == &r[1] && block.last_status == 0 &&
              frames_transfers == 2);
    CHECK("each read has its own sectors, up to its end and no further",
          frames_hold(1, pages[0], pages[1]) && frames_hold(14, pages[2], pages[3]));

    block.completions = 0;
    dev.stall_stage = 2;
    dev.stall_times = 1;
    CHECK("two more are taken",
          device->submit(device, &r[0]) == 0 && device->submit(device, &r[1]) == 0);
    pump_until(1);
    CHECK("the one whose data stage stalls is sent again, into its own frames",
          ended(1, &r[0], 0) && frames_transfers == 4 && frames_hold(1, pages[0], pages[1]));
    pump_until(2);
    passes(10);
    CHECK("and the one behind it is served, each ended once",
          block.completions == 2 && block.last == &r[1] && block.last_status == 0);

    block.completions = 0;
    frames_transfers = 0;
    dev.fail_next_data = 1;
    dev.sense_key = 0x03; /* a sector that cannot be read */
    dev.sense_asc = 0x11;
    CHECK("a read that the stick will fail is taken", device->submit(device, &r[0]) == 0);
    pump_until(1);
    passes(10);
    CHECK("it fails once, and its sense did not go into the frames",
          block.completions == 1 && block.last_status == -EIO && frames_transfers <= 1);
    dev.sense_key = 0;

    block.completions = 0;
    dev.vanish_at = 2;
    CHECK("two are taken by a stick that goes",
          device->submit(device, &r[0]) == 0 && device->submit(device, &r[1]) == 0);
    passes(4);
    msc_detach(0, 1);
    CHECK("the one that waits fails at the pull, the one under way is kept",
          block.completions == 1 && block.last == &r[1] && block.last_status == -EIO);
    td_retire_all();
    msc_slot_closed(0, 1);
    CHECK("until the slot is given back, which fails it",
          block.completions == 2 && block.last == &r[0] && block.last_status == -EIO);
    dev.vanish_at = 0;
}

/** A read whose data stage comes up short under a wrapper that claims no
 * residue is sent again, with no recovery. */
static void short_data_rows(void)
{
    static unsigned char page[2 * SECTOR];

    CHECK("a stick is there", stick_up(0, 0));
    dev.residue = 100;
    csw_residue_zero = 1;
    CHECK("a read with a short data stage under a wrapper claiming no residue is sent again",
          served(0, make_request(0, 0, 2, page), 0) == 0 && dev.sent == 2 && dev.resets == 0);
    CHECK("and is whole", page[2 * SECTOR - 1] == dev.medium[2 * SECTOR - 1]);
}

/**
 * Run the rows and print the result; return 1 when a row failed.
 *
 * A stick fails TEST UNIT READY for a moment after it is plugged in, and
 * most sticks stall Get Max LUN, which means one logical unit. A unit's
 * serial longer than the record holds is left empty rather than cut. Nothing
 * resets a drive while it is being brought up, since some drives stop
 * answering for good when that is done to them.
 *
 * Every rule of the status wrapper is reset recovery. A status wrapper that
 * stalls once is read again, and one that stalls twice is reset recovery,
 * since a device that does not give its status is in a state the driver
 * cannot reason about. A read whose data stage came up short is sent again: a
 * block is whole or it is not. Every stage of a command goes out in the pass
 * that answers the stage before it; a driver that advanced a stage a tick would
 * take three ticks for a read. A check condition is followed by REQUEST SENSE,
 * and the sense decides the request: a sector that cannot be read fails it, and
 * a unit attention has the command sent once more.
 *
 * A device pulled between the command and its answer has every request
 * failed, and nothing of it is used again. Its slot is not free at once: a
 * mount, a description and a held buffer all point at its block device, and
 * a second stick given the slot would get their pointers with it. A new
 * stick's units are published only once it is up, so what shows that it took
 * another slot is that the first slot's device is still the closing one.
 *
 * A completion for a command the driver gave up on is dropped by the
 * generation its transfer carried, since the block layer has the request
 * back and its page may be another request's. Taken as the fresh command's,
 * such an answer would advance a stage that has not happened, so the read
 * would return whatever the page held; as a failure, it would send the
 * device through reset recovery and fail a read with nothing wrong. Tags go
 * up across sticks and attaches, so a completion left from a pulled stick
 * cannot match the next stick's command. A record kept after its slot was
 * given back claims no completion, since one naming the slot is the next
 * device's.
 *
 * A transfer that never answers is not completed at its deadline, since the
 * controller still owns its page; recovery comes first, and the command is
 * sent again when it ends. When the class reset never answers either, the
 * request fails at the recovery's deadline and the stick is handed back to
 * the core, which enumerates its port again as a replug would. A class
 * request the stick stalls halts the control endpoint, which is moved on
 * before the first command's wrapper. A stick that stalls the class reset or
 * the clear of a halt is handed to the core rather than served with an
 * endpoint halted.
 *
 * The request's pages are the controller's while a transfer that names them
 * is in flight. A stick pulled with a read's data stage in flight has the
 * request failed when the slot is given back, not at the pull, and the
 * record goes when the disk layer and the controller have both let go, in
 * either order. Pulled during the command wrapper, the pages are not yet the
 * controller's and the request fails at once; pulled during the status
 * wrapper, the data record is retired but still held, and the request waits
 * for the slot. A Disable Slot never answered leaves the request
 * uncompleted, the record kept, and a message in the log. A data stage that
 * never answers has bulk IN stopped and moved on, then bulk OUT, then the
 * class reset and the two clears, and the command sent again after all of
 * it. A stop refused or never answered on that path leaves the request
 * uncompleted and the record kept, and hands the stick to the core. A clear
 * refused after the reset fails the request, since the quiesces have
 * retired the pages, and hands the stick to the core.
 *
 * The bytes a data stage moved are the command's, whatever the wrapper
 * claims: a short or stalled data stage under a wrapper claiming no residue
 * is not a whole read. A wrapper over a data record the controller has not
 * retired, as QEMU leaves a short transfer, has the endpoint stopped before
 * the next command's wrapper, and so has a failed one before its REQUEST
 * SENSE. A completion delivered twice, one carrying an earlier stage's
 * generation, one after the stick has gone, and one with an old stick's
 * generation after its slot, record and request were reused all move
 * nothing.
 */
int main(void)
{
    static unsigned char page[8 * SECTOR];

    /* A stick that comes up at once. */
    starting_count();
    CHECK("with the capacity the drive reported, which is its last block plus one",
          msc_block_device(0) != 0 && msc_block_device(0)->sector_count == MEDIUM_SECTORS);
    CHECK("and 512-byte sectors", msc_block_device(0)->sector_size == SECTOR);
    CHECK("and no write protection", (msc_block_device(0)->flags & BLOCK_READ_ONLY) == 0);
    CHECK("and it is not fault-safe, since it sleeps its caller",
          (msc_block_device(0)->flags & BLOCK_FAULT_SAFE) == 0);
    CHECK("nor a disk that turns", (msc_block_device(0)->flags & BLOCK_ROTATES) == 0);

    /* A read of one page, and a write of one sector read back. */
    {
        struct block_request *r = make_request(0, 2, 8, page);
        int i;

        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 20 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and completes", block.completions == 1 && block.last_status == 0);
        CHECK("with the medium's own bytes",
              page[0] == dev.medium[2 * SECTOR] && page[SECTOR] == dev.medium[3 * SECTOR]);
        CHECK("as one command, counted", commands_counted == 1);
    }
    admission_rows();

    /* A read of the driver's largest request, 1024 sectors. */
    {
        static unsigned char bigpage[1024 * SECTOR];
        struct block_request *r = make_request(0, 16, 1024, bigpage);
        int i;

        block.completions = 0;
        commands_counted = 0;
        largest_length = 0;
        dev.medium[16 * SECTOR] = 0x5A;
        dev.medium[(16 + 1023) * SECTOR] = 0xA5;
        CHECK("a 1024-sector read is taken",
              msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and completes", block.completions == 1 && block.last_status == 0);
        CHECK("as one command with one data transfer of 512 KiB",
              commands_counted == 1 && largest_length == 1024 * SECTOR);
        CHECK("whose count names the 1024 sectors the transfer carries", command_mismatches == 0);
        CHECK("the 1024 sectors the stick's device publishes as its most",
              msc_block_device(0)->max_sectors == 1024);
        CHECK("with the medium's own bytes, first and last sector",
              bigpage[0] == dev.medium[16 * SECTOR] &&
                  bigpage[1023 * SECTOR] == dev.medium[(16 + 1023) * SECTOR]);
    }
    {
        struct block_request *r = make_request(1, 5, 1, page);
        int i;

        for (i = 0; i < (int)SECTOR; i++) {
            page[i] = (unsigned char)(0xA0 + (i & 0x0F));
        }
        block.completions = 0;
        CHECK("a write is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 20 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and completes", block.completions == 1 && block.last_status == 0);
        CHECK("with the bytes on the medium", dev.medium[5 * SECTOR] == 0xA0);
    }

    /* A stick that fails TEST UNIT READY a dozen times before it is ready. */
    model_reset();
    dev.lun_ready_after[0] = 12;
    CHECK("a stick that is not ready yet is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up when it becomes ready", run_until_settled(4000));
    CHECK("after the tests it needed", dev.tests_seen[0] == 13);

    /* One that never becomes ready is refused at the deadline. */
    model_reset();
    dev.lun_ready_after[0] = 100000;
    CHECK("a stick that never becomes ready is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and is not brought up", run_until_settled(30000) == 0);
    CHECK("and serves nothing", !msc_ready(0));
    CHECK("and the disk layer is never told of it", arrivals == 0);

    /* Get Max LUN stalled, which most sticks do, is one logical unit. */
    model_reset();
    dev.stall_max_lun = 1;
    CHECK("a stick that will not say how many units it has is taken",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up on the one it has", run_until_settled(100));

    /* A drive with a CD-ROM on its first unit and the flash on its second. */
    model_reset();
    dev.max_lun = 1;
    dev.lun_type[0] = 0x05; /* a CD-ROM */
    dev.lun_type[1] = 0x00;
    dev.capacity_lun = -1;
    CHECK("a drive with a CD-ROM in front of its flash is taken",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("on the unit that is a disk and not on the one that is not", dev.capacity_lun == 1);

    /* Each unit's own serial, and one longer than the record holds. */
    model_reset();
    dev.max_lun = 1;
    dev.lun_serial[0] = "FIRST-UNIT";
    dev.lun_serial[1] = "0123456789012345678901234567890123456789012345678901234567890123456789";
    CHECK("a drive with two units and two serials is taken",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct msc_ident ident;

        CHECK("the first unit reports its own serial",
              msc_lun_ident(0, 0, &ident) == 0 && ident.serial[0] == 'F' &&
                  ident.serial[9] == 'T' && ident.serial[10] == '\0');
        CHECK("and the second, whose serial is seventy characters, reports none",
              msc_lun_ident(0, 1, &ident) == 0 && ident.serial[0] == '\0');
    }

    /* A stick without the serial page comes up with an empty serial. */
    model_reset();
    dev.no_serial_page = 1;
    CHECK("a stick without the serial page is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct msc_ident ident;

        CHECK("with an empty serial", msc_ident(0, &ident) == 0 && ident.serial[0] == '\0');
    }

    /* A card reader whose first slot is empty. */
    model_reset();
    dev.max_lun = 1;
    dev.lun_no_medium[0] = 1;
    dev.capacity_lun = -1;
    CHECK("a reader with an empty slot is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("on the slot that has a card", dev.capacity_lun == 1);

    /* The capacity rules. */
    model_reset();
    dev.last_block = 0xFFFFFFFFu;
    CHECK("a drive larger than a ten-byte read can address is taken",
          msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and refused", run_until_settled(200) == 0);

    model_reset();
    dev.block_size = 4096;
    CHECK("a drive with 4 KiB blocks is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and refused", run_until_settled(200) == 0);

    /* Write protection, and the drive that will not answer the question. */
    model_reset();
    dev.write_protect = 1;
    CHECK("a protected stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("read-only", (msc_block_device(0)->flags & BLOCK_READ_ONLY) != 0);
    {
        struct block_request *r = make_request(1, 0, 1, page);

        CHECK("and refuses a write without sending one",
              msc_block_device(0)->submit(msc_block_device(0), r) == -EROFS);
    }

    /* The status wrapper's rules, each of which is reset recovery. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        dev.bad_tag = 1;
        block.completions = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 400 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a read after which a status wrapper names another command is sent again",
              block.completions == 1 && block.last_status == 0 && dev.sent == 2);
        CHECK("and the device is reset", dev.resets == 1);
        CHECK("with the inward endpoint cleared first, then the outward one",
              dev.clears >= 2 && dev.clear_order[0] == EP_IN && dev.clear_order[1] == EP_OUT);
    }

    /* A device pulled between the command and its answer. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);

        block.completions = 0;
        dev.vanish_at = 2; /* it goes during the data stage */
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        msc_detach(0, 1);
        CHECK("the read is kept when the stick goes, its pages the controller's",
              block.completions == 0);
        CHECK("and the stick stops serving", msc_count() == 0 && !msc_ready(0));
        CHECK("the disk layer is told once", departures == 1);
        /* The slot stays taken while the disk layer holds the device. */
        CHECK("its device is kept until the disk layer releases it", msc_block_device(0) != 0);
        CHECK("and refuses what it is asked for",
              msc_block_device(0)->submit(msc_block_device(0), r) == -EIO);
        /* The second stick's units appear only once it is up. */
        CHECK("a second stick is given a different slot",
              msc_attach(0, 2, 0, EP_IN, EP_OUT) == 0 && msc_block_device(0) != 0 &&
                  msc_block_device(0)->submit(msc_block_device(0), r) == -EIO);
        msc_release(0);
        CHECK("and is kept while the controller has not given the slot back",
              msc_block_device(0) != 0);
        close_slot(1);
        CHECK("the slot goes back when the last hold does", msc_block_device(0) == 0);
        CHECK("and the read is failed with it",
              block.completions == 1 && block.last_status == -EIO);
    }

    /* Two requests, admitted in the order they arrived. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        static struct block_request first, second;
        static unsigned char page_a[SECTOR], page_b[SECTOR];
        int i;

        first.write = 0;
        first.lba = 1;
        first.count = 1;
        first.page = page_a;
        first.state = BLOCK_REQ_IN_FLIGHT;
        first.generation = 1;
        second = first;
        second.lba = 2;
        second.page = page_b;
        second.generation = 2;

        block.completions = 0;
        CHECK("the first read is taken",
              msc_block_device(0)->submit(msc_block_device(0), &first) == 0);
        CHECK("and the second waits its turn",
              msc_block_device(0)->submit(msc_block_device(0), &second) == 0);
        for (i = 0; i < 60 && block.completions < 2; i++) {
            pump(1);
        }
        CHECK("both complete", block.completions == 2);
        CHECK("each with its own sector",
              page_a[0] == dev.medium[SECTOR] && page_b[0] == dev.medium[2 * SECTOR]);
    }

    frames_rows();

    /* A read whose data stage came up short. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        dev.residue = 64; /* the drive moved all but the last 64 bytes */
        block.completions = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a read that came up short is sent again",
              block.completions == 1 && block.last_status == 0 && dev.sent == 2 &&
                  page[SECTOR - 1] == dev.medium[SECTOR - 1]);
    }

    /* A status wrapper that stalls once, then one that stalls twice. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        dev.stall_stage = 3;
        dev.stall_times = 1;
        block.completions = 0;
        dev.resets = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a status wrapper that stalled once is read again and the read succeeds",
              block.completions == 1 && block.last_status == 0);
        CHECK("with no reset", dev.resets == 0);
        CHECK("and the inward endpoint cleared once", dev.cleared_in == 1 && dev.cleared_out == 0);
    }
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        dev.stall_stage = 3;
        dev.stall_times = 2;
        block.completions = 0;
        dev.resets = 0;
        dev.clears = 0;
        dev.cleared_in = 0;
        dev.cleared_out = 0;
        CHECK("another read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 400 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a read whose status wrapper stalled twice is sent again",
              block.completions == 1 && block.last_status == 0);
        CHECK("and the device is reset", dev.resets == 1);
    }

    /* The first stage goes out in the pass that admits the read, and each
     * later one in the pass that answers the one before it. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int turns = 0;

        block.completions = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        while (turns < 20 && block.completions == 0) {
            pump(1);
            turns++;
        }
        CHECK("and its admission and three stages take four passes", turns <= 4);
    }

    /* A completion for a command the driver gave up on. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        struct usb_completion late;
        int i;

        dev.vanish_at = 2;
        block.completions = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && drops == 0; i++) {
            pump(20000); /* past the driver's own deadline */
        }
        /* The stick is handed to the core with the request kept. */
        CHECK("the deadline refuses the stick and hands it to the core",
              drops == 1 && !msc_ready(0) && block.completions == 0);
        msc_detach(0, 1);
        close_slot(1);
        msc_release(0);
        CHECK("and the read fails when the core has closed the device",
              block.completions == 1 && block.last_status == -EIO);
        dev.vanish_at = 0;
        dev.attached = 1;
        CHECK("the stick comes back on the same handle",
              msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0 && run_until_settled(200));
        /* A fresh request, and the abandoned transfer's answer during it. */
        r = make_request(0, 3, 1, page);
        page[0] = 0xEE;
        block.completions = 0;
        CHECK("a fresh read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        late.hc = 0; /* the controller this test's sticks are on */
        late.device = 1;
        late.endpoint = EP_IN;
        /* It fails, as a transfer on a device that went away does. */
        late.status = USB_XFER_FAILED;
        late.length = SECTOR;
        late.residual = SECTOR;
        late.generation = 1; /* whatever the abandoned transfer carried */
        dev.resets = 0;
        CHECK("the abandoned transfer's answer is taken by this driver",
              msc_completion(&late) == 1);
        CHECK("and moves nothing on", block.completions == 0);
        CHECK("and sends the device through no recovery", dev.resets == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("so the fresh read completes on its own answers",
              block.completions == 1 && block.last_status == 0);
        CHECK("with the sector it asked for", page[0] == dev.medium[3 * SECTOR]);
    }

    /* No reset while a drive is being brought up. */
    model_reset();
    dev.lun_ready_after[0] = 4;
    CHECK("a stick that takes a moment is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(2000));
    CHECK("with no reset sent while it did", dev.resets == 0);

    /* The flush, and the two answers that are not failures. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 0, page);
        int i;

        block.completions = 0;
        CHECK("a flush is taken", msc_block_device(0)->flush(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and completes", block.completions == 1 && block.last_status == 0);
        CHECK("and is counted with the disk's flushes", flushes_counted == 1);
        {
            struct msc_ident ident;

            CHECK("and on the stick's own line", msc_ident(0, &ident) == 0 && ident.flushes == 1);
            CHECK("and the stick's serial is the unit serial page's",
                  msc_ident(0, &ident) == 0 && ident.serial[0] == 'M' && ident.serial[6] == '1' &&
                      ident.serial[7] == '\0');
        }
    }

    /* A check condition: a medium error, then a unit attention. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.fail_next_data = 1;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a read the stick fails with a medium error is failed",
              block.completions == 1 && block.last_status == -EIO);
        CHECK("after one REQUEST SENSE", dev.senses == 1);
    }
    unit_attention_rows();
    changed_medium_rows();
    slow_stick_rows();
    fixed_disk_rows();
    odd_sense_rows();
    miscounted_sense_rows();
    miscounting_stick_rows();
    queued_time_rows();
    deferred_sense_rows();
    sense_table_rows();
    sense_order_rows();
    motor_rows();
    absent_medium_rows();
    lost_answer_rows();
    passing_error_rows();
    tries_rows();
    swapped_card_rows();
    port_reset_rows();
    port_medium_rows();
    port_queue_rows();
    port_tries_rows();
    port_unit_rows();
    no_memory_rows();
    lost_sense_rows();
    partial_sense_rows();
    mode_refused_rows();

    /* The flush's three answers. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 0, page);
        struct msc_ident ident;
        int i;

        block.completions = 0;
        dev.sync_illegal = 1;
        CHECK("a flush is taken", msc_block_device(0)->flush(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a flush the stick calls an illegal request is not a failure",
              block.completions == 1 && block.last_status == 0 && dev.senses == 1);
        CHECK("and is counted", msc_ident(0, &ident) == 0 && ident.flushes == 1);
        dev.sync_illegal = 0;
        dev.sync_fails = 1;
        block.completions = 0;
        CHECK("a flush is taken", msc_block_device(0)->flush(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a flush the stick fails is failed",
              block.completions == 1 && block.last_status == -EIO);
        CHECK("and is not counted", msc_ident(0, &ident) == 0 && ident.flushes == 1);
    }

    /* A transfer that never answers. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.resets = 0;
        dev.vanish_at = 2; /* the data stage is never answered */
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < (int)MSC_SERVE_MS / 10 - 100; i++) {
            pump(10);
        }
        CHECK("a transfer that never answers is not completed before its deadline",
              block.completions == 0);
        dev.vanish_at = 0;
        for (i = 0; i < 300 && block.completions == 0; i++) {
            pump(10);
        }
        CHECK("and not at its deadline either, before recovery is attempted", dev.resets == 1);
        CHECK("and the read is sent again when recovery ends",
              block.completions == 1 && block.last_status == 0 && dev.sent == 1);
    }

    /* A transfer that never answers, then a class reset that never does. */
    model_reset();
    drops = 0;
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.resets = 0;
        dev.vanish_at = 2;   /* the data stage is never answered */
        dev.reset_never = 1; /* nor the class reset that follows */
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < (int)(MSC_SERVE_MS + 2 * MSC_STEP_MS) / 10 && drops == 0; i++) {
            pump(10);
        }
        CHECK("a recovery that never answers refuses the stick with the request kept",
              dev.resets == 1 && block.completions == 0 && drops == 1);
        msc_detach(0, 1);
        close_slot(1);
        msc_release(0);
        CHECK("and the request fails when the core has closed the device",
              block.completions == 1 && block.last_status == -EIO);
        dev.vanish_at = 0;
        dev.reset_never = 0;
    }

    /* Tags go up across sticks and attaches. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        uint32_t first_tag;
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        first_tag = dev.last_tag;
        msc_detach(0, 1);
        close_slot(1);
        msc_release(0);
        dev.attached = 1;
        CHECK("a second stick is taken on the same handle",
              msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
        CHECK("and comes up", run_until_settled(200));
        CHECK("and its first command's tag is past every tag the first stick used",
              dev.last_tag > first_tag);
    }

    /* A class request the stick stalls halts the control endpoint. */
    model_reset();
    dev.stall_max_lun = 1;
    orders = 0;
    CHECK("a stick that stalls Get Max LUN is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    CHECK("with its control endpoint moved on before its first command",
          orders >= 2 && order[0] == ORDER_CLEAR + EP_CONTROL && order[1] == ORDER_WRAPPER);

    /* A stalled data stage under a wrapper claiming no residue. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 2, page);
        int i;

        block.completions = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and completes", block.completions == 1 && block.last_status == 0);
        r = make_request(0, 4, 2, page);
        block.completions = 0;
        dev.stall_stage = 2;
        dev.stall_times = 1;
        CHECK("a second read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 60 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("whose stalled data stage under a wrapper claiming no residue has it sent again",
              block.completions == 1 && block.last_status == 0 && dev.sent == 3 &&
                  page[0] == dev.medium[4 * SECTOR]);
    }

    /* A bring-up command whose data transfer the controller keeps. */
    model_reset();
    keep_data_td = 1;
    orders = 0;
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(400));
    CHECK("with each unretired transfer's endpoint stopped before the next wrapper",
          orders >= 3 && order[0] == ORDER_WRAPPER && order[1] == ORDER_QUIESCE + EP_IN &&
              order[2] == ORDER_WRAPPER && pages_reused == 0);
    keep_data_td = 0;

    /* A record kept after its slot was given back. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        struct usb_completion next;

        block.completions = 0;
        dev.vanish_at = 2;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        msc_detach(0, 1);
        close_slot(1);
        CHECK("the record is kept for the disk layer", msc_block_device(0) != 0);
        next.hc = 0;
        next.device = 1;
        next.endpoint = EP_CONTROL;
        next.status = USB_XFER_OK;
        next.length = 8;
        next.residual = 0;
        next.generation = 1;
        CHECK("and a completion naming its slot is not taken", msc_completion(&next) == 0);
        msc_release(0);
        dev.vanish_at = 0;
    }

    /* A wrapper that never answers, and the stop of bulk IN refused. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.vanish_at = 1;
        quiesce_answer_for[EP_IN] = -1;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && drops == 0; i++) {
            pump(MSC_STEP_MS / 2);
        }
        CHECK("a stop refused after a wrapper never answered hands the stick to the core",
              drops == 1 && !msc_ready(0) && block.completions == 0);
        msc_detach(0, 1);
        close_slot(1);
        msc_release(0);
        CHECK("and the request fails at the close", block.completions == 1);
        dev.vanish_at = 0;
    }

    /* A class reset the stick stalls. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.phase_error = 1;
        dev.reset_stalls = 1;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 60 && drops == 0; i++) {
            pump(1);
        }
        CHECK("a class reset the stick stalls refuses the stick to the core",
              dev.resets == 1 && drops == 1 && !msc_ready(0) && dev.dev_clears == 0);
        dev.reset_stalls = 0;
    }

    /* A device that will not clear its halt: the same. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.phase_error = 1;
        dev.devclear_stalls = 1;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 60 && drops == 0; i++) {
            pump(1);
        }
        CHECK("a device that stalls the clear of its halt is refused to the core",
              dev.resets == 1 && dev.dev_clears == 1 && drops == 1 && !msc_ready(0));
        dev.devclear_stalls = 0;
    }

    /* ---- the request's pages while the controller can reach them ---- */

    /* A stick pulled with a read's data stage in flight. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);

        block.completions = 0;
        dev.vanish_at = 2;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        CHECK("and its data stage is in flight", sticks[0].stage == STAGE_DATA && sticks[0].owned);
        msc_detach(0, 1);
        CHECK("pulled during the data stage, the request is not completed",
              block.completions == 0 && departures == 1);
        msc_release(0);
        CHECK("the disk layer's release keeps the record",
              msc_block_device(0) != 0 && block.completions == 0);
        close_slot(1);
        CHECK("the slot given back fails the request",
              block.completions == 1 && block.last_status == -EIO);
        CHECK("and reclaims the record once", msc_block_device(0) == 0 && msc_count() == 0);
        CHECK("with no page touched while a transfer named it", pages_reused == 0);
    }
    /* The other order: the slot given back first, the disk layer after. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);

        block.completions = 0;
        dev.vanish_at = 2;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        msc_detach(0, 1);
        close_slot(1);
        CHECK("the slot given back fails the request",
              block.completions == 1 && block.last_status == -EIO);
        CHECK("and keeps the record for the disk layer", msc_block_device(0) != 0);
        msc_release(0);
        CHECK("which reclaims it", msc_block_device(0) == 0);
        CHECK("with no page touched while a transfer named it", pages_reused == 0);
    }
    /* Pulled during the command wrapper, then during the status wrapper. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);

        block.completions = 0;
        dev.vanish_at = 1;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        CHECK("and its wrapper is in flight", sticks[0].stage == STAGE_CBW && !sticks[0].owned);
        msc_detach(0, 1);
        CHECK("pulled during the command wrapper, the request fails at the pull",
              block.completions == 1 && block.last_status == -EIO && pages_reused == 0);
        close_slot(1);
        msc_release(0);
    }
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);

        block.completions = 0;
        dev.vanish_at = 3;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        pump(1);
        CHECK("and its status wrapper is in flight",
              sticks[0].stage == STAGE_CSW && sticks[0].owned);
        msc_detach(0, 1);
        CHECK("pulled during the status wrapper, the request is not completed",
              block.completions == 0);
        close_slot(1);
        CHECK("until the slot is given back", block.completions == 1 && block.last_status == -EIO);
        msc_release(0);
        CHECK("and the record goes with the disk layer's release", msc_block_device(0) == 0);
    }

    /* A Disable Slot never answered. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int i;

        block.completions = 0;
        dev.vanish_at = 2;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        msc_detach(0, 1);
        msc_release(0);
        for (i = 0; i < 50; i++) {
            pump(MSC_STEP_MS);
        }
        CHECK("with the slot never given back, the request is never completed",
              block.completions == 0);
        CHECK("and the record is kept", msc_block_device(0) != 0 && waits_logged == 1);
        CHECK("and a second stick takes another slot",
              msc_attach(0, 2, 0, EP_IN, EP_OUT) == 0 && msc_block_device(0) != 0);
        close_slot(1);
        CHECK("the slot given back at last fails the request and frees the record",
              block.completions == 1 && msc_block_device(0) == 0);
    }

    /* A data stage that never answers: the order of the recovery. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int want[12] = {ORDER_WRAPPER,        ORDER_QUIESCE + EP_IN,   ORDER_QUIESCE + EP_OUT,
                        ORDER_RESET,          ORDER_CLEAR + EP_IN,     ORDER_DEVCLEAR + EP_IN,
                        ORDER_CLEAR + EP_OUT, ORDER_DEVCLEAR + EP_OUT, ORDER_WRAPPER,
                        ORDER_WRAPPER,        ORDER_WRAPPER,           ORDER_WRAPPER};
        int i;

        block.completions = 0;
        dev.vanish_at = 2;
        dev.back_at_reset = 1;
        orders = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 80 && block.completions == 0; i++) {
            pump(MSC_STEP_MS / 2);
        }
        CHECK("a read whose data stage never answers is sent again",
              block.completions == 1 && block.last_status == 0);
        CHECK("after both endpoints were stopped, then the reset, then each clear on the "
              "controller and on the device, then the sense command and the two that ask for "
              "the medium",
              order_is(want, 12));
        CHECK("and the request was completed after all of them", completions_at_reset == 0);
        CHECK("and the stick still serves", msc_ready(0));
        CHECK("with no page touched while a transfer named it", pages_reused == 0);
        CHECK("and nothing handed to the core", drops == 0);
    }
    /* Each refusal on that path, and a stop never answered. */
    {
        int which;

        for (which = 0; which < 3; which++) {
            struct block_request *r;
            int i;

            model_reset();
            CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
            CHECK("and comes up", run_until_settled(200));
            r = make_request(0, 0, 1, page);
            block.completions = 0;
            dev.vanish_at = 2;
            if (which == 0) {
                quiesce_answer_for[EP_IN] = -1;
            } else if (which == 1) {
                quiesce_answer_for[EP_OUT] = -1;
            } else {
                quiesce_answer_for[EP_OUT] = 0;
            }
            CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
            for (i = 0; i < 40 && drops == 0; i++) {
                pump(MSC_STEP_MS / 2);
            }
            CHECK("a stop refused or never answered refuses the stick",
                  drops == 1 && !msc_ready(0) && dev.resets == 0);
            CHECK("with the request uncompleted", block.completions == 0);
            CHECK("and the record kept", msc_block_device(0) != 0 && sticks[0].owned);
            msc_detach(0, 1);
            close_slot(1);
            msc_release(0);
            CHECK("until the core has closed the device",
                  block.completions == 1 && block.last_status == -EIO && msc_block_device(0) == 0 &&
                      pages_reused == 0);
        }
    }
    /* A clear refused after the reset, and the recovery's deadline. */
    {
        int which;

        for (which = 0; which < 2; which++) {
            struct block_request *r;
            int i;

            model_reset();
            CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
            CHECK("and comes up", run_until_settled(200));
            r = make_request(0, 0, 1, page);
            block.completions = 0;
            dev.vanish_at = 2;
            if (which == 0) {
                clear_answer = -1;
            } else {
                dev.reset_never = 1;
            }
            CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
            for (i = 0; i < 40 && drops == 0; i++) {
                pump(MSC_STEP_MS / 2);
            }
            CHECK("a clear refused, or a recovery that never finishes, refuses the stick",
                  drops == 1 && !msc_ready(0) && dev.resets == 1);
            CHECK("with the request uncompleted and the record kept",
                  block.completions == 0 && msc_block_device(0) != 0 && quiesces == 2);
            msc_detach(0, 1);
            close_slot(1);
            msc_release(0);
            CHECK("until the core has closed the device",
                  block.completions == 1 && block.last_status == -EIO && msc_block_device(0) == 0 &&
                      pages_reused == 0);
            dev.reset_never = 0;
        }
    }

    /* The status wrapper against the data stage. */
    short_data_rows();
    /* A wrapper over a data record the controller has not retired. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 2, page);
        /* The second try's record is kept unretired too. */
        int want[5] = {ORDER_WRAPPER, ORDER_QUIESCE + EP_IN, ORDER_WRAPPER, ORDER_QUIESCE + EP_IN,
                       ORDER_WRAPPER};
        int i;

        block.completions = 0;
        dev.residue = 100;
        keep_data_td = 1;
        orders = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a short read over an unretired record is sent again",
              block.completions == 1 && block.last_status == 0);
        CHECK("with its endpoint stopped first",
              quiesces == 2 && quiesce_order[0] == EP_IN && pages_reused == 0);
        keep_data_td = 0;
        r = make_request(0, 4, 1, page);
        block.completions = 0;
        CHECK("the next read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("and completes", block.completions == 1 && block.last_status == 0);
        CHECK("with its wrapper sent after the stop", order_is(want, 5));
    }
    /* A failed wrapper over such a record, then REQUEST SENSE. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        /* The sense command's data record is kept unretired too. */
        int want[4] = {ORDER_WRAPPER, ORDER_QUIESCE + EP_IN, ORDER_WRAPPER, ORDER_QUIESCE + EP_IN};
        int i;

        block.completions = 0;
        dev.fail_next_data = 1;
        dev.sense_key = 0x03; /* a sector that cannot be read: the request fails */
        dev.sense_asc = 0x11;
        keep_data_td = 1;
        orders = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 40 && block.completions == 0; i++) {
            pump(1);
        }
        CHECK("a read the stick failed over an unretired record fails",
              block.completions == 1 && block.last_status == -EIO);
        CHECK("after the stop, then the sense command",
              order_is(want, 4) && dev.senses == 1 && pages_reused == 0);
    }
    /* The status wrapper's own transfer outstanding at a timeout. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        int want[12] = {ORDER_WRAPPER,        ORDER_QUIESCE + EP_IN,   ORDER_QUIESCE + EP_OUT,
                        ORDER_RESET,          ORDER_CLEAR + EP_IN,     ORDER_DEVCLEAR + EP_IN,
                        ORDER_CLEAR + EP_OUT, ORDER_DEVCLEAR + EP_OUT, ORDER_WRAPPER,
                        ORDER_WRAPPER,        ORDER_WRAPPER,           ORDER_WRAPPER};
        int i;

        block.completions = 0;
        dev.vanish_at = 3;
        dev.back_at_reset = 1;
        orders = 0;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 80 && block.completions == 0; i++) {
            pump(MSC_STEP_MS / 2);
        }
        CHECK("a read whose status wrapper never answers is sent again after the recovery",
              block.completions == 1 && block.last_status == 0 && order_is(want, 12) &&
                  msc_ready(0) && pages_reused == 0);
    }
    /* A completion delivered twice, or with an earlier stage's generation. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        struct usb_completion again;
        int i;

        block.completions = 0;
        dev.vanish_at = 3;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        for (i = 0; i < 10 && sticks[0].stage != STAGE_CSW; i++) {
            pump(1);
        }
        CHECK("and waits for its status wrapper", sticks[0].stage == STAGE_CSW);
        again.hc = 0;
        again.device = 1;
        again.endpoint = EP_IN;
        again.status = USB_XFER_OK;
        again.length = SECTOR;
        again.residual = 0;
        again.generation = sticks[0].data_gen;
        CHECK("the data stage's completion delivered again is taken", msc_completion(&again) == 1);
        CHECK("and moves nothing, though it is on the wrapper's endpoint",
              sticks[0].stage == STAGE_CSW && sticks[0].recover == RECOVER_NONE &&
                  block.completions == 0);
    }

    /* A completion after the stick has gone, and one after its reuse. */
    model_reset();
    CHECK("a stick is taken", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
    CHECK("and comes up", run_until_settled(200));
    {
        struct block_request *r = make_request(0, 0, 1, page);
        struct usb_completion old;
        int i;

        block.completions = 0;
        dev.vanish_at = 2;
        CHECK("a read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        old.hc = 0;
        old.device = 1;
        old.endpoint = EP_IN;
        old.status = USB_XFER_OK;
        old.length = SECTOR;
        old.residual = 0;
        old.generation = sticks[0].data_gen;
        msc_detach(0, 1);
        CHECK("a completion for a stick that has gone is taken", msc_completion(&old) == 1);
        CHECK("and completes nothing", block.completions == 0 && pages_reused == 0);
        close_slot(1);
        msc_release(0);
        CHECK("the slot goes back", msc_block_device(0) == 0 && block.completions == 1);
        /* The same handle, the same bring-up, the same request. */
        dev.attached = 1;
        dev.vanish_at = 0;
        CHECK("a new stick is taken on the same handle", msc_attach(0, 1, 0, EP_IN, EP_OUT) == 0);
        CHECK("and comes up", run_until_settled(200));
        r = make_request(0, 0, 1, page);
        block.completions = 0;
        dev.vanish_at = 2;
        CHECK("its read is taken", msc_block_device(0)->submit(msc_block_device(0), r) == 0);
        pump(1);
        pump(1);
        CHECK("and its data stage is in flight", sticks[0].stage == STAGE_DATA);
        CHECK("the old stick's completion is taken", msc_completion(&old) == 1);
        CHECK("and moves the new stick's command nowhere",
              sticks[0].stage == STAGE_DATA && block.completions == 0);
        dev.vanish_at = 0;
    }

    initialization_deadline();

    if (fails == 0) {
        printf("msc_hosttest: OK\n");
        return 0;
    }
    printf("msc_hosttest: %d failure(s)\n", fails);
    return 1;
}

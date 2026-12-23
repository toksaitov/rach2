#ifndef _I8042_H_
#define _I8042_H_

/*
 * i8042.h: the 8042 keyboard and mouse controller's ports and the waits
 * around a write, which the keyboard's driver (ps2kbd.c) and the mouse's
 * (ps2mouse.c) share.
 */

#include "../../lib/kint.h"

/* The data port, where a byte from either device waits and a byte for the
 * keyboard goes; the status port, read; the command port, the same address
 * written. */
#define PS2_DATA_PORT   0x60
#define PS2_STATUS_PORT 0x64
#define PS2_CMD_PORT    0x64

/* The controller's commands that read and write its configuration byte,
 * which follows on the data port, and the byte's bit that has the
 * controller translate the keyboard's set 2 into set 1. */
#define PS2_CMD_READ_CONFIG  0x20
#define PS2_CMD_WRITE_CONFIG 0x60
#define PS2_CONFIG_TRANSLATE 0x40

/* The controller's command that sends the next byte on the data port to the
 * mouse. */
#define PS2_CMD_WRITE_MOUSE 0xD4

/* The status register's bits. A controller that is not there reads 0xFF. */
#define PS2_STATUS_OUTPUT_FULL 0x01 /* a byte waits in the data port */
#define PS2_STATUS_INPUT_FULL  0x02 /* the controller has not taken the last write */
#define PS2_STATUS_MOUSE_DATA  0x20 /* the waiting byte is the mouse's */

/* How many times a wait of the controller reads its status before it gives
 * up, and the wait between two reads, in microseconds: Linux's
 * I8042_CTL_TIMEOUT and the udelay(50) of i8042_wait_read and
 * i8042_wait_write. Under a hypervisor each read is an exit, so the wait
 * between them keeps a wait the controller does not end to 10001 exits and
 * half a second; and the most time such a wait takes, less the reads. */
#define PS2_TIMEOUT    10000
#define PS2_POLL_US    50u
#define PS2_TIMEOUT_US (PS2_TIMEOUT * PS2_POLL_US)

/**
 * Wait until the controller's input buffer is empty, ready for a byte, as
 * Linux's i8042_wait_write: the status read, then PS2_POLL_US, at most
 * PS2_TIMEOUT times. Returns 0 when it is, -1 when the wait is over. For
 * the bring-up, which runs with interrupts off and may wait, and a run of
 * the mouse's commands.
 */
int ps2_wait_input(void);

/**
 * Wait until the controller's output buffer has a byte, of either device,
 * as Linux's i8042_wait_read waits: the status read, then PS2_POLL_US, at
 * most PS2_TIMEOUT times. Returns 0 when it has, -1 when the wait is over.
 */
int ps2_wait_output(void);

/** Write `cmd` to the controller's command port once its input buffer is
 * empty. Returns 0, or -1 when the buffer never empties. */
int ps2_send_command(uint8_t cmd);

/**
 * Write `config` as the controller's configuration byte: WRITE_CONFIG, and
 * the byte once the controller has taken the command. Returns 0, or -1
 * when the controller does not take the command or the byte in time. A
 * controller that takes the command late takes the next byte written to
 * the data port for its configuration, so a caller in the controller's
 * setup fails the setup (`i8042_fail`) and writes nothing more, as Linux's
 * i8042_probe fails. The caller keeps interrupts off.
 */
int ps2_write_config(uint8_t config);

/**
 * Read the controller's configuration byte as Linux's i8042_controller_init
 * reads it: the bytes waiting in the output buffer drained first, at most 16
 * of them, then READ_CONFIG until two reads in a row agree, 50 us apart and
 * at most 10 reads. A key or mouse byte that arrives after the drain answers
 * one read and leaves the controller's byte for the next, so those two
 * reads disagree and the reads go on; the last READ_CONFIG's answer is then
 * still to come. The agreed byte is written back, as Linux's setup writes
 * its CTR, and once the controller has taken it, and so has answered every
 * READ_CONFIG, the bytes left are drained again, as Linux's i8042_flush ends
 * its setup, so that no handler takes one for a device's byte.
 * Returns the byte, or -1 when no controller answers, a read times out, no
 * two reads agree or the write-back times out: then the controller's setup
 * has failed (`i8042_failed`), logged with Linux's messages, and neither
 * port may be bound, as Linux's i8042_probe fails with EIO. Returns -1
 * without touching the controller once its setup has failed. The caller
 * keeps interrupts off, so that no handler takes the byte.
 */
int ps2_read_config(void);

/** Mark the controller's setup failed, as `ps2_read_config` does, for a
 * timeout of a configuration read or write in a port's setup. */
void i8042_fail(void);

/** Whether the controller's setup has failed: then no port is bound, IRQ
 * 1 and IRQ 12 stay masked, and nothing more is written to it. */
int i8042_failed(void);

/**
 * Write `byte` to the keyboard, on the controller's first port, only when
 * the input buffer is empty now: it does not wait for the buffer, so a timer or
 * interrupt handler may call it. Returns 0 when the byte went out, and -1 when
 * the buffer was full or no controller answers, for the caller to try again.
 */
int ps2_kbd_write(uint8_t byte);

/**
 * Write `byte` to the mouse, on the controller's second port: the command that
 * sends the next byte there and the byte, with nothing for the keyboard
 * between, each once the controller has taken the write before. Returns 0, or
 * -1 when the input buffer never empties. Any context; it may wait as
 * `ps2_wait_input` does, with interrupts off.
 */
int ps2_aux_write(uint8_t byte);

/* The 8042's ports: the keyboard's and the auxiliary device's. */
#define I8042_KBD_PORT 0
#define I8042_AUX_PORT 1

/* The most bytes of a port's firmware ID, with its NUL, as Linux's serio
 * keeps it. */
#define I8042_FIRMWARE_ID_MAX 128

/**
 * Take an ACPI device's IDs, its _HID and then each _CID, as Linux's i8042
 * PNP driver takes the PNP device that pnpacpi makes of it: only the IDs of
 * three capitals and four hexadecimal digits count, with those digits in
 * lower case and the first such ID once. When one of them is the
 * keyboard's or the PS/2 mouse's, as Linux's `pnp_kbd_devids` and
 * `pnp_aux_devids` list them, that port's firmware ID becomes "PNP:" and
 * each, as Linux's `i8042_pnp_id_to_string` writes it, the last device
 * found winning. Returns the port, or -1 when the device is neither. Called
 * while ACPICA walks its devices, in process context.
 */
int i8042_pnp_device(const char *const *ids, int n);

/** The firmware ID of `port`, I8042_*_PORT, as Linux's serio has it in
 * `firmware_id`: "PNP: LEN0036 PNP0f13" or the like, or "" when ACPI
 * named no device for it. */
const char *i8042_firmware_id(int port);

/**
 * Whether one of the IDs in the firmware ID of `port` is in `table`, which a
 * NULL ends, compared without case, as Linux's `psmouse_matches_pnp_id`:
 * 1 or 0, and 0 for a port with no firmware ID.
 */
int i8042_matches_pnp_id(int port, const char *const *table);

#endif /* _I8042_H_ */

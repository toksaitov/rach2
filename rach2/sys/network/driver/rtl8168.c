/*
 * rtl8168.c: the driver of one RTL8168GU, ported from a pinned reference.
 *
 * QEMU does not emulate the chip, so this file follows Linux v6.16 (commit
 * 038d61fd642278bab63ee8ef722c50d10ab01e8f),
 * drivers/net/ethernet/realtek/r8169_main.c and r8169_phy_config.c, for the
 * version that file calls RTL_GIGA_MAC_VER_42, and each sequence below names
 * the reference function it was taken from. What the reference does through
 * phylib and a firmware file, this does directly and without firmware. The
 * card's messages and the looks of a timer schedule a bounded poll in a kernel
 * thread; the looks serve it directly before the thread starts. The driver
 * has one card and keeps it in this file's statics: the `dev` every
 * operation is given is NULL and ignored.
 *
 * Two deliberate departures from the reference, stated here because neither
 * shows in the sequences:
 *
 * - The link state is read from PHYstatus (0x6c). The reference defines that
 *   register and its bits and never reads it, because phylib reaches the PHY
 *   over MDIO instead. A kernel with no phylib has no such path, so this
 *   driver reads the MAC's own summary of the link, a documented register
 *   the reference does not use.
 * - The PHY is powered up here. The reference suspends the PHY at the end of
 *   its probe and lets phy_resume wake it when the interface is opened; with
 *   no phylib nothing would clear BMCR's power-down bit, and the MAC would be
 *   configured and silent.
 *
 * All register access goes through an indirection (`io`) so the host test
 * can drive the whole bring-up against a software model of the chip; the
 * kernel's binding is plain MMIO on the mapped window.
 *
 * This file derives from the Linux kernel's r8169 driver, r8169_main.c and
 * r8169_phy_config.c of v6.16, which are under the GNU General Public
 * License, version 2 only, and it keeps that license (COPYING).
 */

#include "../../svctimer.h"
#include "../../klog.h"
#include "../../lib/kstring.h"
#include "rtl8168.h"
#include "../net.h"
#include "../ethernet/ethernet.h"
#include "../../serial.h"
#include "../../timer.h"
#include "../../udelay.h"
#include "../../pci.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/pressure.h"
#include "../../irq.h"
#include "../../lib/spinlock.h"
#include "../../panic.h"
#include "../../proc/sched.h"
#include "../../proc/wait_queue.h"

/* Register access, behind an indirection the host test can replace. */

/**
 * The chip's register window and the short waits its handshakes need.
 *
 * `udelay` waits at least as long as asked: each use below is a poll
 * interval or a settle time the reference gives to fsleep or udelay, and
 * waiting longer than asked is always safe. The kernel's binding is
 * `k_udelay`, which measures against a hardware counter; a counted loop
 * cannot promise a duration on a processor whose speed the kernel never
 * learns, and a settle time that comes up short leaves this chip half
 * configured.
 */
struct r8168_io {
    uint8_t (*r8)(uint32_t off);
    uint16_t (*r16)(uint32_t off);
    uint32_t (*r32)(uint32_t off);
    void (*w8)(uint32_t off, uint8_t value);
    void (*w16)(uint32_t off, uint16_t value);
    void (*w32)(uint32_t off, uint32_t value);
    void (*udelay)(uint32_t usec);
};

/* The mapped window, or 0 before it is mapped; the kernel's accessors read
 * and write through it. */
static uintptr_t r8168_mmio;

/* The window a bring-up mapped and the address it maps, kept so that a
 * second bring-up of the card at the same address maps nothing new; one
 * at an address the BAR left is unmapped. */
static uintptr_t r8168_window;
static uint64_t r8168_window_at;

/** The 256 bytes of the card's window at `addr`, mapped now or by an
 * earlier bring-up at the same address; 0 when it would not map. Called
 * with the card stopped, so that nothing reads the window it replaces. */
static uintptr_t r8168_window_map(uint64_t addr)
{
    if (r8168_window != 0 && r8168_window_at != addr) {
        mmio_unmap(r8168_window, 256);
        r8168_window = 0;
    }
    if (r8168_window == 0) {
        uintptr_t mapped = map_mmio((uintptr_t)addr, 256);

        if (mapped == 0) {
            return 0;
        }
        r8168_window = mapped;
        r8168_window_at = addr;
    }
    return r8168_window;
}

/** Read the byte register at `off` of the window. */
static uint8_t mmio_r8(uint32_t off)
{
    return mmio_read8(r8168_mmio + off);
}

/** Read the 16-bit register at `off` of the window. */
static uint16_t mmio_r16(uint32_t off)
{
    return mmio_read16(r8168_mmio + off);
}

/** Read the 32-bit register at `off` of the window. */
static uint32_t mmio_r32(uint32_t off)
{
    return mmio_read32(r8168_mmio + off);
}

/** Write the byte register at `off` of the window. */
static void mmio_w8(uint32_t off, uint8_t value)
{
    mmio_write8(r8168_mmio + off, value);
}

/** Write the 16-bit register at `off` of the window. */
static void mmio_w16(uint32_t off, uint16_t value)
{
    mmio_write16(r8168_mmio + off, value);
}

/** Write the 32-bit register at `off` of the window. */
static void mmio_w32(uint32_t off, uint32_t value)
{
    mmio_write32(r8168_mmio + off, value);
}

static const struct r8168_io mmio_io = {mmio_r8,  mmio_r16, mmio_r32, mmio_w8,
                                        mmio_w16, mmio_w32, k_udelay};

/* The binding the driver uses. The host test points this at its model. */
static const struct r8168_io *io = &mmio_io;

/* Driver state. */

static pci_device_t r8168_pci;
/* The chip's revision, TxConfig's bits from 20 up under R8168_XID_MASK; 0
 * until the window answers. */
static uint32_t r8168_xid;
/* The CPlusCmd bits kept from the power-on value (R8168_CPCMD_MASK), which
 * the start writes back. */
static uint16_t r8168_cp_cmd;
/* The reason the last bring-up that found no card or failed gave. */
static const char *r8168_err = "no RTL8168 present";
/* Set once the start has finished; transmit, the service routine and the
 * tally commands do nothing without it. */
static int r8168_up;
/* Serializes runtime ring and interrupt state. The bracket and `net_link_lock`
 * (net.h) precede this lock when both are needed. No call into the network
 * stack holds it. */
static struct spinlock r8168_lock = SPINLOCK_INIT_NAMED("rtl8168");
static uint32_t r8168_generation; /* incremented before stopping a card */
static volatile int r8168_pending;
static int r8168_from_look;
static int r8168_threaded;
static wait_queue_t r8168_wq;
static void r8168_log_link(void);

/* The PHY page base the MDIO shim is on, the reference's tp->ocp_base. */
#define R8168_OCP_STD_PHY_BASE 0xa400
static uint32_t r8168_ocp_base = R8168_OCP_STD_PHY_BASE;

/* What the detail lines report: frames received, those the chip reported an
 * error on, those dropped as split or of a bad length, frames sent, and
 * those dropped for a ring that stayed full. */
static uint32_t r8168_rx_packets;
static uint32_t r8168_rx_errors;
static uint32_t r8168_rx_dropped;
static uint32_t r8168_tx_packets;
static uint32_t r8168_tx_stalls;

/* The card's messages: the vector they arrive on, or -1 while the driver is
 * polled; how many arrived; how many found nothing to do; and how many storms
 * there were, runs of R8168_STORM_ENTRIES entries that found a source the
 * acknowledgement does not clear, after which the sources stay masked and
 * the looks alone request polls. */
static int r8168_msi_vector = -1;
static void r8168_interrupts_enable(void);
static uint32_t r8168_msi_entries;
static uint32_t r8168_msi_idle;
static uint32_t r8168_msi_deferred;  /* polls that exhausted their budget */
static uint32_t r8168_txerr_reports; /* status words with the transmit error source set */
static uint32_t r8168_rxerr_reports; /* status words with the receive error source set */
static uint32_t r8168_msi_storms;
static uint32_t r8168_msi_stuck; /* entries in a row: status left set, no work */
static uint32_t r8168_look_work; /* frames polled on a look's request with MSI on */
/* Set when a look found a frame or a source of R8168_INTR_ENABLED that no
 * message had announced, and cleared by the next message; under
 * `r8168_lock`. */
static int r8168_missed;
static void r8168_look(void);
static void r8168_look_next(void);
static struct svc_timer r8168_timer = NET_TIMER_INIT(r8168_look);

/*
 * The rings and their buffers, in .bss, which this kernel's image places
 * below the 64 MiB window's top and so below 4 GiB: what goes into a
 * descriptor is the physical address of the array, `virt_to_phys` of it,
 * with the high half 0. The rings are 256-byte aligned as the reference
 * requires.
 *
 * The rings are volatile and the buffers are not, the same distinction
 * e1000.c draws: the chip writes ownership back into a descriptor while this
 * driver is reading it, and an ownership bit the compiler kept in a register
 * would be a wait that never ends. The kernel builds this file without
 * optimization, where that cannot happen, but the host model builds the same
 * file at -O1, so the type states the sharing whatever the flags. A buffer
 * is read only after its descriptor changed hands, so making the buffers
 * volatile would slow every copy to no purpose.
 *
 * The buffers, and their physical addresses, are made once a card of the
 * GU family is found (`r8168_bufs_make`), as Linux's rtl_open allocates its
 * receive buffers, so that a machine without the card keeps none of the
 * four megabytes: each receive buffer is four consecutive frames of its own, as
 * Linux takes one of order 2, and the transmit buffers lie
 * R8168_TX_PER_PAGE to a page of their own, so that no run of frames is
 * needed for them. A bring-up that fails gives them back once the card's
 * DMA has ended (`rtl8168_stop`).
 */
static volatile struct r8168_desc r8168_tx_ring[R8168_TX_RING] __attribute__((aligned(256)));
static volatile struct r8168_desc r8168_rx_ring[R8168_RX_RING] __attribute__((aligned(256)));
static uint8_t *r8168_rx_buf[R8168_RX_RING];
static uint8_t *r8168_tx_buf[R8168_TX_RING];
static uintptr_t r8168_rx_phys[R8168_RX_RING], r8168_tx_phys[R8168_TX_RING];

#define R8168_RX_PAGES    ((R8168_RX_BUF_SIZE + 1 + PAGE_SIZE - 1) / PAGE_SIZE)
#define R8168_TX_STRIDE   ((R8168_FRAME_MAX + 7) & ~7)
#define R8168_TX_PER_PAGE (PAGE_SIZE / R8168_TX_STRIDE)
/* The block the chip writes its tally counters into on request. */
static struct r8168_counters r8168_counters __attribute__((aligned(64)));
static int r8168_counters_command(uint32_t command);

/* The counts of transmit descriptors filled and reclaimed, and of receive
 * descriptors taken, since the rings were last set up; a descriptor's index
 * is its count modulo the ring's size. */
static uint32_t r8168_tx_head;
static uint32_t r8168_tx_tail;
static uint32_t r8168_rx_cur;

/* Bounded polling, the reference's rtl_loop_wait. */

/**
 * Read the 32-bit register `reg` up to `n` times, `usec` apart, until every
 * bit of `mask` is set, when `high` is nonzero, or clear, when it is zero.
 *
 * The condition is every bit of the mask and not any of them, as the
 * reference's conditions are, which is the only reading that is right for a
 * mask of more than one bit: the FIFO drain waits on two bits, and one FIFO
 * empty while the other still has data is not a drained chip. The condition
 * is checked before the first wait, as in the reference, so a handshake
 * already complete costs nothing.
 *
 * @return 1 when the condition held, 0 when it never did; the caller fails
 *         the bring-up, or, in `rtl8168_stop`, goes on to clear bus
 *         mastering.
 */
static int r8168_wait32(uint32_t reg, uint32_t mask, int high, uint32_t usec, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        uint32_t v = io->r32(reg) & mask;
        int now = (v == (high ? mask : 0u)) ? 1 : 0;

        if (now) {
            return 1;
        }
        io->udelay(usec);
    }
    return 0;
}

/** As r8168_wait32, over an 8-bit register. */
static int r8168_wait8(uint32_t reg, uint8_t mask, int high, uint32_t usec, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        uint8_t v = (uint8_t)(io->r8(reg) & mask);
        int now = (v == (high ? mask : 0)) ? 1 : 0;

        if (now) {
            return 1;
        }
        io->udelay(usec);
    }
    return 0;
}

/* The indirect-access windows. */

/**
 * Read the ERI dword at `addr` (reference: rtl_eri_read); `*ok` is 1, or 0
 * on a timeout, when the value is 0.
 *
 * A timeout is reported apart from the value: the reference returns ~0 on a
 * timeout and its read-modify-write helpers write that back to the chip,
 * which puts 0xffffffff in a configuration register. This port refuses
 * instead.
 */
static uint32_t r8168_eri_read(uint32_t addr, int *ok)
{
    io->w32(R8168_ERIAR, R8168_ERIAR_MASK_1111 | addr);
    if (!r8168_wait32(R8168_ERIAR, R8168_ERIAR_FLAG, 1, 100, 100)) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return io->r32(R8168_ERIDR);
}

/** Write `value` to the ERI dword at `addr` under the byte `mask`
 * (rtl_eri_write): 1, or 0 on a timeout. */
static int r8168_eri_write(uint32_t addr, uint32_t mask, uint32_t value)
{
    io->w32(R8168_ERIDR, value);
    io->w32(R8168_ERIAR, R8168_ERIAR_WRITE | mask | addr);
    return r8168_wait32(R8168_ERIAR, R8168_ERIAR_FLAG, 0, 100, 100);
}

/** Clear `clear` and set `set` in the ERI dword at `addr` (rtl_w0w1_eri):
 * 1, or 0 when the read or the write timed out, which writes nothing. */
static int r8168_eri_rmw(uint32_t addr, uint32_t clear, uint32_t set)
{
    int ok = 0;
    uint32_t v = r8168_eri_read(addr, &ok);

    if (!ok) {
        return 0;
    }
    return r8168_eri_write(addr, R8168_ERIAR_MASK_1111, (v & ~clear) | set);
}

/** Read the MAC-OCP word at `reg` (r8168_mac_ocp_read). No completion poll. */
static uint16_t r8168_mac_ocp_read(uint32_t reg)
{
    io->w32(R8168_OCPDR, reg << 15);
    return (uint16_t)(io->r32(R8168_OCPDR) & 0xffff);
}

/** Write the MAC-OCP word at `reg` (r8168_mac_ocp_write). */
static void r8168_mac_ocp_write(uint32_t reg, uint16_t data)
{
    io->w32(R8168_OCPDR, R8168_OCP_FLAG | (reg << 15) | (uint32_t)data);
}

/** Clear `clear` and set `set` in the MAC-OCP word (r8168_mac_ocp_modify). */
static void r8168_mac_ocp_modify(uint32_t reg, uint16_t clear, uint16_t set)
{
    uint16_t v = r8168_mac_ocp_read(reg);

    r8168_mac_ocp_write(reg, (uint16_t)((v & ~clear) | set));
}

/** Read the PHY-OCP word at `reg` (r8168_phy_ocp_read); `*ok` is 0 on a
 * timeout. */
static uint16_t r8168_phy_ocp_read(uint32_t reg, int *ok)
{
    io->w32(R8168_GPHY_OCP, reg << 15);
    if (!r8168_wait32(R8168_GPHY_OCP, R8168_OCP_FLAG, 1, 25, 10)) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return (uint16_t)(io->r32(R8168_GPHY_OCP) & 0xffff);
}

/** Write the PHY-OCP word at `reg` (r8168_phy_ocp_write): 1, or 0 on a
 * timeout. */
static int r8168_phy_ocp_write(uint32_t reg, uint16_t data)
{
    io->w32(R8168_GPHY_OCP, R8168_OCP_FLAG | (reg << 15) | (uint32_t)data);
    return r8168_wait32(R8168_GPHY_OCP, R8168_OCP_FLAG, 0, 25, 10);
}

/**
 * Select the PHY register page, 0 for the standard one.
 *
 * Register 0x1f never reaches the chip: writing it moves the OCP base that
 * the MII accessors below add, as the reference's `ocp_base` does. Nothing
 * is sent to the chip, so nothing here can fail; the register access that
 * follows can.
 */
static void r8168_mdio_page(uint16_t page)
{
    r8168_ocp_base = page ? ((uint32_t)page << 4) : R8168_OCP_STD_PHY_BASE;
}

/**
 * Write an MII register through the PHY-OCP window (r8168g_mdio_write): 1,
 * or 0 on a timeout. Register 0x1f selects the page (`r8168_mdio_page`).
 *
 * On any page but the standard one the register number is lowered by 0x10,
 * as the reference addresses the paged registers.
 */
static int r8168_mdio_write(uint32_t reg, uint16_t value)
{
    if (reg == 0x1f) {
        r8168_mdio_page(value);
        return 1;
    }
    if (r8168_ocp_base != R8168_OCP_STD_PHY_BASE) {
        reg -= 0x10;
    }
    return r8168_phy_ocp_write(r8168_ocp_base + reg * 2, value);
}

/** Read an MII register through the PHY-OCP window (r8168g_mdio_read);
 * `*ok` is 0 on a timeout. Register 0x1f reads back the page. */
static uint16_t r8168_mdio_read(uint32_t reg, int *ok)
{
    if (reg == 0x1f) {
        *ok = 1;
        return (uint16_t)(r8168_ocp_base == R8168_OCP_STD_PHY_BASE ? 0 : (r8168_ocp_base >> 4));
    }
    if (r8168_ocp_base != R8168_OCP_STD_PHY_BASE) {
        reg -= 0x10;
    }
    return r8168_phy_ocp_read(r8168_ocp_base + reg * 2, ok);
}

/** Read the EPHY word at `reg` (rtl_ephy_read); `*ok` is 0 on a timeout. */
static uint16_t r8168_ephy_read(uint32_t reg, int *ok)
{
    io->w32(R8168_EPHYAR, (reg & 0x1f) << 16);
    if (!r8168_wait32(R8168_EPHYAR, R8168_ERIAR_FLAG, 1, 10, 100)) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return (uint16_t)(io->r32(R8168_EPHYAR) & 0xffff);
}

/**
 * Write the EPHY word at `reg` (rtl_ephy_write): 1, or 0 on a timeout. The
 * wait of 10 microseconds after the poll is the reference's.
 */
static int r8168_ephy_write(uint32_t reg, uint16_t value)
{
    int done;

    io->w32(R8168_EPHYAR, R8168_ERIAR_FLAG | ((reg & 0x1f) << 16) | (uint32_t)value);
    done = r8168_wait32(R8168_EPHYAR, R8168_ERIAR_FLAG, 0, 10, 100);
    io->udelay(10);
    return done;
}

/** Read the CSI dword at `addr` (rtl_csi_read); `*ok` is 0 on a timeout. */
static uint32_t r8168_csi_read(uint32_t addr, int *ok)
{
    io->w32(R8168_CSIAR,
            (addr & 0xfff) | R8168_CSIAR_BYTE_ENABLE | ((uint32_t)r8168_pci.function << 16));
    if (!r8168_wait32(R8168_CSIAR, R8168_CSIAR_FLAG, 1, 10, 100)) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return io->r32(R8168_CSIDR);
}

/** Write the CSI dword at `addr` (rtl_csi_write): 1, or 0 on a timeout. */
static int r8168_csi_write(uint32_t addr, uint32_t value)
{
    io->w32(R8168_CSIDR, value);
    io->w32(R8168_CSIAR, R8168_CSIAR_FLAG | (addr & 0xfff) | R8168_CSIAR_BYTE_ENABLE |
                             ((uint32_t)r8168_pci.function << 16));
    return r8168_wait32(R8168_CSIAR, R8168_CSIAR_FLAG, 0, 10, 100);
}

/* Bring-up. */

/** Unlock the configuration registers (rtl_unlock_config_regs). */
static void r8168_unlock_config(void)
{
    io->w8(R8168_CFG9346, R8168_CFG9346_UNLOCK);
}

/** Lock the configuration registers again (rtl_lock_config_regs). */
static void r8168_lock_config(void)
{
    io->w8(R8168_CFG9346, R8168_CFG9346_LOCK);
}

/** Flush posted writes by reading a register back (rtl_pci_commit). */
static void r8168_pci_commit(void)
{
    (void)io->r8(R8168_CHIPCMD);
}

/** Mask and acknowledge every device interrupt (rtl8169_irq_mask_and_ack). */
static void r8168_irq_mask_and_ack(void)
{
    io->w16(R8168_INTRMASK, 0);
    io->w16(R8168_INTRSTATUS, 0xffff);
}

/**
 * Gate the receiver and wait for both FIFOs to drain (rtl_enable_rxdvgate):
 * 1, or 0 when they did not.
 *
 * The two polls are the reference's rtl_wait_txrx_fifo_empty for this chip
 * version: the transmit FIFO reports empty in TxConfig, the receive side in
 * the MCU register. Both are bounded, so a chip that never drains is
 * reported and not waited on forever.
 */
static int r8168_enable_rxdvgate(void)
{
    io->w32(R8168_MISC, io->r32(R8168_MISC) | R8168_MISC_RXDV_GATED);
    io->udelay(2000);
    if (!r8168_wait32(R8168_TXCONFIG, R8168_TXCFG_EMPTY, 1, 100, 42)) {
        return 0;
    }
    return r8168_wait8(R8168_MCU, R8168_MCU_RXTX_EMPTY, 1, 100, 42);
}

/** Open the receive gate (rtl_disable_rxdvgate); the receiver passes
 * nothing to memory until it is open. */
static void r8168_disable_rxdvgate(void)
{
    io->w32(R8168_MISC, io->r32(R8168_MISC) & ~R8168_MISC_RXDV_GATED);
}

/** Reset the chip and wait for the reset bit to clear (rtl_hw_reset): 1,
 * or 0 when it did not. */
static int r8168_hw_reset(void)
{
    io->w8(R8168_CHIPCMD, R8168_CMD_RESET);
    return r8168_wait8(R8168_CHIPCMD, R8168_CMD_RESET, 0, 100, 100);
}

/**
 * The initialization before the start for this chip version
 * (rtl_hw_init_8168g): 1, or 0 with `r8168_err` set.
 *
 * The out-of-band bit and the two link-list handshakes make this different
 * from an ordinary reset: the firmware, or an operating system that ran
 * before this one, can leave the MAC serving its management engine, and a
 * chip in that state ignores an ordinary bring-up. This sequence takes it
 * back.
 *
 * FIFOs that do not drain are logged and the sequence goes on, as the
 * reference's does: a card taken back from a guest that died in the middle
 * of a transfer has frames it cannot move with bus mastering off, and the
 * reset that follows this sequence empties them.
 */
static int r8168_hw_init_8168g(void)
{
    if (!r8168_enable_rxdvgate()) {
        klog(KLOG_WARN, "rtl8168", "init: the FIFOs did not drain before the reset");
    }

    io->w8(R8168_CHIPCMD,
           (uint8_t)(io->r8(R8168_CHIPCMD) & ~(R8168_CMD_TX_ENB | R8168_CMD_RX_ENB)));
    io->udelay(1000);
    io->w8(R8168_MCU, (uint8_t)(io->r8(R8168_MCU) & ~R8168_MCU_NOW_IS_OOB));

    r8168_mac_ocp_modify(0xe8de, 1u << 14, 0);
    if (!r8168_wait8(R8168_MCU, R8168_MCU_LINK_LIST_RDY, 1, 100, 42)) {
        r8168_err = "the link list did not become ready";
        return 0;
    }
    r8168_mac_ocp_modify(0xe8de, 0, 1u << 15);
    if (!r8168_wait8(R8168_MCU, R8168_MCU_LINK_LIST_RDY, 1, 100, 42)) {
        r8168_err = "the link list did not become ready after sharing";
        return 0;
    }
    return 1;
}

/**
 * Whether `mac` is a usable station address: 1, or 0.
 *
 * The two forms a stale or absent register reads as are all zeroes and an
 * address with the group bit set; neither can be a station's.
 */
static int r8168_mac_valid(const uint8_t *mac)
{
    int i;
    int zero = 1;

    if (mac[0] & 0x01) {
        return 0;
    }
    for (i = 0; i < 6; i++) {
        if (mac[i] != 0) {
            zero = 0;
        }
    }
    return !zero;
}

/**
 * Read the station address the chip was built with.
 *
 * The reference takes the permanent address from the ERI window and uses the
 * MAC registers only when that fails, and the order matters more here than
 * there: an operating system that ran before this kernel, with no power
 * cycle between, may have left any address in the register pair.
 *
 * @return 1 with `mac` filled, 0 when neither source gives a usable address.
 */
static int r8168_read_mac(uint8_t *mac)
{
    int ok = 0;
    uint32_t lo, hi;

    lo = r8168_eri_read(0xe0, &ok);
    if (ok) {
        hi = r8168_eri_read(0xe4, &ok);
        if (ok) {
            mac[0] = (uint8_t)(lo >> 0);
            mac[1] = (uint8_t)(lo >> 8);
            mac[2] = (uint8_t)(lo >> 16);
            mac[3] = (uint8_t)(lo >> 24);
            mac[4] = (uint8_t)(hi >> 0);
            mac[5] = (uint8_t)(hi >> 8);
            if (r8168_mac_valid(mac)) {
                return 1;
            }
        }
    }

    lo = io->r32(R8168_MAC0);
    hi = io->r32(R8168_MAC4);
    mac[0] = (uint8_t)(lo >> 0);
    mac[1] = (uint8_t)(lo >> 8);
    mac[2] = (uint8_t)(lo >> 16);
    mac[3] = (uint8_t)(lo >> 24);
    mac[4] = (uint8_t)(hi >> 0);
    mac[5] = (uint8_t)(hi >> 8);
    return r8168_mac_valid(mac);
}

/**
 * Turn PCIe ASPM, L0s and L1, off at both ends of the link this card is on.
 *
 * The reference asks the PCI layer to disable L1 and says why: on these parts
 * the link state can stop the device and hang the bus. A link has two ends,
 * and clearing the bits in the card alone leaves the state negotiated by the
 * port above it, so the bridge whose secondary bus has the card is found and
 * cleared too. The inventory of the Lenovo G50-70 taken under its earlier
 * operating system shows this card with ASPM enabled, so the bits can be
 * set when this kernel starts.
 *
 * A card with no PCIe capability, or a bridge that cannot be found, is not a
 * failure: a device with no such control cannot be in the state this guards
 * against.
 */
static void r8168_disable_link_state(void)
{
    pci_device_t bridge;
    uint8_t cap;

    cap = pci_find_capability(r8168_pci.bus, r8168_pci.device, r8168_pci.function, PCI_CAP_ID_PCIE);
    if (cap != 0) {
        uint16_t ctl = pci_read_config16(r8168_pci.bus, r8168_pci.device, r8168_pci.function,
                                         (uint8_t)(cap + PCIE_LINK_CONTROL));

        pci_write_config16(r8168_pci.bus, r8168_pci.device, r8168_pci.function,
                           (uint8_t)(cap + PCIE_LINK_CONTROL),
                           (uint16_t)(ctl & ~PCIE_LINK_CTL_ASPM_MASK));
    }

    if (pci_find_bridge_for_bus(r8168_pci.bus, &bridge)) {
        cap = pci_find_capability(bridge.bus, bridge.device, bridge.function, PCI_CAP_ID_PCIE);
        if (cap != 0) {
            uint16_t ctl = pci_read_config16(bridge.bus, bridge.device, bridge.function,
                                             (uint8_t)(cap + PCIE_LINK_CONTROL));

            pci_write_config16(bridge.bus, bridge.device, bridge.function,
                               (uint8_t)(cap + PCIE_LINK_CONTROL),
                               (uint16_t)(ctl & ~PCIE_LINK_CTL_ASPM_MASK));
        }
    }
}

/** Program the station address (rtl_rar_set): two 32-bit writes, with the
 * configuration registers unlocked. */
static void r8168_rar_set(const uint8_t *mac)
{
    uint32_t low = (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) |
                   ((uint32_t)mac[3] << 24);
    uint32_t high = (uint32_t)mac[4] | ((uint32_t)mac[5] << 8);

    r8168_unlock_config();
    io->w32(R8168_MAC4, high);
    r8168_pci_commit();
    io->w32(R8168_MAC0, low);
    r8168_pci_commit();
    r8168_lock_config();
}

/* The EPHY table for this chip version (e_info_8168g_2): register, the bits
 * cleared, the bits set, applied in this order. */
static const uint16_t r8168_ephy_table[][3] = {
    {0x00, 0x0008, 0x0000}, {0x0c, 0x3ff0, 0x0820}, {0x19, 0xffff, 0x7c00},
    {0x1e, 0xffff, 0x20eb}, {0x0d, 0xffff, 0x1666}, {0x00, 0xffff, 0x10a3},
    {0x06, 0xffff, 0xf050}, {0x04, 0x0000, 0x0010}, {0x1d, 0x4000, 0x0000}};

#define R8168_EPHY_ENTRIES ((int)(sizeof(r8168_ephy_table) / sizeof(r8168_ephy_table[0])))

/** Apply the EPHY table (rtl_ephy_init): 1, or 0 when an access timed out,
 * which leaves the rest of the table unapplied. */
static int r8168_ephy_init(void)
{
    int i;

    for (i = 0; i < R8168_EPHY_ENTRIES; i++) {
        int ok = 0;
        uint16_t v = r8168_ephy_read(r8168_ephy_table[i][0], &ok);

        if (!ok) {
            return 0;
        }
        v = (uint16_t)((v & ~r8168_ephy_table[i][1]) | r8168_ephy_table[i][2]);
        if (!r8168_ephy_write(r8168_ephy_table[i][0], v)) {
            return 0;
        }
    }
    return 1;
}

/**
 * The chip-specific configuration (rtl_hw_start_8168g): 1, or 0 when an
 * access timed out.
 *
 * Twelve steps in the reference's order, and the order is the contract: the
 * packet filter is a clear and then a set of one ERI bit, the two changes to
 * ERI 0x1b0 are separate because the reference changes 0x2fc between them,
 * and the receive gate is opened here, not later, because the receiver is
 * enabled after this returns.
 *
 * The ASPM entry latency, 0x27, goes to byte 0x070f of the extended
 * configuration space through the chip's CSI window, since this kernel's
 * PCI calls reach only the first 256 bytes of a function's configuration
 * space. EEE is configured on the MAC side, as the reference does, and not
 * left alone: leaving it would keep whatever an earlier operating system
 * set.
 */
static int r8168_hw_start_8168g(void)
{
    int ok = 0;
    uint32_t v;

    /* FIFO sizes 0x08, 0x10, 0x02, 0x06 (rtl_set_fifo_size). */
    if (!r8168_eri_write(0xc8, R8168_ERIAR_MASK_1111, 0x00080002) ||
        !r8168_eri_write(0xe8, R8168_ERIAR_MASK_1111, 0x00100006)) {
        return 0;
    }
    /* Pause thresholds (rtl8168g_set_pause_thresholds 0x38, 0x48). */
    if (!r8168_eri_write(0xcc, R8168_ERIAR_MASK_0001, 0x38) ||
        !r8168_eri_write(0xd0, R8168_ERIAR_MASK_0001, 0x48)) {
        return 0;
    }
    /* ASPM entry latency (rtl_set_def_aspm_entry_latency). */
    v = r8168_csi_read(0x070c, &ok);
    if (!ok || !r8168_csi_write(0x070c, (v & ~0xff000000u) | 0x27000000u)) {
        return 0;
    }
    /* Packet filter reset (rtl_reset_packet_filter): clear then set. */
    if (!r8168_eri_rmw(0xdc, 1u, 0) || !r8168_eri_rmw(0xdc, 0, 1u)) {
        return 0;
    }
    if (!r8168_eri_write(0x2f8, R8168_ERIAR_MASK_0011, 0x1d8f)) {
        return 0;
    }
    r8168_disable_rxdvgate();
    if (!r8168_eri_write(0xc0, R8168_ERIAR_MASK_0011, 0x0000) ||
        !r8168_eri_write(0xb8, R8168_ERIAR_MASK_0011, 0x0000)) {
        return 0;
    }
    /* EEE on the MAC side (rtl8168_config_eee_mac). */
    io->w8(R8168_EEE_LED, (uint8_t)(io->r8(R8168_EEE_LED) & ~0x07));
    if (!r8168_eri_rmw(0x1b0, 0, 0x0003)) {
        return 0;
    }
    if (!r8168_eri_rmw(0x2fc, 0x06, 0x01)) {
        return 0;
    }
    if (!r8168_eri_rmw(0x1b0, 1u << 12, 0)) {
        return 0;
    }
    /* Config3's Rdy_to_L23 cleared (rtl_pcie_state_l2l3_disable). */
    io->w8(R8168_CONFIG3, (uint8_t)(io->r8(R8168_CONFIG3) & ~0x02));
    return 1;
}

/** Set the receive filter (rtl_set_rx_mode): this card's address,
 * broadcast and every multicast group. */
static void r8168_set_rx_mode(void)
{
    io->w32(R8168_MAR0 + 4, 0xffffffffu);
    io->w32(R8168_MAR0, 0xffffffffu);
    io->w32(R8168_RXCONFIG,
            (io->r32(R8168_RXCONFIG) & ~(uint32_t)R8168_RXCFG_ACCEPT_OK_MASK) | R8168_RXCFG_ACCEPT);
}

/**
 * Start the chip (rtl_hw_start), in the reference's order: 1, or 0 with
 * `r8168_err` set.
 *
 * The order is the whole of it: the configuration registers are unlocked,
 * the chip's own power management is turned off before the EPHY window is
 * touched, the chip-specific configuration and the EPHY table run, the ring
 * addresses go in high half first, the registers are locked, posted writes
 * are flushed, and only then are the receiver and transmitter enabled and
 * the filters set. This chip version's ASPM is left off, and the reference
 * turns nothing back on here either. The interrupt mask is left zero:
 * `r8168_interrupts_enable` unmasks the sources once the card is up and a
 * handler serves its messages, and a card that sends none stays polled.
 */
static int r8168_hw_start(void)
{
    r8168_unlock_config();

    /* Chip ASPM and clock request off before any EPHY access. */
    io->w8(R8168_CONFIG2, (uint8_t)(io->r8(R8168_CONFIG2) & ~0x80));
    io->w8(R8168_CONFIG5, (uint8_t)(io->r8(R8168_CONFIG5) & ~0x01));

    io->w16(R8168_CPLUSCMD, r8168_cp_cmd);

    /* The early-transmit threshold (rtl_hw_start_8168, 8168evl and later). */
    io->w8(R8168_MAXTXPACKETSIZE, 0x27);

    if (!r8168_hw_start_8168g() || !r8168_ephy_init()) {
        r8168_err = "the chip configuration sequence did not complete";
        return 0;
    }

    /* No interrupt coalescing. */
    io->w16(R8168_INTRMITIGATE, 0x0000);

    /* Allow the link to leave L1 (rtl_enable_exit_l1). */
    r8168_mac_ocp_modify(0xc0ac, 0x0000, 0x1f80);

    io->w16(R8168_RXMAXSIZE, R8168_RX_MAX_SIZE);

    /* High halves first (rtl_set_rx_tx_desc_registers). */
    io->w32(R8168_TXDESC_HI, 0);
    io->w32(R8168_TXDESC_LO, (uint32_t)virt_to_phys(r8168_tx_ring));
    io->w32(R8168_RXDESC_HI, 0);
    io->w32(R8168_RXDESC_LO, (uint32_t)virt_to_phys(r8168_rx_ring));

    r8168_lock_config();
    r8168_pci_commit();

    io->w8(R8168_CHIPCMD, R8168_CMD_TX_ENB | R8168_CMD_RX_ENB);
    io->w32(R8168_RXCONFIG, R8168_RXCFG_VALUE);
    io->w32(R8168_TXCONFIG, R8168_TXCFG_VALUE);
    io->w32(R8168_RXCONFIG, io->r32(R8168_RXCONFIG) & ~(uint32_t)R8168_RXCFG_ACCEPT_ERR_MASK);
    r8168_set_rx_mode();

    io->w16(R8168_INTRMASK, 0x0000);
    return 1;
}

/* Rings. */

/** Give back every receive and transmit buffer made, and clear their
 * pointers; the card's DMA has ended. */
static void r8168_bufs_free(void)
{
    uint32_t i;

    for (i = 0; i < R8168_RX_RING; i++) {
        if (r8168_rx_buf[i]) {
            kfree_pages(r8168_rx_buf[i], R8168_RX_PAGES);
        }
        r8168_rx_buf[i] = NULL;
        r8168_rx_phys[i] = 0;
    }
    for (i = 0; i < R8168_TX_RING; i++) {
        if (r8168_tx_buf[i] && i % R8168_TX_PER_PAGE == 0) {
            kfree_pages(r8168_tx_buf[i], 1);
        }
        r8168_tx_buf[i] = NULL;
        r8168_tx_phys[i] = 0;
    }
}

/** Make transmit buffer `i`, the ones before it made: at the start of a page
 * of its own, or behind the one before it in that one's page. 1, or 0 when the
 * heap has no page. */
static int r8168_tx_buf_make(uint32_t i)
{
    if (i % R8168_TX_PER_PAGE == 0) {
        r8168_tx_buf[i] = (uint8_t *)kalloc_pages(1, &r8168_tx_phys[i]);
        return r8168_tx_buf[i] != NULL;
    }
    r8168_tx_buf[i] = r8168_tx_buf[i - 1] + R8168_TX_STRIDE;
    r8168_tx_phys[i] = r8168_tx_phys[i - 1] + R8168_TX_STRIDE;
    return 1;
}

/**
 * Make the receive and transmit buffers unless they are made, and keep
 * them for a later bring-up: 1, or 0 when the heap has no room for one,
 * with none kept.
 */
static int r8168_bufs_make(void)
{
    uint32_t i;

    if (r8168_rx_buf[0]) {
        return 1;
    }
    for (i = 0; i < R8168_RX_RING; i++) {
        r8168_rx_buf[i] = (uint8_t *)kalloc_contig(R8168_RX_PAGES, &r8168_rx_phys[i]);
        if (!r8168_rx_buf[i] || (i < R8168_TX_RING && !r8168_tx_buf_make(i))) {
            r8168_bufs_free();
            return 0;
        }
    }
    return 1;
}

/** Hand every receive descriptor to the chip, the last one marked
 * end-of-ring. */
static void r8168_rx_fill(void)
{
    uint32_t i;

    for (i = 0; i < R8168_RX_RING; i++) {
        uint32_t eor = (i == R8168_RX_RING - 1) ? R8168_DESC_EOR : 0;

        r8168_rx_ring[i].addr_lo = (uint32_t)r8168_rx_phys[i];
        r8168_rx_ring[i].addr_hi = (uint32_t)((uint64_t)r8168_rx_phys[i] >> 32);
        r8168_rx_ring[i].opts2 = 0;
        /* The address and options must be visible before ownership moves. */
        k_barrier();
        r8168_rx_ring[i].opts1 = R8168_DESC_OWN | eor | R8168_RX_BUF_SIZE;
    }
    r8168_rx_cur = 0;
}

/** Clear the transmit ring and its indices. */
static void r8168_tx_clear(void)
{
    uint32_t i;

    for (i = 0; i < R8168_TX_RING; i++) {
        r8168_tx_ring[i].opts1 = 0;
        r8168_tx_ring[i].opts2 = 0;
        r8168_tx_ring[i].addr_lo = 0;
        r8168_tx_ring[i].addr_hi = 0;
    }
    r8168_tx_head = 0;
    r8168_tx_tail = 0;
}

/* The PHY. */

/* MII registers this driver touches. */
#define R8168_MII_BMCR      0x00
#define R8168_MII_BMSR      0x01
#define R8168_MII_ADVERTISE 0x04
#define R8168_MII_CTRL1000  0x09

#define R8168_BMCR_RESET     0x8000
#define R8168_BMCR_ANENABLE  0x1000
#define R8168_BMCR_PDOWN     0x0800
#define R8168_BMCR_ANRESTART 0x0200

/* What the PHY advertises: 10 and 100 Mb/s in both duplexes with the 802.3
 * selector and pause in both directions (bits 10 and 11, which the
 * reference advertises through phylib), and 1000 Mb/s full duplex. Pause
 * lets a switch hold this port instead of dropping a run of frames when the
 * far end is slower, as a 100 Mb/s port is against this one's 1000. */
#define R8168_ADVERTISE_VALUE 0x0de1
#define R8168_CTRL1000_VALUE  0x0200

/**
 * Bring the PHY up and start autonegotiation: 1, or 0 with `r8168_err` set.
 *
 * The reference reaches the PHY through phylib, which powers it up, applies a
 * firmware patch and configures EEE. This port clears the power-down bit the
 * reference's probe leaves set, resets the PHY, waits up to 100 ms for the
 * reset to finish, sets the PHY-side EEE bit (page 0x0a43, register 0x11,
 * bit 4), and negotiates. That bit is the whole of the reference's
 * configuration of this PHY version apart from the firmware patch, and it
 * is set because the MAC side is configured too: an earlier operating
 * system can leave EEE enabled, and a PHY and a MAC that disagree about it
 * make the first link drop and return. The firmware patch is left out on
 * purpose; the reference goes on without it too when it has none.
 */
static int r8168_phy_init(void)
{
    int ok = 0;
    uint16_t bmcr;

    r8168_ocp_base = R8168_OCP_STD_PHY_BASE;

    bmcr = r8168_mdio_read(R8168_MII_BMCR, &ok);
    if (!ok) {
        r8168_err = "the PHY did not answer";
        return 0;
    }
    /* Out of power-down, then a soft reset that the chip clears itself. */
    if (!r8168_mdio_write(R8168_MII_BMCR, (uint16_t)(bmcr & ~R8168_BMCR_PDOWN))) {
        r8168_err = "the PHY would not power up";
        return 0;
    }
    if (!r8168_mdio_write(R8168_MII_BMCR, R8168_BMCR_RESET)) {
        r8168_err = "the PHY would not reset";
        return 0;
    }
    {
        int i;

        for (i = 0; i < 100; i++) {
            bmcr = r8168_mdio_read(R8168_MII_BMCR, &ok);
            if (ok && !(bmcr & R8168_BMCR_RESET)) {
                break;
            }
            io->udelay(1000);
        }
        if (!ok || (bmcr & R8168_BMCR_RESET)) {
            r8168_err = "the PHY reset did not complete";
            return 0;
        }
    }

    /* The PHY-side EEE bit: page 0x0a43, register 0x11, bit 4. */
    r8168_mdio_page(0x0a43);
    {
        int page_ok = 0;
        uint16_t v = r8168_mdio_read(0x11, &page_ok);

        if (!page_ok || !r8168_mdio_write(0x11, (uint16_t)(v | (1u << 4)))) {
            r8168_err = "the PHY energy-efficiency bit would not set";
            r8168_mdio_page(0x0000);
            return 0;
        }
    }
    r8168_mdio_page(0x0000);

    if (!r8168_mdio_write(R8168_MII_ADVERTISE, R8168_ADVERTISE_VALUE) ||
        !r8168_mdio_write(R8168_MII_CTRL1000, R8168_CTRL1000_VALUE) ||
        !r8168_mdio_write(R8168_MII_BMCR, R8168_BMCR_ANENABLE | R8168_BMCR_ANRESTART)) {
        r8168_err = "autonegotiation would not start";
        return 0;
    }
    return 1;
}

/* PHYstatus bits (reference: enum rtl_register_content). */
#define R8168_PHY_TXFLOW  0x40
#define R8168_PHY_RXFLOW  0x20
#define R8168_PHY_LINK    0x02
#define R8168_PHY_1000F   0x10
#define R8168_PHY_100M    0x08
#define R8168_PHY_10M     0x04
#define R8168_PHY_FULLDUP 0x01

/** The link's speed in megabits as the PHYstatus sample `st` says it, or 0. */
static uint32_t r8168_speed_of(uint8_t st)
{
    if (!(st & R8168_PHY_LINK)) {
        return 0;
    }
    if (st & R8168_PHY_1000F) {
        return 1000;
    }
    if (st & R8168_PHY_100M) {
        return 100;
    }
    if (st & R8168_PHY_10M) {
        return 10;
    }
    return 0;
}

/* The driver's entry points. */

/* The card's own station address, read from the chip. */
static uint8_t rtl8168_mac[6];

/* The interface this driver's one card is. Kept from the bring-up, so a
 * frame it delivers says where it arrived. */
static struct netdev *rtl8168_iface;

/** The physical address of the card's first memory window with an
 * address, or 0 when it has none. */
static uint64_t r8168_window_find(void)
{
    uint64_t addr;
    int i;

    for (i = 0; i < 6; i++) {
        if (!pci_bar_is_memory(r8168_pci.bar[i])) {
            continue;
        }
        addr = pci_bar_address64(&r8168_pci, i);
        if (addr != 0) {
            return addr;
        }
        if (pci_bar_is_64bit(r8168_pci.bar[i])) {
            i++;
        }
    }
    return 0;
}

/** Publish a newly started ring to the poll thread and the interrupt, and
 * start the looks. */
static void r8168_service_start(void)
{
    uint32_t flags = net_lock();

    spin_lock(&r8168_lock);
    r8168_pending = 0;
    r8168_from_look = 0;
    r8168_msi_stuck = 0;
    r8168_msi_storms = 0;
    r8168_up = 1;
    spin_unlock(&r8168_lock);
    r8168_look_next();
    net_unlock(flags);
}

/**
 * The driver table's `init` (netdev.h): find the first 10EC:8168 function,
 * take the chip out of whatever state it was left in, and start it. Any
 * `nth` but 0 is absent, and `nd->dev` is left NULL.
 *
 * The order is the reference's three stages: identify and stop the chip,
 * then the rings and the PHY, then the start sequence. A failure at any
 * point returns `NETDEV_FAILED` with `r8168_err` giving the reason, and the
 * probe then stops the card. The memory window is the first memory BAR with
 * an address, of which 256 bytes are mapped. The chip's revision decides
 * whether this driver may drive it, since one PCI device id covers the whole
 * 8168 family and its members need different sequences; any but the GU's is
 * refused. Link power management is turned off before anything else is
 * configured and before the rings exist, since it is the state the
 * reference warns can stop the device outright.
 */
static int rtl8168_init(struct netdev *nd, int nth)
{
    uint32_t txconfig;
    uint64_t addr;
    uintptr_t mapped;

    nd->dev = 0;
    if (nth != 0) {
        return NETDEV_ABSENT;
    }
    rtl8168_iface = nd;
    r8168_mmio = 0; /* a failure before the new window is mapped writes none */

    r8168_up = 0;
    if (!pci_find_device_by_id(0x10EC, 0x8168, &r8168_pci)) {
        r8168_err = "no RTL8168 present";
        return NETDEV_ABSENT;
    }
    nd->pci_key = r8168_pci.bus << 8 | r8168_pci.device << 3 | r8168_pci.function;

    addr = r8168_window_find();
    if (addr == 0) {
        r8168_err = "the RTL8168 has no memory window";
        return NETDEV_FAILED;
    }
    if ((uint64_t)(uintptr_t)addr != addr) {
        r8168_err = "the RTL8168 window is above the addresses this kernel maps";
        return NETDEV_FAILED;
    }
    mapped = r8168_window_map(addr);
    if (mapped == 0) {
        r8168_err = "the RTL8168 window would not map";
        return NETDEV_FAILED;
    }
    r8168_mmio = mapped;
    pci_enable_memory_space(&r8168_pci);

    txconfig = io->r32(R8168_TXCONFIG);
    if (txconfig == 0xffffffffu) {
        r8168_err = "the RTL8168 window reads back all ones";
        return NETDEV_FAILED;
    }
    r8168_xid = (txconfig >> R8168_XID_SHIFT) & R8168_XID_MASK;
    if ((r8168_xid & R8168_XID_FAMILY_MASK) != R8168_XID_8168GU) {
        r8168_err = "this RTL8168 is not the GU this driver was written for";
        return NETDEV_FAILED;
    }
    if (!r8168_bufs_make()) {
        r8168_err = "no memory for the RTL8168's buffers";
        return NETDEV_FAILED;
    }

    r8168_disable_link_state();

    r8168_cp_cmd = (uint16_t)(io->r16(R8168_CPLUSCMD) & R8168_CPCMD_MASK);
    io->w32(R8168_RXCONFIG, R8168_RXCFG_VALUE);
    r8168_irq_mask_and_ack();

    if (!r8168_hw_init_8168g()) {
        return NETDEV_FAILED;
    }
    if (!r8168_hw_reset()) {
        r8168_err = "the chip did not come out of reset";
        return NETDEV_FAILED;
    }

    if (!r8168_read_mac(rtl8168_mac)) {
        r8168_err = "the chip reports no usable station address";
        return NETDEV_FAILED;
    }

    r8168_tx_clear();
    r8168_rx_fill();
    pci_enable_bus_master(&r8168_pci);

    if (!r8168_phy_init()) {
        return NETDEV_FAILED;
    }

    /* The reference resets once more between the PHY work and the start. */
    r8168_irq_mask_and_ack();
    io->w32(R8168_RXCONFIG, io->r32(R8168_RXCONFIG) & ~(uint32_t)0x3f); /* rtl_rx_close */
    if (!r8168_enable_rxdvgate()) {
        klog(KLOG_WARN, "rtl8168", "init: the FIFOs did not drain before the second reset");
    }
    io->udelay(2000);
    if (!r8168_hw_reset()) {
        r8168_err = "the chip did not come out of the second reset";
        return NETDEV_FAILED;
    }
    r8168_tx_clear();
    r8168_rx_fill();
    r8168_rar_set(rtl8168_mac);

    if (!r8168_hw_start()) {
        return NETDEV_FAILED;
    }

    r8168_service_start();
    /* The tally outlives a warm restart (rtl8169_init_counter_offsets). */
    if (!r8168_counters_command(R8168_COUNTER_RESET)) {
        klog(KLOG_WARN, "rtl8168", "tally: not reset; its counts include earlier boots");
    }
    r8168_interrupts_enable();
    {
        int b;

        for (b = 0; b < 6; b++) {
            nd->mac[b] = rtl8168_mac[b];
        }
    }
    return NETDEV_UP;
}

/**
 * Reclaim the transmit descriptors the chip has given back, oldest first,
 * and return how many.
 *
 * While descriptors are still outstanding the doorbell is rung again, also
 * when none was reclaimed, so that a lost doorbell write is made good.
 */
static uint32_t r8168_tx_reclaim(void)
{
    uint32_t reclaimed = 0;

    while (r8168_tx_tail != r8168_tx_head) {
        uint32_t idx = r8168_tx_tail % R8168_TX_RING;

        if (r8168_tx_ring[idx].opts1 & R8168_DESC_OWN) {
            break;
        }
        k_barrier(); /* the rest of the descriptor is read only after OWN */
        r8168_tx_tail++;
        reclaimed++;
    }
    (void)reclaimed;
    if (r8168_tx_tail != r8168_tx_head) {
        io->w8(R8168_TXPOLL, R8168_TXPOLL_NPQ);
    }
    return reclaimed;
}

/**
 * The driver table's `tx`: fill the next descriptor, give it to the chip,
 * ring the doorbell and return. A frame of 0 bytes or more than
 * R8168_FRAME_MAX, and any frame while the chip is not up, is dropped.
 *
 * The chip sends in its own time and the service routine reclaims. Waiting
 * here for completion would put a bounded busy-wait inside every transmit,
 * and every netconsole frame would run that wait with interrupts off.
 *
 * A full ring is the one case that waits, briefly. Dropping the moment a
 * burst outruns the chip would lose frames that a moment would have
 * made room for, so this rings the doorbell and reclaims for
 * R8168_TX_WAIT_STEPS waits first, and counts a stall, and drops the frame,
 * only if the next descriptor is still the chip's after them. A stuck chip
 * therefore costs one bounded wait per frame, not a kernel that stops. The
 * chip does not pad a short frame, so it is padded here with zeroes to the
 * 60-byte minimum, which also keeps the bytes of an earlier frame off the
 * wire.
 *
 * The ring work runs under the driver's lock: the poll reclaims from the
 * same ring indices this advances. A send holds `net_link_lock` throughout, so
 * the driver lock can be released between waits for the chip without another
 * sender advancing the head. A panic's netconsole send tries the lock,
 * since the processor it stopped may hold it. A frame sent is looked after at
 * the next tick (`r8168_look_next`).
 */
static int rtl8168_tx(void *dev, const uint8_t *data, uint16_t len)
{
    uint32_t idx;
    uint32_t eor;
    uint32_t i;
    uint16_t total = len;
    uint32_t flags;

    (void)dev;

    if (len == 0 || len > R8168_FRAME_MAX) {
        return NETDEV_TX_DROPPED;
    }
    flags = net_link_enter();
    if (k_panicking()) {
        if (!spin_trylock(&r8168_lock)) {
            net_link_leave(flags);
            return NETDEV_TX_DROPPED;
        }
    } else {
        spin_lock(&r8168_lock);
    }
    if (!r8168_up) {
        spin_unlock(&r8168_lock);
        net_link_leave(flags);
        return NETDEV_TX_DROPPED;
    }
    /* Completion normally belongs to the poll; make room on a full ring. */
    if (r8168_tx_head - r8168_tx_tail == R8168_TX_RING) {
        r8168_tx_reclaim();
    }

    idx = r8168_tx_head % R8168_TX_RING;
    if (r8168_tx_ring[idx].opts1 & R8168_DESC_OWN) {
        for (i = 0; i < R8168_TX_WAIT_STEPS; i++) {
            io->w8(R8168_TXPOLL, R8168_TXPOLL_NPQ);
            if (!k_panicking()) {
                spin_unlock(&r8168_lock);
                io->udelay(R8168_TX_WAIT_USEC);
                spin_lock(&r8168_lock);
            } else {
                io->udelay(R8168_TX_WAIT_USEC);
            }
            r8168_tx_reclaim();
            if (!(r8168_tx_ring[idx].opts1 & R8168_DESC_OWN)) {
                break;
            }
        }
        if (r8168_tx_ring[idx].opts1 & R8168_DESC_OWN) {
            r8168_tx_stalls++;
            spin_unlock(&r8168_lock);
            net_link_leave(flags);
            return NETDEV_TX_DROPPED;
        }
    }

    if (r8168_tx_head - r8168_tx_tail == R8168_TX_RING) {
        r8168_tx_reclaim();
    }
    k_memcpy(r8168_tx_buf[idx], data, len);
    if (total < 60) {
        k_memset(r8168_tx_buf[idx] + total, 0, (size_t)(60 - total));
        total = 60;
    }

    eor = (idx == R8168_TX_RING - 1) ? R8168_DESC_EOR : 0;
    r8168_tx_ring[idx].addr_lo = (uint32_t)r8168_tx_phys[idx];
    r8168_tx_ring[idx].addr_hi = (uint32_t)((uint64_t)r8168_tx_phys[idx] >> 32);
    r8168_tx_ring[idx].opts2 = 0;
    /* Every field must be visible before ownership moves to the chip. */
    k_barrier();
    r8168_tx_ring[idx].opts1 =
        R8168_DESC_OWN | R8168_DESC_FS | R8168_DESC_LS | eor | (uint32_t)total;
    k_barrier();
    r8168_tx_head++;

    io->w8(R8168_TXPOLL, R8168_TXPOLL_NPQ);
    r8168_tx_packets++;
    spin_unlock(&r8168_lock);
    svc_timer_by(&r8168_timer, (uint32_t)tick_count() + 1u);
    net_link_leave(flags);
    return NETDEV_TX_OK;
}

/* The descriptors of one pass, which the stack takes in one bracket of its
 * lock: Linux's NAPI_POLL_WEIGHT (include/linux/netdevice.h), the budget its
 * rtl8169_poll is given, so that as many segments of a stream come together
 * and can be joined. A full pass keeps the sources masked and asks for
 * another, as NAPI does when a driver returns its budget, with a service
 * point between the two; a quarter of the ring stays out of the chip's hands
 * for the time of a pass, since the stack reads the buffers in place. */
#define R8168_POLL_BUDGET   64
#define R8168_STORM_ENTRIES 16

struct r8168_batch {
    uint32_t generation;
    uint32_t first;
    uint32_t count;
    uint32_t opts[R8168_POLL_BUDGET];
    uint16_t status;
    int storm;
};

/**
 * Acknowledge the sources, reclaim transmits and take up to a budget of
 * received descriptors under the driver lock. The chip cannot reuse their
 * buffers until the poll gives them back. The generation identifies the
 * bring-up to which the batch belongs.
 */
static int r8168_collect(struct r8168_batch *batch)
{
    uint32_t flags = spin_lock_irqsave(&r8168_lock);
    int stuck = 0;

    if (!r8168_up || !r8168_pending) {
        spin_unlock_irqrestore(&r8168_lock, flags);
        return 0;
    }
    batch->generation = r8168_generation;
    batch->first = r8168_rx_cur;
    batch->count = 0;
    batch->storm = 0;
    batch->status = io->r16(R8168_INTRSTATUS);
    if (batch->status) {
        io->w16(R8168_INTRSTATUS, batch->status);
        stuck = (io->r16(R8168_INTRSTATUS) & batch->status) == batch->status;
        if (batch->status & R8168_INTR_TXERR) {
            r8168_txerr_reports++;
        }
        if (batch->status & R8168_INTR_RXERR) {
            r8168_rxerr_reports++;
        }
    }
    (void)r8168_tx_reclaim();
    while (batch->count < R8168_POLL_BUDGET) {
        uint32_t idx = (batch->first + batch->count) % R8168_RX_RING;
        uint32_t opts = r8168_rx_ring[idx].opts1;

        if (opts & R8168_DESC_OWN) {
            break;
        }
        /* The payload is read only after the chip returns ownership. */
        k_barrier();
        batch->opts[batch->count++] = opts;
    }
    if (r8168_from_look && r8168_msi_vector >= 0) {
        r8168_look_work += batch->count;
    }
    if (r8168_msi_vector >= 0 && !r8168_msi_storms) {
        if (stuck && batch->count == 0) {
            if (++r8168_msi_stuck >= R8168_STORM_ENTRIES) {
                r8168_msi_storms++;
                batch->storm = 1;
            }
        } else {
            r8168_msi_stuck = 0;
        }
    }
    spin_unlock_irqrestore(&r8168_lock, flags);
    return 1;
}

/**
 * Deliver a batch, a pass (`ethernet_rx_begin`), inside a `net_lock` bracket.
 * The driver lock is free, since the stack can send a reply through this card.
 * A stop or a new bring-up while the worker waited for the bracket invalidates
 * the batch before any of its buffers are read, and one that comes later waits
 * for its end.
 */
static void r8168_deliver(const struct r8168_batch *batch)
{
    uint32_t i;

    if (!r8168_up || batch->generation != r8168_generation) {
        return;
    }
    if (batch->status & R8168_INTR_LINKCHG) {
        netdev_carrier_changed(rtl8168_iface);
        r8168_log_link();
    }
    if (batch->storm) {
        klog(KLOG_WARN, "rtl8168",
             "interrupts: a source the acknowledgement does not clear; polled from now on");
        r8168_look_next();
    }
    ethernet_rx_begin();
    for (i = 0; i < batch->count; i++) {
        uint32_t idx = (batch->first + i) % R8168_RX_RING;
        uint32_t opts = batch->opts[i];
        uint32_t len = opts & R8168_DESC_LEN_MASK;

        if (opts & R8168_DESC_RX_RES) {
            r8168_rx_errors++;
            ethernet_note_rx_error(rtl8168_iface);
        } else if ((opts & (R8168_DESC_FS | R8168_DESC_LS)) != (R8168_DESC_FS | R8168_DESC_LS) ||
                   len <= 4 || len > R8168_RX_BUF_SIZE) {
            r8168_rx_dropped++;
            ethernet_note_rx_drop(rtl8168_iface);
        } else {
            r8168_rx_packets++;
            ethernet_rx(rtl8168_iface, r8168_rx_buf[idx], (uint16_t)(len - 4));
        }
    }
    ethernet_rx_end();
}

/**
 * Recycle the descriptors and finish the poll under the driver lock. An
 * under-budget poll unmasks the sources, so that an event during the poll
 * raises another message. An overfull ring or a storm remains masked.
 */
static void r8168_complete(const struct r8168_batch *batch)
{
    uint32_t flags = spin_lock_irqsave(&r8168_lock);
    uint32_t i;

    if (r8168_up && batch->generation == r8168_generation) {
        for (i = 0; i < batch->count; i++) {
            uint32_t idx = (batch->first + i) % R8168_RX_RING;
            uint32_t eor = (idx == R8168_RX_RING - 1) ? R8168_DESC_EOR : 0;

            r8168_rx_ring[idx].opts2 = 0;
            k_barrier();
            r8168_rx_ring[idx].opts1 = R8168_DESC_OWN | eor | R8168_RX_BUF_SIZE;
        }
        r8168_rx_cur += batch->count;
        r8168_pending = batch->count == R8168_POLL_BUDGET;
        if (r8168_pending) {
            r8168_msi_deferred++;
        } else if (r8168_msi_vector >= 0 && !r8168_msi_storms) {
            io->w16(R8168_INTRMASK, R8168_INTR_ENABLED);
        }
    }
    spin_unlock_irqrestore(&r8168_lock, flags);
}

/** Run one deferred poll. Ring work takes only the driver lock. The stack
 * gets one `net_lock` bracket for each batch of frames or link notification. */
static void r8168_run_poll(void)
{
    struct r8168_batch batch;

    if (!r8168_collect(&batch)) {
        return;
    }
    if (batch.count || (batch.status & R8168_INTR_LINKCHG) || batch.storm) {
        uint32_t flags = net_lock();

        /* Input uses the interrupt path's non-sleeping allocations. */
        irq_enter();
        r8168_deliver(&batch);
        irq_leave();
        net_unlock(flags);
    }
    r8168_complete(&batch);
}

/** Whether an interrupt or a look has asked for a poll. */
static int r8168_poll_wanted(void *arg)
{
    (void)arg;
    return r8168_pending;
}

/** Run the driver's deferred work, with a service point between budgets. */
static void r8168_poll_thread(void)
{
    arch_irq_enable();
    for (;;) {
        (void)wq_wait_event_idle(&r8168_wq, r8168_poll_wanted, NULL);
        r8168_run_poll();
        sched_service_point();
    }
}

/** Start the poll thread after the first program has its pid. */
void rtl8168_thread_start(void)
{
    uint32_t flags;

    if (!r8168_up || r8168_threaded) {
        return;
    }
    flags = net_lock();
    if (kthread_create("krtl8168", r8168_poll_thread)) {
        r8168_threaded = 1;
    } else {
        klog(KLOG_WARN, "rtl8168", "poll: no thread; the interrupt of a timer will serve the card");
    }
    net_unlock(flags);
}

/** Have the next look at the card run when the card needs it: a millisecond
 * from now while the looks alone serve it, and from one that found work until
 * the next message; at the next tick while frames sent are outstanding, whose
 * doorbell the chip may have lost; otherwise the message handler wakes the
 * thread for all the card has, and a look only finds what a lost message
 * left. Nothing for a card that is off. Inside a `net_lock` bracket. */
static void r8168_look_next(void)
{
    uint32_t flags = spin_lock_irqsave(&r8168_lock);
    int up = r8168_up;
    int polled = !r8168_threaded || r8168_msi_vector < 0 || r8168_msi_storms || r8168_missed;
    int sent = r8168_tx_tail != r8168_tx_head;

    spin_unlock_irqrestore(&r8168_lock, flags);
    if (!up) {
        return;
    }
    if (polled) {
        svc_timer_soon(&r8168_timer);
    } else if (sent) {
        svc_timer_by(&r8168_timer, (uint32_t)tick_count() + 1u);
    } else {
        svc_timer_look(&r8168_timer);
    }
}

/**
 * Look at the card: ask for a poll if the rings or the status need service.
 * Before the worker exists the look runs a budget itself, also on a machine
 * without MSI. It recovers a lost message and serves a card whose messages
 * storm. A status bit outside R8168_INTR_ENABLED sends no message and needs no
 * poll, as Linux's rtl8169_interrupt judges by the sources it enabled: the
 * chip sets one, transmit descriptor unavailable, after every frame sent. The
 * work of `r8168_timer`.
 */
static void r8168_look(void)
{
    uint32_t flags = spin_lock_irqsave(&r8168_lock);
    int wake = 0;

    if (r8168_up && !r8168_pending) {
        int found = (io->r16(R8168_INTRSTATUS) & R8168_INTR_ENABLED) ||
                    !(r8168_rx_ring[r8168_rx_cur % R8168_RX_RING].opts1 & R8168_DESC_OWN);

        if (found || r8168_tx_tail != r8168_tx_head) {
            io->w16(R8168_INTRMASK, 0);
            r8168_pending = 1;
            r8168_from_look = 1;
            r8168_missed |= found;
            wake = 1;
        }
    }
    spin_unlock_irqrestore(&r8168_lock, flags);
    if (!r8168_threaded) {
        r8168_run_poll();
    } else if (wake) {
        wq_wake_all(&r8168_wq);
    }
    r8168_look_next();
}

/** Mask the card's sources and schedule the poll. The poll acknowledges the
 * sources and unmasks after it drains the ring. An interrupt arriving while a
 * poll is pending leaves that poll in charge. */
static void rtl8168_isr(isr_params_t *params)
{
    uint32_t flags = spin_lock_irqsave(&r8168_lock);
    int wake = 0;

    (void)params;
    if (r8168_up) {
        r8168_msi_entries++;
        r8168_missed = 0;
        if (!io->r16(R8168_INTRSTATUS)) {
            r8168_msi_idle++;
        }
        if (!r8168_pending) {
            io->w16(R8168_INTRMASK, 0);
            r8168_pending = 1;
            r8168_from_look = 0;
            wake = 1;
        }
    }
    spin_unlock_irqrestore(&r8168_lock, flags);
    if (wake) {
        wq_wake_all(&r8168_wq);
    }
}

/**
 * Take the card's messages, when the machine can route them, and log which
 * way the card is served.
 *
 * The handler is registered before the device's messages are enabled, so no
 * message can arrive on a vector nothing serves, and the sources are
 * unmasked last, once the device is known to send to this vector. A machine
 * with no usable APIC, no vector to give, or a capability that does not
 * enable stays polled, which the log line and the detail lines report; in
 * the last case the vector is given back, handler and all.
 */
static void r8168_interrupts_enable(void)
{
    int vector;

    r8168_msi_vector = -1;
    if (!isr_msi_ready()) {
        klog(KLOG_INFO, "rtl8168", "interrupts: polled, no usable APIC");
        return;
    }
    vector = isr_alloc_vector();
    if (vector < 0) {
        klog(KLOG_INFO, "rtl8168", "interrupts: polled, no vector free");
        return;
    }
    register_isr_handler((uint8_t)vector, rtl8168_isr, "rtl8168");
    if (pci_msi_enable(&r8168_pci, (uint8_t)vector) != 0) {
        klog(KLOG_INFO, "rtl8168", "interrupts: polled, the card sends no messages");
        isr_free_vector(vector);
        return;
    }
    {
        uint32_t flags = spin_lock_irqsave(&r8168_lock);

        r8168_msi_vector = vector;
        io->w16(R8168_INTRSTATUS, 0xffff);
        if (!r8168_pending) {
            io->w16(R8168_INTRMASK, R8168_INTR_ENABLED);
        }
        spin_unlock_irqrestore(&r8168_lock, flags);
    }
    klog(KLOG_INFO, "rtl8168", "interrupts: messages on vector %d", vector);
}

/** The driver table's `error`: the reason the last bring-up that found no
 * card or failed gave. */
static const char *rtl8168_error(void)
{
    return r8168_err;
}

/**
 * The pause the link resolved, as the PHYstatus sample `st` reports it, in
 * words for the log: whether this port sends pause frames when its ring is
 * full and whether it holds when the far end sends them.
 */
static const char *r8168_pause_words(uint8_t st)
{
    if ((st & (R8168_PHY_TXFLOW | R8168_PHY_RXFLOW)) == (R8168_PHY_TXFLOW | R8168_PHY_RXFLOW)) {
        return "both ways";
    }
    if (st & R8168_PHY_TXFLOW) {
        return "sent only";
    }
    if (st & R8168_PHY_RXFLOW) {
        return "taken only";
    }
    return "none";
}

/**
 * Log the link as the MAC's summary has it: speed, duplex and pause, or
 * that it is down. Written at bring-up and at every link change the card
 * reports, so that a link that drops and returns, or one that came up at
 * a speed or without the pause expected, is in the log with its time.
 */
static void r8168_log_link(void)
{
    uint8_t st = io->r8(R8168_PHYSTATUS); /* one sample: every field of one state */
    uint32_t speed = r8168_speed_of(st);

    if (speed == 0) {
        klog(KLOG_INFO, "rtl8168", "link down");
        return;
    }
    klog(KLOG_INFO, "rtl8168", "link %d Mb/s, %s duplex, pause %s", (int)speed,
         (st & R8168_PHY_FULLDUP) ? "full" : "half", r8168_pause_words(st));
}

/**
 * The driver table's `link`, from the MAC's own summary of the link.
 *
 * The speed comes from `r8168_speed_of` on one PHYstatus sample; a speed of
 * zero is what this chip says for no link.
 *
 * @return 1 with `*out` filled; 0 only when no window is mapped.
 */
static int rtl8168_link(void *dev, struct netdev_link *out)
{
    uint32_t speed;
    uint8_t st;

    (void)dev;

    if (r8168_mmio == 0) {
        return 0;
    }
    st = io->r8(R8168_PHYSTATUS); /* one sample: every field of one state */
    speed = r8168_speed_of(st);
    out->up = speed != 0;
    out->mbps = (uint16_t)speed;
    out->full_duplex = (st & R8168_PHY_FULLDUP) ? 1 : 0;
    return 1;
}

/**
 * Give the chip a tally command (rtl8169_do_counters): `R8168_COUNTER_DUMP`
 * to write the counts into `r8168_counters`, or `R8168_COUNTER_RESET` to
 * zero them. The block's address goes into the two counter registers with
 * the command bit set, and the chip clears the bit once it has done the
 * command.
 *
 * Returns 1 once the chip cleared the bit, after which the block may be
 * read; 0 when it did not within R8168_COUNTERS_WAIT_STEPS waits, or when
 * the chip is not up, since the reference notes that some of these chips
 * cannot dump with the receiver stopped.
 *
 * The writes are in the reference's order: the high word, read back so the
 * write has landed, the low word as the address alone, then the address
 * with the command.
 */
static int r8168_counters_command(uint32_t command)
{
    uint32_t i;

    if (r8168_mmio == 0 || !r8168_up) {
        return 0;
    }
    io->w32(R8168_COUNTERADDRHIGH, 0);
    (void)io->r32(R8168_COUNTERADDRHIGH);
    io->w32(R8168_COUNTERADDRLOW, (uint32_t)virt_to_phys(&r8168_counters));
    io->w32(R8168_COUNTERADDRLOW, (uint32_t)virt_to_phys(&r8168_counters) | command);
    for (i = 0; i < R8168_COUNTERS_WAIT_STEPS; i++) {
        if (!(io->r32(R8168_COUNTERADDRLOW) & command)) {
            /* The block is read only after the chip says it wrote it. */
            k_barrier();
            return 1;
        }
        io->udelay(R8168_COUNTERS_WAIT_USEC);
    }
    return 0;
}

/**
 * The driver table's `counters`, from a dump of the tally block: 1 with
 * `*out` filled, or 0 when the chip did not dump it.
 *
 * Missed frames are `rx_missed`, alignment errors `rx_frame`, underruns
 * `tx_fifo`, the frames sent after one collision and after more than one
 * together `tx_collisions`, and the transmissions the chip aborted
 * `tx_carrier`.
 */
static int rtl8168_counters(void *dev, struct netdev_counters *out)
{
    (void)dev;

    if (!r8168_counters_command(R8168_COUNTER_DUMP)) {
        return 0;
    }
    out->rx_missed = r8168_counters.rx_missed;
    out->rx_frame = r8168_counters.align_errors;
    out->rx_multicast = r8168_counters.rx_multicast;
    out->tx_errors = r8168_counters.tx_errors_lo;
    out->tx_fifo = r8168_counters.tx_underrun;
    out->tx_collisions = r8168_counters.tx_one_collision + r8168_counters.tx_multi_collision;
    out->tx_carrier = r8168_counters.tx_aborted;
    return 1;
}

/**
 * The driver table's `print_info`: the card's detail lines under the boot
 * summary.
 *
 * The chip revision, the window and the address are a debug record, since
 * the station address is on the interface's `net: ethN:` line above. The
 * link follows, then the counters once they count something, then how the
 * card is served: its messages and what the looks took, or the looks alone. At
 * boot no message has arrived yet, and the line of a card with messages on
 * says that none has.
 */
static void rtl8168_print_info(void *dev)
{
    struct netdev_link link;

    (void)dev;

    klog(KLOG_DEBUG, "rtl8168",
         "RTL8168GU: xid 0x%X, MMIO 0x%X, "
         "MAC %X%X:%X%X:%X%X:%X%X:%X%X:%X%X",
         r8168_xid, (unsigned)r8168_mmio, (unsigned)(rtl8168_mac[0] >> 4),
         (unsigned)(rtl8168_mac[0] & 0xF), (unsigned)(rtl8168_mac[1] >> 4),
         (unsigned)(rtl8168_mac[1] & 0xF), (unsigned)(rtl8168_mac[2] >> 4),
         (unsigned)(rtl8168_mac[2] & 0xF), (unsigned)(rtl8168_mac[3] >> 4),
         (unsigned)(rtl8168_mac[3] & 0xF), (unsigned)(rtl8168_mac[4] >> 4),
         (unsigned)(rtl8168_mac[4] & 0xF), (unsigned)(rtl8168_mac[5] >> 4),
         (unsigned)(rtl8168_mac[5] & 0xF));
    if (rtl8168_link(0, &link) && link.up) {
        r8168_log_link();
    } else {
        klog(KLOG_INFO, "rtl8168", "no link yet");
    }
    if (r8168_rx_packets || r8168_rx_errors || r8168_rx_dropped || r8168_rxerr_reports ||
        r8168_tx_packets || r8168_tx_stalls || r8168_txerr_reports) {
        klog(KLOG_INFO, "rtl8168",
             "rx %d (%d error, %d dropped, %d error reports), tx %d (%d stalled, %d error reports)",
             r8168_rx_packets, r8168_rx_errors, r8168_rx_dropped, r8168_rxerr_reports,
             r8168_tx_packets, r8168_tx_stalls, r8168_txerr_reports);
    }
    if (r8168_msi_vector < 0) {
        klog(KLOG_INFO, "rtl8168", "polled");
    } else if (r8168_msi_storms > 0) {
        klog(KLOG_INFO, "rtl8168",
             "messages on vector %d: %d, %d idle, %d deferred, masked after %d storm(s), %d by "
             "looks",
             r8168_msi_vector, r8168_msi_entries, r8168_msi_idle, r8168_msi_deferred,
             r8168_msi_storms, r8168_look_work);
    } else if (r8168_msi_entries > 0) {
        klog(KLOG_INFO, "rtl8168", "messages on vector %d: %d, %d idle, %d deferred, %d by looks",
             r8168_msi_vector, r8168_msi_entries, r8168_msi_idle, r8168_msi_deferred,
             r8168_look_work);
    } else {
        klog(KLOG_INFO, "rtl8168", "messages on vector %d: none yet, %d by looks", r8168_msi_vector,
             r8168_look_work);
    }
}

/**
 * The driver table's `stop`: interrupts masked, messages off and their
 * vector given back with its handler once a message sent before then has
 * run it (`isr_vector_sync`), as Linux's free_irq and pci_free_irq_vectors,
 * the receiver and transmitter off with the receive gate closed, and bus
 * mastering cleared, which ends the chip's DMA.
 *
 * The frames the chip has taken are first given R8168_DRAIN_STEPS waits to
 * be sent: the shutdown sends its last log line and then stops the card,
 * and a transmit returns once the descriptor is given to the chip, before
 * the frame has gone. The gate is closed as well as the enables cleared
 * because it is how this chip stops data at the receiver, and the bring-up
 * already uses it so. Bus mastering goes last, since it ends DMA whatever
 * state the chip is in, and the descriptor rings it has addresses for are
 * kernel memory.
 *
 * Safe on a chip that never finished starting, which is how the probe calls
 * it after a failed bring-up. `rtl8168_init` enables bus mastering and can
 * still fail afterwards in the PHY sequence or the hardware start, so this
 * runs against a half-configured chip and assumes none of it. After such a
 * bring-up it gives the buffers back once bus mastering is off, as Linux's
 * rtl_open frees what it allocated when the open fails; a card that came up
 * keeps them for its next bring-up.
 *
 * What it may write depends on how far the bring-up got, and the revision
 * check decides it. One PCI device id covers the whole 8168 family, and the
 * registers this driver uses are the GU's: `MISC` at 0xf0 is the receive
 * gate on this member and something else on older ones. A chip whose
 * revision this driver refused therefore gets only what is safe on any of
 * them, the interrupt mask and the bus, and none of the sequence written for
 * the GU.
 */
static void rtl8168_stop(void *dev)
{
    uint32_t flags = net_lock(); /* after the batch being delivered, if any */
    int was_up = r8168_up;
    uint32_t i;

    (void)dev;
    spin_lock(&r8168_lock);
    r8168_up = 0;
    r8168_generation++;
    r8168_pending = 0;
    if (r8168_mmio != 0) {
        r8168_irq_mask_and_ack();
    }
    spin_unlock(&r8168_lock);
    net_unlock(flags);

    if (r8168_mmio != 0) {
        for (i = 0; i < R8168_DRAIN_STEPS; i++) {
            uint32_t drain_flags = spin_lock_irqsave(&r8168_lock);
            int drained;

            r8168_tx_reclaim();
            drained = r8168_tx_tail == r8168_tx_head;
            if (!drained) {
                io->w8(R8168_TXPOLL, R8168_TXPOLL_NPQ);
            }
            spin_unlock_irqrestore(&r8168_lock, drain_flags);
            if (drained) {
                break;
            }
            io->udelay(R8168_DRAIN_USEC);
        }
        r8168_irq_mask_and_ack();
        if (r8168_msi_vector >= 0) {
            pci_msi_disable(&r8168_pci);
            /* A message sent before the disable runs this handler first. */
            isr_vector_sync(r8168_msi_vector);
            isr_free_vector(r8168_msi_vector);
            r8168_msi_vector = -1;
            r8168_irq_mask_and_ack();
        }
        if ((r8168_xid & R8168_XID_FAMILY_MASK) == R8168_XID_8168GU) {
            io->w8(R8168_CHIPCMD, 0);
            io->w32(R8168_RXCONFIG,
                    io->r32(R8168_RXCONFIG) & ~(uint32_t)R8168_RXCFG_ACCEPT_OK_MASK);
            (void)r8168_enable_rxdvgate();
        }
    }
    if (r8168_pci.vendor_id == 0x10EC && r8168_pci.device_id == 0x8168) {
        pci_disable_bus_master(&r8168_pci);
    }
    /* With bus mastering off the card writes no buffer, and a bring-up
     * that never finished has had no transmit or service in them. */
    if (!was_up) {
        r8168_bufs_free();
    }
}

const struct netdev_ops rtl8168_netdev = {"RTL8168GU",        rtl8168_init,     rtl8168_tx,
                                          rtl8168_stop,       rtl8168_link,     rtl8168_error,
                                          rtl8168_print_info, rtl8168_counters, 0};

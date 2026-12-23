/*
 * i915_uncore.c: forcewake and the GT FIFO of Haswell, through which the
 * driver reads and writes the registers of the GT, after Linux 6.12's
 * intel_uncore.c.
 */

#include "i915.h"
#include "i915_reg.h"

#include "../../arch/arch.h"
#include "../../hrtimer.h"
#include "../../klog.h"
#include "../../rtc.h"
#include "../../lib/kerrno.h"
#include "../../proc/smp.h"

/* The bounds of Linux's waits: an acknowledgement of forcewake
 * (FORCEWAKE_ACK_TIMEOUT_MS), the GT's threads leaving C0's sleep, and
 * room in the GT FIFO (GT_FIFO_TIMEOUT_MS). */
#define I915_FW_ACK_US    50000u
#define I915_FW_THREAD_US 5000u
#define I915_GT_FIFO_US   10000u

/* The release timer's wait, and how much later it may run to share a wake of
 * the processor: Linux's fw_domain_arm_timer gives NSEC_PER_MSEC for both. */
#define I915_FW_TIMER_NS 1000000

/* The GT's registers lie below 0x40000, the one range of Linux's
 * __gen6_fw_ranges, and need forcewake to read. A write waits for room in
 * the GT FIFO below 0x40000 and from 0x116000, Linux's NEEDS_FORCE_WAKE,
 * which gen6_write tests. */
#define I915_GT_REG_END   0x40000u
#define I915_GT_FIFO_HIGH 0x116000u

/** Whether `reg` is a register of the GT, which a read wakes. */
static int i915_gt_reg(uint32_t reg)
{
    return reg < I915_GT_REG_END;
}

/** Whether a write to `reg` goes through the GT FIFO. */
static int i915_gt_fifo_reg(uint32_t reg)
{
    return reg < I915_GT_REG_END || reg >= I915_GT_FIFO_HIGH;
}

static void i915_fw_timer_run(struct hrtimer *timer);

void i915_uncore_init(struct drm_i915_private *i915)
{
    struct i915_hw *hw = &i915->hw;
    uint32_t dbg;

    if (i915_read(hw, FPGA_DBG) & FPGA_DBG_RM_NOCLAIM) {
        klog(KLOG_INFO, "i915", "uncore: an unclaimed access before the bind, cleared");
        i915_write(hw, FPGA_DBG, FPGA_DBG_RM_NOCLAIM);
    }
    dbg = i915_read(hw, GTFIFODBG);
    if (dbg != 0) {
        klog(KLOG_INFO, "i915", "uncore: GT FIFO errors 0x%x before the bind, cleared",
             (unsigned)dbg);
        i915_write(hw, GTFIFODBG, dbg);
    }
    /* WaRsClearFWBitsAtReset: every request bit, the firmware's too. */
    i915_write(hw, FORCEWAKE_MT, I915_MASKED_DISABLE(0xffffu));
    i915->uncore.wake_count = 0;
    i915->uncore.timer_armed = 0;
    i915->uncore.active = 0;
    i915->uncore.gone = 0;
    hrtimer_init(&i915->uncore.timer, i915_fw_timer_run);
    i915->uncore.fifo_count = i915_read(hw, GTFIFOCTL) & GT_FIFO_FREE_ENTRIES_MASK;
}

/**
 * Wake the GT: wait for the last release's acknowledgement to clear, set
 * the kernel's request, wait for its acknowledgement, then for the GT's
 * threads. Under the register lock. 0, or -ETIMEDOUT with no request left
 * set.
 */
static int32_t i915_fw_wake(struct drm_i915_private *i915)
{
    struct i915_hw *hw = &i915->hw;
    int32_t err;

    err = i915_wait_for(hw, "forcewake ack clear", FORCEWAKE_ACK_HSW, FORCEWAKE_KERNEL, 0,
                        I915_FW_ACK_US);
    if (err < 0) {
        return err;
    }
    i915_write(hw, FORCEWAKE_MT, I915_MASKED_ENABLE(FORCEWAKE_KERNEL));
    err = i915_wait_for(hw, "forcewake ack", FORCEWAKE_ACK_HSW, FORCEWAKE_KERNEL, FORCEWAKE_KERNEL,
                        I915_FW_ACK_US);
    if (err < 0) {
        i915_write(hw, FORCEWAKE_MT, I915_MASKED_DISABLE(FORCEWAKE_KERNEL));
        return err;
    }
    /* WaRsForcewakeWaitTC0: Linux warns and goes on. */
    if (i915_wait_for(hw, "gt thread c0", GEN6_GT_THREAD_STATUS_REG,
                      GEN6_GT_THREAD_STATUS_CORE_MASK, 0, I915_FW_THREAD_US) < 0) {
        i915->uncore.thread_timeouts++;
    }
    return 0;
}

/** Whether forcewake is held on the chip: a reference is held or the
 * release timer is armed. Under the register lock. */
static int i915_fw_held(const struct i915_uncore *u)
{
    return u->wake_count != 0 || u->timer_armed;
}

/** Arm the release timer, which withdraws the request one to two
 * milliseconds later unless a reference is held then (`i915_fw_timer_run`),
 * as Linux's fw_domain_arm_timer. Under the register lock, with forcewake
 * held. */
static void i915_fw_arm_timer(struct i915_uncore *u)
{
    u->timer_armed = 1;
    u->active = 0;
    hrtimer_start_range(&u->timer, rtc_monotonic_ns() + I915_FW_TIMER_NS, I915_FW_TIMER_NS);
}

/** Withdraw the kernel's request. Under the register lock, once nothing
 * holds forcewake. */
static void i915_fw_release(struct drm_i915_private *i915)
{
    i915_write(&i915->hw, FORCEWAKE_MT, I915_MASKED_DISABLE(FORCEWAKE_KERNEL));
}

/** The release timer's function, Linux's intel_uncore_fw_release_timer: run
 * once more when a reference was taken or dropped since the timer was armed,
 * and otherwise withdraw the request unless one is held. A timer that a
 * suspend or the teardown disarmed as it came changes nothing. */
static void i915_fw_timer_run(struct hrtimer *timer)
{
    struct i915_uncore *u = rb_entry(timer, struct i915_uncore, timer);
    uint64_t start = arch_cycles();
    uint32_t flags = spin_lock_irqsave(&u->lock);

    if (u->timer_armed && u->active) {
        i915_fw_arm_timer(u);
    } else if (u->timer_armed) {
        u->timer_armed = 0;
        if (u->wake_count == 0) {
            i915_fw_release(rb_entry(u, struct drm_i915_private, uncore));
        }
    }
    spin_unlock_irqrestore(&u->lock, flags);
    (void)bkl_tick_charge(BKL_TICK_I915, start);
}

int32_t i915_forcewake_get(struct drm_i915_private *i915)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t flags = spin_lock_irqsave(&u->lock);
    int32_t err = 0;

    if (u->gone) {
        err = -ENODEV;
    } else if (!i915_fw_held(u)) {
        err = i915_fw_wake(i915);
    } else if (u->timer_armed) {
        u->active = 1;
    }
    if (err == 0) {
        u->wake_count++;
    }
    spin_unlock_irqrestore(&u->lock, flags);
    return err;
}

void i915_forcewake_put(struct drm_i915_private *i915)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t flags = spin_lock_irqsave(&u->lock);

    if (u->gone) {
        spin_unlock_irqrestore(&u->lock, flags);
        return;
    }
    if (u->wake_count == 0) {
        spin_unlock_irqrestore(&u->lock, flags);
        klog(KLOG_ERR, "i915", "forcewake: put with no reference held");
        return;
    }
    if (--u->wake_count == 0) {
        if (u->timer_armed) {
            u->active = 1;
        } else {
            i915_fw_arm_timer(u);
        }
    }
    spin_unlock_irqrestore(&u->lock, flags);
}

/**
 * Have forcewake held for an access that follows under the same hold of
 * the register lock, as Linux's __force_wake_auto: when it is not held,
 * wake the GT and arm the release timer, which lets it go. Under the
 * register lock. 0; -ENODEV once `i915_uncore_fini` has run; the error of
 * `i915_fw_wake`.
 */
static int32_t i915_fw_auto(struct drm_i915_private *i915)
{
    struct i915_uncore *u = &i915->uncore;
    int32_t err;

    if (u->gone) {
        return -ENODEV;
    }
    if (i915_fw_held(u)) {
        return 0;
    }
    err = i915_fw_wake(i915);
    if (err == 0) {
        i915_fw_arm_timer(u);
    }
    return err;
}

uint32_t i915_uncore_read(struct drm_i915_private *i915, uint32_t reg)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t flags, value = 0xffffffffu;

    if (!i915_gt_reg(reg)) {
        return i915_read(&i915->hw, reg);
    }
    flags = spin_lock_irqsave(&u->lock);
    if (i915_fw_auto(i915) == 0) {
        value = i915_read(&i915->hw, reg);
    }
    spin_unlock_irqrestore(&u->lock, flags);
    return value;
}

int32_t i915_uncore_read64(struct drm_i915_private *i915, uint32_t lo, uint32_t hi, int whole,
                           uint64_t *val)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t flags = spin_lock_irqsave(&u->lock);
    int32_t err = i915_fw_auto(i915);

    if (err == 0 && whole) {
        *val = i915_read64_2x32(&i915->hw, lo, hi);
    } else if (err == 0) {
        *val = i915_read(&i915->hw, lo);
        *val |= (uint64_t)i915_read(&i915->hw, hi) << 32;
    }
    spin_unlock_irqrestore(&u->lock, flags);
    return err;
}

void i915_uncore_fini(struct drm_i915_private *i915)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t flags = spin_lock_irqsave(&u->lock);

    if (!u->gone && i915_fw_held(u)) {
        i915_fw_release(i915);
    }
    u->wake_count = 0;
    u->timer_armed = 0;
    u->active = 0;
    u->gone = 1;
    spin_unlock_irqrestore(&u->lock, flags);
    (void)hrtimer_cancel(&u->timer);
}

int32_t i915_uncore_suspend(struct drm_i915_private *i915)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t flags = spin_lock_irqsave(&u->lock);

    if (u->wake_count != 0) {
        spin_unlock_irqrestore(&u->lock, flags);
        return -EBUSY;
    }
    if (!u->gone && u->timer_armed) {
        i915_fw_release(i915);
    }
    u->timer_armed = 0;
    u->active = 0;
    spin_unlock_irqrestore(&u->lock, flags);
    (void)hrtimer_try_to_cancel(&u->timer);
    return 0;
}

/** The wait's condition: more free entries in the GT FIFO than its
 * reserve, the count left in `*arg`. */
static int i915_fifo_has_room(struct i915_hw *hw, void *arg)
{
    uint32_t *n = (uint32_t *)arg;

    *n = i915_read(hw, GTFIFOCTL) & GT_FIFO_FREE_ENTRIES_MASK;
    return *n > GT_FIFO_NUM_RESERVED_ENTRIES;
}

/**
 * Count one entry of the GT FIFO for a write about to be made, reading the
 * free entries again, and waiting for them, once the count is down to the
 * reserve, as Linux's __gen6_gt_wait_for_fifo. Under the register lock.
 */
static void i915_gt_fifo_wait(struct drm_i915_private *i915)
{
    struct i915_uncore *u = &i915->uncore;
    uint32_t n = u->fifo_count;

    if (n <= GT_FIFO_NUM_RESERVED_ENTRIES &&
        i915_wait_until(&i915->hw, "gt fifo", i915_fifo_has_room, &n, I915_GT_FIFO_US) < 0) {
        u->fifo_timeouts++;
        return;
    }
    u->fifo_count = n - 1;
}

void i915_uncore_write(struct drm_i915_private *i915, uint32_t reg, uint32_t value)
{
    uint32_t flags;

    if (!i915_gt_fifo_reg(reg)) {
        i915_write(&i915->hw, reg, value);
        return;
    }
    flags = spin_lock_irqsave(&i915->uncore.lock);
    i915_gt_fifo_wait(i915);
    i915_write(&i915->hw, reg, value);
    spin_unlock_irqrestore(&i915->uncore.lock, flags);
}

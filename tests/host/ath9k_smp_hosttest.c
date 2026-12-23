/*
 * ath9k_smp_hosttest.c: the trial of ath9k_trial_hosttest.c on two
 * processors, for the card's lock: the wireless worker runs on the first,
 * and the chip's messages, or the looks of a polled card, on the second.
 *
 * host-deps: tests/host/ath9k_model.c rach2/sys/network/driver/ath9k/hw.c
 * host-deps: rach2/sys/network/driver/ath9k/eeprom.c
 * host-deps: rach2/sys/network/driver/ath9k/chips.c
 * host-deps: rach2/sys/network/driver/ath9k/io.c
 * host-deps: rach2/sys/network/driver/ath9k/phy.c
 * host-deps: rach2/sys/network/driver/ath9k/calib.c
 * host-deps: rach2/sys/network/driver/ath9k/ani.c
 * host-deps: rach2/sys/network/driver/ath9k/mac.c
 * host-deps: rach2/sys/network/driver/ath9k/recv.c
 * host-deps: rach2/sys/network/driver/ath9k/xmit.c
 * host-deps: rach2/sys/network/driver/ath9k/key.c
 * host-deps: rach2/sys/network/driver/ath9k/intr.c
 * host-deps: rach2/sys/network/driver/ath9k/recover.c
 * host-deps: rach2/sys/network/driver/ath9k/antenna.c
 * host-deps: rach2/sys/network/driver/ath9k/power.c
 * host-deps: rach2/sys/network/driver/ath9k/ampdu.c
 * host-deps: rach2/sys/network/wireless/tx.c rach2/sys/network/wireless/rx.c
 * host-deps: rach2/sys/network/wireless/key.c
 * host-deps: rach2/sys/network/wireless/agg_rx.c
 * host-deps: rach2/sys/network/wireless/rate.c
 * host-deps: rach2/sys/network/wireless/elems.c
 * host-deps: rach2/sys/network/wireless/rc_minstrel.c
 * host-deps: rach2/sys/network/wireless/crypto/aes.c
 * host-deps: rach2/sys/network/wireless/crypto/ccmp.c
 * host-deps: rach2/sys/network/wireless/crypto/bip.c
 * host-deps: rach2/sys/network/wireless/crypto/tkip.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/fiber_host.c
 * host-deps: rach2/sys/lib/crc32.c tests/host/compat/bkltimer_host.c
 * host-cflags: -DTICK_HZ=1000
 *
 * Each processor is a call on a stack of its own (fiber_host.c). At any
 * access to a register, and at any take or give of a lock, the one that runs
 * may give way to the other, by a random sequence that a seed fixes, so that
 * the handler stops in the middle of the worker's work and the worker goes
 * on in the middle of the handler's. The second processor also moves the
 * air: it finishes a chain the chip holds and fills a receive buffer while
 * the worker runs. A processor that finds a lock held gives way until it is
 * free, and the first lets the second finish what it serves before the next
 * millisecond passes, which is far longer than a handler takes.
 *
 * While the station is joined, `churn` makes what the trial does a few times
 * a few hundred times under load: a channel away and back, a fatal error, a key
 * removed while frames name it and another installed, a session stopped and
 * started, and a scan's hold of the BlockAckReqs.
 *
 * With the lock every check of the trial holds, at every seed. Without it,
 * the takes excluding nobody, the trial must fail, or the two did not meet.
 * `ath9k_smp_hosttest N SEED LOOKS` runs once, polled when LOOKS is not 0,
 * and leaves out only the lock's Nth taking place, by the order of their first
 * use, or none and prints the places for an N of 0: for a reader who wants to
 * know what one of them is for.
 */
#include "compat/bkltimer_host.h"
#include "compat/fiber_host.h"

/** The looks due when a millisecond passes: the first processor's, or left
 * for a millisecond at most to the second, which finds them during the
 * worker's accesses. */
static int looks_pass(void);

#define bkl_timers_pass looks_pass
#define main            ath9k_trial_main
#include "ath9k_trial_hosttest.c"
#undef main
#undef bkl_timers_pass

/* The most turns of a run, twice what one with the lock takes: one
 * without it may go round for ever. */
#define TURNS_MAX 1300000u

/* The places that take the card's lock, by the address they return to. */
#define PLACES 40
static const void *places[PLACES];

static uint32_t seed = 1;
static int lock_off;          /* the card's lock excludes nobody */
static const void *place_off; /* or not at this place */
static int place_wanted;      /* the number of that place, from 1 */
static unsigned turns, waits; /* times a processor gave way; those for a lock */
static unsigned in_worker;    /* messages and looks begun during the worker's work */
static int serving;           /* the second processor is in a handler or a look */
static int result, over;

/** The next of the sequence of random numbers (xorshift). */
static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

/** Let the other processor run; the interrupt flag is each one's own. A run
 * whose lock excludes nobody ends at its first failed check, since what it
 * has broken may be a list the driver then walks for ever. */
static void give_way(void)
{
    int irq = cpu_irq_off;

    if (lock_off && failures)
        _exit(1);
    if (++turns > TURNS_MAX) {
        printf("ath9k_smp_hosttest: the run does not end\n");
        fflush(stdout);
        _exit(1);
    }
    fiber_yield();
    cpu_irq_off = irq;
}

static uint32_t often = 3; /* a mask of the random number, 0 for a turn */
static int bare;           /* the one place without the lock is at its work */

/** Perhaps let the other processor run, one time in `often` and one, or
 * always at the work of the one place that goes without the lock. */
static void perhaps(void)
{
    if (fiber_running() >= 0 && (bare || (rnd() & often) == 0))
        give_way();
}

/** Once the second processor has served what it began, run the looks due, or
 * leave them to it for one millisecond; how many ran. */
static int looks_pass(void)
{
    static int left;

    while (serving)
        give_way();
    left = !left && (rnd() & 1);
    return left ? 0 : bkl_timers_pass();
}

/** Whether the lock is left out at the place that returns to `at`. */
static int left_out(const struct spinlock *lock, const void *at)
{
    int i;

    if (lock != &card.lock)
        return 0;
    for (i = 0; i < PLACES && places[i] && places[i] != at; i++)
        ;
    if (i < PLACES && !places[i]) {
        places[i] = at;
        if (i + 1 == place_wanted)
            place_off = at;
    }
    return lock_off || place_off == at;
}

uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    uint32_t flags = kirq_save();

    perhaps();
    if (left_out(lock, __builtin_return_address(0))) {
        bare = !lock_off;
        return flags | 2u;
    }
    while (lock->locked) {
        waits++;
        give_way();
    }
    lock->locked = 1;
    return flags;
}

void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    if (flags & 2u)
        bare = 0;
    else
        lock->locked = 0;
    kirq_restore(flags & 1u);
    perhaps();
}

/* The rounds of `churn`. */
#define ROUNDS 300

/** Install a CCMP key for a peer that is not the AP, whose frames the AP
 * passes over, queue `n` frames that name it, and remove it: it dies with them
 * in the queue, on whatever processor reaps it. */
static void short_key(unsigned n)
{
    static const uint8_t peer[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x77};
    static uint8_t f[64];
    struct wlan_tx_info info;
    struct wlan_key k;
    int slot = -1;

    k_memset(&k, 0, sizeof(k));
    k.cipher = WLAN_CIPHER_SUITE_CCMP;
    k.len = 16;
    k.flags = WLAN_KEY_PAIRWISE;
    k_memcpy(k.peer, peer, 6);
    k_memcpy(k.data, gtk, 16);
    CHECK(registered->ops->set_key(registered, 1, peer, &k, &slot) == 0);
    CHECK(slot >= AR_RSVD_KEYTABLE_ENTRIES && slot != pairwise_slot() &&
          entry_holds((unsigned)slot, gtk, peer));
    k_memset(f, 0, sizeof(f));
    f[0] = 0x40; /* of a kind the AP does not answer */
    k_memcpy(f + 4, peer, 6);
    k_memset(&info, 0, sizeof(info));
    info.flags = WLAN_TX_HW_KEY;
    info.hw_key = (int16_t)slot;
    info.rates[0].count = 1;
    info.rates[1].index = info.rates[2].index = info.rates[3].index = -1;
    while (n--)
        (void)registered->ops->tx(registered, f, sizeof(f), &info);
    CHECK(registered->ops->set_key(registered, 0, peer, &k, &slot) == 0);
}

/** The entries of the key cache that hold a key, and those that die. */
static unsigned entries(void)
{
    unsigned i, n = 0;

    for (i = 0; i < AR_KEY_CACHE_SIZE; i++)
        n += card.keys.entry[i].used != ATH9K_KEY_FREE;
    return n;
}

/** One of what `churn` does, by `what`. */
static void upset(unsigned what)
{
    switch (what) {
    case 0:
        CHECK(registered->ops->config(registered, &card.radio.band.channels[5],
                                      WLAN_FILTER_OTHER_BSS) == 0);
        CHECK(registered->ops->config(registered, &card.radio.band.channels[3], 0) == 0);
        break;
    case 1:
        sync_cause = AR_INTR_SYNC_HOST1_FATAL;
        break;
    case 2:
        CHECK(registered->ops->ampdu_action(registered, WLAN_AMPDU_TX_STOP, ap_mac, 0, 0, 0) == 0);
        CHECK(registered->ops->ampdu_action(registered, WLAN_AMPDU_TX_START, ap_mac, 0,
                                            data.tx_seq[0], 64) == 0);
        break;
    case 3:
        (void)registered->ops->tx_idle(registered, 1);
        run_for(1);
        (void)registered->ops->tx_idle(registered, 0);
        break;
    default:
        short_key(what);
        break;
    }
}

/** Upset the driver ROUNDS times with frames both ways under way, let them
 * end, and check that every datagram taken was heard or reported failed, that
 * nothing is left in a queue, and that the chip has the station's two keys
 * alone. */
static void churn(void)
{
    static uint8_t ip[1400];
    unsigned i, k, sent = 0, data0 = ap.data, failed0 = tx_failed;
    int slot = pairwise_slot();

    k_memset(ip, 0, sizeof(ip));
    ip[0] = 0x45;
    often = 1;
    for (i = 0; i < ROUNDS; i++) {
        for (k = 0; k < 6; k++)
            sent += station_send(0x0800, ip, sizeof(ip), 0) == 0;
        for (k = 0; k < 3; k++)
            ap_data(0x0800, ip, 200, 1, 0, slot);
        upset(rnd() % 8);
        if (i % 4 == 0)
            run_for(1);
    }
    often = 3;
    run_for(600);
    CHECK(ap.data - data0 <= sent && ap.data - data0 + (tx_failed - failed0) >= sent);
    CHECK(card.tx.q[WLAN_AC_BE].count == 0 && card.mac.irq_on && !card.recover.pending);
    CHECK(card.keys.dying == 0 && entries() == 2);
    CHECK(slot >= 0 && entry_holds((unsigned)slot, tk, ap_mac) && entry_holds(1, gtk, 0));
    CHECK(ap.bad == 0 && delivered_bad == 0);
    model_clean("the churn");
}

/** The first processor: the trial, whose own steps are the worker's. */
static void first(void)
{
    result = trial();
    over = 1;
}

/** The second processor: the air moves on by a chain and a frame, and what
 * the chip asks for then is served here. */
static void second(void)
{
    for (;;) {
        unsigned q = rnd() % AR_NUM_QCU;

        if (model.tx[q].count && !model.stuck_tx_dma) {
            if (ap.present)
                ap_finish(q);
            else
                (void)ath9k_model_tx_complete(&model, q, NULL);
        }
        if (registered && station_on)
            ap_air();
        serving = 1;
        if (msi_handler && registered && chip_asks()) {
            msi_handler(0);
            messages++;
            in_worker++;
        } else {
            in_worker += (unsigned)bkl_timers_pass();
        }
        serving = 0;
        give_way();
    }
}

/** Run the trial on the two processors; its failures, at most 255. */
static int run(void)
{
    int next = 1;

    between = perhaps;
    more = churn;
    (void)fiber_start(0, first);
    if (!over)
        (void)fiber_start(1, second);
    while (!over) {
        next ^= 1;
        (void)fiber_resume(next);
    }
    fiber_drop(1);
    printf("ath9k_smp_hosttest: %s, %s: %u turns, %u served beside the worker, %u waits for a "
           "lock\n",
           polled ? "polled" : "messages", lock_off || place_off ? "no lock" : "lock", turns,
           in_worker, waits);
    CHECK(in_worker > 1000);
    return result ? result : failures != 0;
}

/** Run `run` in a process of its own, silent when `quiet`; its pid. */
static pid_t start(int looks, uint32_t from, int no_lock, int quiet)
{
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        polled = looks;
        seed = from;
        lock_off = no_lock;
        if (quiet && (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)))
            _exit(0);
        exit(run());
    }
    return pid;
}

/** Whether process `pid` ended with status 0. */
static int passed(pid_t pid)
{
    int status;

    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0;
}

/** The decimal number `s` begins with. */
static unsigned number(const char *s)
{
    unsigned n = 0;

    while (*s >= '0' && *s <= '9')
        n = n * 10 + (unsigned)(*s++ - '0');
    return n;
}

int main(int argc, char **argv)
{
    pid_t with[4], without[2];
    int i, bad = 0;

    if (argc == 4) {
        place_wanted = (int)number(argv[1]);
        seed = number(argv[2]);
        polled = number(argv[3]) != 0;
        bad = run();
        for (i = 0; place_wanted == 0 && i < PLACES && places[i]; i++)
            printf("%d %p\n", i + 1, places[i]);
        return bad;
    }
    for (i = 0; i < 4; i++)
        with[i] = start(i & 1, (uint32_t)i + 1, 0, 0);
    for (i = 0; i < 2; i++)
        without[i] = start(i, 1, 1, 1);
    for (i = 0; i < 4; i++)
        if (!passed(with[i])) {
            printf("ath9k_smp_hosttest: run %d failed\n", i);
            bad++;
        }
    for (i = 0; i < 2; i++)
        if (passed(without[i])) {
            printf("ath9k_smp_hosttest: %s: passes without the lock\n", i ? "polled" : "messages");
            bad++;
        }
    printf("ath9k_smp_hosttest: %s\n", bad ? "failed" : "ok");
    return bad;
}

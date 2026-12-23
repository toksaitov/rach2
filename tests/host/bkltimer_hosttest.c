/*
 * bkltimer_hosttest.c: the timers that run under the big lock: the tries for
 * the lock, and the deadlines `bkl_timer_by` gathers.
 *
 * host-deps: rach2/sys/tick.c
 */
#include "../../rach2/sys/bkltimer.c"

extern int printf(const char *format, ...);

struct percpu cpu_table[NR_CPUS];
static uint64_t now = 1000; /* the tick count */
static int64_t clock_ns = 5000000;
static int busy;   /* the tries for the lock that fail */
static int depth;  /* the holds of it */
static int waited; /* the takes that waited */
static int panicking;
static int starts;   /* the starts of a timer */
static int64_t soft; /* the time of the last */
static int ran;
static int failures;

#define CHECK(x, what)                                       \
    do {                                                     \
        if (!(x)) {                                          \
            printf("bkltimer_hosttest: FAILED: %s\n", what); \
            failures++;                                      \
        }                                                    \
    } while (0)

/** A cycle count nobody reads. */
uint64_t arch_cycles(void)
{
    return 0;
}

/** The clock the test moves. */
int64_t rtc_monotonic_ns(void)
{
    return clock_ns;
}

/** The count the test moves. */
uint64_t tick_count(void)
{
    return now;
}

/** A tick's time is its number here, to be told from the clock's. */
int64_t timer_tick_at(uint64_t tick)
{
    return (int64_t)tick;
}

/** Whether the test has the kernel panic. */
int k_panicking(void)
{
    return panicking;
}

/** Take the lock, or fail as often as the row asks. */
int bkl_try_enter(void)
{
    if (busy > 0) {
        busy--;
        return 0;
    }
    depth++;
    return 1;
}

/** Take the lock however long it takes. */
void bkl_enter(void)
{
    busy = 0;
    waited++;
    depth++;
}

/** Let it go. */
void bkl_exit(void)
{
    depth--;
}

/** No row is kept. */
uint64_t bkl_tick_charge(int part, uint64_t start)
{
    (void)part;
    return start;
}

/** Record a start. */
void hrtimer_start_range(struct hrtimer *timer, int64_t ns, int64_t slack)
{
    (void)timer;
    (void)slack;
    starts++;
    soft = ns;
}

/** Record a start. */
void hrtimer_start(struct hrtimer *timer, int64_t ns)
{
    hrtimer_start_range(timer, ns, 0);
}

/** No timer of a tree is here to take out. */
int hrtimer_try_to_cancel(struct hrtimer *timer)
{
    (void)timer;
    return 0;
}

/* The deadlines the work names when it runs, 0 for none, and whether it asks
 * to run a millisecond later. */
static uint32_t names[3];
static int asks_soon;
static void work(void);
static struct bkl_timer timer = BKL_TIMER_INIT(work, 0);

/** The work: it holds the lock, and names its deadlines. */
static void work(void)
{
    int i;

    CHECK(depth == 1, "the work runs under the lock");
    ran++;
    for (i = 0; i < 3; i++) {
        if (names[i] != 0) {
            bkl_timer_by(&timer, names[i]);
        }
        if (asks_soon && i == 1) {
            bkl_timer_soon(&timer);
        }
    }
}

/** Set what the next row counts to nothing. */
static void clear(void)
{
    starts = ran = waited = 0;
    names[0] = names[1] = names[2] = 0;
    asks_soon = 0;
}

/** A busy lock is tried again a millisecond later, and waited for at the
 * sixteenth try. */
static void tries(void)
{
    int i;

    clear();
    busy = 3;
    for (i = 0; i < 3; i++) {
        bkl_timer_event(&timer.timer);
        CHECK(ran == 0 && starts == i + 1 && soft == clock_ns + 1000000,
              "a busy lock is tried again");
    }
    bkl_timer_event(&timer.timer);
    CHECK(ran == 1 && waited == 0 && depth == 0 && starts == 3,
          "and the work runs once it is free");
    clear();
    busy = 100;
    for (i = 0; i < 16; i++) {
        bkl_timer_event(&timer.timer);
    }
    CHECK(ran == 1 && waited == 1 && depth == 0, "the sixteenth try waits");
}

/** Only a sooner deadline moves the timer, and one that has passed is the
 * next tick's, also where the count's low half wraps. */
static void sooner(void)
{
    clear();
    bkl_timer_by(&timer, 1100);
    CHECK(starts == 1 && soft == 1100, "the first deadline starts the timer");
    bkl_timer_by(&timer, 1200);
    bkl_timer_by(&timer, 1100);
    CHECK(starts == 1, "a later one does not move it");
    bkl_timer_by(&timer, 1050);
    CHECK(starts == 2 && soft == 1050, "a sooner one does");
    bkl_timer_by(&timer, 900);
    CHECK(starts == 3 && soft == 1001, "one that has passed is the next tick's");
    bkl_timer_event(&timer.timer);
    CHECK(ran == 1 && starts == 3, "work that names none leaves the timer stopped");
    now = 0x1FFFFFFF0ull;
    bkl_timer_by(&timer, 0x10u);
    CHECK(starts == 4 && soft == 0x200000010ll, "the low half may wrap");
    bkl_timer_event(&timer.timer);
    now = 1000;
}

/** Of the deadlines the work names the soonest starts the timer, once, also
 * when the work ran early. */
static void gathered(void)
{
    clear();
    names[0] = 1300;
    names[1] = 1150;
    names[2] = 1400;
    bkl_timer_event(&timer.timer);
    CHECK(ran == 1 && starts == 1 && soft == 1150, "the soonest of three starts the timer once");
    bkl_timer_by(&timer, 1200);
    CHECK(starts == 1, "and stands afterwards");
    names[1] = 0;
    now = 1150;
    bkl_timer_event(&timer.timer);
    CHECK(starts == 2 && soft == 1300, "the next run waits for the next");
    now = 1000;
}

/** A poll a millisecond away takes the place of a deadline, is asked for
 * once, and does not outlast the work's next run. */
static void soon(void)
{
    clear();
    bkl_timer_by(&timer, 1100);
    bkl_timer_soon(&timer);
    CHECK(starts == 2 && soft == clock_ns + 1000000, "a poll is a millisecond away");
    clock_ns += 400000;
    bkl_timer_soon(&timer);
    bkl_timer_by(&timer, 1001);
    CHECK(starts == 2, "and nothing puts it off");
    names[0] = 1300;
    names[2] = 1200;
    asks_soon = 1;
    bkl_timer_event(&timer.timer);
    CHECK(ran == 1 && starts == 3 && soft == clock_ns + 1000000,
          "work that asks for one among its deadlines is polled again");
    asks_soon = 0;
    bkl_timer_event(&timer.timer);
    CHECK(ran == 2 && starts == 4 && soft == 1200, "and waits for the soonest once it does not");
    names[0] = names[2] = 0;
    bkl_timer_event(&timer.timer);
    CHECK(ran == 3 && starts == 4, "or for nothing");
}

/** The looks fall on one grid whoever asks for them, always ahead. */
static void looks(void)
{
    clear();
    now = 4 * IDLE_LOOK_TICKS;
    bkl_timer_look(&timer);
    CHECK(starts == 1 && soft == 5 * IDLE_LOOK_TICKS, "a look is a whole wait away on the grid");
    bkl_timer_event(&timer.timer);
    now = 5 * IDLE_LOOK_TICKS - 1;
    bkl_timer_look(&timer);
    CHECK(starts == 2 && soft == 5 * IDLE_LOOK_TICKS, "and at the grid's next count off it");
    bkl_timer_event(&timer.timer);
    now = 1000;
}

/** A panic starts no timer. */
static void panics(void)
{
    clear();
    panicking = 1;
    bkl_timer_by(&timer, 1100);
    bkl_timer_soon(&timer);
    CHECK(starts == 0, "a panic starts no timer");
    panicking = 0;
    bkl_timer_by(&timer, 1100);
    CHECK(starts == 1, "and leaves none marked as started");
    bkl_timer_event(&timer.timer);
}

/** Run the rows. */
int main(void)
{
    tries();
    sooner();
    gathered();
    soon();
    looks();
    panics();
    printf("bkltimer_hosttest: %s\n", failures ? "FAILED" : "PASS");
    return failures != 0;
}

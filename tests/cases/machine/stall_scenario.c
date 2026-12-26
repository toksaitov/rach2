/*
 * stall_scenario.c: the scenario of the stall suite,
 * tests/cases/machine.stall.json: the load that stalled the Lenovo, with
 * sshd probed and a stream kept through the guest's echo service from the
 * host while it runs, and in machine.stall.usb keys pressed on a USB
 * keyboard at a steady pace, judged by the kernel's counts and the peer's.
 * Beside the load's records it prints when the guest itself stood, by QEMU's
 * answers and KVM's counts, so that a delay or a lost press of that time is
 * not taken for the kernel's.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "history_json.h"
#include "lifecycle.h"

/* The keys pressed in turn, QEMU's qcodes, in the order the load's key
 * reader (tests/kvm/stall-load.c) expects them. */
static const char key_order[] = "1234567890qwertyuiopasdfghjklzxcvbnm";

/* One press and release of a key through QMP's input-send-event. */
#define KEY_EVENT                                                                            \
    "{\"type\": \"key\", \"data\": {\"down\": %s, \"key\": {\"type\": \"qcode\", \"data\": " \
    "\"%c\"}}}"

/* The time from one question to QEMU to the next, ms, where the load asks for
 * no keys; with keys it is their period. */
#define BEAT_MS 100u
/* What each question asks: how often the host's interrupts have taken each
 * processor out of the guest. QEMU takes the processors out of the guest one
 * after the other to answer. A processor leaves at once whatever Rach2 does,
 * its interrupts off too, so a later answer than STAND_MS is a time in which
 * QEMU, or the host under it, stood. */
#define EXITS_ASKED                                                              \
    "{\"target\": \"vcpu\", \"providers\": [{\"provider\": \"kvm\", \"names\": " \
    "[\"irq_exits\"]}]}"
#define STAND_MS   50.0
/* A processor that leaves the guest for the host's interrupts more often than
 * this each millisecond stands: some 1 is usual, and some 200 is KVM under
 * Hyper-V sending itself an interrupt before the guest has taken the software
 * interrupt of a system call, again and again (dev-log/95-ext4/upstream.md). */
#define EXITS_A_MS 40.0
#define PROCESSORS 4u

/* What the load's USB readers counted in one phase. */
struct usb_count {
    int seen; /* the phase's line was read */
    unsigned keys, lost, errors;
    unsigned long long kib;
};

/* The key presses the scenario has sent. */
struct presses {
    unsigned period;      /* ms between presses, from the load; 0 for none */
    unsigned sent;        /* presses sent */
    struct timespec next; /* when the next press is due */
    double late;          /* the longest a press was sent past its time, s */
};

/* The times in which the guest itself stood. All but `late` and `exits` are in
 * seconds, of the monotonic clock where they are a time. */
struct stands {
    double begun;             /* the first question */
    double asked;             /* the last answer whose counts were taken, or 0 */
    double from, to;          /* the stand under way; `to` is 0 for none */
    double late;              /* its latest answer, ms */
    int64_t exits;            /* the most exits of one processor in it */
    int64_t last[PROCESSORS]; /* each processor's exits at the last answer */
    unsigned n, due;          /* the stands that ended, and the presses due in them */
    double total, longest;    /* their time in all, and the longest one's */
};

/* What the guest's records and the peer's result said. */
struct result {
    int capacity;      /* the holder runs past memory's capacity */
    int readings;      /* the load reached its readings */
    int status;        /* the guest's status line, -1 before it */
    unsigned died;     /* workers that died */
    int holder_killed; /* the holder died of SIGKILL */
    unsigned long long kills;
    unsigned long long high_events, high_current, high_limit;
    unsigned long long low_events, low_faults, other_faults;
    int low;  /* the protected program lived to the readings */
    int peer; /* the peer's result line was read */
    unsigned long probes, answered, failed, echo_failed;
    unsigned long long returned;
    double longest, mean, longest_wait;
    struct usb_count usb[2]; /* the baseline and the hold */
    struct presses keys;
    struct stands stands;
};

/** Take what a USB reader's record `text`, after `stall-load: usb `, says of
 * the baseline or the hold. */
static void take_usb(struct result *r, const char *text)
{
    struct usb_count u;
    char phase[16];

    memset(&u, 0, sizeof(u));
    if (sscanf(text,
               "%15s keys %u lost %u longest %*f ms read %*f ms; stick %llu KiB longest %*f ms "
               "errors %u",
               phase, &u.keys, &u.lost, &u.kib, &u.errors) != 5) {
        return;
    }
    u.seen = 1;
    if (strcmp(phase, "baseline") == 0) {
        r->usb[0] = u;
    } else if (strcmp(phase, "hold") == 0) {
        r->usb[1] = u;
    }
}

/** Take what record `text`, a line after `stall-load: `, says. */
static void take(struct result *r, const char *text)
{
    char name[32];
    int sig;

    if (strncmp(text, "memory ", 7) == 0) {
        r->capacity = strstr(text, "mode capacity") != NULL;
    } else if (strncmp(text, "phase readings", 14) == 0) {
        r->readings = 1;
    } else if (sscanf(text, "died %31s pid %*d signal %d", name, &sig) == 2) {
        r->died++;
        r->holder_killed |= strcmp(name, "holder0") == 0 && sig == 9;
    } else if (strncmp(text, "died ", 5) == 0) {
        r->died++;
    } else if (sscanf(text, "usb ready keys every %u ms", &r->keys.period) == 1) {
    } else if (strncmp(text, "usb ", 4) == 0) {
        take_usb(r, text + 4);
    } else if (sscanf(text, "result: kills %llu", &r->kills) == 1) {
    } else if (sscanf(text, "result: high events %llu current %llu high %llu", &r->high_events,
                      &r->high_current, &r->high_limit) == 3) {
    } else if (sscanf(text, "result: low events %llu majflt %llu others %llu", &r->low_events,
                      &r->low_faults, &r->other_faults) == 3) {
        r->low = 1;
    } else {
        (void)sscanf(text, "status %d", &r->status);
    }
}

/** Whether `text` is a five-second record of the baseline or the hold, such
 * as "hold 19.3 s free ...", and not the phase's closing "longest sleep". */
static int window_record(const char *text)
{
    if (strncmp(text, "baseline ", 9) == 0) {
        text += 9;
    } else if (strncmp(text, "hold ", 5) == 0) {
        text += 5;
    } else {
        return 0;
    }
    return strncmp(text, "longest ", 8) != 0;
}

/** Seconds of the monotonic clock. */
static double clock_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** Take each processor's exits from QEMU's answer `reply` to EXITS_ASKED.
 *
 * @return the most that one processor made since the last answer; 0 for the
 *         first answer and for one without counts, as under TCG. */
static int64_t take_exits(struct stands *s, const char *reply)
{
    struct eh_json *doc = reply != NULL ? eh_json_parse(reply) : NULL;
    const struct eh_json *list = doc != NULL ? eh_json_get(doc, "return") : NULL, *cpu, *stats;
    int64_t most = 0, n;
    unsigned i = 0;

    for (cpu = list != NULL ? list->child : NULL; cpu != NULL && i < PROCESSORS; cpu = cpu->next) {
        stats = eh_json_get(cpu, "stats");
        stats = stats != NULL && stats->child != NULL ? eh_json_get(stats->child, "value") : NULL;
        n = stats != NULL && stats->type == 'n' ? stats->number : s->last[i];
        if (s->asked != 0 && n - s->last[i] > most) {
            most = n - s->last[i];
        }
        s->last[i++] = n;
    }
    eh_json_free(doc);
    return most;
}

/** Print the stand under way, if there is one, and add it to those that
 * ended. `period` is the ms between presses, or 0. */
static void stand_ends(struct stands *s, unsigned period)
{
    double length = s->to - s->from;
    unsigned due = period != 0 ? (unsigned)(length * 1e3 / period) : 0;

    if (s->to == 0) {
        return;
    }
    printf("stall_scenario: the guest itself stood at %.1f s for %.0f ms: latest answer %.1f ms, "
           "most exits of a processor %lld, presses due %u\n",
           s->from - s->begun, length * 1e3, s->late, (long long)s->exits, due);
    fflush(stdout);
    s->n++;
    s->due += due;
    s->total += length;
    s->longest = length > s->longest ? length : s->longest;
    s->to = s->late = 0;
    s->exits = 0;
}

/** Ask QEMU for the processors' exits, and begin, lengthen or end a stand by
 * what it answers and how late: later than `sent`, when the beat's first
 * command went, a key press or this one.
 *
 * @return 1, or 0 when QEMU could not be asked. An error it answers with, as
 *         one without the command does, still has its time. */
static int ask(struct lc *l, struct etude_case_machine *guest, struct result *r, double sent)
{
    struct stands *s = &r->stands;
    double now, late;
    char *reply = NULL;
    int64_t exits;
    enum etude_status st;
    int storm, counted;

    s->begun = s->begun == 0 ? sent : s->begun;
    st = etude_qmp(guest, "query-stats", EXITS_ASKED, &reply);
    now = clock_s();
    late = (now - sent) * 1e3;
    if (st != ETUDE_OK && st != ETUDE_FAILED) {
        free(reply);
        lc_halt(l, st, "a question to QEMU");
        return 0;
    }
    /* A short time since the last counts, as between presses sent late, tells
     * no storm. */
    counted = (now - s->asked) * 1e3 >= STAND_MS;
    exits = counted ? take_exits(s, reply) : 0;
    free(reply);
    storm = (double)exits > EXITS_A_MS * (now - s->asked) * 1e3;
    if (late >= STAND_MS || storm) {
        if (s->to == 0) {
            s->from = storm ? s->asked : sent;
        }
        s->to = now;
        s->late = late > s->late ? late : s->late;
        s->exits += storm ? exits : 0;
    } else {
        stand_ends(s, r->keys.period);
    }
    s->asked = counted ? now : s->asked;
    return 1;
}

/** Send the next key's press and release at its time. The library reads the
 * console while QMP's reply is awaited.
 *
 * @return 1, or 0 when the press could not be sent. */
static int press(struct lc *l, struct etude_case_machine *guest, struct presses *k)
{
    char args[320], key = key_order[k->sent % (sizeof(key_order) - 1)];
    char *reply;
    enum etude_status st;

    snprintf(args, sizeof(args), "{\"events\": [" KEY_EVENT ", " KEY_EVENT "]}", "true", key,
             "false", key);
    st = etude_qmp(guest, "input-send-event", args, &reply);
    free(reply);
    if (st != ETUDE_OK) {
        lc_halt(l, st, "a key press");
        return 0;
    }
    k->sent++;
    return 1;
}

/** Until a whole record of the load follows console offset `at`, press a key
 * each period, if the load asked for keys, and ask QEMU for the processors'
 * exits.
 *
 * @return 1 when the record is there, 0 when QEMU could not be asked. */
static int beats(struct lc *l, struct etude_case_machine *guest, uint64_t at, struct result *r)
{
    struct presses *k = &r->keys;
    unsigned period = k->period != 0 ? k->period : BEAT_MS;
    uint64_t found, end;
    struct timespec t;
    double late, sent;

    while (etude_console_find(guest, "stall-load: ", at, &found) != ETUDE_OK ||
           etude_console_find(guest, "\n", found, &end) != ETUDE_OK) {
        if (r->stands.begun == 0 || (k->period != 0 && k->sent == 0)) {
            clock_gettime(CLOCK_MONOTONIC, &k->next);
        }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &k->next, NULL) == EINTR) {
        }
        clock_gettime(CLOCK_MONOTONIC, &t);
        late = (double)(t.tv_sec - k->next.tv_sec) + (double)(t.tv_nsec - k->next.tv_nsec) / 1e9;
        k->late = k->period != 0 && late > k->late ? late : k->late;
        sent = clock_s();
        if ((k->period != 0 && !press(l, guest, k)) || !ask(l, guest, r, sent)) {
            return 0;
        }
        k->next.tv_nsec += (long)period * 1000000L;
        k->next.tv_sec += k->next.tv_nsec / 1000000000L;
        k->next.tv_nsec %= 1000000000L;
    }
    return 1;
}

/** Read and print each of the load's records until its status, marking
 * progress at each five-second record of the baseline and the hold; between
 * them watch for a stand of the guest itself and, once the load asks for
 * keys, press them. */
static void records(struct lc *l, struct etude_case_machine *guest, uint64_t at, struct result *r)
{
    static const char prefix[] = "stall-load: ";
    uint64_t from, windows = 0;
    char *line;

    while (r->status < 0 && beats(l, guest, at, r) && lc_wait(l, guest, prefix, &at, NULL)) {
        from = at - (sizeof(prefix) - 1);
        if (!lc_wait(l, guest, "\n", &at, NULL)) {
            return;
        }
        line = lc_console(l, "guest", from, at);
        if (line == NULL) {
            return;
        }
        printf("%s", line);
        fflush(stdout);
        if (window_record(line + sizeof(prefix) - 1)) {
            etude_progress(l->c, "window", ++windows);
        }
        take(r, line + sizeof(prefix) - 1);
        free(line);
    }
    stand_ends(&r->stands, r->keys.period);
    printf("stall_scenario: the guest itself stood %u times, %.0f ms in all, %.0f ms at most\n",
           r->stands.n, r->stands.total * 1e3, r->stands.longest * 1e3);
    if (r->keys.period != 0) {
        printf("stall_scenario: keys sent %u, one every %u ms, the longest past its time %.1f ms, "
               "due while the guest itself stood %u\n",
               r->keys.sent, r->keys.period, r->keys.late * 1e3, r->stands.due);
    }
    fflush(stdout);
}

/** Read the peer's result line from its kept output, and print it. */
static void peer_result(struct etude_case *c, struct result *r)
{
    const char *path = etude_evidence(c, "peer.1.out");
    FILE *fp = path != NULL ? fopen(path, "r") : NULL;
    char line[512];

    while (fp != NULL && fgets(line, sizeof(line), fp) != NULL) {
        if (sscanf(line,
                   "stall_peer: result: probes %lu answered %lu failed %lu longest %lf s mean %lf "
                   "s; echo sent %*u KiB returned %llu KiB longest wait %lf s failed %lu",
                   &r->probes, &r->answered, &r->failed, &r->longest, &r->mean, &r->returned,
                   &r->longest_wait, &r->echo_failed) == 8) {
            r->peer = 1;
            printf("%s", line);
        }
    }
    if (fp != NULL) {
        fclose(fp);
    }
}

/** Start the peer on the case's two ports, run the load to its status, and
 * stop the peer. */
static void load(struct lc *l, struct etude_case_machine *guest, uint64_t at, struct result *r)
{
    char ssh[16], echo[16];
    char *args[] = {ssh, echo, NULL};
    struct etude_case_service *peer = NULL;
    struct etude_termination end;
    enum etude_status st;

    snprintf(ssh, sizeof(ssh), "%u", etude_port(l->c, 0));
    snprintf(echo, sizeof(echo), "%u", etude_port(l->c, 1));
    st = etude_service(l->c, "peer", args, &peer, &end);
    if (st != ETUDE_OK) {
        lc_halt(l, st, "the peer");
        return;
    }
    records(l, guest, at, r);
    st = etude_service_stop(peer, &end);
    if (st != ETUDE_OK) {
        lc_halt(l, st, "the peer's stop");
        return;
    }
    peer_result(l->c, r);
}

/** Report the assertion of the USB readers: presses came in the baseline
 * and the hold, and the stick was read in the hold with no read failing.
 * The delays and the presses lost are printed, not judged. */
static void judge_usb(struct lc *l, const struct result *r)
{
    char why[200];

    snprintf(why, sizeof(why),
             "baseline %u presses, %u read errors; hold %u presses, %llu KiB read, %u read errors",
             r->usb[0].keys, r->usb[0].errors, r->usb[1].keys, r->usb[1].kib, r->usb[1].errors);
    lc_assert(l, "usb",
              r->usb[0].seen && r->usb[1].seen && r->usb[0].keys > 0 && r->usb[1].keys > 0 &&
                  r->usb[1].kib > 0 && r->usb[0].errors == 0 && r->usb[1].errors == 0,
              why);
}

/** Report the assertions from what the guest and the peer said; with `usb`,
 * the USB readers' in place of memory.high's and memory.low's, which the
 * capacity and bursts cases judge without the USB load beside them. `last`:
 * the holder takes the protected pages too, once nothing else is left. */
static void judge(struct lc *l, const struct result *r, int usb, int last)
{
    char why[200];

    lc_assert(l, "load", r->readings && r->status == 0,
              "the load did not reach its readings or its status was not 0");
    snprintf(why, sizeof(why), "probes %lu answered %lu failed %lu, echo returned %llu failed %lu",
             r->probes, r->answered, r->failed, r->returned, r->echo_failed);
    lc_assert(l, "answered",
              r->peer && r->probes > 0 && r->answered == r->probes && r->failed == 0 &&
                  r->returned > 0 && r->echo_failed == 0,
              why);
    snprintf(why, sizeof(why), "%llu OOM kills and %u workers died, the holder %s", r->kills,
             r->died, r->holder_killed ? "among them" : "not among them");
    lc_assert(l, "victim",
              r->capacity ? r->kills == 1 && r->died == 1 && r->holder_killed
                          : r->kills == r->died && r->died == (unsigned)r->holder_killed,
              why);
    if (usb) {
        judge_usb(l, r);
        return;
    }
    snprintf(why, sizeof(why), "memory.high %llu, %llu events, memory.current %llu", r->high_limit,
             r->high_events, r->high_current);
    lc_assert(l, "high",
              r->high_limit > 0 && r->high_events > 0 &&
                  r->high_current <= r->high_limit + r->high_limit / 8u,
              why);
    /* With no swap the capacity's holder takes every page there is, the
     * protected ones last, whose program then reads them back. Linux 6.18's
     * takes 735 faults there against 709 of the others, so that case asks for
     * no more than theirs. */
    snprintf(why, sizeof(why), "%s%llu major faults under memory.low against %llu of the others",
             r->low ? "" : "the protected program died; ", r->low_faults, r->other_faults);
    lc_assert(l, "low",
              r->low && r->other_faults > 0 && r->low_faults * (last ? 1u : 4u) <= r->other_faults,
              why);
}

/** Boot the guest, run the load beside the peer and judge it. The library
 * stops QEMU and the peer on every exit and keeps the console on failure. */
int etude_scenario(struct etude_case *c)
{
    static const char *const ids[] = {"load", "answered", "victim", "high", "low", NULL};
    static const char *const usb_ids[] = {"load", "answered", "victim", "usb", NULL};
    int usb = strcmp(etude_case_id(c), "machine.stall.usb") == 0;
    struct lc l;
    struct etude_case_machine *guest;
    struct result r;
    uint64_t at = 0;

    memset(&r, 0, sizeof(r));
    r.status = -1;
    lc_begin(&l, c, usb ? usb_ids : ids);
    if (lc_step(&l, "boot") && (guest = lc_boot(&l, "guest")) != NULL) {
        if (lc_wait(&l, guest, "stall-load: ready", &at, NULL) && lc_step(&l, "load")) {
            load(&l, guest, at, &r);
        }
        lc_quit(&l, guest, NULL);
    }
    if (lc_ok(&l)) {
        judge(&l, &r, usb, strcmp(etude_case_id(c), "machine.stall.capacity") == 0);
    }
    return lc_finish(&l);
}

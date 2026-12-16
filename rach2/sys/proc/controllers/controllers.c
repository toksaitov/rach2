/*
 * controllers.c: the cgroup controllers' start at boot (component.h) and the
 * helpers their files share.
 */

#include "controllers.h"

#include "../../component.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../panic.h"
#include "../../timer.h"
#include "../process.h"

void ctl_text_init(struct ctl_text *t, void *buf, uint32_t count, uint64_t offset)
{
    t->buf = buf;
    t->left = count;
    t->used = 0;
    t->skip = offset;
}

void ctl_put(struct ctl_text *t, const char *s)
{
    uint32_t n = (uint32_t)k_strlen(s);

    if (t->skip >= n) {
        t->skip -= n;
        return;
    }
    s += (uint32_t)t->skip;
    n -= (uint32_t)t->skip;
    t->skip = 0;
    if (n > t->left) {
        n = t->left;
    }
    k_memcpy(t->buf + t->used, s, n);
    t->used += n;
    t->left -= n;
}

void ctl_num(struct ctl_text *t, uint64_t n)
{
    char buf[21];
    size_t i = sizeof(buf);
    uint64_t rem;

    buf[--i] = 0;
    do {
        n = tick_div64(n, 10u, &rem);
        buf[--i] = (char)('0' + rem);
    } while (n);
    ctl_put(t, buf + i);
}

void ctl_max(struct ctl_text *t, uint64_t n)
{
    if (n == CTL_MAX) {
        ctl_put(t, "max");
    } else {
        ctl_num(t, n);
    }
    ctl_put(t, "\n");
}

void ctl_pair(struct ctl_text *t, const char *key, uint64_t n)
{
    ctl_put(t, key);
    ctl_put(t, " ");
    ctl_num(t, n);
    ctl_put(t, "\n");
}

int ctl_parse_max(const char *s, uint32_t len, uint64_t *out)
{
    uint64_t v = 0;
    uint32_t i;

    if (len != 0 && s[len - 1] == '\n') {
        len--;
    }
    if (len == 3 && s[0] == 'm' && s[1] == 'a' && s[2] == 'x') {
        *out = CTL_MAX;
        return 0;
    }
    if (len == 0) {
        return -EINVAL;
    }
    for (i = 0; i < len; i++) {
        uint32_t d = (uint32_t)(s[i] - '0');

        /* 1844674407370955161 is CTL_MAX / 10, whose remainder is 5. */
        if (d > 9 || v > 1844674407370955161ull || (v == 1844674407370955161ull && d > 5)) {
            return -EINVAL;
        }
        v = v * 10u + d;
    }
    *out = v;
    return 0;
}

/** The controllers' park at a thread's return to user mode: the freezer's
 * first, then the CPU cap's (`signal_set_park`). */
static int controllers_park(void)
{
    return freezer_park() || cpu_park();
}

/** Register each controller and its files, in Linux's order, and the
 * park of the freezer and the CPU cap. */
void controllers_start(void)
{
    if (cpu_register() || memory_register() || pids_register() || freezer_register()) {
        k_panic("controllers: cannot register");
    }
    signal_set_park(controllers_park);
}

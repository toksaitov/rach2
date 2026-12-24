# sites.py TREE: has debugfs's bkl/tick show, after its rows, each place that
# took the big lock: the thread, whether an interrupt or a call, six return
# addresses above the take, the holds and their cycles. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/proc/smp.c'
s=open(t).read()
def sub(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a[:70])
    s=s.replace(a,b)
sub('static struct bkl_thread_count bkl_threads[BKL_THREAD_SLOTS];\n','''static struct bkl_thread_count bkl_threads[BKL_THREAD_SLOTS];
#define SITE_SLOTS 1024
#define SITE_PCS   7
static struct site_count {
    uintptr_t pc[SITE_PCS];
    char comm[16];
    uint32_t holds, irq, nr;
    uint64_t held, waited;
} sites[SITE_SLOTS];
static uint32_t sites_lost;
static struct site_count site_now[NR_CPUS];

static int site_same(const struct site_count *a, const struct site_count *b)
{
    int i;

    for (i = 0; i < SITE_PCS && a->pc[i] == b->pc[i]; i++) {
    }
    if (i < SITE_PCS || a->irq != b->irq || a->nr != b->nr) {
        return 0;
    }
    for (i = 0; i < 16 && a->comm[i] == b->comm[i]; i++) {
    }
    return i == 16;
}
''')
i=s.index('static void bkl_mark_hold(struct percpu *cpu)\n{\n')
j=s.index('    cpu->bkl_mark_at = arch_cycles();\n',i)
s=s[:j]+'''    {
        struct site_count *n = &site_now[arch_cpu_id()];
        const char *frame = (const char *)__builtin_frame_address(0);
        uintptr_t fp = (uintptr_t)frame, low = fp;
        uintptr_t end = (fp | (KERNEL_STACK_SIZE - 1u)) - 32u;
        int k;

        for (k = 0; k < SITE_PCS; k++) {
            n->pc[k] = 0;
        }
        for (k = 0; k < SITE_PCS && fp >= low && fp < end && fp % sizeof(fp) == 0; k++) {
            n->pc[k] = ((const uintptr_t *)fp)[1];
            low = fp + 1u;
            fp = ((const uintptr_t *)fp)[0];
        }
        n->irq = in_interrupt() ? 1u : 0u;
        n->nr = p && p->in_syscall && !p->kthread_entry ? (uint32_t)p->orig_nr : 9999u;
        k_memset(n->comm, 0, sizeof(n->comm));
        if (p) {
            k_memcpy(n->comm, p == cpu->idle ? "idle" : p->comm, p == cpu->idle ? 5u : 15u);
        }
    }
'''+s[j:]
sub('    if (!cpu->bkl_unfiltered) {\n        bkl_hold_count(','''    {
        const struct site_count *n = &site_now[c];
        uint32_t h = n->irq + n->nr * 31u, k;

        for (k = 0; k < SITE_PCS; k++) {
            h = h * 33u + (uint32_t)n->pc[k];
        }
        for (k = 0; k < SITE_SLOTS; k++) {
            struct site_count *q = &sites[(h + k) % SITE_SLOTS];

            if (q->holds == 0) {
                *q = *n;
                q->held = q->waited = 0;
            }
            if (site_same(q, n)) {
                q->holds++;
                q->held += held;
                q->waited += waited;
                break;
            }
        }
        if (k == SITE_SLOTS) {
            sites_lost++;
        }
    }
    if (!cpu->bkl_unfiltered) {
        bkl_hold_count(''')
sub(r'''        text_dec(&t, snap[row].held);
        text_ch(&t, '\n');
    }
''',r'''        text_dec(&t, snap[row].held);
        text_ch(&t, '\n');
    }
    for (row = 0; row < SITE_SLOTS; row++) {
        const struct site_count *q = &sites[row];

        if (q->holds != 0) {
            text_str(&t, q->irq ? "site irq " : "site - ");
            text_str(&t, q->comm[0] ? q->comm : "?");
            text_ch(&t, ' ');
            text_dec(&t, q->nr);
            text_ch(&t, ' ');
            text_dec(&t, q->holds);
            text_ch(&t, ' ');
            text_dec(&t, timer_cycles_us(q->held));
            text_ch(&t, ' ');
            text_dec(&t, timer_cycles_us(q->waited));
            for (c = 0; c < SITE_PCS; c++) {
                text_ch(&t, ' ');
                text_hex(&t, q->pc[c]);
            }
            text_ch(&t, '\n');
        }
    }
    text_str(&t, "sites_lost ");
    text_dec(&t, sites_lost);
    text_ch(&t, '\n');
''')
i=s.index('int32_t smp_tick_store(void *data'); j=s.index('\n    return ',i)
s=s[:j]+'\n    k_memset(sites, 0, sizeof(sites));\n    sites_lost = 0;'+s[j:]
open(t,'w').write(s)

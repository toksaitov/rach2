# sites.py TREE: has debugfs's bkl/tick show, after its rows, each place that
# took the big lock: the thread, its ABI and call, the kind of file or the path
# the call named, and seven return addresses above the take, with the holds and
# their time. Test only.
import sys
r=sys.argv[1]+'/rach2/sys/'
s=''
def sub(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a[:70])
    s=s.replace(a,b)
s=open(r+'mm/usercopy.c').read()
sub('''    room = user_string_room((__force uintptr_t)src, n);
    return user_string_end(arch_user_strcpy(dst, (const char __force *)src, room), room, n);''','''    room = user_string_room((__force uintptr_t)src, n);
    {
        int left = arch_user_strcpy(dst, (const char __force *)src, room);

        site_path(dst, room);
        return user_string_end(left, room, n);
    }''')
sub('int strncpy_from_user(char *dst, const char __user *src, uint32_t n)\n','void site_path(const char *text, uint32_t room);\nint strncpy_from_user(char *dst, const char __user *src, uint32_t n)\n')
open(r+'mm/usercopy.c','w').write(s)
s=open(r+'arch/x86/isr.c').read()
sub('int isr_call_compat(const process_t *p)\n','''uint32_t site_call(const process_t *p, uintptr_t *a);
uint32_t site_call(const process_t *p, uintptr_t *a)
{
    const isr_params_t *f = proc_user_frame(p);

    *a = (uintptr_t)SC_ARG(f, 0);
    return (p->in_syscall ? (uint32_t)p->orig_nr : (uint32_t)SC_NR(f)) + (SC_COMPAT(f) ? 1000u : 0u);
}

int isr_call_compat(const process_t *p)
''')
open(r+'arch/x86/isr.c','w').write(s)
s=open(r+'proc/smp.c').read()
i=s.index('#include'); s=s[:i]+'#include "../fs/vfs.h"\n#include "../fs/fd.h"\n'+s[i:]
sub('static struct bkl_thread_count bkl_threads[BKL_THREAD_SLOTS];\n','''static struct bkl_thread_count bkl_threads[BKL_THREAD_SLOTS];
#define SITE_SLOTS 8192
#define SITE_PCS   7
#define SITE_TEXT  28
static struct site_count {
    uintptr_t pc[SITE_PCS];
    char comm[16];
    char file[SITE_TEXT];
    uint32_t holds, irq, nr;
    uint64_t held, waited, max;
} sites[SITE_SLOTS];
static uint32_t sites_lost;
static struct site_count site_now[NR_CPUS];
static char site_paths[4096][SITE_TEXT];
uint32_t site_call(const struct process *p, uintptr_t *a);
void site_path(const char *text, uint32_t room);

/* Copy the end of the text, a run of digits as one #. */
static void site_text(char *to, const char *from, uint32_t room)
{
    uint32_t n = 0, i, k = 0;

    while (n < room && from[n]) {
        n++;
    }
    for (i = n > SITE_TEXT - 6 ? n - (SITE_TEXT - 6) : 0; i < n && k < SITE_TEXT - 6; i++) {
        char c = from[i];

        if (c >= '0' && c <= '9') {
            if (k > 0 && to[k - 1] == '#') {
                continue;
            }
            c = '#';
        }
        to[k++] = c <= ' ' || c > '~' ? '_' : c;
    }
    to[k] = 0;
}

void site_path(const char *text, uint32_t room)
{
    if (current_proc) {
        site_text(site_paths[current_proc->pid % 4096u], text, room);
    }
}

static void site_file(char *to, const struct process *p, uint32_t nr, uintptr_t a)
{
    static const uint16_t byfd[] = {0, 1, 3, 5, 8, 16, 17, 18, 19, 20, 54, 72, 217, 295, 296,
                                    1003, 1004, 1006, 1019, 1054, 1108, 1140, 1145, 1146, 1180,
                                    1181, 1197, 1220, 1221, 1333};
    uint32_t i;
    const fd_entry_t *e;
    const char *t;

    for (i = 0; i < sizeof(byfd) / sizeof(byfd[0]) && byfd[i] != nr; i++) {
    }
    if (sizeof(uintptr_t) == 4 || i == sizeof(byfd) / sizeof(byfd[0])) {
        k_memcpy(to, site_paths[p->pid % 4096u], SITE_TEXT);
        return;
    }
    to[0] = 0;
    if (!p->fds || a >= (uintptr_t)p->fds->cap) {
        return;
    }
    e = fd_table_entry(p->fds, (int)a);
    if (e->ofd && e->ofd->vmnt) {
        site_text(to, e->ofd->opened ? e->ofd->opened->text : "vmnt", 200);
        t = e->ofd->vmnt->type->name;
        for (i = 0; to[i]; i++) {
        }
        to[i++] = ':';
        for (; i < SITE_TEXT - 1 && *t; t++) {
            to[i++] = *t;
        }
        to[i] = 0;
        return;
    }
    t = "0123456789abcdef";
    to[0] = 't';
    to[1] = t[(uint32_t)e->type >> 4 & 15u];
    to[2] = t[(uint32_t)e->type & 15u];
    to[3] = '@';
    for (i = 0; i < 16; i++) {
        to[4 + i] = t[(uintptr_t)e->ops >> (60 - 4 * i) & 15u];
    }
    to[20] = 0;
}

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
    if (i < 16) {
        return 0;
    }
    for (i = 0; i < SITE_TEXT && a->file[i] == b->file[i]; i++) {
    }
    return i == SITE_TEXT;
}
''')
i=s.index('static void bkl_mark_hold(struct percpu *cpu)\n{\n')
j=s.index('    cpu->bkl_mark_at = arch_cycles();\n',i)
s=s[:j]+'''    {
        struct site_count *n = &site_now[arch_cpu_id()];
        const char *frame = (const char *)__builtin_frame_address(0);
        uintptr_t fp = (uintptr_t)frame, low = fp, arg;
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
        n->nr = 9999u;
        k_memset(n->file, 0, sizeof(n->file));
        if (p && p != cpu->idle && !p->kthread_entry && p->kernel_stack && !n->irq) {
            n->nr = site_call(p, &arg);
            site_file(n->file, p, n->nr, arg);
            for (k = 0; k < SITE_TEXT && n->file[k]; k++) {
            }
            for (; k < SITE_TEXT; k++) {
                n->file[k] = 0;
            }
        }
        k_memset(n->comm, 0, sizeof(n->comm));
        if (p) {
            k_memcpy(n->comm, p == cpu->idle ? "idle" : p->comm, p == cpu->idle ? 5u : 15u);
            for (k = 0; k < 15; k++) {
                if (n->comm[k] == ' ') {
                    n->comm[k] = '_';
                } else if (n->comm[k] >= '0' && n->comm[k] <= '9') {
                    n->comm[k] = '#';
                }
            }
        }
    }
'''+s[j:]
sub('    if (!cpu->bkl_unfiltered) {\n        bkl_hold_count(','''    {
        const struct site_count *n = &site_now[c];
        uint32_t h = n->irq + n->nr * 31u, k;

        for (k = 0; k < SITE_PCS; k++) {
            h = h * 33u + (uint32_t)n->pc[k];
        }
        for (k = 0; k < SITE_TEXT; k++) {
            h = h * 33u + (uint32_t)(unsigned char)n->file[k];
        }
        for (k = 0; k < SITE_SLOTS; k++) {
            struct site_count *q = &sites[(h + k) % SITE_SLOTS];

            if (q->holds == 0) {
                *q = *n;
                q->held = q->waited = q->max = 0;
            }
            if (site_same(q, n)) {
                q->holds++;
                q->held += held;
                q->waited += waited;
                if (held > q->max) {
                    q->max = held;
                }
                break;
            }
        }
        if (k == SITE_SLOTS) {
            sites_lost++;
        }
    }
    if (!cpu->bkl_unfiltered) {
        bkl_hold_count(''')
sub(r'''        text_dec(&t, timer_cycles_us(snap[row].max));
        text_ch(&t, '\n');
    }
''',r'''        text_dec(&t, timer_cycles_us(snap[row].max));
        text_ch(&t, '\n');
    }
    for (row = 0; row < SITE_SLOTS; row++) {
        const struct site_count *q = &sites[row];

        if (q->holds != 0) {
            text_str(&t, q->irq ? "site irq " : "site - ");
            text_str(&t, q->comm[0] ? q->comm : "?");
            text_ch(&t, ' ');
            text_str(&t, q->file[0] ? q->file : "-");
            text_ch(&t, ' ');
            text_dec(&t, q->nr);
            text_ch(&t, ' ');
            text_dec(&t, q->holds);
            text_ch(&t, ' ');
            text_dec(&t, timer_cycles_us(q->held));
            text_ch(&t, ' ');
            text_dec(&t, timer_cycles_us(q->waited));
            text_ch(&t, ' ');
            text_dec(&t, timer_cycles_us(q->max));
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
open(r+'proc/smp.c','w').write(s)

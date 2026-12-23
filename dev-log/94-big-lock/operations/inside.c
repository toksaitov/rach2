/* inside: a QEMU plugin that counts what the kernel runs inside one function.
 *
 *     qemu-system-x86_64 -accel tcg -smp 1 \
 *         -plugin inside.so,from=ADDR,to=ADDR[+ADDR...],out=FILE ...
 *
 * `from` is the address of the function's first instruction and `to` those of
 * its returns, in hexadecimal. FILE gets the number of calls, then for each
 * block of kernel code run between the two its address, its instructions and
 * its runs; inside.py sums them by function. One processor only, and an
 * interrupt within the function is counted with it. Written to the plugins'
 * interface of QEMU 11.1, version 7; 10.2 passes other arguments. */
#include <inttypes.h>
#include <qemu-plugin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KERNEL_FIRST 0xffff000000000000ull
#define RETURNS      16

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

/* A translated block. One address may have several, translated anew. */
struct block {
    uint64_t at;
    size_t insns;
    int starts, ends; /* holds the function's entry, one of its returns */
    unsigned long long runs;
    struct block *next;
};

static struct block *blocks;
static uint64_t from, to[RETURNS];
static int returns, within;
static unsigned long long calls;
static const char *out = "inside.out";

static void ran(unsigned int cpu, void *arg)
{
    struct block *b = arg;

    (void)cpu;
    if (b->starts) {
        within = 1;
        calls++;
    }
    if (within) {
        b->runs++;
    }
    if (b->ends) {
        within = 0;
    }
}

static void translated(struct qemu_plugin_tb *tb, void *arg)
{
    struct block *b;
    size_t i;
    int k;

    (void)arg;
    if (qemu_plugin_tb_vaddr(tb) < KERNEL_FIRST) {
        return;
    }
    b = calloc(1, sizeof(*b));
    if (!b) {
        abort();
    }
    b->at = qemu_plugin_tb_vaddr(tb);
    b->insns = qemu_plugin_tb_n_insns(tb);
    b->next = blocks;
    blocks = b;
    for (i = 0; i < b->insns; i++) {
        uint64_t at = qemu_plugin_insn_vaddr(qemu_plugin_tb_get_insn(tb, i));

        b->starts |= at == from;
        for (k = 0; k < returns; k++) {
            b->ends |= at == to[k];
        }
    }
    qemu_plugin_register_vcpu_tb_exec_cb(tb, ran, QEMU_PLUGIN_CB_NO_REGS, b);
}

static void ended(void *arg)
{
    FILE *f = fopen(out, "w");
    struct block *b;

    (void)arg;
    if (!f) {
        perror(out);
        return;
    }
    fprintf(f, "calls %llu\n", calls);
    for (b = blocks; b; b = b->next) {
        if (b->runs) {
            fprintf(f, "%" PRIx64 " %zu %llu\n", b->at, b->insns, b->runs);
        }
    }
    fclose(f);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc,
                                           char **argv)
{
    int i;

    (void)info;
    for (i = 0; i < argc; i++) {
        if (strncmp(argv[i], "from=", 5) == 0) {
            from = strtoull(argv[i] + 5, NULL, 16);
        } else if (strncmp(argv[i], "to=", 3) == 0) {
            char *at = argv[i] + 3;

            while (*at && returns < RETURNS) {
                to[returns++] = strtoull(at, &at, 16);
                at += *at == '+';
            }
        } else if (strncmp(argv[i], "out=", 4) == 0) {
            out = strdup(argv[i] + 4);
        } else {
            return -1;
        }
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    qemu_plugin_register_atexit_cb(id, ended, NULL);
    return 0;
}

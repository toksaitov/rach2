/*
 * lines.c: a QEMU plugin that writes each block the kernel runs and each word
 * of memory it touches between the FROMth and the TOth run of the block at
 * MARK: "x PC BYTES INSNS" and "m PC ADDRESS w|r". lines.py reads it.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

struct block {
    uint64_t at;
    unsigned int bytes, insns;
};

static uint64_t mark, from, to, seen;
static int on;
static FILE *out;

static void ran(unsigned int cpu, void *arg)
{
    struct block *b = arg;

    (void)cpu;
    if (b->at == mark) {
        seen++;
        on = seen >= from && seen < to;
        if (seen >= from && seen <= to) {
            fprintf(out, "mark\n");
        }
        if (seen == to) {
            fclose(out);
            exit(0);
        }
    }
    if (on) {
        fprintf(out, "x %" PRIx64 " %u %u\n", b->at, b->bytes, b->insns);
    }
}

static void touched(unsigned int cpu, qemu_plugin_meminfo_t info, uint64_t at, void *pc)
{
    (void)cpu;
    if (on) {
        fprintf(out, "m %" PRIx64 " %" PRIx64 " %c\n", (uint64_t)(uintptr_t)pc, at,
                qemu_plugin_mem_is_store(info) ? 'w' : 'r');
    }
}

static void translated(struct qemu_plugin_tb *tb, void *arg)
{
    struct block *b;
    size_t i, n = qemu_plugin_tb_n_insns(tb);

    (void)arg;
    if (qemu_plugin_tb_vaddr(tb) < 0xffff000000000000ull) {
        return;
    }
    b = malloc(sizeof(*b));
    b->at = qemu_plugin_tb_vaddr(tb);
    b->insns = n;
    b->bytes = 0;
    for (i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);

        b->bytes += qemu_plugin_insn_size(insn);
        qemu_plugin_register_vcpu_mem_cb(insn, touched, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW,
                                         (void *)(uintptr_t)qemu_plugin_insn_vaddr(insn));
    }
    qemu_plugin_register_vcpu_tb_exec_cb(tb, ran, QEMU_PLUGIN_CB_NO_REGS, b);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc,
                                           char **argv)
{
    int i;

    (void)info;
    for (i = 0; i < argc; i++) {
        if (strncmp(argv[i], "mark=", 5) == 0) {
            mark = strtoull(argv[i] + 5, NULL, 16);
        } else if (strncmp(argv[i], "from=", 5) == 0) {
            from = strtoull(argv[i] + 5, NULL, 10);
        } else if (strncmp(argv[i], "to=", 3) == 0) {
            to = strtoull(argv[i] + 3, NULL, 10);
        } else if (strncmp(argv[i], "out=", 4) == 0) {
            out = fopen(argv[i] + 4, "w");
        }
    }
    if (!out || !mark) {
        return -1;
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, translated, NULL);
    return 0;
}

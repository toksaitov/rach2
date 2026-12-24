"""Throwaway: iolog.py, run in the top of a checkout: a log of each request of the
block layer in /sys/kernel/debug/bkl/iolog, with its time, task and callers. A
digit written there marks the log, and 0 empties it first. record.py reads it."""
F='rach2/'  # run in the top of a checkout
p=F+'sys/block/request.c'; s=open(p).read()
top='''
#include "../mm/usercopy.h"
uint32_t bcache_dirty_count(void);
#define IOLOG_ROWS 49152
struct iolog_row {
    uint32_t at, us, lba, count, flags;
    int pid;
    char kind, comm[15];
    uintptr_t up[16];
};
static struct iolog_row iolog[IOLOG_ROWS];
static uint32_t iolog_n;
void iolog_add(int kind, uint64_t lba, uint32_t count, uint32_t flags, uint32_t start, const uintptr_t *fp);
int32_t iolog_show(void *data, char *buf, uint32_t cap);
int32_t iolog_store(void *data, const char __user *buf, uint32_t len);
void iolog_add(int kind, uint64_t lba, uint32_t count, uint32_t flags, uint32_t start, const uintptr_t *fp)
{
    uint32_t at = __sync_fetch_and_add(&iolog_n, 1u);
    struct iolog_row *r;
    int i;

    if (at >= IOLOG_ROWS) {
        return;
    }
    r = &iolog[at];
    r->at = start;
    r->us = timer_now_us() - start;
    r->lba = (uint32_t)lba;
    r->count = count;
    r->flags = flags;
    r->kind = (char)kind;
    r->pid = current_proc ? (int)current_proc->pid : -1;
    if (current_proc) {
        k_memcpy(r->comm, current_proc->comm, 14);
    }
    for (i = 0; i < 16; i++) {
        uintptr_t next;

        if (!fp || (uintptr_t)fp < 0xffff800000000000ul) {
            r->up[i] = 0;
            continue;
        }
        r->up[i] = fp[1];
        next = fp[0];
        fp = next > (uintptr_t)fp && next - (uintptr_t)fp < 16384u ? (const uintptr_t *)next : 0;
    }
}
int32_t iolog_show(void *data, char *buf, uint32_t cap)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t i, len = 0, n = iolog_n < IOLOG_ROWS ? iolog_n : IOLOG_ROWS;
    int k, d;

    (void)data;
    for (i = 0; i < n; i++) {
        const struct iolog_row *r = &iolog[i];
        uintptr_t v[22];
        char line[440];
        uint32_t at = 0;

        line[at++] = r->kind;
        line[at++] = ' ';
        for (k = 0; k < 14 && r->comm[k]; k++) {
            line[at++] = r->comm[k] == ' ' ? '_' : r->comm[k];
        }
        v[0] = r->at;
        v[1] = r->us;
        v[2] = r->lba;
        v[3] = r->count;
        v[4] = r->flags;
        v[5] = (uintptr_t)r->pid;
        for (k = 0; k < 16; k++) {
            v[6 + k] = r->up[k];
        }
        for (k = 0; k < 22; k++) {
            int on = 0;

            line[at++] = ' ';
            for (d = 60; d >= 0; d -= 4) {
                uint32_t nib = (uint32_t)(v[k] >> d) & 15u;

                if (nib || on || d == 0) {
                    line[at++] = hex[nib];
                    on = 1;
                }
            }
        }
        line[at++] = '\\n';
        for (k = 0; k < (int)at; k++, len++) {
            if (len < cap) {
                buf[len] = line[k];
            }
        }
    }
    return (int32_t)len;
}
int32_t iolog_store(void *data, const char __user *buf, uint32_t len)
{
    char c = 0;

    (void)data;
    if (len == 0 || copy_from_user(&c, buf, 1) != 0) {
        return -EFAULT;
    }
    if (c == '0') {
        iolog_n = 0;
    }
    iolog_add('M', (uint64_t)(unsigned char)c, bcache_dirty_count(), 0, timer_now_us(), 0);
    return (int32_t)len;
}
'''
i=s.rindex('\n#include'); i=s.index('\n',i+1)
# after the last include and any conditional that holds it
s=s[:i]+'\n'+top+s[i:]
s=s.replace("    count_in_flight(device, disk, -1);\n    if (rc == 0) {\n        uint32_t us = timer_now_us() - start;\n\n        flags = pool_lock();\n        count_transfer(&device->stats, write, count, us);",
"    count_in_flight(device, disk, -1);\n    iolog_add(write ? 'W' : 'R', block_submitter_lba(device, lba), count, block_submitter(device)->backing ? 1u : 0u, start, __builtin_frame_address(0));\n    if (rc == 0) {\n        uint32_t us = timer_now_us() - start;\n\n        flags = pool_lock();\n        count_transfer(&device->stats, write, count, us);",1)
assert "iolog_add(write" in s
a="        rc = req_run_frames(device, lba + done, chunk, frames + done / BLOCK_REQ_SECTORS);\n"
assert s.count(a)==1
s=s.replace(a,"        uint32_t t0 = timer_now_us();\n\n"+a+"        iolog_add('P', block_submitter_lba(device, lba + done), chunk, 0, t0, __builtin_frame_address(0));\n")
# the chunk's declaration comes first
s=s.replace("        uint32_t chunk = count - done > most ? most : count - done;\n\n        uint32_t t0 = timer_now_us();\n","        uint32_t chunk = count - done > most ? most : count - done;\n        uint32_t t0 = timer_now_us();\n",1)
a="        if (rc != 0) {\n            break;\n        }\n        started += chunk;\n"
assert s.count(a)==1
s=s.replace(a,"        iolog_add('A', block_submitter_lba(device, lba + started), chunk, 0, timer_now_us(), __builtin_frame_address(0));\n"+a)
a="    return flush_device(device);\n}"
assert s.count(a)==1
s=s.replace(a,"    {\n        uint32_t t0 = timer_now_us();\n        int rc = flush_device(device);\n\n        iolog_add('F', 0, 0, block_submitter(device)->backing ? 1u : 0u, t0, __builtin_frame_address(0));\n        return rc;\n    }\n}")
open(p,'w').write(s)
p=F+'kernel.c'; s=open(p).read()
s=s.replace("static const struct debugfs_text_ops bkl_profile_ops","int32_t iolog_show(void *data, char *buf, uint32_t cap);\nint32_t iolog_store(void *data, const char __user *buf, uint32_t len);\nstatic const struct debugfs_text_ops iolog_ops = {iolog_show, iolog_store};\nstatic const struct debugfs_text_ops bkl_profile_ops",1)
s=s.replace('    if (debugfs_create_text("bkl/calls"','    (void)debugfs_create_text("bkl/iolog", 0644u, &iolog_ops, NULL);\n    if (debugfs_create_text("bkl/calls"',1)
assert 'bkl/iolog' in s
open(p,'w').write(s)

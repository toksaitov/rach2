#!/usr/bin/env python3
"""trace.py: add to the kernel's sources the log lines that waits.py reads (task
6804). For a scratch tree alone, from its root; `git checkout rach2/sys` takes
them out.

The i915 driver then logs, after `i915: t6804:`, each wait for a buffer's pages of
0.1 s or more and each buffer of 256 pages or more, whatever its wait; and each
purge and each free of such a buffer marked DONTNEED, with the time since its
mark. The fault handler logs, once a second for each of the desktop's programs,
how often and how long they reclaimed before a fault, by the kind of page: a
device object's, a shared file's, one in swap, or another.
"""

import sys

I915 = "rach2/sys/drm/i915/"
MS = "* (1000u / TICK_HZ)"
AGE = f"(uint32_t)(tick_count() - obj->t_marked) {MS}"


def edit(name, pairs):
    """Replace in the file `name` the first text of each pair, there once."""
    with open(name) as f:
        text = f.read()
    for old, new in pairs:
        if text.count(old) != 1:
            sys.exit(f"trace: {name}: {text.count(old)} times, and not once: {old}")
        text = text.replace(old, new)
    with open(name, "w") as f:
        f.write(text)


def gone(what, indent):
    """The log line of a buffer marked DONTNEED that lost its pages."""
    return (f'{indent}klog(KLOG_INFO, "i915", "t6804: %s: {what} %u pages, %u ms after DONTNEED",\n'
            f'{indent}     current_proc ? current_proc->comm : "none", obj->pages.held, {AGE});\n')


edit(I915 + "i915.h", [
    ("    struct drm_i915_gem_object *free_next;\n",
     "    struct drm_i915_gem_object *free_next;\n    uint64_t t_marked;\n")])
edit(I915 + "i915_gem.c", [
    ("static int object_reclaim(void)\n{", "static int object_reclaim(uint32_t *gave)\n{"),
    ("    got = mem_reclaim();\n", "    got = mem_reclaim();\n    *gave = got;\n"),
    ("    uint64_t since = 0; /*",
     "    uint32_t gave = 0, batches = 0, sum = 0, slept = 0, bottom = 0;\n    int reserve;\n"
     "    uint64_t t0, begin = tick_count();\n    uint64_t since = 0; /*"),
    ("            progress = object_reclaim();\n",
     "            t0 = tick_count();\n            reserve = frame_free_count() <= mem_reserve_frames();\n"
     "            progress = object_reclaim(&gave);\n            slept += (uint32_t)(tick_count() - t0);\n"
     "            bottom += reserve ? (uint32_t)(tick_count() - t0) : 0u;\n            batches++;\n            sum += gave;\n"),
    ("    if (waits) {\n        page_wait_end(i915, 0);\n    }\n",
     "    if (waits) {\n        page_wait_end(i915, 0);\n    }\n"
     "    if (n >= 256u || tick_count() - begin >= TICK_HZ / 10u) {\n"
     '        klog(KLOG_INFO, "i915", "t6804: %s: %u pages, %u ms: %u batches gave %u, %u ms in reclaim, %u ms of it at the reserve",\n'
     f'             current_proc ? current_proc->comm : "none", n, (uint32_t)(tick_count() - begin) {MS}, batches, sum,\n'
     f"             slept {MS}, bottom {MS});\n    }}\n"),
    ("            i915->gem.shrinker.madvised++;\n",
     "            i915->gem.shrinker.madvised++;\n            obj->t_marked = tick_count();\n"),
    ("    int taken = i915_gem_lock(i915);\n\n    if (!taken && !i915->gem.no_yield) {",
     "    int taken = i915_gem_lock(i915);\n\n    if (obj->pages.held >= 256u && obj->madv == I915_MADV_DONTNEED) {\n"
     + gone("freed", " " * 8) + "    }\n    if (!taken && !i915->gem.no_yield) {")])
edit(I915 + "i915_gem_shrinker.c", [
    ('#include "i915.h"\n', '#include "i915.h"\n#include "../../klog.h"\n'),
    ("                got += i915_gem_object_truncate(obj);\n",
     "                if (obj->pages.held >= 256u) {\n" + gone("purged", " " * 20)
     + "                }\n                got += i915_gem_object_truncate(obj);\n")])
edit("rach2/sys/mm/paging.c", [
    ("static int vm_resolve_once(struct mm *mm, uintptr_t addr, int write, uintptr_t as_limit,\n"
     "                           int *balanced, int force)\n{",
     """static uint32_t t_n[4][4], t_ms[4][4];
static uint64_t t_said[4];

static int t_who(const char *c)
{
    static const char *const names[4] = {"labwc", "rdp-connection", "rdp-session", "pattern"};
    int i, k;

    for (i = 0; i < 4; i++) {
        for (k = 0; names[i][k] && c[k] == names[i][k]; k++) {
        }
        if (!names[i][k]) {
            return i;
        }
    }
    return -1;
}

static void t_note(int who, int kind, uint64_t t0)
{
    uint64_t now = tick_count();
    uint32_t *n = t_n[who], *m = t_ms[who];
    int i;

    n[kind]++;
    m[kind] += (uint32_t)(now - t0) * (1000u / TICK_HZ);
    if (now - t_said[who] < TICK_HZ) {
        return;
    }
    t_said[who] = now;
    klog(KLOG_INFO, "vm", "t6804: %s: reclaim before faults: device %u, %u ms; shared %u, %u ms; swap %u, %u ms; other %u, %u ms",
         current_proc->comm, n[0], m[0], n[1], m[1], n[2], m[2], n[3], m[3]);
    for (i = 0; i < 4; i++) {
        n[i] = 0;
        m[i] = 0;
    }
}

static int vm_resolve_once(struct mm *mm, uintptr_t addr, int write, uintptr_t as_limit,
                           int *balanced, int force)
{"""),
    ("            (void)balance_unlocked(mm); /* a lost lock ends the caller's loop */\n            return -1;",
     """            int who = current_proc ? t_who(current_proc->comm) : -1;
            pte_t *te = user_pte(dir, addr);
            int kind = vma && (vma->prot & VM_PROT_IO)              ? 0
                       : te && PTE_IS_SWAP(*te)                    ? 2
                       : vma && vma->file && vma->file->share      ? 1
                                                                   : 3;
            uint64_t t0 = tick_count();

            (void)balance_unlocked(mm); /* a lost lock ends the caller's loop */
            if (who >= 0) {
                t_note(who, kind, t0);
            }
            return -1;""")])

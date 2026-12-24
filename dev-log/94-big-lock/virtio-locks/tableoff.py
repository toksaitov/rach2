# tableoff.py TREE: a kernel on which off=BITS of its line leaves out a
# protection of the debugfs files: 1 the mode lock over the text of an EDID
# override, 2 the mutex over a fair server's pair, 4 the claim of the lockup
# test's sleep, 8 the description held for a seek, 16 the mutex over the text of
# bkl/profile, 32 the big lock over the text of bkl/trace, 64 the GEM lock over
# i915's reads of the chip, 128 the GEM lock over first light. With any, and
# with 1024, which leaves nothing out, the windows they close are milliseconds
# wide and a freed EDID or status page is filled with a pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
BITS = [1, 2, 4, 8, 16, 32, 64, 128, 1024]
def load(p):
    s = open(T + p).read()
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    return s if p == 'syscall.c' else s[:i] + '\nextern unsigned int call_off;\nvoid call_wait(unsigned int n);\n' + s[i:]
def save(p, s): open(T + p, 'w').write(s)
def one(s, a, b, n=1):
    assert s.count(a) == n, (a, s.count(a))
    return s.replace(a, b)
def within(s, name, a, b, n=1):
    i = s.index(name); i = s.rindex('\n', 0, i) + 1
    j = s.index('\n}\n', i) + 3
    return s[:i] + one(s[i:j], a, b, n) + s[j:]

s = load('syscall.c')
i = s.index('\n', s.rindex('\n#include "') + 1) + 1
s = s[:i] + '''#include "udelay.h"

unsigned int call_off;
void call_wait(unsigned int n);
void call_wait(unsigned int n) { if (call_off) k_udelay(n); }
''' + s[i:]
s = one(s, 'void init_syscall(void)\n{\n    uint32_t i;\n', '''void init_syscall(void)
{
    static const char *const words[] = {%s};
    static const unsigned int bits[] = {%s};
    uint32_t i;

    for (i = 0; i < %d; i++) if (kcmdline_has(words[i])) call_off = bits[i];
''' % (', '.join('"off=%d"' % b for b in BITS), ', '.join(map(str, BITS)), len(BITS)))
save('syscall.c', s)

# 1
s = load('drm/drm_debugfs.c')
s = within(s, 'static int32_t edid_show(', '    drm_modeset_lock_nointr(connector->dev);\n', '    if (!(call_off & 1)) drm_modeset_lock_nointr(connector->dev);\n')
s = within(s, 'static int32_t edid_show(', '        emit_bytes(&e, (const char *)connector->edid_override, connector->edid_override_len);\n',
           '''        const char *was = (const char *)connector->edid_override;
        uint32_t n = connector->edid_override_len;
        call_wait(200);
        emit_bytes(&e, was, n);
''')
s = within(s, 'static int32_t edid_show(', '    drm_modeset_unlock(connector->dev);\n', '    if (!(call_off & 1)) drm_modeset_unlock(connector->dev);\n')
save('drm/drm_debugfs.c', s)
s = load('drm/drm_edid.c')
s = within(s, 'int32_t drm_edid_override_set(', '    kfree(connector->edid_override);\n', '    if (call_off && connector->edid_override) k_memset(connector->edid_override, 0x6b, connector->edid_override_len);\n    kfree(connector->edid_override);\n')
s = within(s, 'void drm_edid_override_reset(', '    kfree(connector->edid_override);\n', '    if (call_off && connector->edid_override) k_memset(connector->edid_override, 0x6b, connector->edid_override_len);\n    kfree(connector->edid_override);\n')
save('drm/drm_edid.c', s)

# 2
s = load('proc/sched_debug.c')
s = within(s, 'static int32_t server_store(', '    mutex_lock(&server_mutex);\n', '    if (!(call_off & 2)) mutex_lock(&server_mutex);\n')
s = within(s, 'static int32_t server_store(', '    rc = sched_set_fair_server(', '    call_wait(200);\n    rc = sched_set_fair_server(')
s = within(s, 'static int32_t server_store(', '    mutex_unlock(&server_mutex);\n', '    if (!(call_off & 2)) mutex_unlock(&server_mutex);\n')
save('proc/sched_debug.c', s)

# 4
s = load('watchdog.c')
s = within(s, 'static int test_claim(', '    return arch_atomic_xchg(', '''    if (call_off & 4) {
        if (test_busy) return -EBUSY;
        call_wait(1000);
        test_busy = 1;
        return 0;
    }
    return arch_atomic_xchg(''')
save('watchdog.c', s)

# 8
s = load('syscall_fs.c')
s = within(s, 'static int64_t seek_ops(', '    struct open_file *held = ops_offset_held(entry);\n', '    struct open_file *held = (call_off & 8) ? NULL : ops_offset_held(entry);\n')
s = within(s, 'static int64_t seek_ops(', '        entry->ofd->offset = (uint64_t)at;\n', '        call_wait(100);\n        entry->ofd->offset = (uint64_t)at;\n')
save('syscall_fs.c', s)
s = load('fs/debugfs.c')
s = within(s, 'static int32_t text_read_locked(', '    ofd->offset = off + n;\n', '    if (off) call_wait(200);\n    ofd->offset = off + n;\n')
save('fs/debugfs.c', s)

# 16, 32
s = load('proc/smp.c')
s = within(s, 'int32_t smp_profile_show(', '    mutex_lock(&profile_mutex);\n', '    if (!(call_off & 16)) mutex_lock(&profile_mutex);\n')
s = within(s, 'int32_t smp_profile_show(', '    text_str(&t, "\\nlost ");\n', '    call_wait(5000);\n    text_str(&t, "\\nlost ");\n')
s = within(s, 'int32_t smp_profile_show(', '    mutex_unlock(&profile_mutex);\n', '    if (!(call_off & 16)) mutex_unlock(&profile_mutex);\n')
s = within(s, 'int32_t smp_trace_show(', '    int taken = !bkl_held();\n', '    int taken = !bkl_held() && !(call_off & 32);\n')
s = within(s, 'static int32_t trace_change(', '        kfree(rows);\n', '        if (call_off) k_memset(rows, 0x6b, 65536);\n        kfree(rows);\n')
s = within(s, 'int32_t smp_trace_show(', '                k_memcpy(buf + sizeof(bkl_trace), bkl_trace_rows, bytes);\n', '                k_memcpy(buf + sizeof(bkl_trace), was, bytes);\n')
s = within(s, 'int32_t smp_trace_show(', '            k_memcpy(buf, &bkl_trace, sizeof(bkl_trace));\n', '            k_memcpy(buf, &bkl_trace, sizeof(bkl_trace));\n            was = bkl_trace_rows;\n            call_wait(500);\n')
s = within(s, 'int32_t smp_trace_show(', '    uint32_t bytes;\n', '    uint32_t bytes;\n    const struct bkl_trace_row *was;\n')
save('proc/smp.c', s)

# 64
s = load('drm/i915/i915_debugfs.c')
s = within(s, 'static int32_t awake_show(int32_t (*show)(void *, char *, uint32_t), void *data, char *buf,\n                          uint32_t cap)\n{',
           '    taken = i915_gem_lock(i915);\n', '    taken = (call_off & 64) ? 0 : i915_gem_lock(i915);\n')
s = within(s, 'static int32_t awake_show(int32_t (*show)(void *, char *, uint32_t), void *data, char *buf,\n                          uint32_t cap)\n{',
           '    i915_gem_unlock(i915, taken);\n', '    if (!(call_off & 64)) i915_gem_unlock(i915, taken);\n')
s = within(s, 'static void engine_dump(', '        hexdump_ring(e, en->hws, I915_GTT_PAGE_SIZE / 4u, 0, I915_GTT_PAGE_SIZE);\n',
           '''        const uint32_t *was = en->hws;
        call_wait(1000);
        hexdump_ring(e, was, I915_GTT_PAGE_SIZE / 4u, 0, I915_GTT_PAGE_SIZE);
''')
save('drm/i915/i915_debugfs.c', s)
s = load('drm/i915/i915_ring.c')
s = within(s, 'void i915_gt_pages_unmap(', '    kfree_pages(vaddr, npages);\n', '    if (call_off) k_memset(vaddr, 0x6b, npages * I915_GTT_PAGE_SIZE);\n    kfree_pages(vaddr, npages);\n')
save('drm/i915/i915_ring.c', s)

# 128
s = load('drm/i915/i915_fake.c')
s = within(s, 'static int32_t fake_light(', '    taken = i915_gem_lock(f->i915);\n', '    taken = (call_off & 128) ? 0 : i915_gem_lock(f->i915);\n')
s = within(s, 'static int32_t fake_light(', '    i915_gem_unlock(f->i915, taken);\n', '    if (!(call_off & 128)) i915_gem_unlock(f->i915, taken);\n')
save('drm/i915/i915_fake.c', s)
s = load('drm/i915/i915_firstlight.c')
s = within(s, 'int32_t i915_firstlight_run(', '    cs[0] = MI_STORE_DWORD_IMM_GEN4 | MI_USE_GGTT;\n', '    call_wait(300);\n    cs[0] = MI_STORE_DWORD_IMM_GEN4 | MI_USE_GGTT;\n')
save('drm/i915/i915_firstlight.c', s)

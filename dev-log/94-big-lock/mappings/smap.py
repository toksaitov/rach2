#!/usr/bin/env python3
"""smap.py TREE: have the x86-64 kernel at TREE log each place that touches a
program's memory by a plain access, and not by a copy of usercopy.s: turn SMAP
on, open it in those copies alone, and let any other access go on once it has
been logged, `vm: smap: plain access at ADDRESS, pc PC`. Test only. It wants a
processor with SMAP.
"""
import os
import re
import sys

os.chdir(sys.argv[1])
p = 'rach2/sys/arch/x86/fpu.c'
s = open(p).read()
s = s.replace('''    if (use_pkeys) {
        cr4 |= CR4_PKE;
    }
''', '''    if (use_pkeys) {
        cr4 |= CR4_PKE;
    }
    cr4 |= 0x200000u;
''', 1)
open(p, 'w').write(s)
p = 'rach2/sys/arch/x86_64/usercopy.s'
s = open(p).read()
for f in ('arch_user_copy','arch_user_strcpy','arch_user_strlen','arch_user_load','arch_user_cmpxchg'):
    assert s.count('\n%s:\n' % f) == 1
    s = s.replace('\n%s:\n' % f, '\n%s:\n    stac\n' % f)
s = re.sub(r'\n    ret\n', '\n    clac\n    ret\n', s)
open(p, 'w').write(s)
p = 'rach2/sys/mm/paging.c'
s = open(p).read()
a = '''static void _page_fault_handler(isr_params_t *params)
{
    uintptr_t fault_address = arch_fault_address();
'''
assert s.count(a) == 1
s = s.replace(a, '''static unsigned long smap_pcs[256];
static int smap_n;
/** Log a plain access of user memory once a place, and let it go on. */
static int smap_seen(isr_params_t *params, uintptr_t addr)
{
    unsigned long pc = (unsigned long)FRAME_PC(params);
    int i;

    if (FAULT_USER(params) || addr >= USER_ADDR_MAX || (params->rflags & 0x40000UL) ||
        !(params->error_code & 1)) {
        return 0;
    }
    params->rflags |= 0x40000UL;
    for (i = 0; i < smap_n; i++) {
        if (smap_pcs[i] == pc) {
            return 1;
        }
    }
    if (smap_n < 256) {
        smap_pcs[smap_n++] = pc;
        klog(KLOG_CRIT, "vm", "smap: plain access at 0x%lX, pc 0x%lX", (unsigned long)addr, pc);
        fault_callers((uintptr_t)FRAME_FP(params));
    }
    return 1;
}

'''+a+'''
    if (smap_seen(params, fault_address)) {
        return;
    }
''')
open(p, 'w').write(s)

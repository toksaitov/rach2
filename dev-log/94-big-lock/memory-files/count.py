# count.py TREE: makes /sys/kernel/debug/bkl/profile count each call of a
# function of tmpfs.c and shmem.c that runs under the big lock, with its callers
# and the system call it is for, in place of the timer's samples. Test only.
import sys
t=sys.argv[1]+'/rach2/'
def sub(f,a,b):
    s=open(t+f).read()
    assert s.count(a)==1,(f,s.count(a),a[:80])
    open(t+f,'w').write(s.replace(a,b))
sub('Makefile','CFLAGS += $(KEXTRA)\n','CFLAGS += $(KEXTRA)\n$(BUILD)/sys/fs/tmpfs.o $(BUILD)/sys/mm/shmem.o : CFLAGS += -finstrument-functions\n')
s=open(t+'sys/arch/x86/isr.c').read()
a='            bkl_profile_sample((uintptr_t)FRAME_PC(params), fp);\n'
assert s.count(a)==1
i=s.index(a); j=s.rindex('        if (',0,i); k=s.index('        }\n',i)+len('        }\n')
open(t+'sys/arch/x86/isr.c','w').write(s[:j]+s[k:])
sub('sys/proc/smp.h','#define BKL_PROFILE_FRAMES 4','#define BKL_PROFILE_FRAMES 8')
s=open(t+'sys/proc/smp.c').read()
a='    entry = entry_of(cpu->current, &cmd);\n    spin_lock(&profile_lock);\n'
assert s.count(a)==1
# the last frame is the program's name, its first eight bytes
s=s.replace(a,a.replace('    spin_lock','    chain[BKL_PROFILE_FRAMES - 1] = 0;\n    if (cpu->current) {\n        k_memcpy(&chain[BKL_PROFILE_FRAMES - 1], cpu->current->comm, sizeof(chain[0]));\n    }\n    spin_lock'))
s+='''
void __cyg_profile_func_enter(void *fn, void *site);
void __cyg_profile_func_exit(void *fn, void *site);

void __cyg_profile_func_enter(void *fn, void *site)
{
    uintptr_t flags;

    (void)site;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    if (this_cpu()->bkl_depth > 0) {
        bkl_profile_sample((uintptr_t)fn, *(uintptr_t *)__builtin_frame_address(0));
    }
    if (flags & 0x200u) {
        __asm__ volatile("sti" : : : "memory");
    }
}

void __cyg_profile_func_exit(void *fn, void *site)
{
    (void)fn;
    (void)site;
}
'''
open(t+'sys/proc/smp.c','w').write(s)

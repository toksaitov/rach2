# hold.py TREE: put the hold of #6923 and its records in a throwaway tree of
# dca3593ee, with or without the change of proc/smp.c in b043fff30b. The boot
# words race.report, race.ring and race.acpi choose the lock that is held.
import sys
top = sys.argv[1] + '/rach2/sys/'
def edit(name, pairs):
    p = top + name; s = open(p).read()
    for old, new in pairs:
        assert s.count(old) == 1, (name, old, s.count(old))
        s = s.replace(old, new)
    open(p, 'w').write(s)

edit('proc/smp.h', [('void smp_ipi(void);\n', '''void smp_ipi(void);

/* The hold of #6923, throwaway. */
extern volatile unsigned int race_after;
void race_say(const char *what, uintptr_t a, uintptr_t b);
void race_seen(const volatile void *lock, uintptr_t from);
void race_klog(int kind, int take);
void race_acpi(int take);
''')])

edit('proc/smp.c', [
('static void smp_stop_here(struct percpu *cpu)\n{\n', '''static uintptr_t race_from[NR_CPUS];
static void race_ipi(void);

static void smp_stop_here(struct percpu *cpu)
{
    race_say("stopped: processor, place", arch_cpu_id(), race_from[arch_cpu_id()]);
'''),
('void smp_service(void)\n{\n    struct percpu *cpu = this_cpu();\n', '''void smp_service(void)
{
    struct percpu *cpu = this_cpu();

    race_ipi();
    race_from[arch_cpu_id()] = (uintptr_t)(const char *)__builtin_return_address(0);
'''),
('void smp_ipi(void)\n{\n', '''static struct spinlock race_spin = SPINLOCK_INIT_NAMED("race_spin");
static volatile unsigned int race_on, race_held, race_in, race_first, race_second;
static volatile unsigned int race_port;
volatile unsigned int race_after;
static int race_kind;

static void race_byte(char c)
{
    __asm__ __volatile__("outb %0, %1" : : "a"(c), "Nd"((unsigned short)0xe9));
}

static void race_hex(uintptr_t v)
{
    int i;

    race_byte(' ');
    for (i = (int)sizeof(v) * 8 - 4; i >= 0; i -= 4) {
        race_byte("0123456789abcdef"[(v >> i) & 15u]);
    }
}

void race_say(const char *what, uintptr_t a, uintptr_t b)
{
    uint32_t flags = kirq_save();

    while (arch_atomic_xchg(&race_port, 1u) != 0u) {
        arch_relax();
    }
    while (*what) {
        race_byte(*what++);
    }
    race_hex(a);
    race_hex(b);
    race_byte('\\n');
    k_barrier();
    race_port = 0;
    kirq_restore(flags);
}

void race_seen(const volatile void *lock, uintptr_t from)
{
    if (race_after == arch_cpu_id() + 1u) {
        race_say("last asks for: lock, place", (uintptr_t)lock, from);
    }
}

static void race_lock(int take)
{
    if (race_kind == 3) {
        race_acpi(take);
    } else {
        race_klog(race_kind, take);
    }
}

/* The first processor keeps race_spin until 5 ms after its stop was asked
 * for; the second takes the lock under test and waits for race_spin. */
static void race_ipi(void)
{
    struct percpu *cpu = this_cpu();
    unsigned int me = arch_cpu_id() + 1u;

    if (!race_on || race_first == me || race_second == me) {
        return;
    }
    if (arch_atomic_cmpxchg(&race_first, 0u, me) == 0u) {
        spin_lock(&race_spin);
        race_held = 1;
        while (!cpu->stop_request) {
            arch_relax();
        }
        k_udelay(5000);
        spin_unlock(&race_spin);
        race_say("helper let race_spin go: processor", me - 1u, 0);
    } else if (arch_atomic_cmpxchg(&race_second, 0u, me) == 0u) {
        while (!race_held) {
            arch_relax();
        }
        race_lock(1);
        race_say("holder has the lock and waits: processor, kind", me - 1u, (uintptr_t)race_kind);
        race_in = 1;
        spin_lock(&race_spin);
        spin_unlock(&race_spin);
        race_lock(0);
        race_say("holder let the lock go: processor", me - 1u, 0);
    }
}

static void race_begin(void)
{
    uint32_t waited;
    int c;

    race_kind = kcmdline_has("race.report") ? 1
                : kcmdline_has("race.ring") ? 2
                : kcmdline_has("race.acpi") ? 3
                                            : 0;
    race_say("stop begins: processor, kind", arch_cpu_id(), (uintptr_t)race_kind);
    if (race_kind == 0) {
        return;
    }
    race_on = 1;
    for (c = 0; c < NR_CPUS; c++) {
        if (c != (int)arch_cpu_id() && cpu_table[c].online) {
            ipi_send(c, SMP_IPI_KICK);
        }
    }
    for (waited = 0; !race_in && waited < 1000000u; waited += 10u) {
        k_udelay(10);
    }
}

void smp_ipi(void)
{
'''),
('    int c, asked[NR_CPUS];\n    uint32_t waited;\n', '''    int c, asked[NR_CPUS];
    uint32_t waited;

    race_begin();
'''),
('    if (!stop_pending(asked)) {\n        return;\n    }\n', '''    race_say("stop waited: us, pending", waited, (uintptr_t)stop_pending(asked));
    race_after = arch_cpu_id() + 1u;
    if (!stop_pending(asked)) {
        return;
    }
'''),
])

edit('lib/spinlock.c', [
('void spin_lock(struct spinlock *lock)\n{\n', 'void spin_lock(struct spinlock *lock)\n{\n    race_seen(lock, SPIN_CALLER);\n'),
('int spin_trylock(struct spinlock *lock)\n{\n', 'int spin_trylock(struct spinlock *lock)\n{\n    race_seen(lock, SPIN_CALLER);\n'),
('    uint32_t flags = kirq_save();\n\n    lockdep_acquire(&lock->dep, 0, LOCKDEP_SPIN, SPIN_CALLER);\n',
 '    uint32_t flags = kirq_save();\n\n    race_seen(lock, SPIN_CALLER);\n    lockdep_acquire(&lock->dep, 0, LOCKDEP_SPIN, SPIN_CALLER);\n'),
])

edit('klog.c', [
('static int ring_get(void)\n{\n', 'static int ring_get(void)\n{\n    race_seen(&ring_lock, 0);\n'),
('    start = arch_cycles();\n    while (arch_atomic_cmpxchg(&report_owner', '    race_seen(&report_owner, 0);\n    start = arch_cycles();\n    while (arch_atomic_cmpxchg(&report_owner'),
('/**\n * Write the record `r` to the port, after a newline', '''void race_klog(int kind, int take)
{
    static int how;

    if (kind == 1) {
        if (take) {
            how = report_get(0);
        } else {
            report_put(how);
        }
    } else if (take) {
        how = ring_get();
    } else {
        ring_put(how);
    }
}

/**
 * Write the record `r` to the port, after a newline'''),
])
s = open(top + 'klog.c').read()
if 'proc/smp.h' not in s:
    s = s.replace('#include "klog.h"\n', '#include "klog.h"\n\n#include "proc/smp.h"\n', 1); open(top + 'klog.c', 'w').write(s)

edit('acpi/sleep.c', [
('#include "../klog.h"\n', '#include "../klog.h"\n#include "../proc/smp.h"\n'),
('/* Whether acpica_power_off_prepare ran', '''extern ACPI_SPINLOCK AcpiGbl_HardwareLock;

void race_acpi(int take)
{
    static ACPI_CPU_FLAGS flags;

    if (take) {
        flags = AcpiOsAcquireLock(AcpiGbl_HardwareLock);
    } else {
        AcpiOsReleaseLock(AcpiGbl_HardwareLock, flags);
    }
}

/* Whether acpica_power_off_prepare ran'''),
('    (void)AcpiWrite(rega, &AcpiGbl_FADT.XPm1aControlBlock);\n', '    race_say("last writes SLP_EN", 0, 0);\n    (void)AcpiWrite(rega, &AcpiGbl_FADT.XPm1aControlBlock);\n'),
])

# The interrupt's place comes after the declaration that b043fff30b adds.
p = top + 'proc/smp.c'; s = open(p).read(); head = 'void smp_ipi(void)\n{\n'
i = s.index(head) + len(head); decl = '    struct percpu *cpu = this_cpu();\n\n'
if s.startswith(decl, i):
    i += len(decl)
s = s[:i] + '    race_ipi();\n    race_from[arch_cpu_id()] = (uintptr_t)&smp_ipi;\n' + s[i:]
open(p, 'w').write(s)

"""probe.py TREE base|lock: time each stretch with interrupts off in a pass over the USB stack, in
all and by the caller that turned them off, for usb/pump: a test build, never committed. Cycles go to microseconds by the host's 4192 MHz."""
import sys
tree, which = sys.argv[1:3]
def sub(f, pairs):
    p = tree + "/" + f; s = open(p).read()
    for a, b in pairs:
        assert s.count(a) == 1, (f, s.count(a), a)
        s = s.replace(a, b)
    open(p, "w").write(s)
sub("rach2/sys/arch/x86/kirq.c", [
('#include "../../lib/lockdep.h"\n', '#include "../../lib/lockdep.h"\nvoid usb_probe_off(uintptr_t who);\nvoid usb_probe_on(void);\n'),
('    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) : : "memory");\n    return (uint32_t)flags;\n',
 '    __asm__ __volatile__("pushfq; popq %0; cli" : "=r"(flags) : : "memory");\n    if (flags & 0x200u) {\n        usb_probe_off(((uintptr_t *)*(uintptr_t *)__builtin_frame_address(0))[1]);\n    }\n    return (uint32_t)flags;\n'),
('#if defined(__x86_64__)\n    __asm__ __volatile__("pushq %0; popfq"', '    if (flags & 0x200u) {\n        usb_probe_on();\n    }\n#if defined(__x86_64__)\n    __asm__ __volatile__("pushq %0; popfq"'),
])
code = '''
/* PROBE */
static volatile int probe_pass;
static uint64_t probe_at, probe_in;
static uint32_t probe_own, probe_own_100, probe_own_1000;
static uintptr_t probe_who, probe_longest_who;
static uint32_t probe_longest, probe_count, probe_100, probe_1000, probe_tick;
#define PROBE_SITES 64
static struct { uintptr_t who; uint32_t count, longest, past, own; } probe_site[PROBE_SITES];
void usb_probe_off(uintptr_t who);
void usb_probe_on(void);
void usb_probe_mmio(uint64_t t);
static process_t *usb_thread;
void usb_probe_off(uintptr_t who)
{
    if (probe_pass && current_proc && current_proc == usb_thread) {
        probe_who = who;
        probe_in = 0;
        probe_at = arch_cycles();
    }
}
void usb_probe_mmio(uint64_t t)
{
    if (probe_pass && probe_at && current_proc && current_proc == usb_thread) {
        probe_in += arch_cycles() - t;
    }
}
void usb_probe_on(void)
{
    uint32_t us, own;

    if (probe_pass && probe_at && current_proc && current_proc == usb_thread) {
        us = (uint32_t)((uint32_t)(arch_cycles() - probe_at) / 4192u);
        own = (uint32_t)((uint32_t)(arch_cycles() - probe_at - probe_in) / 4192u);
        probe_own_100 += own >= 100u;
        probe_own_1000 += own >= 1000u;
        if (own > probe_own) {
            probe_own = own;
        }
        probe_at = 0;
        probe_count++;
        probe_100 += us >= 100u;
        probe_1000 += us >= 1000u;
        {
            int i;

            for (i = 0; i < PROBE_SITES - 1 && probe_site[i].who && probe_site[i].who != probe_who; i++) {
            }
            probe_site[i].who = probe_who;
            probe_site[i].count++;
            probe_site[i].past += us >= 1000u;
            if (own > probe_site[i].own) {
                probe_site[i].own = own;
            }
            if (us > probe_site[i].longest) {
                probe_site[i].longest = us;
            }
        }
        if (us > probe_longest) {
            probe_longest = us;
            probe_longest_who = probe_who;
        }
    }
}
static void probe_tick_end(uint64_t t)
{
    uint32_t us = (uint32_t)((uint32_t)(arch_cycles() - t) / 4192u);

    if (us > probe_tick) {
        probe_tick = us;
    }
}
'''
show = '''    at = put_figure(buf, cap, at, "delay_max_us", pump_delay_max);
    at = put_figure(buf, cap, at, "off_max_us", probe_longest);
    at = put_figure(buf, cap, at, "off_from", (uint32_t)probe_longest_who);
    at = put_figure(buf, cap, at, "off_count", probe_count);
    at = put_figure(buf, cap, at, "off_100us", probe_100);
    at = put_figure(buf, cap, at, "off_1000us", probe_1000);
    at = put_figure(buf, cap, at, "off_own_us", probe_own);
    at = put_figure(buf, cap, at, "off_own_100us", probe_own_100);
    at = put_figure(buf, cap, at, "off_own_1000us", probe_own_1000);
    at = put_figure(buf, cap, at, "tick_max_us", probe_tick);
    {
        int i;

        for (i = 0; i < PROBE_SITES && probe_site[i].who; i++) {
            at = put_figure(buf, cap, at, "site_us", (uint32_t)probe_site[i].who);
            at = put_figure(buf, cap, at, "site_longest_us", probe_site[i].longest);
            at = put_figure(buf, cap, at, "site_count_us", probe_site[i].count);
            at = put_figure(buf, cap, at, "site_1000_us", probe_site[i].past);
            at = put_figure(buf, cap, at, "site_own_us", probe_site[i].own);
        }
    }
'''
p = [('static uint32_t pump_delay_max;\n', 'static uint32_t pump_delay_max;\n' + code),
     ('    at = put_figure(buf, cap, at, "delay_max_us", pump_delay_max);\n', show)]
if which == "base":
    p += [('    arch_irq_disable();\n    passed = usb_passed(&bus_clock);\n', '    arch_irq_disable();\n    probe_pass = 1;\n    usb_probe_off(1);\n    passed = usb_passed(&bus_clock);\n'),
          ('        pump_delay_max = end - entry;\n    }\n    bkl_exit();\n}\n', '        pump_delay_max = end - entry;\n    }\n    bkl_exit();\n    usb_probe_on();\n    probe_pass = 0;\n}\n')]
else:
    p += [('    passed = usb_passed(&bus_clock);\n    for (n = 0; n < xhci_controllers(); n++) {\n        struct', '    probe_pass = 1;\n    passed = usb_passed(&bus_clock);\n    for (n = 0; n < xhci_controllers(); n++) {\n        struct'),
          ('        pump_longest(&pump_delay_max, end - entry);\n    }\n}\n', '        pump_longest(&pump_delay_max, end - entry);\n    }\n    probe_pass = 0;\n}\n')]
sub("rach2/sys/usb/usb.c", p)
s = open(tree + "/rach2/sys/usb/usb.c").read()
i = s.index("static process_t *usb_thread;\n", s.index("probe_tick_end"))
s = s[:i] + s[i + len("static process_t *usb_thread;\n"):]
i = s.index("void usb_poll(void)\n{"); s = s[:i] + s[i:].replace("void usb_poll(void)\n{", "static void probed_poll(void)\n{", 1)
s += "\nvoid usb_poll(void)\n{\n    uint64_t t = arch_cycles();\n\n    probed_poll();\n    probe_tick_end(t);\n}\n"
open(tree + "/rach2/sys/usb/usb.c", "w").write(s)

p = tree + "/rach2/sys/usb/xhci.c"; s = open(p).read()
i = s.index("static uint32_t xhci_mmio_r32("); j = s.index("static const struct xhci_io xhci_mmio_io")
s = s[:i] + """void usb_probe_mmio(uint64_t t);
static uint32_t xhci_mmio_r32(struct xhci_ctrl *hc, uint32_t offset)
{
    uint64_t t = arch_cycles();
    uint32_t v = mmio_read32(hc->base + offset);

    usb_probe_mmio(t);
    return v;
}
static void xhci_mmio_w32(struct xhci_ctrl *hc, uint32_t offset, uint32_t value)
{
    uint64_t t = arch_cycles();

    mmio_write32(hc->base + offset, value);
    usb_probe_mmio(t);
}

""" + s[j:]
open(p, "w").write(s)

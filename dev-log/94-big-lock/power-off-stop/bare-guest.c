/* bare-guest.c: a guest with no system in it, for the wake of QEMU's main loop. It
 * starts a virtio disk, reads a sector from it, stops it, and reads a sector
 * from an IDE disk, COUNT times, and then powers off. An answer that has not
 * come after 100 ms is a stop: the guest says so on the debug port and waits on.
 *
 * The command line is COUNT, or "COUNT off" to leave the IDE disk out, so that
 * the power off comes straight after the last stop of the virtio disk, as it
 * does when a system shuts down.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

__attribute__((section(".multiboot"), used)) static const u32 header[3] = {0x1BADB002, 0, -0x1BADB002};

static inline void outb(u16 p, u8 v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(p)); }
static inline void outw(u16 p, u16 v) { __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(p)); }
static inline void outl(u16 p, u32 v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(p)); }
static inline u8 inb(u16 p) { u8 v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline u16 inw(u16 p) { u16 v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline u32 inl(u16 p) { u32 v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline u64 tsc(void) { u32 a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return (u64)d << 32 | a; }

static void say(const char *s) { while (*s) outb(0xE9, *s++); }
static void num(u32 v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = '0' + v % 10; while (v /= 10); say(b + i); }
static u32 pci(u32 dev, u32 reg) { outl(0xCF8, 0x80000000u | dev << 11 | reg); return inl(0xCFC); }

struct desc { u64 addr; u32 len; u16 flags, next; };
static u8 ring[4 * 4096] __attribute__((aligned(4096)));
static struct { u32 type, prio; u64 sector; } request;
static u8 data[512], status;

/* One second in ticks, by the PIT's third counter. */
static u32 second(void) {
    u64 t;
    outb(0x61, (inb(0x61) & ~2) | 1);
    outb(0x43, 0xB0); outb(0x42, 59659 & 255); outb(0x42, 59659 >> 8);
    t = tsc();
    while (!(inb(0x61) & 32)) ;
    return (u32)(tsc() - t) / 50 * 1000;
}

/* Turns the disk's MSI-X on, with its first entry an address and a vector that
 * nothing uses: the guest asks for no interrupt. A driver for a system does the
 * same, and QEMU then hands the queue's interrupts to KVM. */
static void msix(u32 dev) {
    u32 at = pci(dev, 0x34) & 0xFC, c, table;
    while (at && ((c = pci(dev, at)) & 0xFF) != 0x11) at = c >> 8 & 0xFC;
    if (!at) { say("no MSI-X\n"); return; }
    table = pci(dev, at + 4);
    table = (pci(dev, 0x10 + 4 * (table & 7)) & ~15u) + (table & ~7u);
    ((volatile u32 *)table)[0] = 0xFEE00000; ((volatile u32 *)table)[1] = 0;
    ((volatile u32 *)table)[2] = 0x40; ((volatile u32 *)table)[3] = 0;
    c = pci(dev, at);
    outl(0xCFC, c | 0x80000000u);
}

static u32 ticks;

/* Waits some microseconds, and says so once when 100 ms are over since *t. */
static u32 wait(u64 *t, u32 tenths, u32 turn, const char *what) {
    u64 now = tsc();
    while (tsc() - now < ticks / 20000) __asm__ volatile("pause");
    if (now - *t <= ticks) return tenths;
    if (!tenths) { say("restart "); num(turn); say(": no answer from "); say(what); say(" in 100 ms"); }
    *t += ticks;
    return tenths + 1;
}

static u32 told(u32 tenths) {
    if (tenths) { say(", it came after "); num(tenths); say(" tenths of a second\n"); }
    return tenths != 0;
}

void start(u32 magic, u32 *info) {
    const char *words = (const char *)info[4];
    u32 dev, io = 0, count = 0, i, k, stops = 0, off = 0;
    volatile struct desc *d = (void *)ring;
    (void)magic; ticks = second() / 10;
    while (*words && *words != ' ') words++;          /* the kernel's own name */
    while (*words == ' ') words++;
    while (*words >= '0' && *words <= '9') count = count * 10 + *words++ - '0';
    while (*words) if (*words++ == 'o') off = 1;
    for (dev = 0; dev < 32; dev++)
        if (pci(dev, 0) == 0x10011AF4) {
            io = pci(dev, 0x10) & ~3u;
            outl(0xCF8, 0x80000000u | dev << 11 | 4); outl(0xCFC, 7);
            msix(dev);
        }
    if (!io) { say("no disk\n"); for (;;) ; }
    for (i = 0; i < count; i++) {
        u16 size; volatile u16 *avail, *used; u64 t;
        for (k = 0; k < sizeof(ring); k++) ring[k] = 0;
        outb(io + 0x12, 1); outb(io + 0x12, 3);
        outl(io + 4, 0);
        outw(io + 0xE, 0);
        outw(io + 0x16, 0);                            /* the queue's MSI-X entry */
        size = inw(io + 0xC);
        outl(io + 8, (u32)ring >> 12);
        outb(io + 0x12, 7);
        avail = (void *)(ring + 16 * size);
        used = (void *)(ring + ((16 * size + 6 + 2 * size + 4095) & ~4095));
        request.sector = i & 7; status = 255;
        d[0].addr = (u32)&request; d[0].len = 16; d[0].flags = 1; d[0].next = 1;
        d[1].addr = (u32)data; d[1].len = 512; d[1].flags = 3; d[1].next = 2;
        d[2].addr = (u32)&status; d[2].len = 1; d[2].flags = 2;
        avail[0] = 1;                                  /* no interrupt: the guest looks */
        avail[2] = 0; avail[1] = 1;
        __asm__ volatile("lock; addl $0, (%esp)");
        outw(io + 0x10, 0);
        for (t = tsc(), k = 0; used[1] != 1; ) k = wait(&t, k, i, "virtio");
        stops += told(k);
        outb(io + 0x12, 0);                            /* the stop of the disk */
        if (off) continue;
        outb(0x1F6, 0xE0); outb(0x1F2, 1); outb(0x1F3, i & 7); outb(0x1F4, 0); outb(0x1F5, 0);
        outb(0x1F7, 0x20);
        for (t = tsc(), k = 0; (inb(0x1F7) & 0x88) != 8; ) k = wait(&t, k, i, "IDE");
        for (size = 0; size < 256; size++) (void)inw(0x1F0);
        stops += told(k);
    }
    num(count); say(" restarts, "); num(stops); say(" stops\n");
    outw(0x604, 0x2000);
    for (;;) __asm__ volatile("hlt");
}

__asm__(".section .text.entry\n.globl _start\n_start: movl $stack + 16384, %esp\npushl %ebx\npushl %eax\ncall start\n"
        ".bss\n.align 16\nstack: .skip 16384\n.text");

/*
 * elf.c: the check and the loading of user programs, ELF files of the
 * class and machine the architecture's programs have.
 */

#include "elf.h"
#include "../mm/kmap.h"
#include "../mm/paging.h"
#include "../mm/vm.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../serial.h"

/* The user image window: a PT_LOAD segment must fit between USER_ADDR_MIN,
 * the bottom of user space as `user_range_ok` has it, and the stack's top
 * page, USER_STACK_BASE. Segments outside it are rejected so a hostile ELF
 * cannot request kernel- or stack-range mappings. On i686 the floor is
 * below the conventional ELF base (a freestanding -Ttext=0x08048000 binary
 * maps its header page at 0x08047000). */
#define ELF_USER_MIN USER_ADDR_MIN
#define ELF_USER_MAX USER_STACK_BASE

/* Whether a file offset or size, 64 bits in ELF64, fits the 32 bits the
 * readers take; always so for ELF32. */
#define ELF_FITS32(v) (((uint64_t)(v) >> 31 >> 1) == 0)

/**
 * The table's bound is taken by division and not by addition, since an
 * offset near 2^32 and a table length would wrap a sum and pass a table
 * that starts past the image; the caller reads the table straight after
 * this returns.
 */
bool elf_check(const void *data, uint32_t size)
{
    const Elf_Ehdr *ehdr = (const Elf_Ehdr *)data;

    if (size < sizeof(Elf_Ehdr)) {
        return false;
    }

    if (ehdr->e_ident[EI_MAG0] != ELFMAG0 || ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
        ehdr->e_ident[EI_MAG2] != ELFMAG2 || ehdr->e_ident[EI_MAG3] != ELFMAG3) {
        return false;
    }

    if (ehdr->e_ident[EI_CLASS] != ELF_CLASS) {
        return false;
    }

    if (ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
        return false;
    }

    if (ehdr->e_ident[EI_VERSION] != EV_CURRENT) {
        return false;
    }

    if (ehdr->e_type != ET_EXEC) {
        return false;
    }

    if (ehdr->e_machine != ELF_MACHINE) {
        return false;
    }

    if (ehdr->e_phoff == 0 || ehdr->e_phnum == 0) {
        return false;
    }

    if (ehdr->e_phentsize != sizeof(Elf_Phdr)) {
        return false;
    }
    if (ehdr->e_phoff > size ||
        (uint32_t)ehdr->e_phnum > (size - (uint32_t)ehdr->e_phoff) / sizeof(Elf_Phdr)) {
        return false;
    }

    if (ehdr->e_entry == 0) {
        return false;
    }

    return true;
}

uintptr_t elf_entry_point(const void *data)
{
    const Elf_Ehdr *ehdr = (const Elf_Ehdr *)data;
    return (uintptr_t)ehdr->e_entry;
}

const Elf_Phdr *elf_program_headers(const void *data)
{
    const Elf_Ehdr *ehdr = (const Elf_Ehdr *)data;

    if (ehdr->e_phoff == 0 || ehdr->e_phnum == 0) {
        return NULL;
    }

    return (const Elf_Phdr *)((const uint8_t *)data + (uintptr_t)ehdr->e_phoff);
}

uint16_t elf_program_header_count(const void *data)
{
    const Elf_Ehdr *ehdr = (const Elf_Ehdr *)data;
    return ehdr->e_phnum;
}

/** Whether the identification bytes at `id` are those of a little-endian
 * ELF file of the current version, of any class. */
static bool elf_ident_ok(const uint8_t *id)
{
    return id[EI_MAG0] == ELFMAG0 && id[EI_MAG1] == ELFMAG1 && id[EI_MAG2] == ELFMAG2 &&
           id[EI_MAG3] == ELFMAG3 && id[EI_DATA] == ELFDATA2LSB && id[EI_VERSION] == EV_CURRENT;
}

#if ELF_IA32
/** Whether the ELF32 header `e` is an i386 program's that the x86-64
 * kernel loads: ET_EXEC or ET_DYN, EM_386, and a nonempty table of ELF32
 * program headers. */
static bool elf_valid_ia32(const Elf32_Ehdr *e)
{
    return (e->e_type == ET_EXEC || e->e_type == ET_DYN) && e->e_machine == EM_386 &&
           e->e_phoff != 0 && e->e_phnum != 0 && e->e_phentsize == sizeof(Elf32_Phdr);
}
#endif

bool elf_valid_exec(const void *ehdr, uint32_t len)
{
    const Elf_Ehdr *e = (const Elf_Ehdr *)ehdr;

    if (len < EI_NIDENT || !elf_ident_ok(e->e_ident)) {
        return false;
    }
#if ELF_IA32
    if (e->e_ident[EI_CLASS] == ELFCLASS32) {
        Elf32_Ehdr e32;

        if (len < sizeof(e32)) {
            return false;
        }
        k_memcpy(&e32, ehdr, sizeof(e32));
        return elf_valid_ia32(&e32) && ia32_enabled_verbose();
    }
#endif
    if (len < sizeof(Elf_Ehdr) || e->e_ident[EI_CLASS] != ELF_CLASS) {
        return false;
    }
    if ((e->e_type != ET_EXEC && e->e_type != ET_DYN) || e->e_machine != ELF_MACHINE) {
        return false;
    }
    if (e->e_phoff == 0 || e->e_phnum == 0 || e->e_phentsize != sizeof(Elf_Phdr) ||
        !ELF_FITS32(e->e_phoff)) {
        return false;
    }
    return true;
}

/**
 * Read `count` bytes at file offset `off` into `dst` through `readfn`: 0,
 * -EIO when the read failed, or -ENOEXEC when the file ended first, which
 * makes an image whose headers name bytes past its end a malformed one.
 */
static int elf_read_exact(elf_read_fn readfn, void *ctx, void *dst, uint32_t count, uint32_t off)
{
    int got = readfn(ctx, dst, count, off);

    if (got < 0) {
        return -EIO;
    }
    return got == (int)count ? 0 : -ENOEXEC;
}

#if ELF_IA32
/**
 * Turn the ELF32 header at the start of `ehdr` and the `phnum` ELF32 program
 * headers at the start of `phdrs`, an i386 program's as read from its file,
 * into the native class's, in place. The headers are rewritten from the
 * last, whose native form lies wholly past the ELF32 entries not yet
 * rewritten, since a native entry is the larger.
 */
static void elf_widen(Elf_Ehdr *ehdr, Elf_Phdr *phdrs, uint16_t phnum)
{
    Elf32_Ehdr e32;
    uint16_t i = phnum;

    k_memcpy(&e32, ehdr, sizeof(e32));
    ehdr->e_type = e32.e_type;
    ehdr->e_machine = e32.e_machine;
    ehdr->e_version = e32.e_version;
    ehdr->e_entry = e32.e_entry;
    ehdr->e_phoff = e32.e_phoff;
    ehdr->e_shoff = e32.e_shoff;
    ehdr->e_flags = e32.e_flags;
    ehdr->e_ehsize = e32.e_ehsize;
    ehdr->e_phentsize = e32.e_phentsize;
    ehdr->e_phnum = e32.e_phnum;
    ehdr->e_shentsize = e32.e_shentsize;
    ehdr->e_shnum = e32.e_shnum;
    ehdr->e_shstrndx = e32.e_shstrndx;
    while (i > 0) {
        Elf32_Phdr p32;
        Elf_Phdr *ph;

        i--;
        k_memcpy(&p32, (const uint8_t *)phdrs + (uint32_t)i * sizeof(p32), sizeof(p32));
        ph = &phdrs[i];
        ph->p_type = p32.p_type;
        ph->p_flags = p32.p_flags;
        ph->p_offset = p32.p_offset;
        ph->p_vaddr = p32.p_vaddr;
        ph->p_paddr = p32.p_paddr;
        ph->p_filesz = p32.p_filesz;
        ph->p_memsz = p32.p_memsz;
        ph->p_align = p32.p_align;
    }
}
#endif

/**
 * Read an image's ELF header into `ehdr` and its program headers into
 * `phdrs`, ELF_MAX_PHNUM long, in the native class's form, and its class
 * into `*cls`: an i386 program's under ELF_IA32 are read in their own form
 * and widened (`elf_widen`), its `e_phentsize` staying the 32 bytes of its
 * file's entries. 0, -ENOEXEC for an image `elf_valid_exec` refuses or with
 * more than ELF_MAX_PHNUM program headers, or `elf_read_exact`'s error.
 */
static int elf_read_headers(elf_read_fn readfn, void *ctx, Elf_Ehdr *ehdr, Elf_Phdr *phdrs,
                            uint8_t *cls)
{
    int rc = elf_read_exact(readfn, ctx, ehdr, sizeof(*ehdr), 0);

    if (rc != 0) {
        return rc;
    }
    if (!elf_valid_exec(ehdr, sizeof(*ehdr))) {
        return -ENOEXEC;
    }
    *cls = ehdr->e_ident[EI_CLASS];
#if ELF_IA32
    if (*cls == ELFCLASS32) {
        Elf32_Ehdr e32;

        k_memcpy(&e32, ehdr, sizeof(e32));
        if (e32.e_phnum > ELF_MAX_PHNUM) {
            return -ENOEXEC;
        }
        rc = elf_read_exact(readfn, ctx, phdrs, (uint32_t)e32.e_phnum * sizeof(Elf32_Phdr),
                            e32.e_phoff);
        if (rc == 0) {
            elf_widen(ehdr, phdrs, e32.e_phnum);
        }
        return rc;
    }
#endif
    if (ehdr->e_phnum > ELF_MAX_PHNUM) {
        return -ENOEXEC;
    }
    return elf_read_exact(readfn, ctx, phdrs, (uint32_t)ehdr->e_phnum * sizeof(Elf_Phdr),
                          (uint32_t)ehdr->e_phoff);
}

/** The end of the address space an image of class `cls` is loaded in: the
 * stack's top page for the native class, IA32_TASK_SIZE for an i386 one. */
static uintptr_t elf_user_max(uint8_t cls)
{
#if ELF_IA32
    if (cls == ELFCLASS32) {
        return IA32_TASK_SIZE;
    }
#endif
    (void)cls;
    return ELF_USER_MAX;
}

int elf_read_layout(elf_read_fn readfn, void *ctx, int interp, elf_layout_t *out)
{
    Elf_Phdr phdrs[ELF_MAX_PHNUM];
    Elf_Ehdr ehdr;
    uintptr_t top;
    uint16_t i;
    int rc;

    k_memset(out, 0, sizeof(*out));
    rc = elf_read_headers(readfn, ctx, &ehdr, phdrs, &out->cls);
    if (rc != 0) {
        return rc;
    }
    top = out->cls == ELF_CLASS ? USER_ADDR_MAX : elf_user_max(out->cls);
    out->type = ehdr.e_type;
    out->lo = ~(uintptr_t)0;
    for (i = 0; i < ehdr.e_phnum; i++) {
        const Elf_Phdr *ph = &phdrs[i];

        if (ph->p_type == PT_LOAD) {
            uintptr_t end = (uintptr_t)(ph->p_vaddr + ph->p_memsz);

            if (end < ph->p_vaddr || end > top) {
                return -ENOEXEC;
            }
            if ((ph->p_vaddr & ~(uintptr_t)(PAGE_SIZE - 1)) < out->lo) {
                out->lo = (uintptr_t)ph->p_vaddr & ~(uintptr_t)(PAGE_SIZE - 1);
            }
            if (((end + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1)) > out->hi) {
                out->hi = (end + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
            }
        } else if (ph->p_type == PT_INTERP && interp) {
            if (ph->p_filesz < 2 || ph->p_filesz > sizeof(out->interp) ||
                !ELF_FITS32(ph->p_offset)) {
                return -ENOEXEC;
            }
            rc = elf_read_exact(readfn, ctx, out->interp, (uint32_t)ph->p_filesz,
                                (uint32_t)ph->p_offset);
            if (rc != 0) {
                return rc;
            }
            if (out->interp[ph->p_filesz - 1] != '\0') {
                return -ENOEXEC;
            }
            if (out->interp[0] == '\0') {
                return -EACCES; /* Linux opens the working directory by it */
            }
        }
    }
    return out->hi == 0 ? -ENOEXEC : 0;
}

/**
 * The segment must contain the whole table, not just its first byte, so
 * that AT_PHDR names a complete table. The subtractions run only after the
 * bounds that keep them from underflowing, and `table_bytes` cannot
 * overflow, since `phnum` has 16 bits and `phent` is a header's size.
 */
uintptr_t elf_phdr_vaddr(const Elf_Phdr *phdrs, uint16_t phnum, uint32_t phent, uint64_t phoff)
{
    uint32_t table_bytes = (uint32_t)phnum * phent;
    uint16_t i;

    for (i = 0; i < phnum; i++) {
        const Elf_Phdr *p = &phdrs[i];

        if (p->p_type == PT_LOAD && phoff >= p->p_offset && p->p_filesz >= table_bytes &&
            phoff - p->p_offset <= p->p_filesz - table_bytes) {
            return (uintptr_t)(p->p_vaddr + (phoff - p->p_offset));
        }
    }
    return 0;
}

int elf_load_image(elf_read_fn readfn, void *ctx, page_dir_t *dir, elf_image_t *out)
{
    int rc = elf_load_image_at(readfn, ctx, dir, 0, NULL, out);

    return rc == 0 && out->cls != ELF_CLASS ? -ENOEXEC : rc;
}

/* Bytes of the file the loader copies: `count` of them from the offset
 * `off`, to the address `vaddr`. */
struct elf_bytes {
    uintptr_t vaddr;
    uint32_t off;
    uint32_t count;
};

/* The bytes of the file from `off` that `elf_page_read` reads. */
struct elf_page {
    elf_read_fn readfn;
    void *ctx;
    uint32_t off;
};

/** Read all of the bytes asked for of a `struct elf_page` with
 * `elf_read_exact`, a `kmap_read_fn`: `n`, or its error. */
static int32_t elf_page_read(void *ctx, uint8_t *to, uint32_t n, uint32_t done)
{
    const struct elf_page *p = (const struct elf_page *)ctx;
    int rc = elf_read_exact(p->readfn, p->ctx, to, n, p->off + done);

    return rc == 0 ? (int32_t)n : rc;
}

/**
 * Back the pages from `pages->start` to `pages->end` in `dir` with zeroed
 * frames, read `bytes` of the file into them, and give them the rights of
 * the segment flags `pages->flags`. 0, or the error `elf_load_image_at`
 * gives for a page or a read.
 */
static int elf_fill(elf_read_fn readfn, void *ctx, page_dir_t *dir, const elf_seg_t *pages,
                    const struct elf_bytes *bytes)
{
    struct elf_page p;
    uintptr_t page_addr;
    uint32_t copied = 0;
    int32_t got;

    p.readfn = readfn;
    p.ctx = ctx;

    for (page_addr = pages->start; page_addr < pages->end; page_addr += PAGE_SIZE) {
        uintptr_t phys_addr = alloc_user_page(dir, page_addr);

        if (phys_addr == 0 || paging_zero_frame(phys_addr) != 0) {
            return -ENOMEM;
        }
    }

    while (copied < bytes->count) {
        uintptr_t curr_vaddr = bytes->vaddr + copied;
        uintptr_t page_base = curr_vaddr & ~(uintptr_t)(PAGE_SIZE - 1);
        uint32_t page_offset = (uint32_t)(curr_vaddr & (PAGE_SIZE - 1));
        uint32_t chunk_size = PAGE_SIZE - page_offset;
        uintptr_t phys_base;

        if (chunk_size > bytes->count - copied) {
            chunk_size = bytes->count - copied;
        }
        phys_base = paging_user_phys(dir, page_base) & ~(uintptr_t)(PAGE_SIZE - 1);
        if (!phys_base) {
            return -ENOMEM;
        }
        p.off = bytes->off + copied;
        got = kmap_read(phys_base + page_offset, chunk_size, elf_page_read, &p);
        if (got < 0) {
            return got;
        }
        copied += chunk_size;
    }

    for (page_addr = pages->start; page_addr < pages->end; page_addr += PAGE_SIZE) {
        if (!(pages->flags & PF_W)) {
            paging_set_writable(dir, page_addr, false);
        }
        if (!(pages->flags & PF_X)) {
            paging_set_exec(dir, page_addr, false);
        }
    }
    return 0;
}

/**
 * The program headers are kept on this call's stack: a read can sleep and
 * let another process load another program, which would overwrite a
 * static array.
 * Each PT_LOAD is checked before its pages are taken. The segments ascend
 * by page, since two that shared a page would take it twice, leaking a
 * frame and losing the first one's bytes; and a PT_LOAD past ELF_MAX_SEGS
 * fails the load, since a segment without a record would stay writable and
 * have no region. A segment that maps the file has its last file byte read
 * here, so a file that ends before it fails the load as a copy would, and
 * not the first touch of the page.
 */
/** Widen `out`'s code and data bounds by a PT_LOAD at `vaddr`, before the
 * bias, with `filesz` bytes of the file and the flags `flags`, as Linux's
 * load_elf_binary does (fs/binfmt_elf.c:1202-1226). */
static void elf_note_bounds(elf_image_t *out, uintptr_t vaddr, uintptr_t filesz, uint32_t flags)
{
    uintptr_t end = vaddr + filesz;

    if ((flags & PF_X) && vaddr < out->start_code) {
        out->start_code = vaddr;
    }
    if (out->start_data < vaddr) {
        out->start_data = vaddr;
    }
    if ((flags & PF_X) && out->end_code < end) {
        out->end_code = end;
    }
    if (out->end_data < end) {
        out->end_data = end;
    }
}

int elf_load_image_at(elf_read_fn readfn, void *ctx, page_dir_t *dir, uintptr_t bias,
                      struct vm_file *file, elf_image_t *out)
{
    Elf_Phdr phdrs[ELF_MAX_PHNUM];
    Elf_Ehdr ehdr;
    uint16_t i;
    uintptr_t prev_end = ELF_USER_MIN; /* page-aligned end of the previous PT_LOAD */
    uintptr_t top;
    int nload = 0;
    int rc;

    if (!readfn || !dir || !out) {
        return -EINVAL;
    }

    out->nsegs = 0;
    out->image_end = 0;
    out->start_code = ~(uintptr_t)0;
    out->end_code = out->start_data = out->end_data = 0;
    out->file = file;

    rc = elf_read_headers(readfn, ctx, &ehdr, phdrs, &out->cls);
    if (rc != 0) {
        return rc;
    }
    if ((ehdr.e_type == ET_EXEC && bias != 0) || (bias & (PAGE_SIZE - 1)) != 0) {
        return -ENOEXEC;
    }
    top = elf_user_max(out->cls);

    for (i = 0; i < ehdr.e_phnum; i++) {
        const Elf_Phdr *ph = &phdrs[i];
        uintptr_t vaddr, vaddr_end, seg_start, seg_end, file_end;
        uint32_t off, filesz;
        struct elf_bytes bytes;
        elf_seg_t *seg;

        if (ph->p_type != PT_LOAD) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz) {
            return -ENOEXEC;
        }

        vaddr = (uintptr_t)ph->p_vaddr + bias;
        vaddr_end = vaddr + (uintptr_t)ph->p_memsz;

        if (vaddr < bias || vaddr_end < vaddr || ph->p_offset + ph->p_filesz < ph->p_offset ||
            !ELF_FITS32(ph->p_offset + ph->p_filesz)) {
            return -ENOEXEC;
        }
        if (vaddr < ELF_USER_MIN || vaddr_end > top) {
            return -ENOEXEC;
        }
        if ((vaddr & ~(uintptr_t)(PAGE_SIZE - 1)) < prev_end) {
            return -ENOEXEC;
        }
        seg_start = vaddr & ~(uintptr_t)(PAGE_SIZE - 1);
        seg_end = (vaddr_end + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
        prev_end = seg_end;
        nload++;
        elf_note_bounds(out, (uintptr_t)ph->p_vaddr, (uintptr_t)ph->p_filesz, ph->p_flags);

        if (out->nsegs >= ELF_MAX_SEGS) {
            return -ENOEXEC;
        }
        off = (uint32_t)ph->p_offset;
        filesz = (uint32_t)ph->p_filesz;
        seg = &out->segs[out->nsegs++];
        seg->start = seg_start;
        seg->end = seg_end;
        seg->file_end = seg_start;
        seg->pgoff = 0;
        seg->flags = ph->p_flags;
        if (seg_end > out->image_end) {
            out->image_end = seg_end;
        }

        bytes.vaddr = vaddr;
        bytes.off = off;
        bytes.count = filesz;
        if (file == NULL || filesz == 0 || ((off ^ vaddr) & (PAGE_SIZE - 1)) != 0) {
            rc = elf_fill(readfn, ctx, dir, seg, &bytes);
            if (rc != 0) {
                return rc;
            }
            continue;
        }

        file_end = (vaddr + filesz + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
        seg->file_end = file_end;
        seg->pgoff = off / PAGE_SIZE;
        if (ph->p_memsz > filesz && ((vaddr + filesz) & (PAGE_SIZE - 1)) != 0) {
            elf_seg_t last = *seg;

            last.start = file_end - PAGE_SIZE;
            last.end = file_end;
            bytes.vaddr = last.start;
            bytes.off = seg->pgoff * PAGE_SIZE + (uint32_t)(last.start - seg_start);
            bytes.count = (uint32_t)(vaddr + filesz - last.start);
            rc = elf_fill(readfn, ctx, dir, &last, &bytes);
        } else {
            uint8_t byte;

            rc = elf_read_exact(readfn, ctx, &byte, 1, off + filesz - 1);
        }
        if (rc != 0) {
            return rc;
        }
    }

    out->phdr_vaddr = elf_phdr_vaddr(phdrs, ehdr.e_phnum, ehdr.e_phentsize, ehdr.e_phoff);
    if (nload == 0 || out->phdr_vaddr == 0) {
        return -ENOEXEC;
    }
    out->phdr_vaddr += bias;
    out->start_code += bias;
    out->end_code += bias;
    out->start_data += bias;
    out->end_data += bias;
    if (ehdr.e_entry + bias < ELF_USER_MIN || ehdr.e_entry + bias >= top) {
        return -ENOEXEC;
    }
    out->entry = (uintptr_t)ehdr.e_entry + bias;
    out->phent = ehdr.e_phentsize;
    out->phnum = ehdr.e_phnum;
    return 0;
}

int elf_add_vmas(struct vm_space *vm, const elf_image_t *img)
{
    int si;

    for (si = 0; si < img->nsegs; si++) {
        const elf_seg_t *seg = &img->segs[si];
        uint32_t prot = 0;
        vm_type_t vt;

        if (seg->flags & PF_R) {
            prot |= VM_PROT_READ;
        }
        if (seg->flags & PF_W) {
            prot |= VM_PROT_WRITE | VM_PROT_READ | VM_PROT_ACCOUNT;
        }
        if (seg->flags & PF_X) {
            prot |= VM_PROT_EXEC | VM_PROT_READ;
        }
        vt = (seg->flags & PF_X) ? VM_CODE : VM_DATA;
        if (seg->file_end > seg->start &&
            vm_insert_file(vm, seg->start, seg->file_end, prot, vt, img->file, seg->pgoff) != 0) {
            return -1;
        }
        /* The pages past a mapped file's part are anonymous, as Linux's
         * vm_brk_flags makes them; a copied segment's stay the image's. */
        if (seg->end > seg->file_end && vm_insert(vm, seg->file_end, seg->end, prot,
                                                  seg->file_end > seg->start ? VM_ANON : vt) != 0) {
            return -1;
        }
    }
    return 0;
}

int elf_setup_vmas(struct vm_space *vm, const elf_image_t *img, uintptr_t heap_start,
                   uintptr_t stack_top, uintptr_t stack_growth, uintptr_t mmap_base)
{
    vm_init(vm);
    if (elf_add_vmas(vm, img) != 0) {
        return -1;
    }

    vm->heap_start = heap_start;
    vm->brk = heap_start;

    vm->stack_limit = stack_top - stack_growth;
    vm->mmap_base = mmap_base;
    return vm_insert(vm, stack_top, stack_top + PAGE_SIZE,
                     VM_PROT_READ | VM_PROT_WRITE | VM_PROT_ACCOUNT, VM_STACK);
}

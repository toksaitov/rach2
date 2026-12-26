/*
 * interpelf.h: a small ELF program whose interpreter a test names, for the
 * tests of what execve does with a PT_INTERP.
 */
#ifndef RACH2_TESTS_INTERPELF_H
#define RACH2_TESTS_INTERPELF_H

#include <elf.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/* The ELF image of a program of this architecture, which the kernel loads. */
#if defined __x86_64__
typedef Elf64_Ehdr Ehdr;
typedef Elf64_Phdr Phdr;
#define ELF_CLASS   ELFCLASS64
#define ELF_MACHINE EM_X86_64
#else
typedef Elf32_Ehdr Ehdr;
typedef Elf32_Phdr Phdr;
#define ELF_CLASS   ELFCLASS32
#define ELF_MACHINE EM_386
#endif

/* Where the image lies: past where the linker places a program, so that a
 * static program can be its interpreter. */
#define LOAD_BASE 0x10000000

/**
 * Write the ELF image `path`, mode 0755, whose PT_INTERP is `interp`: the
 * ELF header, the PT_INTERP, and one PT_LOAD at LOAD_BASE that covers the
 * whole file, headers and interpreter path included, which the kernel loads
 * before it opens the interpreter. 0, or -1 when the file could not be
 * written.
 */
static int write_elf(const char *path, const char *interp)
{
    unsigned char img[sizeof(Ehdr) + 2 * sizeof(Phdr) + 320];
    Ehdr eh;
    Phdr ph[2];
    size_t at = sizeof(eh) + sizeof(ph);
    size_t size = at + strlen(interp) + 1;
    int fd;
    int ok;

    if (size > sizeof(img)) {
        return -1;
    }
    memset(&eh, 0, sizeof(eh));
    memcpy(eh.e_ident, ELFMAG, SELFMAG);
    eh.e_ident[EI_CLASS] = ELF_CLASS;
    eh.e_ident[EI_DATA] = ELFDATA2LSB;
    eh.e_ident[EI_VERSION] = EV_CURRENT;
    eh.e_type = ET_EXEC;
    eh.e_machine = ELF_MACHINE;
    eh.e_version = EV_CURRENT;
    eh.e_entry = LOAD_BASE + at;
    eh.e_phoff = sizeof(eh);
    eh.e_ehsize = sizeof(eh);
    eh.e_phentsize = sizeof(Phdr);
    eh.e_phnum = 2;
    memset(ph, 0, sizeof(ph));
    ph[0].p_type = PT_INTERP;
    ph[0].p_offset = at;
    ph[0].p_vaddr = LOAD_BASE + at;
    ph[0].p_filesz = size - at;
    ph[0].p_memsz = size - at;
    ph[0].p_flags = PF_R;
    ph[1].p_type = PT_LOAD;
    ph[1].p_vaddr = LOAD_BASE;
    ph[1].p_filesz = size;
    ph[1].p_memsz = size;
    ph[1].p_flags = PF_R | PF_X;
    ph[1].p_align = 4096;
    memcpy(img, &eh, sizeof(eh));
    memcpy(img + sizeof(eh), ph, sizeof(ph));
    memcpy(img + at, interp, size - at);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ok = fd >= 0 && write(fd, img, size) == (ssize_t)size;
    if (fd >= 0) {
        close(fd);
    }
    return ok ? 0 : -1;
}

#endif /* RACH2_TESTS_INTERPELF_H */

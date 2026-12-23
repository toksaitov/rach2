# The kernel's accesses to user memory, which take no lock (mm/usercopy.c). A
# fault in one that the page fault handler does not resolve resumes at its
# fixup (`arch_user_fixup`, arch/x86/userfix.c), which ends the access with
# its answer for a fault, as Linux's exception table does.
.section .text
.code64

# size_t arch_user_copy(void *dst, const void *src, size_t n): the bytes
# of the n not copied, 0 when all were, as Linux's copy_user_generic
# (arch/x86/lib/copy_user_64.S).
.global arch_user_copy
.type arch_user_copy, @function
arch_user_copy:
    cld
    movq %rdx, %rcx
    shrq $3, %rcx
    andl $7, %edx
.global arch_user_copy_words
arch_user_copy_words:
    rep movsq
    movl %edx, %ecx
.global arch_user_copy_bytes
arch_user_copy_bytes:
    rep movsb
    xorl %eax, %eax
    ret
.size arch_user_copy, .-arch_user_copy

# A fault in the words leaves RCX words and the RDX bytes after them, which
# the bytes then copy one at a time from the faulting word, so that the copy
# ends at the exact byte, as Linux's clear_user_original retries a faulting
# quadword byte by byte (arch/x86/lib/clear_page_64.S). A fault in the bytes
# leaves RCX bytes.
.global arch_user_copy_words_fault
arch_user_copy_words_fault:
    leaq (%rdx,%rcx,8), %rcx
    jmp arch_user_copy_bytes

.global arch_user_copy_bytes_fault
arch_user_copy_bytes_fault:
    movq %rcx, %rax
    ret

# size_t arch_user_strcpy(char *dst, const char *src, size_t n): the index of
# the NUL, which is copied too, n with none among the n bytes, or -1 after a
# fault. A word at a time once the source is aligned, so that no word reaches
# into a page the string does not, as Linux's strncpy_from_user, and single
# bytes before that and in the last 8. Each byte is read once and tested as it
# was copied; the bytes of the last word past the NUL are zero in `dst`, where
# they are among the n.
.global arch_user_strcpy
.type arch_user_strcpy, @function
arch_user_strcpy:
    xorl %eax, %eax
    testq %rdx, %rdx
    jz 2f
    movabsq $0x0101010101010101, %r9
    movabsq $0x8080808080808080, %r10
    testb $7, %sil
    jz 3f
.global arch_user_strcpy_byte
arch_user_strcpy_byte:
    movb (%rsi,%rax), %cl
    movb %cl, (%rdi,%rax)
    testb %cl, %cl
    jz 2f
    incq %rax
    cmpq %rdx, %rax
    jae 2f
    leal (%rsi,%rax), %ecx
    testb $7, %cl
    jnz arch_user_strcpy_byte
3:
    leaq 8(%rax), %rcx
    cmpq %rdx, %rcx
    ja arch_user_strcpy_byte
.global arch_user_strcpy_word
arch_user_strcpy_word:
    movq (%rsi,%rax), %rcx
    movq %rcx, %r8
    movq %rcx, %r11
    subq %r9, %r8
    notq %r11
    andq %r11, %r8
    andq %r10, %r8
    jnz 4f
    movq %rcx, (%rdi,%rax)
    addq $8, %rax
    cmpq %rdx, %rax
    jb 3b
2:
    ret
# The lowest bit of R8 is the top one of the word's first zero byte.
4:
    leaq -1(%r8), %r11
    bsfq %r8, %r9
    notq %r8
    andq %r8, %r11
    andq %r11, %rcx
    movq %rcx, (%rdi,%rax)
    shrl $3, %r9d
    addq %r9, %rax
    ret
.size arch_user_strcpy, .-arch_user_strcpy

# size_t arch_user_strlen(const char *src, size_t n): `arch_user_strcpy`
# without the copy.
.global arch_user_strlen
.type arch_user_strlen, @function
arch_user_strlen:
    xorl %eax, %eax
    testq %rsi, %rsi
    jz 2f
.global arch_user_strlen_byte
arch_user_strlen_byte:
    cmpb $0, (%rdi,%rax)
    jz 2f
    incq %rax
    cmpq %rsi, %rax
    jb arch_user_strlen_byte
2:
    ret
.size arch_user_strlen, .-arch_user_strlen

.global arch_user_strcpy_fault
arch_user_strcpy_fault:
.global arch_user_strlen_fault
arch_user_strlen_fault:
    movq $-1, %rax
    ret

# int arch_user_load(uint32_t *val, const uint32_t *src): 0 with the word in
# *val, or 1 after a fault.
.global arch_user_load
.type arch_user_load, @function
arch_user_load:
.global arch_user_load_word
arch_user_load_word:
    movl (%rsi), %eax
    movl %eax, (%rdi)
    xorl %eax, %eax
    ret
.size arch_user_load, .-arch_user_load

# int arch_user_cmpxchg(uint32_t *dst, uint32_t old, uint32_t value,
# uint32_t *prev): 0 with what the word held in *prev, or 1 after a fault,
# which leaves the word as it was.
.global arch_user_cmpxchg
.type arch_user_cmpxchg, @function
arch_user_cmpxchg:
    movl %esi, %eax
.global arch_user_cmpxchg_word
arch_user_cmpxchg_word:
    lock; cmpxchgl %edx, (%rdi)
    movl %eax, (%rcx)
    xorl %eax, %eax
    ret
.size arch_user_cmpxchg, .-arch_user_cmpxchg

.global arch_user_word_fault
arch_user_word_fault:
    movl $1, %eax
    ret

.section .note.GNU-stack,"",@progbits

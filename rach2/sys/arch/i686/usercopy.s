# The kernel's accesses to user memory, which take no lock (mm/usercopy.c). A
# fault in one that the page fault handler does not resolve resumes at its
# fixup (`arch_user_fixup`, arch/x86/userfix.c), which ends the access with
# its answer for a fault, as Linux's exception table does. A fixup finds the
# stack as the access left it.
.text

# size_t arch_user_copy(void *dst, const void *src, size_t n): the bytes
# of the n not copied, 0 when all were.
.global arch_user_copy
.type arch_user_copy, @function
arch_user_copy:
    pushl %esi
    pushl %edi
    movl 12(%esp), %edi
    movl 16(%esp), %esi
    movl 20(%esp), %edx
    cld
    movl %edx, %ecx
    shrl $2, %ecx
    andl $3, %edx
.global arch_user_copy_words
arch_user_copy_words:
    rep movsl
    movl %edx, %ecx
.global arch_user_copy_bytes
arch_user_copy_bytes:
    rep movsb
    xorl %eax, %eax
    popl %edi
    popl %esi
    ret
.size arch_user_copy, .-arch_user_copy

# A fault in the words leaves ECX words and the EDX bytes after them, which
# the bytes then copy one at a time from the faulting word, so that the copy
# ends at the exact byte, as Linux's clear_user_original retries a faulting
# quadword byte by byte (arch/x86/lib/clear_page_64.S). A fault in the bytes
# leaves ECX bytes.
.global arch_user_copy_words_fault
arch_user_copy_words_fault:
    leal (%edx,%ecx,4), %ecx
    jmp arch_user_copy_bytes

.global arch_user_copy_bytes_fault
arch_user_copy_bytes_fault:
    movl %ecx, %eax
    popl %edi
    popl %esi
    ret

# size_t arch_user_strcpy(char *dst, const char *src, size_t n): the index of
# the NUL, which is copied too, n with none among the n bytes, or -1 after a
# fault. A word at a time once the source is aligned, so that no word reaches
# into a page the string does not, as Linux's strncpy_from_user, and single
# bytes before that and in the last 4. Each byte is read once and tested as it
# was copied; the bytes of the last word past the NUL are zero in `dst`, where
# they are among the n.
.global arch_user_strcpy
.type arch_user_strcpy, @function
arch_user_strcpy:
    pushl %esi
    pushl %edi
    pushl %ebx
    movl 16(%esp), %edi
    movl 20(%esp), %esi
    movl 24(%esp), %edx
    xorl %eax, %eax
    testl %edx, %edx
    jz 2f
    testl $3, %esi
    jz 3f
.global arch_user_strcpy_byte
arch_user_strcpy_byte:
    movb (%esi,%eax), %cl
    movb %cl, (%edi,%eax)
    testb %cl, %cl
    jz 2f
    incl %eax
    cmpl %edx, %eax
    jae 2f
    leal (%esi,%eax), %ecx
    testb $3, %cl
    jnz arch_user_strcpy_byte
3:
    leal 4(%eax), %ecx
    cmpl %edx, %ecx
    ja arch_user_strcpy_byte
.global arch_user_strcpy_word
arch_user_strcpy_word:
    movl (%esi,%eax), %ecx
    leal -0x01010101(%ecx), %ebx
    notl %ecx
    andl %ecx, %ebx
    notl %ecx
    andl $0x80808080, %ebx
    jnz 4f
    movl %ecx, (%edi,%eax)
    addl $4, %eax
    cmpl %edx, %eax
    jb 3b
2:
    popl %ebx
    popl %edi
    popl %esi
    ret
# The lowest bit of EBX is the top one of the word's first zero byte.
4:
    leal -1(%ebx), %edx
    bsfl %ebx, %esi
    notl %ebx
    andl %ebx, %edx
    andl %edx, %ecx
    movl %ecx, (%edi,%eax)
    shrl $3, %esi
    addl %esi, %eax
    jmp 2b
.size arch_user_strcpy, .-arch_user_strcpy

.global arch_user_strcpy_fault
arch_user_strcpy_fault:
    movl $-1, %eax
    popl %ebx
    popl %edi
    popl %esi
    ret

# size_t arch_user_strlen(const char *src, size_t n): `arch_user_strcpy`
# without the copy.
.global arch_user_strlen
.type arch_user_strlen, @function
arch_user_strlen:
    movl 4(%esp), %ecx
    movl 8(%esp), %edx
    xorl %eax, %eax
    testl %edx, %edx
    jz 2f
.global arch_user_strlen_byte
arch_user_strlen_byte:
    cmpb $0, (%ecx,%eax)
    jz 2f
    incl %eax
    cmpl %edx, %eax
    jb arch_user_strlen_byte
2:
    ret
.size arch_user_strlen, .-arch_user_strlen

.global arch_user_strlen_fault
arch_user_strlen_fault:
    movl $-1, %eax
    ret

# int arch_user_load(uint32_t *val, const uint32_t *src): 0 with the word in
# *val, or 1 after a fault.
.global arch_user_load
.type arch_user_load, @function
arch_user_load:
    movl 4(%esp), %edx
    movl 8(%esp), %ecx
.global arch_user_load_word
arch_user_load_word:
    movl (%ecx), %eax
    movl %eax, (%edx)
    xorl %eax, %eax
    ret
.size arch_user_load, .-arch_user_load

# int arch_user_cmpxchg(uint32_t *dst, uint32_t old, uint32_t value,
# uint32_t *prev): 0 with what the word held in *prev, or 1 after a fault,
# which leaves the word as it was.
.global arch_user_cmpxchg
.type arch_user_cmpxchg, @function
arch_user_cmpxchg:
    movl 4(%esp), %edx
    movl 8(%esp), %eax
    movl 12(%esp), %ecx
.global arch_user_cmpxchg_word
arch_user_cmpxchg_word:
    lock; cmpxchgl %ecx, (%edx)
    movl 16(%esp), %ecx
    movl %eax, (%ecx)
    xorl %eax, %eax
    ret
.size arch_user_cmpxchg, .-arch_user_cmpxchg

.global arch_user_word_fault
arch_user_word_fault:
    movl $1, %eax
    ret

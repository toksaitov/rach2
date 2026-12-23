/* userfix.c: where a fault in the kernel's accesses to user memory resumes. */

#include "../arch.h"

/* The instructions of usercopy.s, of i686 and x86_64, that touch user memory,
 * and the fixup of each. */
extern const char arch_user_copy_words[], arch_user_copy_words_fault[];
extern const char arch_user_copy_bytes[], arch_user_copy_bytes_fault[];
extern const char arch_user_strcpy_byte[], arch_user_strcpy_word[], arch_user_strcpy_fault[];
extern const char arch_user_strlen_byte[], arch_user_strlen_fault[];
extern const char arch_user_load_word[], arch_user_cmpxchg_word[], arch_user_word_fault[];

/* One access, and where a fault in it resumes. */
struct user_fixup {
    const char *access, *resume;
};

static const struct user_fixup user_fixups[] = {
    {arch_user_copy_words, arch_user_copy_words_fault},
    {arch_user_copy_bytes, arch_user_copy_bytes_fault},
    {arch_user_strcpy_byte, arch_user_strcpy_fault},
    {arch_user_strcpy_word, arch_user_strcpy_fault},
    {arch_user_strlen_byte, arch_user_strlen_fault},
    {arch_user_load_word, arch_user_word_fault},
    {arch_user_cmpxchg_word, arch_user_word_fault},
};

int arch_user_fixup(isr_params_t *p)
{
    uintptr_t pc = (uintptr_t)FRAME_PC(p);
    unsigned int i;

    for (i = 0; i < sizeof(user_fixups) / sizeof(user_fixups[0]); i++) {
        if (pc == (uintptr_t)user_fixups[i].access) {
            FRAME_PC(p) = (uintptr_t)user_fixups[i].resume;
            return 1;
        }
    }
    return 0;
}

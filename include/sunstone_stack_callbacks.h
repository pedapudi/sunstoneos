#ifndef SUNSTONE_STACK_CALLBACKS_H
#define SUNSTONE_STACK_CALLBACKS_H

/* A slot names a callback in the linked stack analysis. At the call use
 * SS_STACK_CALL around the pointer expression. Beside registration use
 * SS_STACK_BIND for an assignment or SS_STACK_TARGET for a table entry.
 * A literal zero explicitly records that a registration installs no
 * target. Slot names are unquoted tokens, such as resource.clock. */
#ifdef SUNSTONE_STACK_CALLBACK_METADATA

#ifdef __cplusplus
#define SS_STACK_AUTO auto
#else
#define SS_STACK_AUTO __auto_type
#endif

/* Records are little-endian AArch64: site, target, kind, length, slot,
 * and optionally register. The two strings are NUL-terminated. The linked
 * section has no allocated or retain flag so it cannot keep code alive.
 * Use an explicit symbol relocation for an interior site. LLD then writes
 * zero if that site's enclosing code is removed, even at a nonzero offset. */
#define SS_STACK_RECORD(slot, target_word, kind_word)                                  \
    ".Lss_stack_site%=:\n\t"                                                          \
    ".pushsection .sunstone_callbacks,\"\",%%progbits\n\t"                             \
    ".balign 8\n\t"                                                                   \
    ".Lss_stack_record%=:\n\t"                                                        \
    ".reloc ., R_AARCH64_ABS64, .Lss_stack_site%=\n\t"                                  \
    ".xword 0\n\t"                                                                    \
    ".xword " target_word "\n\t"                                                      \
    ".word " kind_word "\n\t"                                                         \
    ".word .Lss_stack_end%= - .Lss_stack_record%=\n\t"                                 \
    ".asciz \"" #slot "\"\n\t"

#define SS_STACK_RECORD_END                                                            \
    ".balign 8\n\t"                                                                   \
    ".Lss_stack_end%=:\n\t"                                                           \
    ".popsection"

#define SS_STACK_CALL(slot, pointer)                                                   \
    __extension__ ({                                                                  \
        SS_STACK_AUTO ss_stack_callback_pointer = (pointer);                           \
        __asm__ volatile (SS_STACK_RECORD(slot, "0", "1")                               \
                          ".asciz \"%x0\"\n\t" SS_STACK_RECORD_END                      \
                          : "+r" (ss_stack_callback_pointer));                         \
        ss_stack_callback_pointer;                                                      \
    })

#define SS_STACK_TARGET(slot, target)                                                  \
    __asm__ volatile (SS_STACK_RECORD(slot, "%c[callee]", "%c[kind]")                   \
                      SS_STACK_RECORD_END                                              \
                      :: [callee] "i" ((__UINTPTR_TYPE__)(target)),                    \
                         [kind] "i" (__builtin_constant_p((__UINTPTR_TYPE__)(target))  \
                                     && !(__UINTPTR_TYPE__)(target) ? 3 : 2))

#define SS_STACK_BIND(slot, target)                                                    \
    __extension__ ({                                                                  \
        SS_STACK_TARGET(slot, target);                                                 \
        (target);                                                                     \
    })

#else

#define SS_STACK_CALL(slot, pointer) (pointer)
#define SS_STACK_BIND(slot, target) (target)
#define SS_STACK_TARGET(slot, target) ((void)0)

#endif
#endif

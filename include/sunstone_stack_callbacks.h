#ifndef SUNSTONE_STACK_CALLBACKS_H
#define SUNSTONE_STACK_CALLBACKS_H

/* A slot names a callback in the linked stack analysis. At the call use
 * SS_STACK_CALL around the pointer expression. Beside registration use
 * SS_STACK_BIND for an assignment or SS_STACK_TARGET for a known entry.
 * SS_STACK_TABLE and SS_STACK_ARRAY describe immutable linked tables.
 * A literal zero explicitly records that a registration installs no
 * target. Slot names are unquoted tokens, such as resource.clock. */
#if defined(SUNSTONE_STACK_CALLBACK_METADATA) && defined(__aarch64__)

#ifdef __cplusplus
#define SS_STACK_AUTO auto
#define SS_STACK_POINTER_TYPE(pointer) __remove_cv(__typeof__(pointer))
#else
#define SS_STACK_AUTO __auto_type
#define SS_STACK_POINTER_TYPE(pointer) __typeof__(1 ? (pointer) : (pointer))
#endif

/* Records start with a little-endian site, target, kind and byte length.
 * The rest holds a slot and any kind-specific fields. The linked
 * section has no allocated or retain flag so it cannot keep code alive.
 * Use an explicit symbol relocation for an interior site. LLD then writes
 * zero if that site's enclosing code is removed, even at a nonzero offset. */
#define SS_STACK_RECORD(target_word, kind_word)                                    \
    ".Lss_stack_site%=:\n\t"                                                       \
    ".pushsection .sunstone_callbacks,\"\",%%progbits\n\t"                         \
    ".balign 8\n\t"                                                                \
    ".Lss_stack_record%=:\n\t"                                                     \
    ".reloc ., R_AARCH64_ABS64, .Lss_stack_site%=\n\t"                             \
    ".xword 0\n\t"                                                                 \
    ".xword " target_word "\n\t"                                                   \
    ".word " kind_word "\n\t"                                                      \
    ".word .Lss_stack_end%= - .Lss_stack_record%=\n\t"

#define SS_STACK_SLOT(slot) ".asciz \"" #slot "\"\n\t"

#define SS_STACK_RECORD_END                                                        \
    ".balign 8\n\t"                                                                \
    ".Lss_stack_end%=:\n\t"                                                        \
    ".popsection"

#define SS_STACK_CALL(slot, pointer)                                               \
    __extension__ ({                                                               \
        SS_STACK_AUTO ss_stack_callback_pointer = (pointer);                       \
        __asm__ volatile (SS_STACK_RECORD("0", "1")                                \
                          SS_STACK_SLOT(slot)                                      \
                          ".asciz \"%x0\"\n\t" SS_STACK_RECORD_END                 \
                          : "+r" (ss_stack_callback_pointer));                     \
        ss_stack_callback_pointer;                                                 \
    })

/* Give a load from a callback table its own instruction address when
 * control-flow joins would make a zero-width marker ambiguous. */
#define SS_STACK_LOAD(slot, member)                                                \
    __extension__ ({                                                               \
        SS_STACK_POINTER_TYPE(member) ss_stack_callback_pointer;                   \
        __asm__ volatile (SS_STACK_RECORD("0", "8")                                \
                          SS_STACK_SLOT(slot)                                      \
                          ".asciz \"%x0\"\n\t" SS_STACK_RECORD_END "\n\t"           \
                          "ldr %x0, %1"                                           \
                          : "=r" (ss_stack_callback_pointer) : "m" (member));     \
        ss_stack_callback_pointer;                                                 \
    })

#define SS_STACK_TARGET(slot, target)                                              \
    __asm__ volatile (SS_STACK_RECORD("%c[callee]", "%c[kind]")                    \
                      SS_STACK_SLOT(slot)                                          \
                      SS_STACK_RECORD_END                                          \
                      :: [callee] "i" ((__UINTPTR_TYPE__)(target)),                \
                         [kind] "i" (__builtin_constant_p((__UINTPTR_TYPE__)(target)) \
                                     && !(__UINTPTR_TYPE__)(target) ? 3 : 2))

#define SS_STACK_BIND(slot, target)                                                \
    __extension__ ({                                                               \
        SS_STACK_TARGET(slot, target);                                             \
        (target);                                                                  \
    })

/* A static initializer uses its data symbol to keep the declaration live. */
#define SS_STACK_STATIC_TARGET(slot, owner, target)                                \
    __asm__ (".pushsection .sunstone_callbacks,\"\",%progbits\n\t"                 \
             ".balign 8\n\t"                                                       \
             "1:\n\t.reloc ., R_AARCH64_ABS64, " #owner "\n\t.xword 0\n\t"        \
             ".xword " #target "\n\t.word 10\n\t.word 2f - 1b\n\t"                 \
             SS_STACK_SLOT(slot) ".balign 8\n\t2:\n\t.popsection")

/* Immutable table records place the member offset and row size before the
 * slot. The linked object supplies the array's extent. */
#define SS_STACK_TABLE_RECORD(slot, address, row, member, kind)                    \
    __asm__ volatile (SS_STACK_RECORD("%c[base]", #kind)                           \
                      ".long %c[offset]\n\t.long %c[stride]\n\t"                   \
                      SS_STACK_SLOT(slot) SS_STACK_RECORD_END                      \
                      :: [base] "i" ((__UINTPTR_TYPE__)(address)),                 \
                         [offset] "i" (__builtin_offsetof(row, member)),           \
                         [stride] "i" (sizeof(row)))

#define SS_STACK_TABLE(slot, table, member)                                        \
    SS_STACK_TABLE_RECORD(slot, &(table), __typeof__(table), member, 4)

#define SS_STACK_ARRAY(slot, table, member)                                        \
    SS_STACK_TABLE_RECORD(slot, &(table)[0], __typeof__((table)[0]), member, 5)

/* A linked producer needs its own bindings. Absence applies only when the
 * producer cannot be inlined and the linker discards its code. */
#define SS_STACK_EMPTY_IF_DEAD(slot, producer)                                      \
    __asm__ volatile (SS_STACK_RECORD("%c[address]", "6")                           \
                      SS_STACK_SLOT(slot) SS_STACK_RECORD_END                      \
                      :: [address] "i" ((__UINTPTR_TYPE__)(producer)))

/* Include a separately registered part of a callback table. */
#define SS_STACK_REQUIRE(slot, prerequisite)                                        \
    __asm__ volatile (SS_STACK_RECORD("0", "7")                                    \
                      SS_STACK_SLOT(slot) SS_STACK_SLOT(prerequisite)               \
                      SS_STACK_RECORD_END :::)

/* The caller's code establishes how often its single edge to target can
 * be active on one stack. Zero means the linked edge cannot execute. */
#define SS_STACK_BOUND_CALLS(caller, target, maximum)                              \
    __asm__ volatile (SS_STACK_RECORD("%c[destination_symbol]", "9")               \
                      ".xword %c[source_symbol]\n\t.long %c[depth]\n\t"             \
                      SS_STACK_SLOT(target) SS_STACK_RECORD_END                    \
                      :: [source_symbol] "i" ((__UINTPTR_TYPE__)(caller)),         \
                         [destination_symbol] "i" ((__UINTPTR_TYPE__)(target)),    \
                         [depth] "i" (maximum))

/* A pinned external library whose source cannot carry the markers above: its
 * indirect calls are declared from the caller, beside the use. units names the
 * library's source files, entries the functions its callers may enter, and
 * targets every function whose address the library takes, as name@file.c
 * for a local symbol; each list is space-separated. The analysis resolves
 * each unmarked indirect transfer in the units to every target, and rejects
 * the declaration unless the targets are exactly the function addresses the
 * units' code and data produce, no entry has a parameter that can carry a
 * function pointer, and every call into the units from outside them enters
 * through an entry (tools/task-stack-depth.py). */
#define SS_STACK_EXTERNAL_UNITS(units, entries, targets)                           \
    __asm__ volatile (SS_STACK_RECORD("0", "11")                                   \
                      ".asciz \"" units "\"\n\t"                                   \
                      ".asciz \"" entries "\"\n\t"                                 \
                      ".asciz \"" targets "\"\n\t" SS_STACK_RECORD_END :::)

#else

#define SS_STACK_CALL(slot, pointer) (pointer)
#define SS_STACK_LOAD(slot, member) (member)
#define SS_STACK_BIND(slot, target) (target)
#define SS_STACK_TARGET(slot, target) ((void)0)
#define SS_STACK_STATIC_TARGET(slot, owner, target)
#define SS_STACK_TABLE(slot, table, member) ((void)0)
#define SS_STACK_ARRAY(slot, table, member) ((void)0)
#define SS_STACK_EMPTY_IF_DEAD(slot, producer) ((void)0)
#define SS_STACK_REQUIRE(slot, prerequisite) ((void)0)
#define SS_STACK_BOUND_CALLS(caller, target, maximum) ((void)0)
#define SS_STACK_EXTERNAL_UNITS(units, entries, targets) ((void)0)

#endif
#endif

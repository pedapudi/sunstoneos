#include "port/mpconfigport_common.h"
#define MICROPY_HW_BOARD_NAME "A733"
#define MICROPY_HW_MCU_NAME "SunstoneOS"
#define MICROPY_PY_SYS_PLATFORM "sunstone"
#define MICROPY_CONFIG_ROM_LEVEL MICROPY_CONFIG_ROM_LEVEL_CORE_FEATURES
#define MICROPY_ENABLE_COMPILER 1
#define MICROPY_ENABLE_GC 1
#define MP_STATE_PORT MP_STATE_VM
#define MICROPY_ENABLE_EXTERNAL_IMPORT 1
#define MICROPY_LONGINT_IMPL MICROPY_LONGINT_IMPL_MPZ
#define MICROPY_FLOAT_IMPL MICROPY_FLOAT_IMPL_NONE
#define MICROPY_STACK_CHECK 1
#define MICROPY_GCREGS_SETJMP 1
#define MICROPY_NLR_SETJMP 1
#define MICROPY_HELPER_REPL 1
#define MICROPY_HAL_HAS_VT100 0
void mp_hal_move_cursor_back(unsigned columns);
void mp_hal_erase_line_from_cursor(unsigned columns);
#define MICROPY_REPL_AUTO_INDENT 1
#define MICROPY_KBD_EXCEPTION 1
#define MICROPY_PY_IO 1
#define MICROPY_PY_SYS_STDFILES 1
#define MICROPY_PY_TIME 1
#define MICROPY_PY_GC 1
#define MICROPY_PY_BUILTINS_INPUT 1
#define MICROPY_PYEXEC_ENABLE_EXIT_CODE_HANDLING 1
#define MICROPY_PERSISTENT_CODE_LOAD 0
void mp_hal_set_interrupt_char(int);
#define MICROPY_EMIT_X64 0
#define MICROPY_EMIT_X86 0
#define MICROPY_EMIT_THUMB 0
#define MICROPY_EMIT_ARM 0
void ss_python_poll(void);
#define MICROPY_VM_HOOK_LOOP ss_python_poll();
#define MICROPY_VM_HOOK_RETURN ss_python_poll();
#define MICROPY_ENABLE_FINALISER 1
/* Pointer-bearing array and struct formats belong to trusted native code. */
#define MICROPY_PY_ARRAY 0
#define MICROPY_PY_STRUCT 0
#define MICROPY_BANNER_NAME_AND_VERSION "MicroPython " MICROPY_VERSION_STRING

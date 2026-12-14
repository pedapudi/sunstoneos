/* The lifetime words that the vectors and the stop path still test (apps/os/vectors.patch): the EL1 vectors read
 * os_crumb_lifetime and EL3 reads a733_smp_lifetime from monitor memory. The OS has one lifetime, run until stopped,
 * whose word is the resident one (apps/os/admission.c); the returning word selects code that no boot reaches. */
#ifndef SUNSTONE_OS_SEALED_LIFETIME_H
#define SUNSTONE_OS_SEALED_LIFETIME_H
#define OS_LIFETIME_RETURN_WORD 3
#define OS_LIFETIME_RESIDENT_WORD 2
#endif

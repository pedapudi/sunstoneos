/* The EL1 vectors read os_crumb_lifetime. EL3 reads a733_smp_lifetime
 * from monitor memory. The C header for the launch contract defines the
 * lifetime values. */
#ifndef SUNSTONE_OS_SEALED_LIFETIME_H
#define SUNSTONE_OS_SEALED_LIFETIME_H
#define OS_SEALED_LIFETIME_OFFSET 12
#define OS_LIFETIME_RETURN_WORD 3
#define OS_LIFETIME_RESIDENT_WORD 2
#endif

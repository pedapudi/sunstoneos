#ifndef SUNSTONE_BOARD_BOOT_SESSION_H
#define SUNSTONE_BOARD_BOOT_SESSION_H
#include "a733_board_application.h"
/* Compatibility names used only by the reused boot publication patch. */
#define A733_STORAGE_SESSION_ADDRESS A733_BOARD_SESSION_ADDRESS
/* Primary EL3 seals the already admitted contract's complete session span.
 * The getter exposes only the authenticated board prefix after publication. */
int board_session_prepare(const struct a733_smp_contract *);
const struct a733_board_session *board_session_snapshot(void);
/* The complete authenticated span, for an image whose session extends the
 * board prefix. Its contract admission fixes the span length; bytes past the
 * sealed length read as zero. */
const void *board_session_sealed(void);
/* A linked standalone device declares its ordinary PCK client from the
 * authenticated session it already uses at provider startup. */
int board_application_pck_client(unsigned *);
#define BOARD_SESSION_PCK_CLIENT(type, admitted_session) \
    int board_application_pck_client(unsigned *client) \
    { \
        const type *s=admitted_session(); \
        if(!s || (uint64_t)s->pck_client>UINT32_MAX)return 0; \
        *client=(unsigned)s->pck_client; \
        return 1; \
    }
/* The OS image (apps/os/sealed.c): the lifetime that EL3 admission verified
 * from the contract magic (enum a733_lifetime), copied with the session; 0
 * before the session is sealed. */
unsigned board_session_lifetime(void);
#endif

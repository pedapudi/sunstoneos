#ifndef SUNSTONE_OS_CE_APP_H
#define SUNSTONE_OS_CE_APP_H
/* Between the Crypto Engine's owner (apps/os/ce.c) and the applications' hash and cipher calls (apps/os/ce-app.c). */
#include "device-owner.h"
#include "a733_ce.h"
#include "a733_ce_events.h"

/* The applications' calls, served by the CE owner between its entropy refills. */
extern struct os_owner os_ce_app_calls;
/* Start the CE on an application's first call, as the entropy consumers do; 1 when the owner exists. */
int os_ce_app_open(void);
/* Owner task only: serve the oldest queued application call, if any. 1 served. */
int os_ce_app_serve_one(void);
/* Owner task only: the engine and its completion interrupt, and whether the bring-up left the engine usable. */
struct a733_ce *os_ce_engine(void);
struct a733_ce_events *os_ce_events(void);
int os_ce_engine_usable(void);
/* Owner task only: 1 once a stop asks for the engine. A call ends then, at its next engine task. */
int os_ce_closing(void);
#endif

#ifndef SUNSTONE_AIC8800_SECURITY_H
#define SUNSTONE_AIC8800_SECURITY_H
#include "aic8800_wifi.h"
/* A stop or fault site: the calling file's code (AIC8800_SITE_FILE: 1 aic8800_supplicant.c, 2 aic8800_supplicant_os.c,
 * 3 aic8800_sae.c, 4 aic8800_sdio_transport.c, 5 aic8800_security.c; 0 another unit) << 12 | its source line. Each
 * driver unit defines its code before its includes. */
#ifndef AIC8800_SITE_FILE
#define AIC8800_SITE_FILE 0u
#endif
#define AIC8800_SITE ((unsigned)(AIC8800_SITE_FILE)<<12|((unsigned)__LINE__&0xfffu))
#define AIC8800_SECURITY_KEYS 5u
struct aic8800_supplicant;
enum aic8800_security_state { AIC8800_SECURITY_IDLE, AIC8800_SECURITY_REQUEST,
    AIC8800_SECURITY_WAITING, AIC8800_SECURITY_DONE, AIC8800_SECURITY_FAULT };
enum aic8800_security_operation { AIC8800_SECURITY_ADD, AIC8800_SECURITY_DELETE, AIC8800_SECURITY_PORT };
/* Why the security worker first stopped, for the record. EXTERNAL: another worker's fault stopped it. */
enum aic8800_security_stop_reason { AIC8800_SECURITY_STOP_EXTERNAL, AIC8800_SECURITY_STOP_DEADLINE,
    AIC8800_SECURITY_STOP_COMPLETION, AIC8800_SECURITY_STOP_CLOCK, AIC8800_SECURITY_STOP_LINK,
    AIC8800_SECURITY_STOP_GENERATION, AIC8800_SECURITY_STOP_CONFIRMATION };
struct aic8800_security_key {
    uint64_t generation;
    uint8_t material[16], valid, pairwise, key_id, hardware_index;
};
struct aic8800_security {
    const void *owner;
    struct aic8800_wifi *wifi;
    struct aic8800_supplicant *supplicant;
    struct aic8800_security_key keys[AIC8800_SECURITY_KEYS], pending_key;
    enum aic8800_security_state state;
    enum aic8800_security_operation operation;
    uint64_t generation, last_now, deadline, completion_deadline;
    uint8_t initialized, slot, requested_open, authorized, retiring, retired, port_confirmed;
    uint8_t request[512], last_cfm[64];
    uint16_t expected_cfm, last_cfm_bytes;
    /* For the record: the parameter bytes and first byte (MM_KEY_ADD_CFM's status) of the confirmation that matched
     * the outstanding request, before it is judged (zero until one matches), and the state at the first stop. */
    uint16_t seen_cfm_bytes;
    uint8_t seen_cfm_status, stop_from, stopped, stop_reason;
};
/* Privileged transport/RSN adapter only. All key material remains private to
 * these objects; no diagnostic dump or generic application key-write API.
 * Fresh zero storage, one association generation, no reentry. Fault retains
 * installed and uncertain keys and commands until external recovery proves
 * quiescence. Normal retirement closes the firmware port and deletes each key
 * before secret disposal/reconnection. A key already installed is not sent again, so the firmware, which decrypts and
 * checks the receive packet number, never has its counter reset. */
int aic8800_security_init(struct aic8800_security *);
int aic8800_security_claim(struct aic8800_security *,const void *,struct aic8800_wifi *,struct aic8800_supplicant *,uint64_t);
int aic8800_security_add(struct aic8800_security *,const void *,unsigned pairwise,unsigned key_id,
    const uint8_t key[16],uint64_t now,uint64_t deadline);
int aic8800_security_delete(struct aic8800_security *,const void *,unsigned slot,uint64_t,uint64_t);
int aic8800_security_port(struct aic8800_security *,const void *,int opened,uint64_t,uint64_t);
void aic8800_security_observe(struct aic8800_security *,const void *,uint64_t);
int aic8800_security_sent(struct aic8800_security *,const void *);
/* 1 when the worker takes this message: the confirmation it waits for. The response handler and the dispatcher's
 * claim both ask it. NULL takes nothing. */
static inline int aic8800_security_takes(const struct aic8800_security *s,uint16_t id)
{return s&&s->state==AIC8800_SECURITY_WAITING&&id==s->expected_cfm;}
enum aic8800_codec_result aic8800_security_response(struct aic8800_security *,const void *,
    const struct aic8800_sdio_response *,uint64_t);
void aic8800_security_stop(struct aic8800_security *,const void *);
int aic8800_security_open(const struct aic8800_security *);
void aic8800_security_zero(void *,size_t);
#endif

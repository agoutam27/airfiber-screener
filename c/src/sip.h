#ifndef SCREENER_SIP_H
#define SCREENER_SIP_H

#include "audio.h"
#include "config.h"
#include "util.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SIP_CODEC_NONE = 0,
    SIP_CODEC_PCMU = 1,
    SIP_CODEC_PCMA = 2,
    SIP_CODEC_AMR  = 3,
} sip_codec_t;

typedef enum {
    SIP_EV_NONE = 0,
    SIP_EV_REGISTERED,
    SIP_EV_INCOMING_RINGING,
    SIP_EV_INCOMING_ANSWERED,
    SIP_EV_CALL_ENDED,
    SIP_EV_ERROR,
} sip_event_type_t;

typedef struct {
    char call_id[160];
    char sip_call_id[160];
    char caller[96];
    char caller_uri[256];
    sip_codec_t codec;
    int rtp_pt;
    bool amr_octet_aligned;
    int amr_mode;
    uint8_t amr_mode_mask;
} sip_call_info_t;

typedef struct {
    uint32_t rx, tx;     /* RTP packets received / sent during the call */
    uint32_t lost;       /* gaps in the received sequence numbers */
    uint16_t last_seq;
    bool seen;
} sip_rtp_stats_t;

typedef struct sip_ctx sip_ctx_t;

sip_ctx_t *sip_create(const screener_config_t *cfg);
void sip_destroy(sip_ctx_t *ctx);

bool sip_start(sip_ctx_t *ctx);
int sip_tls_fd(const sip_ctx_t *ctx);
int sip_rtp_fd(const sip_ctx_t *ctx);
bool sip_is_registered(const sip_ctx_t *ctx);

/* Never wait longer than this between REGISTER refreshes, whatever the server grants: each refresh
 * is also our proof that the proxy still routes to us, so it bounds how long a silent loss lasts. */
#define SIP_REGISTER_REFRESH_MAX_S 240
/* Expiry of OUR binding in a REGISTER 200 OK that lists several Contacts; -1 = not listed,
 * -2 = listed without expires=. */
int sip_register_own_expires(const char *hdrs, const char *local_ip, int local_port);
/* Seconds to wait before refreshing a registration the server granted for `granted_s` seconds:
 * 80% of it, never more than SIP_REGISTER_REFRESH_MAX_S and never a busy loop (10 s floor). */
int sip_register_refresh_seconds(int granted_s);

/* A REGISTER that gets no answer this long means the Jio side has stopped talking to us even
 * though the TCP link may still look fine; the registration is then treated as lost. */
#define SIP_REGISTER_REPLY_TIMEOUT_MS 20000ULL
/* True when a REGISTER has been waiting for a reply too long. Never while a call is up. */
bool sip_register_reply_overdue(bool awaiting, uint64_t sent_ms, uint64_t now_ms, bool call_idle);
bool sip_in_call(const sip_ctx_t *ctx);
bool sip_has_pending(const sip_ctx_t *ctx);
int sip_next_timeout_ms(const sip_ctx_t *ctx);
const sip_call_info_t *sip_active_call(const sip_ctx_t *ctx);

/* Drive timers, TLS SIP reads, and answer-delay state machine. */
sip_event_type_t sip_poll(sip_ctx_t *ctx);

/* Read/decode up to max_samples (in 160-sample frames) of 8 kHz PCM16 from RTP. Returns samples decoded. */
int sip_recv_rtp_pcm(sip_ctx_t *ctx, int16_t *pcm_out, size_t max_samples);

/* Encode/send one 20 ms (160-sample) 8 kHz PCM16 frame to peer RTP. */
bool sip_send_rtp_pcm(sip_ctx_t *ctx, const int16_t pcm160[160]);

/* Packet counters of the current (or just finished) call. */
void sip_get_rtp_stats(const sip_ctx_t *ctx, sip_rtp_stats_t *out);
/* Exposed for unit testing: account for one received packet with this sequence number. */
void sip_rtp_note_seq(sip_rtp_stats_t *st, uint16_t seq);

/* Initiate local hangup (sends BYE if call active, or 486 if still ringing). */
void sip_hangup(sip_ctx_t *ctx);

/* ---- Second leg: ringing the owner while the incoming call stays up ----
 * G.711 only, audio only, and no codec-narrowing UPDATE: the Jio box's SIP service went down
 * right after one. The leg is hung up automatically when the incoming call ends. */
typedef enum {
    SIP_DIAL_IDLE = 0,
    SIP_DIAL_CALLING,  /* dialled, not yet answered */
    SIP_DIAL_ANSWERED,
    SIP_DIAL_FAILED,   /* busy, declined, refused or no reply */
    SIP_DIAL_ENDED,    /* answered, then the other side hung up */
} sip_dial_state_t;

/* Ring `number` ("+91...") while the incoming call is active. False when it cannot be started. */
bool sip_dial(sip_ctx_t *ctx, const char *number);
/* Cancel a ringing leg or hang up an answered one; safe to call in any state. */
void sip_dial_hangup(sip_ctx_t *ctx);
sip_dial_state_t sip_dial_state(const sip_ctx_t *ctx);
/* Send a CANCEL/BYE that failed while the connection was down. sip_poll() does this itself. */
void sip_dial_resend(sip_ctx_t *ctx);
int sip_dial_rtp_fd(const sip_ctx_t *ctx);
/* Same contract as the RTP calls above, for the second leg. */
int sip_dial_recv_pcm(sip_ctx_t *ctx, int16_t *pcm_out, size_t max_samples);
bool sip_dial_send_pcm(sip_ctx_t *ctx, const int16_t pcm160[160]);

/* For unit tests: see what would be sent, and hand the client one received SIP message. */
typedef bool (*sip_tx_hook_t)(void *userdata, const char *msg, size_t len); /* false = send failed */
void sip_set_tx_hook(sip_ctx_t *ctx, sip_tx_hook_t hook, void *userdata);
sip_event_type_t sip_feed(sip_ctx_t *ctx, const char *msg);

/* Helpers exposed for unit testing */
void sip_extract_caller_number(const char *uri, char *out, size_t cap);
bool sip_parse_uri_hostport(const char *uri, char *host, size_t hcap, int *port, int def_port);
void sip_compute_digest(const char *username, const char *realm, const char *password,
                        const char *method, const char *uri, const char *nonce,
                        const char *qop, const char *nc, const char *cnonce,
                        char out_hex[33]);
bool sip_build_register_msg(sip_ctx_t *ctx, const char *auth_hdr, strbuf_t *out);

#endif

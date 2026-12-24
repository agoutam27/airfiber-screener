#include "sip.h"
#include "tls.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define SIP_MAX_RX (64 * 1024)

typedef enum {
    CALL_IDLE = 0,
    CALL_RINGING,
    CALL_ACTIVE,
} call_state_t;

typedef enum {
    DIAL_IDLE = 0,
    DIAL_CALLING,
    DIAL_ANSWERED,
    DIAL_CANCELLING, /* we gave up; waiting for the final answer to our INVITE */
    DIAL_FAILED,
    DIAL_ENDED,
} dial_phase_t;

/* How long a cancelled INVITE may stay unanswered before we forget it. */
#define DIAL_CANCEL_WAIT_MS 5000ULL

/* The outbound leg to the owner. */
typedef enum { DIAL_UNSENT_NONE = 0, DIAL_UNSENT_CANCEL, DIAL_UNSENT_BYE } dial_unsent_t;

typedef struct {
    dial_phase_t phase;
    dial_unsent_t unsent; /* a hang-up that could not be sent: the connection was down */
    bool provisional;     /* a 1xx arrived, so CANCEL is allowed */
    bool cancel_wanted;   /* asked to cancel before any 1xx */
    bool auth_tried;
    uint64_t cancelled_ms;
    char call_id[40];
    char from[256];
    char to[256];         /* as sent, without a tag */
    char peer_to[320];    /* with the peer's tag, once it sent one */
    char uri[192];        /* request URI of the INVITE */
    char target[256];     /* the peer's Contact */
    char route[768];      /* route set from Record-Route, reversed */
    char branch[32];      /* of the INVITE: CANCEL and non-2xx ACK reuse it */
    char auth[768];       /* credentials header for this INVITE, "" until challenged */
    int invite_cseq;
    int cseq;
    long rseq;            /* last reliable provisional we acknowledged */
    char local_sdp[512];
    int rtp_fd;
    int rtp_port;
    struct sockaddr_in peer_rtp;
    bool peer_rtp_valid;
    int pt;               /* 8 = PCMA, 0 = PCMU */
    uint16_t rtp_seq;
    uint32_t rtp_ts;
    uint32_t rtp_ssrc;
    int session_expires_sec;
    uint64_t session_refresh_ms;
} dial_leg_t;

struct sip_ctx {
    const screener_config_t *cfg;
    dial_leg_t dial;
    sip_tx_hook_t tx_hook;
    void *tx_hook_ud;
    tls_conn_t *tls;

    char local_ip[64];
    int local_port;
    char proxy_host[128];
    int proxy_port;
    bool has_proxy;
    char reg_host[128];
    char user_part[128];
    char id_uri_bracketed[192];

    char reg_call_id[64];
    char reg_tag[32];
    int reg_cseq;
    int auth_attempts;
    bool registered;
    bool reg_awaiting;          /* a REGISTER is out and no final answer has arrived yet */
    uint64_t reg_sent_ms;
    uint64_t last_reg_ok_ms;
    uint64_t next_register_ms;
    uint64_t next_keepalive_ms;
    uint64_t last_reconnect_ms;

    strbuf_t rx;

    /* Active call state */
    call_state_t call_state;
    sip_call_info_t call;
    uint64_t answer_at_ms;
    uint64_t session_refresh_ms;
    int session_expires_sec;

    char inv_via[512];
    char inv_from[320];
    char inv_to_with_tag[320];
    char inv_cseq[64];
    int inv_cseq_num;
    char inv_contact[256];
    char inv_record_route[512];
    char inv_session_expires[64];
    char local_sdp[1024];

    int local_cseq;
    int rtp_fd;
    int rtp_port;
    struct sockaddr_in peer_rtp;
    bool peer_rtp_valid;
    uint16_t rtp_seq;
    sip_rtp_stats_t rtp_stats;
    uint32_t rtp_ts;
    uint32_t rtp_ssrc;
    amr_codec_t *amr;
};

void sip_extract_caller_number(const char *uri, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!uri || !*uri) { str_lcpy(out, "unknown", cap); return; }
    const char *p = str_casestr(uri, "sips:");
    if (p) p += 5;
    else if ((p = str_casestr(uri, "sip:")) != NULL) p += 4;
    else if ((p = str_casestr(uri, "tel:")) != NULL) p += 4;
    else { str_lcpy(out, uri, cap); return; }

    size_t i = 0;
    while (p[i] && p[i] != '@' && p[i] != ';' && p[i] != '>' && i + 1 < cap) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    if (i == 0) str_lcpy(out, "unknown", cap);
}

bool sip_parse_uri_hostport(const char *uri, char *host, size_t hcap, int *port, int def_port) {
    if (!uri || !host || hcap == 0) return false;
    const char *p = str_casestr(uri, "sips:");
    if (p) p += 5;
    else if ((p = str_casestr(uri, "sip:")) != NULL) p += 4;
    else p = uri;

    /* Find the earliest delimiter among ';', '>', and end-of-string */
    const char *limit = p + strlen(p);
    const char *semi = strchr(p, ';');
    const char *gt = strchr(p, '>');
    const char *qm = strchr(p, '?');
    if (semi && semi < limit) limit = semi;
    if (gt && gt < limit) limit = gt;
    if (qm && qm < limit) limit = qm;

    const char *at = memchr(p, '@', (size_t)(limit - p));
    if (at) p = at + 1;

    const char *colon = memchr(p, ':', (size_t)(limit - p));
    if (colon) {
        size_t hl = (size_t)(colon - p);
        if (hl == 0 || hl >= hcap) return false;
        memcpy(host, p, hl);
        host[hl] = '\0';
        int pt = atoi(colon + 1);
        if (port) *port = pt > 0 ? pt : def_port;
    } else {
        size_t hl = (size_t)(limit - p);
        if (hl == 0 || hl >= hcap) return false;
        memcpy(host, p, hl);
        host[hl] = '\0';
        if (port) *port = def_port;
    }
    return true;
}

void sip_compute_digest(const char *username, const char *realm, const char *password,
                        const char *method, const char *uri, const char *nonce,
                        const char *qop, const char *nc, const char *cnonce,
                        char out_hex[33]) {
    char a1[512], a2[512], ha1[33], ha2[33], resp_in[512];
    snprintf(a1, sizeof(a1), "%s:%s:%s", username, realm, password);
    md5_hex(a1, strlen(a1), ha1);
    snprintf(a2, sizeof(a2), "%s:%s", method, uri);
    md5_hex(a2, strlen(a2), ha2);
    if (qop && *qop) {
        snprintf(resp_in, sizeof(resp_in), "%s:%s:%s:%s:%s:%s", ha1, nonce, nc, cnonce, qop, ha2);
    } else {
        snprintf(resp_in, sizeof(resp_in), "%s:%s:%s", ha1, nonce, ha2);
    }
    md5_hex(resp_in, strlen(resp_in), out_hex);
}

static bool extract_header(const char *hdrs, const char *name, char *out, size_t cap) {
    if (!hdrs || !name || !out || cap == 0) return false;
    out[0] = '\0';
    size_t nlen = strlen(name);
    const char *p = hdrs;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > nlen && str_ncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < p + llen && (*v == ' ' || *v == '\t')) v++;
            size_t vl = (size_t)((p + llen) - v);
            if (vl >= cap) vl = cap - 1;
            memcpy(out, v, vl);
            out[vl] = '\0';
            return true;
        }
        if (!eol) break;
        p = eol + 2;
    }
    return false;
}

static void extract_all_lines_named(const char *hdrs, const char *name, bool keep_header_name,
                                    char *out, size_t cap) {
    out[0] = '\0';
    size_t pos = 0;
    size_t nlen = strlen(name);
    const char *p = hdrs;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > nlen + 1 && str_ncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            if (keep_header_name) {
                int n = snprintf(out + pos, cap - pos, "%.*s\r\n", (int)llen, p);
                if (n > 0 && pos + (size_t)n < cap) pos += (size_t)n;
            } else {
                const char *v = p + nlen + 1;
                while (v < p + llen && (*v == ' ' || *v == '\t')) v++;
                size_t vl = (size_t)((p + llen) - v);
                if (vl > 0) {
                    int n = snprintf(out + pos, cap - pos, "%s%.*s",
                                     pos > 0 ? ", " : "", (int)vl, v);
                    if (n > 0 && pos + (size_t)n < cap) pos += (size_t)n;
                }
            }
        }
        if (!eol) break;
        p = eol + 2;
    }
}

static bool parse_auth_param(const char *hdr, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = hdr;
    while (*p) {
        const char *hit = str_casestr(p, key);
        if (!hit) return false;
        if (hit > hdr && (isalnum((unsigned char)hit[-1]) || hit[-1] == '_')) {
            p = hit + klen;
            continue;
        }
        const char *q = hit + klen;
        while (*q == ' ') q++;
        if (*q != '=') { p = hit + klen; continue; }
        q++;
        while (*q == ' ') q++;
        if (*q == '"') {
            q++;
            const char *endq = strchr(q, '"');
            if (!endq) return false;
            size_t len = (size_t)(endq - q);
            if (len >= cap) len = cap - 1;
            memcpy(out, q, len);
            out[len] = '\0';
            return true;
        }
        size_t len = 0;
        while (q[len] && q[len] != ',' && q[len] != ';' && q[len] != ' ' && len + 1 < cap) {
            out[len] = q[len];
            len++;
        }
        out[len] = '\0';
        return len > 0;
    }
    return false;
}

static void extract_angle_uri(const char *hdr_val, char *out, size_t cap) {
    const char *lt = strchr(hdr_val, '<');
    const char *gt = lt ? strchr(lt + 1, '>') : NULL;
    if (lt && gt) {
        size_t l = (size_t)(gt - (lt + 1));
        if (l >= cap) l = cap - 1;
        memcpy(out, lt + 1, l);
        out[l] = '\0';
    } else {
        str_lcpy(out, hdr_val, cap);
        char *semi = strchr(out, ';');
        if (semi) *semi = '\0';
    }
}

/* Log a SIP message header block line by line (LOG_TOPICS=wire / -vv only; the headers
 * contain phone numbers). Credentials in
 * Authorization / Proxy-Authorization headers are redacted. */
static void sip_trace(const char *dir, const char *msg, size_t len) {
    if (!log_wanted(LOG_DEBUG, LT_WIRE)) return;
    const char *end = msg + len;
    const char *p = msg;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t n = eol ? (size_t)(eol - p) : (size_t)(end - p);
        const char *next = eol ? eol + 1 : end;
        while (n > 0 && p[n - 1] == '\r') n--;
        if (n == 0) break; /* end of headers */
        if ((n >= 14 && strncasecmp(p, "Authorization:", 14) == 0) ||
            (n >= 20 && strncasecmp(p, "Proxy-Authorization:", 20) == 0)) {
            LOGD(LT_WIRE, "SIP %s %.*s <redacted>", dir, (int)(strchr(p, ':') - p + 1), p);
        } else {
            LOGD(LT_WIRE, "SIP %s %.*s", dir, (int)n, p);
        }
        p = next;
    }
}

static bool sip_send_msg(sip_ctx_t *ctx, const char *msg, size_t len) {
    if (ctx->tx_hook) {
        return ctx->tx_hook(ctx->tx_hook_ud, msg, len);
    }
    if (!ctx->tls) return false;
    sip_trace("TX", msg, len);
    return tls_write_all(ctx->tls, msg, len, 2000);
}

bool sip_build_register_msg(sip_ctx_t *ctx, const char *auth_hdr, strbuf_t *sb) {
    if (!ctx || !sb) return false;
    char branch[32];
    rand_hex(branch, 10);
    ctx->reg_cseq++;

    strbuf_appendf(sb,
                   "REGISTER sip:%s;transport=tls SIP/2.0\r\n"
                   "Via: SIP/2.0/TLS %s:%d;rport;branch=z9hG4bKPj%s;alias\r\n",
                   ctx->reg_host,
                   ctx->local_ip[0] ? ctx->local_ip : "127.0.0.1",
                   ctx->local_port > 0 ? ctx->local_port : 5061,
                   branch);
    if (ctx->has_proxy) {
        strbuf_appendf(sb, "Route: <sip:%s:%d;transport=tls;lr>\r\n",
                       ctx->proxy_host, ctx->proxy_port);
    }
    strbuf_appendf(sb,
                   "Max-Forwards: 70\r\n"
                   "From: %s;tag=%s\r\n"
                   "To: %s\r\n"
                   "Call-ID: %s\r\n"
                   "CSeq: %d REGISTER\r\n"
                   "User-Agent: %s\r\n"
                   "Supported: outbound, path\r\n",
                   ctx->id_uri_bracketed, ctx->reg_tag,
                   ctx->id_uri_bracketed,
                   ctx->reg_call_id,
                   ctx->reg_cseq,
                   ctx->cfg->sip_user_agent);

    if (ctx->cfg->sip_instance_id[0]) {
        strbuf_appendf(sb,
                       "Contact: <sip:%s@%s:%d;transport=TLS;ob>;+sip.instance=\"%s\";reg-id=1\r\n",
                       ctx->user_part,
                       ctx->local_ip[0] ? ctx->local_ip : "127.0.0.1",
                       ctx->local_port > 0 ? ctx->local_port : 5061,
                       ctx->cfg->sip_instance_id);
    } else {
        strbuf_appendf(sb,
                       "Contact: <sip:%s@%s:%d;transport=TLS;ob>;reg-id=1\r\n",
                       ctx->user_part,
                       ctx->local_ip[0] ? ctx->local_ip : "127.0.0.1",
                       ctx->local_port > 0 ? ctx->local_port : 5061);
    }
    strbuf_append_lit(sb,
                      "Expires: 300\r\n"
                      "Allow: INVITE, ACK, BYE, CANCEL, UPDATE, OPTIONS\r\n");
    if (auth_hdr && *auth_hdr) {
        strbuf_appendf(sb, "%s\r\n", auth_hdr);
    }
    return strbuf_append_lit(sb, "Content-Length: 0\r\n\r\n");
}

static void send_register(sip_ctx_t *ctx, const char *auth_hdr) {
    if (!auth_hdr) ctx->auth_attempts = 0;
    strbuf_t sb;
    strbuf_init(&sb, 1024);
    if (sip_build_register_msg(ctx, auth_hdr, &sb)) {
        sip_send_msg(ctx, sb.data, sb.len);
    }
    strbuf_free(&sb);
    ctx->reg_awaiting = true;
    ctx->reg_sent_ms = now_ms();
    ctx->next_register_ms = now_ms() + 240000ULL;
}

/* A non-blocking UDP socket on any port; returns -1 on failure. */
static int bind_udp(int *port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in sin = {0};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = INADDR_ANY;
    sin.sin_port = 0;
    socklen_t slen = sizeof(sin);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
        getsockname(fd, (struct sockaddr *)&sin, &slen) != 0) {
        close(fd);
        return -1;
    }
    *port = ntohs(sin.sin_port);
    return fd;
}

static bool open_rtp_socket(sip_ctx_t *ctx) {
    if (ctx->rtp_fd >= 0) { close(ctx->rtp_fd); ctx->rtp_fd = -1; }
    ctx->rtp_fd = bind_udp(&ctx->rtp_port);
    if (ctx->rtp_fd < 0) return false;
    ctx->rtp_seq = 1;
    memset(&ctx->rtp_stats, 0, sizeof(ctx->rtp_stats));
    ctx->rtp_ts = 160;
    uint32_t s = fast_rand32();
    ctx->rtp_ssrc = s ? s : 0x12345678U;
    return true;
}

/* The payload of an RTP v2 packet carrying payload type `pt`, or NULL. */
static const uint8_t *rtp_payload(const uint8_t *pkt, ssize_t n, int pt, size_t *plen) {
    if (n < 12 || (pkt[0] >> 6) != 2) return NULL;
    size_t hdr_len = 12 + (size_t)(pkt[0] & 0x0F) * 4;
    if ((size_t)n < hdr_len) return NULL;
    if (pkt[0] & 0x10) {
        if ((size_t)n < hdr_len + 4) return NULL;
        uint16_t ext_words = (uint16_t)((pkt[hdr_len + 2] << 8) | pkt[hdr_len + 3]);
        if ((size_t)ext_words > (((size_t)n - hdr_len - 4) / 4)) return NULL;
        hdr_len += 4 + (size_t)ext_words * 4;
    }
    if ((size_t)n <= hdr_len) return NULL;
    if ((pkt[1] & 0x7F) != pt) return NULL; /* ignore telephone-event / RTCP */

    size_t len = (size_t)n - hdr_len;
    if (pkt[0] & 0x20) {
        uint8_t pad = pkt[n - 1];
        if (pad == 0 || pad > len) return NULL;
        len -= pad;
    }
    *plen = len;
    return pkt + hdr_len;
}

static void rtp_header(uint8_t *pkt, int pt, uint16_t seq, uint32_t ts, uint32_t ssrc) {
    pkt[0] = 0x80;
    pkt[1] = (uint8_t)(pt & 0x7F);
    pkt[2] = (uint8_t)(seq >> 8);
    pkt[3] = (uint8_t)(seq & 0xFF);
    pkt[4] = (uint8_t)(ts >> 24);
    pkt[5] = (uint8_t)((ts >> 16) & 0xFF);
    pkt[6] = (uint8_t)((ts >> 8) & 0xFF);
    pkt[7] = (uint8_t)(ts & 0xFF);
    pkt[8] = (uint8_t)(ssrc >> 24);
    pkt[9] = (uint8_t)((ssrc >> 16) & 0xFF);
    pkt[10] = (uint8_t)((ssrc >> 8) & 0xFF);
    pkt[11] = (uint8_t)(ssrc & 0xFF);
}

static const char *contact_entry_end(const char *s);

static void close_call_media(sip_ctx_t *ctx) {
    sip_dial_hangup(ctx); /* never leave the owner's phone ringing for a call that is gone */
    if (ctx->rtp_fd >= 0) { close(ctx->rtp_fd); ctx->rtp_fd = -1; }
    if (ctx->amr) { amr_codec_destroy(ctx->amr); ctx->amr = NULL; }
    ctx->rtp_port = 0;
    ctx->peer_rtp_valid = false;
    ctx->session_refresh_ms = 0;
    ctx->session_expires_sec = 0;
    ctx->call_state = CALL_IDLE;
}

static uint8_t parse_mode_set_mask(const char *fmtp, int *best_mode) {
    const char *ms = str_casestr(fmtp, "mode-set=");
    if (!ms) { *best_mode = 7; return 0xFF; }
    ms += 9;
    uint8_t mask = 0;
    int hi = -1;
    while (*ms && *ms != ';' && *ms != ' ' && *ms != '\r' && *ms != '\n') {
        if (*ms >= '0' && *ms <= '7') {
            int m = *ms - '0';
            mask |= (uint8_t)(1U << m);
            if (m > hi) hi = m;
        }
        ms++;
    }
    if (!mask) { *best_mode = 7; return 0xFF; }
    *best_mode = hi;
    return mask;
}

static void format_mode_set(uint8_t mask, char *out, size_t cap) {
    size_t pos = 0;
    for (int m = 0; m <= 7 && pos + 3 < cap; m++) {
        if (mask & (1U << m)) {
            if (pos > 0) out[pos++] = ',';
            out[pos++] = (char)('0' + m);
        }
    }
    out[pos] = '\0';
}

static bool parse_offer_sdp(sip_ctx_t *ctx, const char *sdp, sip_call_info_t *info) {
    char ip[64] = {0};
    int port = 0;
    int pts[16];
    int pt_count = 0;

    int pcmu_pt = -1, pcma_pt = -1, amr_pt = -1, telev_pt = 101;
    bool amr_oa = false;
    uint8_t amr_mask = 0xFF;
    int amr_best = 7;
    bool telev_seen = false;

    const char *p = sdp;
    while (*p) {
        const char *eol = strpbrk(p, "\r\n");
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[256];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';

        if (strncmp(line, "c=IN IP4 ", 9) == 0) {
            str_lcpy(ip, line + 9, sizeof(ip));
            str_trim(ip);
        } else if (strncmp(line, "m=audio ", 8) == 0) {
            char *tok = line + 8;
            port = (int)strtol(tok, &tok, 10);
            while (*tok == ' ') tok++;
            char *sp = strchr(tok, ' ');
            if (sp) {
                tok = sp + 1;
                while (*tok && pt_count < 16) {
                    while (*tok == ' ') tok++;
                    if (!isdigit((unsigned char)*tok)) break;
                    int pt = (int)strtol(tok, &tok, 10);
                    pts[pt_count++] = pt;
                    if (pt == 0 && pcmu_pt < 0) pcmu_pt = 0;
                    else if (pt == 8 && pcma_pt < 0) pcma_pt = 8;
                }
            }
        } else if (strncmp(line, "a=rtpmap:", 9) == 0) {
            int pt = atoi(line + 9);
            const char *sp = strchr(line + 9, ' ');
            if (sp) {
                sp++;
                if (str_ncasecmp(sp, "PCMU/8000", 9) == 0) pcmu_pt = pt;
                else if (str_ncasecmp(sp, "PCMA/8000", 9) == 0) pcma_pt = pt;
                else if (str_ncasecmp(sp, "AMR/8000", 8) == 0 && amr_pt < 0) amr_pt = pt;
                else if (str_ncasecmp(sp, "telephone-event/8000", 20) == 0 && !telev_seen) {
                    telev_pt = pt;
                    telev_seen = true;
                }
            }
        } else if (strncmp(line, "a=fmtp:", 7) == 0) {
            int pt = atoi(line + 7);
            const char *sp = strchr(line + 7, ' ');
            if (sp && pt == amr_pt) {
                sp++;
                if (str_casestr(sp, "octet-align=1")) amr_oa = true;
                amr_mask = parse_mode_set_mask(sp, &amr_best);
            }
        }

        if (!eol) break;
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }

    if (!ip[0] || port <= 0 || pt_count == 0) return false;
    memset(&ctx->peer_rtp, 0, sizeof(ctx->peer_rtp));
    ctx->peer_rtp.sin_family = AF_INET;
    ctx->peer_rtp.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &ctx->peer_rtp.sin_addr) != 1) return false;
    ctx->peer_rtp_valid = true;

    info->codec = SIP_CODEC_NONE;
    if (strcmp(ctx->cfg->sip_codec, "pcmu") == 0 && pcmu_pt >= 0) {
        info->codec = SIP_CODEC_PCMU; info->rtp_pt = pcmu_pt;
    } else if (strcmp(ctx->cfg->sip_codec, "pcma") == 0 && pcma_pt >= 0) {
        info->codec = SIP_CODEC_PCMA; info->rtp_pt = pcma_pt;
    } else if (strcmp(ctx->cfg->sip_codec, "amr") == 0 && amr_pt >= 0) {
        info->codec = SIP_CODEC_AMR; info->rtp_pt = amr_pt;
    } else {
        /* auto: prefer G.711 PCMU/PCMA for minimal MIPS CPU, fall back to AMR */
        if (pcmu_pt >= 0) { info->codec = SIP_CODEC_PCMU; info->rtp_pt = pcmu_pt; }
        else if (pcma_pt >= 0) { info->codec = SIP_CODEC_PCMA; info->rtp_pt = pcma_pt; }
#ifdef HAVE_AMR
        else if (amr_pt >= 0) { info->codec = SIP_CODEC_AMR; info->rtp_pt = amr_pt; }
#endif
    }

    if (info->codec == SIP_CODEC_NONE) return false;
    info->amr_octet_aligned = amr_oa;
    info->amr_mode = amr_best;
    info->amr_mode_mask = amr_mask;
    if (telev_pt == info->rtp_pt) telev_seen = false; /* avoid PT collision */

    char tel_line[96] = {0};
    char tel_m[16] = {0};
    if (telev_seen) {
        snprintf(tel_m, sizeof(tel_m), " %d", telev_pt);
        snprintf(tel_line, sizeof(tel_line),
                 "a=rtpmap:%d telephone-event/8000\r\na=fmtp:%d 0-15\r\n",
                 telev_pt, telev_pt);
    }

    if (info->codec == SIP_CODEC_AMR) {
        char modes[32];
        format_mode_set(amr_mask, modes, sizeof(modes));
        snprintf(ctx->local_sdp, sizeof(ctx->local_sdp),
                 "v=0\r\no=- %u 1 IN IP4 %s\r\ns=airfiber-c\r\nc=IN IP4 %s\r\nt=0 0\r\n"
                 "m=audio %d RTP/AVP %d%s\r\n"
                 "a=rtpmap:%d AMR/8000\r\n"
                 "a=fmtp:%d %smode-set=%s\r\n"
                 "%s"
                 "a=ptime:20\r\na=sendrecv\r\n",
                 (unsigned)(now_ms() / 1000), ctx->local_ip, ctx->local_ip,
                 ctx->rtp_port, info->rtp_pt, tel_m,
                 info->rtp_pt, info->rtp_pt,
                 amr_oa ? "octet-align=1;" : "", modes,
                 tel_line);
    } else {
        const char *cname = (info->codec == SIP_CODEC_PCMU) ? "PCMU" : "PCMA";
        snprintf(ctx->local_sdp, sizeof(ctx->local_sdp),
                 "v=0\r\no=- %u 1 IN IP4 %s\r\ns=airfiber-c\r\nc=IN IP4 %s\r\nt=0 0\r\n"
                 "m=audio %d RTP/AVP %d%s\r\n"
                 "a=rtpmap:%d %s/8000\r\n"
                 "%s"
                 "a=ptime:20\r\na=sendrecv\r\n",
                 (unsigned)(now_ms() / 1000), ctx->local_ip, ctx->local_ip,
                 ctx->rtp_port, info->rtp_pt, tel_m,
                 info->rtp_pt, cname, tel_line);
    }
    return true;
}

static void send_simple_response(sip_ctx_t *ctx, int code, const char *reason,
                                 const char *vias, const char *from, const char *to,
                                 const char *call_id, const char *cseq, const char *body_sdp) {
    strbuf_t sb;
    strbuf_init(&sb, 1536);
    strbuf_appendf(&sb, "SIP/2.0 %d %s\r\n%sFrom: %s\r\nTo: %s\r\nCall-ID: %s\r\nCSeq: %s\r\nUser-Agent: %s\r\n",
                   code, reason, vias, from, to, call_id, cseq, ctx->cfg->sip_user_agent);
    if (ctx->inv_record_route[0] && code == 200 && str_casestr(cseq, "INVITE")) {
        strbuf_appendf(&sb, "Record-Route: %s\r\n", ctx->inv_record_route);
    }
    if (code >= 180 && code <= 200 && str_casestr(cseq, "INVITE")) {
        if (ctx->cfg->sip_instance_id[0]) {
            strbuf_appendf(&sb,
                           "Contact: <sip:%s@%s:%d;transport=TLS;ob>;+sip.instance=\"%s\"\r\n",
                           ctx->user_part, ctx->local_ip, ctx->local_port, ctx->cfg->sip_instance_id);
        } else {
            strbuf_appendf(&sb,
                           "Contact: <sip:%s@%s:%d;transport=TLS;ob>\r\n",
                           ctx->user_part, ctx->local_ip, ctx->local_port);
        }
    }
    if (body_sdp && *body_sdp) {
        strbuf_append_lit(&sb, "Allow: INVITE, ACK, BYE, CANCEL, UPDATE, OPTIONS\r\n");
        if (ctx->inv_session_expires[0]) {
            strbuf_appendf(&sb, "Supported: replaces, timer\r\nSession-Expires: %s;refresher=uas\r\n",
                           ctx->inv_session_expires);
        }
        strbuf_appendf(&sb, "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n%s",
                       strlen(body_sdp), body_sdp);
    } else {
        strbuf_append_lit(&sb, "Content-Length: 0\r\n\r\n");
    }
    sip_send_msg(ctx, sb.data, sb.len);
    strbuf_free(&sb);
}

static void send_200_invite(sip_ctx_t *ctx) {
    send_simple_response(ctx, 200, "OK", ctx->inv_via, ctx->inv_from, ctx->inv_to_with_tag,
                         ctx->call.sip_call_id, ctx->inv_cseq, ctx->local_sdp);
    ctx->call_state = CALL_ACTIVE;
    if (ctx->session_expires_sec >= 30) {
        ctx->session_refresh_ms = now_ms() + (uint64_t)(ctx->session_expires_sec / 2) * 1000ULL;
    }
    char who[64];
    LOGD(LT_SIP, "SIP answered 200 OK (caller=%s codec=%s pt=%d)",
            log_number(ctx->call.caller, who, sizeof(who)),
            ctx->call.codec == SIP_CODEC_AMR ? "AMR" :
            (ctx->call.codec == SIP_CODEC_PCMU ? "PCMU" : "PCMA"),
            ctx->call.rtp_pt);
}

static void send_session_refresh_update(sip_ctx_t *ctx) {
    const char *target = ctx->inv_contact[0] ? ctx->inv_contact : ctx->cfg->sip_proxy;
    char branch[32];
    rand_hex(branch, 10);
    ctx->local_cseq++;

    strbuf_t sb;
    strbuf_init(&sb, 1024);
    strbuf_appendf(&sb,
                   "UPDATE %s SIP/2.0\r\n"
                   "Via: SIP/2.0/TLS %s:%d;rport;branch=z9hG4bKPj%s;alias\r\n"
                   "Max-Forwards: 70\r\n"
                   "From: %s\r\n"
                   "To: %s\r\n"
                   "Call-ID: %s\r\n"
                   "CSeq: %d UPDATE\r\n"
                   "User-Agent: %s\r\n"
                   "Supported: timer\r\n"
                   "Session-Expires: %d;refresher=uac\r\n",
                   target, ctx->local_ip, ctx->local_port, branch,
                   ctx->inv_to_with_tag, ctx->inv_from,
                   ctx->call.sip_call_id, ctx->local_cseq,
                   ctx->cfg->sip_user_agent, ctx->session_expires_sec);
    if (ctx->inv_record_route[0]) strbuf_appendf(&sb, "Route: %s\r\n", ctx->inv_record_route);
    strbuf_append_lit(&sb, "Content-Length: 0\r\n\r\n");
    sip_send_msg(ctx, sb.data, sb.len);
    strbuf_free(&sb);
    ctx->session_refresh_ms = now_ms() + (uint64_t)(ctx->session_expires_sec / 2) * 1000ULL;
}

/* A 200 OK to REGISTER lists every binding on the line (for example a phone app's push
 * registration, which Jio gives about 24 h) as separate Contact entries, either one per header
 * line or comma-joined. Only the entry that is ours says how long WE are registered, so find it by
 * our "ip:port" and read the expires= inside that entry only.
 * Returns the expiry (>= 0), -1 when our entry is not listed, -2 when it is listed without a
 * usable expires= value. */
static const char *contact_entry_end(const char *s) {
    int depth = 0;
    bool quoted = false;
    for (; *s; s++) {
        if (*s == '"') quoted = !quoted;
        else if (!quoted && *s == '<') depth++;
        else if (!quoted && *s == '>' && depth > 0) depth--;
        else if (!quoted && depth == 0 && *s == ',') break;
    }
    return s;
}

static int entry_expires(char *entry) {
    const char *e = str_casestr(entry, ";expires=");
    if (!e) return -2;
    e += 9;
    if (*e < '0' || *e > '9') return -2;
    long v = 0;
    while (*e >= '0' && *e <= '9' && v < 100000000L) v = v * 10 + (*e++ - '0');
    return (int)v;
}

int sip_register_own_expires(const char *hdrs, const char *local_ip, int local_port) {
    if (!hdrs || !local_ip || !local_ip[0]) return -1;
    char needle[96];
    snprintf(needle, sizeof(needle), "%s:%d", local_ip, local_port);
    size_t nlen = strlen(needle);
    const char *p = hdrs;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        size_t hn = 0;
        if (llen > 8 && str_ncasecmp(p, "Contact:", 8) == 0) hn = 8;
        else if (llen > 2 && str_ncasecmp(p, "m:", 2) == 0) hn = 2;
        if (hn) {
            char *line = malloc(llen - hn + 1);
            if (!line) return -1;
            memcpy(line, p + hn, llen - hn);
            line[llen - hn] = '\0';
            char *entry = line;
            while (*entry) {
                const char *end = contact_entry_end(entry);
                char saved = *end;
                *(char *)end = '\0';
                for (const char *q = entry; (q = strstr(q, needle)) != NULL; q++) {
                    char before = q > entry ? q[-1] : '\0';
                    char after = q[nlen];
                    if ((before == '@' || before == ':') &&
                        (after == ';' || after == '>' || after == ',' || after == ' ' || after == '\0')) {
                        int r = entry_expires(entry);
                        free(line);
                        return r;
                    }
                }
                *(char *)end = saved;
                if (!saved) break;
                entry = (char *)end + 1;
            }
            free(line);
        }
        if (!eol) break;
        p = eol + 2;
    }
    return -1;
}

int sip_register_refresh_seconds(int granted_s) {
    if (granted_s > 86400) granted_s = 86400;
    int r = (granted_s * 4) / 5;
    if (r > SIP_REGISTER_REFRESH_MAX_S) r = SIP_REGISTER_REFRESH_MAX_S;
    if (r < 10) r = 10;
    return r;
}

/* Seconds the registrar granted us. *gone is set when our own binding says expires=0: the registrar
 * has removed us, so the caller must not treat us as registered. */
static int parse_register_expires(sip_ctx_t *ctx, const char *hdrs, bool *gone) {
    *gone = false;
    int own = sip_register_own_expires(hdrs, ctx->local_ip, ctx->local_port);
    if (own == 0) {
        *gone = true;
        return 300;
    }
    if (own > 0) return own > 86400 ? 86400 : own;
    char exp_str[64] = {0};
    if (extract_header(hdrs, "Expires", exp_str, sizeof(exp_str))) {
        int e = atoi(exp_str);
        if (e > 0) return e > 86400 ? 86400 : e;
    }
    { static log_rl_t rl; LOG_RL(LOG_WARN, &rl, 600000, LT_SIP,
          "SIP 200 OK to REGISTER %s; assuming the 300 s we asked for",
          own == -2 ? "lists our binding without a usable expires=" : "does not list our own binding"); }
    return 300;
}

#include "sip_dial.inc"

static sip_event_type_t handle_sip_message(sip_ctx_t *ctx, const char *hdrs, const char *body) {
    sip_trace("RX", hdrs, strlen(hdrs));
    const char *eol = strstr(hdrs, "\r\n");
    size_t flen = eol ? (size_t)(eol - hdrs) : strlen(hdrs);
    char first[256];
    if (flen >= sizeof(first)) flen = sizeof(first) - 1;
    memcpy(first, hdrs, flen);
    first[flen] = '\0';

    /* Response */
    if (strncmp(first, "SIP/2.0 ", 8) == 0) {
        int code = atoi(first + 8);
        char cseq[64] = {0};
        extract_header(hdrs, "CSeq", cseq, sizeof(cseq));
        char resp_call_id[160] = {0};
        extract_header(hdrs, "Call-ID", resp_call_id, sizeof(resp_call_id));
        if (ctx->dial.call_id[0] && strcmp(resp_call_id, ctx->dial.call_id) == 0) {
            if (str_casestr(cseq, "INVITE")) dial_on_response(ctx, code, hdrs, body);
            return SIP_EV_NONE;
        }
        /* the only INVITEs we ever send are the ones that ring the owner */
        if (str_casestr(cseq, "INVITE")) {
            if (code >= 200 && code < 300) dial_hangup_stray(ctx, hdrs);
            return SIP_EV_NONE;
        }
        if (str_casestr(cseq, "REGISTER")) {
            if (code == 200) {
                bool gone = false;
                int exp_s = parse_register_expires(ctx, hdrs, &gone);
                ctx->reg_awaiting = false;
                if (gone) {
                    LOGW(LT_SIP, "SIP REGISTER 200 OK says our own binding has expires=0 (removed); retrying in 30s");
                    ctx->registered = false;
                    ctx->next_register_ms = now_ms() + 30000ULL;
                    return SIP_EV_ERROR;
                }
                if (!ctx->registered) {
                    LOGI(LT_SIP, "SIP REGISTERED (200 OK). Ready for incoming calls.");
                }
                ctx->registered = true;
                ctx->auth_attempts = 0;
                LOGD(LT_SIP, "SIP REGISTER refreshed (expires=%ds, %llus since the last one)", exp_s,
                     ctx->last_reg_ok_ms ? (unsigned long long)((now_ms() - ctx->last_reg_ok_ms) / 1000ULL) : 0ULL);
                ctx->last_reg_ok_ms = now_ms();
                int refresh_s = sip_register_refresh_seconds(exp_s);
                ctx->next_register_ms = now_ms() + (uint64_t)refresh_s * 1000ULL;
                return SIP_EV_REGISTERED;
            } else if (code == 401 || code == 407) {
                if (ctx->auth_attempts >= 3) {
                    LOGE(LT_SIP, "SIP REGISTER auth rejected %d times; backing off 30s", ctx->auth_attempts);
                    ctx->registered = false;
                    ctx->reg_awaiting = false;
                    ctx->next_register_ms = now_ms() + 30000ULL;
                    return SIP_EV_ERROR;
                }
                ctx->auth_attempts++;

                char auth_chal[512] = {0};
                const char *hdr_name = (code == 401) ? "WWW-Authenticate" : "Proxy-Authenticate";
                if (!extract_header(hdrs, hdr_name, auth_chal, sizeof(auth_chal))) {
                    LOGE(LT_SIP, "SIP %d without auth challenge", code);
                    return SIP_EV_ERROR;
                }
                char realm[128], nonce[128], qop[64], opaque[128];
                parse_auth_param(auth_chal, "realm", realm, sizeof(realm));
                parse_auth_param(auth_chal, "nonce", nonce, sizeof(nonce));
                parse_auth_param(auth_chal, "qop", qop, sizeof(qop));
                parse_auth_param(auth_chal, "opaque", opaque, sizeof(opaque));
                if (!realm[0]) str_lcpy(realm, ctx->cfg->sip_realm, sizeof(realm));

                char reg_uri[160];
                snprintf(reg_uri, sizeof(reg_uri), "sip:%s;transport=tls", ctx->reg_host);
                char cnonce[17];
                rand_hex(cnonce, 8);
                const char *use_qop = str_casestr(qop, "auth") ? "auth" : "";
                char resp_hex[33];
                sip_compute_digest(ctx->cfg->sip_username, realm, ctx->cfg->sip_password,
                                   "REGISTER", reg_uri, nonce, use_qop, "00000001", cnonce, resp_hex);

                char auth_hdr[768];
                const char *resp_hdr = (code == 401) ? "Authorization" : "Proxy-Authorization";
                if (use_qop[0]) {
                    snprintf(auth_hdr, sizeof(auth_hdr),
                             "%s: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                             "qop=auth, nc=00000001, cnonce=\"%s\", response=\"%s\", algorithm=MD5",
                             resp_hdr, ctx->cfg->sip_username, realm, nonce, reg_uri, cnonce, resp_hex);
                } else {
                    snprintf(auth_hdr, sizeof(auth_hdr),
                             "%s: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                             "response=\"%s\", algorithm=MD5",
                             resp_hdr, ctx->cfg->sip_username, realm, nonce, reg_uri, resp_hex);
                }
                if (opaque[0]) {
                    size_t cur = strlen(auth_hdr);
                    snprintf(auth_hdr + cur, sizeof(auth_hdr) - cur, ", opaque=\"%s\"", opaque);
                }
                send_register(ctx, auth_hdr);
            } else if (code >= 400) {
                LOGE(LT_SIP, "SIP REGISTER failed: %s", first);
                ctx->registered = false;
                ctx->reg_awaiting = false;
                ctx->next_register_ms = now_ms() + 30000ULL;
                return SIP_EV_ERROR;
            }
        }
        return SIP_EV_NONE;
    }

    /* Request */
    char vias[512], from[320], to[320], call_id[160], cseq[64];
    extract_all_lines_named(hdrs, "Via", true, vias, sizeof(vias));
    extract_header(hdrs, "From", from, sizeof(from));
    extract_header(hdrs, "To", to, sizeof(to));
    extract_header(hdrs, "Call-ID", call_id, sizeof(call_id));
    extract_header(hdrs, "CSeq", cseq, sizeof(cseq));

    if (ctx->dial.call_id[0] && strcmp(call_id, ctx->dial.call_id) == 0) {
        dial_on_request(ctx, first, body, vias, from, to, call_id, cseq);
        return SIP_EV_NONE;
    }

    if (strncmp(first, "INVITE ", 7) == 0) {
        if (ctx->call_state == CALL_RINGING && strcmp(call_id, ctx->call.sip_call_id) == 0) {
            /* Duplicate INVITE retransmission while ringing */
            send_simple_response(ctx, 180, "Ringing", vias, from,
                                 ctx->inv_to_with_tag, call_id, cseq, NULL);
            return SIP_EV_NONE;
        }
        if (ctx->call_state == CALL_ACTIVE && strcmp(call_id, ctx->call.sip_call_id) == 0) {
            /* Mid-call re-INVITE: re-parse SDP if present and echo updated SDP */
            LOGD(LT_SIP, "SIP re-INVITE received; answering 200 OK");
            if (body && *body) {
                parse_offer_sdp(ctx, body, &ctx->call);
                if (ctx->amr && ctx->call.codec == SIP_CODEC_AMR) {
                    amr_codec_set_octet_aligned(ctx->amr, ctx->call.amr_octet_aligned);
                    amr_codec_set_mode_mask(ctx->amr, ctx->call.amr_mode_mask);
                    amr_codec_set_mode(ctx->amr, ctx->call.amr_mode);
                }
            }
            str_lcpy(ctx->inv_via, vias, sizeof(ctx->inv_via));
            str_lcpy(ctx->inv_cseq, cseq, sizeof(ctx->inv_cseq));
            send_simple_response(ctx, 200, "OK", ctx->inv_via, ctx->inv_from, ctx->inv_to_with_tag,
                                 ctx->call.sip_call_id, ctx->inv_cseq, ctx->local_sdp);
            return SIP_EV_NONE;
        }
        if (ctx->call_state != CALL_IDLE) {
            char busy_to[320];
            char tag[17]; rand_hex(tag, 6);
            snprintf(busy_to, sizeof(busy_to), "%s%s%s", to, str_casestr(to, ";tag=") ? "" : ";tag=",
                     str_casestr(to, ";tag=") ? "" : tag);
            send_simple_response(ctx, 486, "Busy Here", vias, from, busy_to, call_id, cseq, NULL);
            return SIP_EV_NONE;
        }

        /* New incoming call */
        memset(&ctx->call, 0, sizeof(ctx->call));
        rand_hex(ctx->call.call_id, 16);
        str_lcpy(ctx->call.sip_call_id, call_id, sizeof(ctx->call.sip_call_id));
        str_lcpy(ctx->call.caller_uri, from, sizeof(ctx->call.caller_uri));
        sip_extract_caller_number(from, ctx->call.caller, sizeof(ctx->call.caller));

        char ltag[17]; rand_hex(ltag, 8);
        char err_to[320];
        if (str_casestr(to, ";tag=")) str_lcpy(err_to, to, sizeof(err_to));
        else snprintf(err_to, sizeof(err_to), "%s;tag=%s", to, ltag);

        if (!open_rtp_socket(ctx) || !parse_offer_sdp(ctx, body ? body : "", &ctx->call)) {
            close_call_media(ctx);
            send_simple_response(ctx, 488, "Not Acceptable Here", vias, from, err_to, call_id, cseq, NULL);
            char who[64];
            LOGW(LT_SIP, "Rejected INVITE from %s: no supported codec/SDP",
                 log_number(ctx->call.caller, who, sizeof(who)));
            return SIP_EV_NONE;
        }
        if (ctx->call.codec == SIP_CODEC_AMR) {
            ctx->amr = amr_codec_create(ctx->call.amr_octet_aligned, ctx->call.amr_mode);
            if (!ctx->amr) {
                close_call_media(ctx);
                send_simple_response(ctx, 488, "Not Acceptable Here", vias, from, err_to, call_id, cseq, NULL);
                return SIP_EV_NONE;
            }
            amr_codec_set_mode_mask(ctx->amr, ctx->call.amr_mode_mask);
        }

        str_lcpy(ctx->inv_via, vias, sizeof(ctx->inv_via));
        str_lcpy(ctx->inv_from, from, sizeof(ctx->inv_from));
        str_lcpy(ctx->inv_to_with_tag, err_to, sizeof(ctx->inv_to_with_tag));
        str_lcpy(ctx->inv_cseq, cseq, sizeof(ctx->inv_cseq));
        ctx->inv_cseq_num = atoi(cseq);

        char contact_hdr[256] = {0};
        extract_header(hdrs, "Contact", contact_hdr, sizeof(contact_hdr));
        extract_angle_uri(contact_hdr, ctx->inv_contact, sizeof(ctx->inv_contact));
        extract_all_lines_named(hdrs, "Record-Route", false, ctx->inv_record_route, sizeof(ctx->inv_record_route));

        char se[64] = {0};
        if (extract_header(hdrs, "Session-Expires", se, sizeof(se))) {
            char *semi = strchr(se, ';');
            if (semi) *semi = '\0';
            str_lcpy(ctx->inv_session_expires, str_trim(se), sizeof(ctx->inv_session_expires));
            ctx->session_expires_sec = atoi(ctx->inv_session_expires);
        } else {
            ctx->inv_session_expires[0] = '\0';
            ctx->session_expires_sec = 0;
        }
        ctx->local_cseq = 100;

        send_simple_response(ctx, 100, "Trying", ctx->inv_via, ctx->inv_from, to, call_id, cseq, NULL);
        char who[64];
        LOGI(LT_SIP, "Incoming INVITE from %s (codec=%s)",
                log_number(ctx->call.caller, who, sizeof(who)),
                ctx->call.codec == SIP_CODEC_AMR ? "AMR" :
                (ctx->call.codec == SIP_CODEC_PCMU ? "PCMU" : "PCMA"));

        if (ctx->cfg->sip_answer_delay_ms > 0) {
            send_simple_response(ctx, 180, "Ringing", ctx->inv_via, ctx->inv_from,
                                 ctx->inv_to_with_tag, call_id, cseq, NULL);
            ctx->call_state = CALL_RINGING;
            ctx->answer_at_ms = now_ms() + (uint64_t)ctx->cfg->sip_answer_delay_ms;
            return SIP_EV_INCOMING_RINGING;
        }
        send_200_invite(ctx);
        return SIP_EV_INCOMING_ANSWERED;
    }

    if (strncmp(first, "CANCEL ", 7) == 0) {
        if (ctx->call_state == CALL_RINGING && strcmp(call_id, ctx->call.sip_call_id) == 0 &&
            atoi(cseq) == ctx->inv_cseq_num) {
            send_simple_response(ctx, 200, "OK", vias, from, ctx->inv_to_with_tag, call_id, cseq, NULL);
            send_simple_response(ctx, 487, "Request Terminated", ctx->inv_via, ctx->inv_from,
                                 ctx->inv_to_with_tag, call_id, ctx->inv_cseq, NULL);
            close_call_media(ctx);
            return SIP_EV_CALL_ENDED;
        }
        if (ctx->call_state == CALL_ACTIVE && strcmp(call_id, ctx->call.sip_call_id) == 0) {
            send_simple_response(ctx, 200, "OK", vias, from, ctx->inv_to_with_tag, call_id, cseq, NULL);
        } else {
            send_simple_response(ctx, 481, "Call/Transaction Does Not Exist", vias, from, to, call_id, cseq, NULL);
        }
        return SIP_EV_NONE;
    }

    if (strncmp(first, "ACK ", 4) == 0) {
        return SIP_EV_NONE;
    }

    if (strncmp(first, "BYE ", 4) == 0) {
        send_simple_response(ctx, 200, "OK", vias, from, to, call_id, cseq, NULL);
        if (ctx->call_state != CALL_IDLE && strcmp(call_id, ctx->call.sip_call_id) == 0) {
            LOGD(LT_SIP, "Remote party hung up (BYE)");
            close_call_media(ctx);
            return SIP_EV_CALL_ENDED;
        }
        return SIP_EV_NONE;
    }

    if (strncmp(first, "OPTIONS ", 8) == 0 || strncmp(first, "UPDATE ", 7) == 0) {
        send_simple_response(ctx, 200, "OK", vias, from, to, call_id, cseq, NULL);
    }
    return SIP_EV_NONE;
}

sip_ctx_t *sip_create(const screener_config_t *cfg) {
    sip_ctx_t *ctx = calloc(1, sizeof(sip_ctx_t));
    if (!ctx) return NULL;
    ctx->cfg = cfg;
    ctx->rtp_fd = -1;
    ctx->dial.rtp_fd = -1;
    strbuf_init(&ctx->rx, 4096);

    sip_parse_uri_hostport(cfg->sip_registrar, ctx->reg_host, sizeof(ctx->reg_host), NULL, 5061);
    if (cfg->sip_proxy[0]) {
        ctx->has_proxy = true;
        sip_parse_uri_hostport(cfg->sip_proxy, ctx->proxy_host, sizeof(ctx->proxy_host), &ctx->proxy_port, 5068);
    } else {
        ctx->has_proxy = false;
        str_lcpy(ctx->proxy_host, ctx->reg_host, sizeof(ctx->proxy_host));
        ctx->proxy_port = 5061;
    }
    sip_extract_caller_number(cfg->sip_identity, ctx->user_part, sizeof(ctx->user_part));

    if (strchr(cfg->sip_identity, '<')) {
        str_lcpy(ctx->id_uri_bracketed, cfg->sip_identity, sizeof(ctx->id_uri_bracketed));
    } else {
        snprintf(ctx->id_uri_bracketed, sizeof(ctx->id_uri_bracketed), "<%s>", cfg->sip_identity);
    }

    rand_hex(ctx->reg_call_id, 16);
    rand_hex(ctx->reg_tag, 8);
    return ctx;
}

void sip_destroy(sip_ctx_t *ctx) {
    if (!ctx) return;
    close_call_media(ctx);
    tls_close(ctx->tls);
    strbuf_free(&ctx->rx);
    free(ctx);
}

bool sip_start(sip_ctx_t *ctx) {
    if (!ctx) return false;
    tls_close(ctx->tls);
    ctx->tls = NULL;
    ctx->registered = false;
    ctx->reg_awaiting = false;
    ctx->rx.len = 0;

    ctx->tls = tls_connect_ipv4(ctx->proxy_host, ctx->proxy_port, ctx->cfg->sip_verify_server, 10000, -1);
    if (!ctx->tls) return false;
    if (!tls_local_addr(ctx->tls, ctx->local_ip, sizeof(ctx->local_ip), &ctx->local_port)) {
        str_lcpy(ctx->local_ip, "127.0.0.1", sizeof(ctx->local_ip));
        ctx->local_port = 5061;
    }
    send_register(ctx, NULL);
    ctx->next_keepalive_ms = now_ms() + 15000ULL;
    return true;
}

int sip_tls_fd(const sip_ctx_t *ctx) { return ctx && ctx->tls ? tls_fd(ctx->tls) : -1; }
int sip_rtp_fd(const sip_ctx_t *ctx) { return ctx ? ctx->rtp_fd : -1; }
bool sip_is_registered(const sip_ctx_t *ctx) { return ctx && ctx->registered; }
bool sip_register_reply_overdue(bool awaiting, uint64_t sent_ms, uint64_t now, bool call_idle) {
    return awaiting && call_idle && now >= sent_ms && now - sent_ms >= SIP_REGISTER_REPLY_TIMEOUT_MS;
}
bool sip_in_call(const sip_ctx_t *ctx) { return ctx && ctx->call_state != CALL_IDLE; }
bool sip_has_pending(const sip_ctx_t *ctx) {
    if (!ctx) return false;
    return ctx->rx.len > 0 || (ctx->tls && tls_pending(ctx->tls) > 0);
}
const sip_call_info_t *sip_active_call(const sip_ctx_t *ctx) { return ctx ? &ctx->call : NULL; }

int sip_next_timeout_ms(const sip_ctx_t *ctx) {
    if (!ctx) return 1000;
    uint64_t now = now_ms();
    if (!ctx->tls) {
        uint64_t due = ctx->last_reconnect_ms + 5000ULL;
        return due > now ? (int)(due - now) : 0;
    }
    uint64_t soonest = ctx->next_keepalive_ms < ctx->next_register_ms ? ctx->next_keepalive_ms : ctx->next_register_ms;
    if (ctx->reg_awaiting) {
        uint64_t deadline = ctx->reg_sent_ms + SIP_REGISTER_REPLY_TIMEOUT_MS;
        if (deadline < soonest) soonest = deadline;
    }
    if (ctx->call_state == CALL_RINGING && ctx->answer_at_ms < soonest) soonest = ctx->answer_at_ms;
    if (ctx->call_state == CALL_ACTIVE && ctx->session_refresh_ms > 0 && ctx->session_refresh_ms < soonest) {
        soonest = ctx->session_refresh_ms;
    }
    if (ctx->dial.phase == DIAL_ANSWERED && ctx->dial.session_refresh_ms > 0 &&
        ctx->dial.session_refresh_ms < soonest) {
        soonest = ctx->dial.session_refresh_ms;
    }
    if (soonest <= now) return 0;
    uint64_t diff = soonest - now;
    return diff > 15000ULL ? 15000 : (int)diff;
}

static int ev_priority(sip_event_type_t e) {
    switch (e) {
    case SIP_EV_CALL_ENDED:        return 5;
    case SIP_EV_INCOMING_ANSWERED: return 4;
    case SIP_EV_INCOMING_RINGING:  return 3;
    case SIP_EV_ERROR:             return 2;
    case SIP_EV_REGISTERED:        return 1;
    default:                       return 0;
    }
}

sip_event_type_t sip_poll(sip_ctx_t *ctx) {
    uint64_t now = now_ms();

    if (!ctx->tls) {
        if (now - ctx->last_reconnect_ms >= 5000ULL) {
            ctx->last_reconnect_ms = now;
            sip_start(ctx);
        }
        return SIP_EV_NONE;
    }

    if (sip_register_reply_overdue(ctx->reg_awaiting, ctx->reg_sent_ms, now, ctx->call_state == CALL_IDLE)) {
        LOGW(LT_SIP, "SIP REGISTER got no reply in %llus; the registration may be stale, reconnecting",
             (unsigned long long)(SIP_REGISTER_REPLY_TIMEOUT_MS / 1000ULL));
        tls_close(ctx->tls);
        ctx->tls = NULL;
        ctx->registered = false;
        ctx->reg_awaiting = false;
        ctx->last_reconnect_ms = now;
        return SIP_EV_NONE;
    }

    if (now >= ctx->next_register_ms) {
        send_register(ctx, NULL);
    } else if (now >= ctx->next_keepalive_ms) {
        if (!sip_send_msg(ctx, "\r\n\r\n", 4)) {
            { static log_rl_t rl; LOG_RL(LOG_WARN, &rl, 60000, LT_SIP, "SIP keepalive write failed; reconnecting"); }
            tls_close(ctx->tls);
            ctx->tls = NULL;
            ctx->registered = false;
            ctx->last_reconnect_ms = now;
            if (ctx->call_state != CALL_IDLE) {
                close_call_media(ctx);
                return SIP_EV_CALL_ENDED;
            }
            return SIP_EV_NONE;
        }
        ctx->next_keepalive_ms = now + 15000ULL;
    }

    if (ctx->call_state == CALL_ACTIVE && ctx->session_refresh_ms > 0 && now >= ctx->session_refresh_ms) {
        send_session_refresh_update(ctx);
    }
    if (ctx->dial.phase == DIAL_ANSWERED && ctx->dial.session_refresh_ms > 0 && now >= ctx->dial.session_refresh_ms) {
        dial_refresh(ctx);
    }
    sip_dial_resend(ctx); /* we have a connection again */

    char tmp[1024];
    for (int iter = 0; iter < 16; iter++) {
        if (ctx->rx.len >= SIP_MAX_RX) break;
        bool eof = false;
        int n = tls_read(ctx->tls, tmp, sizeof(tmp), &eof);
        if (n > 0) {
            if (ctx->rx.len + (size_t)n > SIP_MAX_RX || !strbuf_append(&ctx->rx, tmp, (size_t)n)) {
                LOGW(LT_SIP, "SIP RX buffer exceeded 64 KB; resetting connection");
                tls_close(ctx->tls);
                ctx->tls = NULL;
                ctx->registered = false;
                ctx->rx.len = 0;
                ctx->last_reconnect_ms = now;
                if (ctx->call_state != CALL_IDLE) {
                    close_call_media(ctx);
                    return SIP_EV_CALL_ENDED;
                }
                return SIP_EV_NONE;
            }
            continue;
        }
        if (eof || n < 0) {
            { static log_rl_t rl; LOG_RL(LOG_WARN, &rl, 60000, LT_SIP, "SIP TLS connection closed; reconnecting"); }
            tls_close(ctx->tls);
            ctx->tls = NULL;
            ctx->registered = false;
            ctx->last_reconnect_ms = now;
            if (ctx->call_state != CALL_IDLE) {
                close_call_media(ctx);
                return SIP_EV_CALL_ENDED;
            }
            return SIP_EV_NONE;
        }
        break;
    }

    /* Parse all buffered SIP messages BEFORE checking answer_at_ms so CANCEL wins */
    sip_event_type_t best_ev = SIP_EV_NONE;
    while (ctx->rx.len > 0) {
        size_t skip = 0;
        while (skip < ctx->rx.len && (ctx->rx.data[skip] == '\r' || ctx->rx.data[skip] == '\n')) skip++;
        if (skip > 0) {
            memmove(ctx->rx.data, ctx->rx.data + skip, ctx->rx.len - skip);
            ctx->rx.len -= skip;
            ctx->rx.data[ctx->rx.len] = '\0';
        }
        if (ctx->rx.len == 0) break;

        char *hdr_end = strstr(ctx->rx.data, "\r\n\r\n");
        if (!hdr_end) break;

        size_t hdr_len = (size_t)(hdr_end - ctx->rx.data);
        char *hdrs = malloc(hdr_len + 1);
        if (!hdrs) break;
        memcpy(hdrs, ctx->rx.data, hdr_len);
        hdrs[hdr_len] = '\0';

        char cl_str[32] = {0};
        size_t body_len = 0;
        if (extract_header(hdrs, "Content-Length", cl_str, sizeof(cl_str)) ||
            extract_header(hdrs, "l", cl_str, sizeof(cl_str))) {
            unsigned long parsed_cl = strtoul(cl_str, NULL, 10);
            if (parsed_cl > SIP_MAX_RX) {
                free(hdrs);
                ctx->rx.len = 0;
                break;
            }
            body_len = (size_t)parsed_cl;
        }

        if (body_len > ctx->rx.len - hdr_len - 4) {
            free(hdrs);
            break;
        }
        size_t total_msg = hdr_len + 4 + body_len;

        char *body = NULL;
        if (body_len > 0) {
            body = malloc(body_len + 1);
            if (body) {
                memcpy(body, ctx->rx.data + hdr_len + 4, body_len);
                body[body_len] = '\0';
            }
        }

        sip_event_type_t ev = handle_sip_message(ctx, hdrs, body);
        if (ev_priority(ev) > ev_priority(best_ev)) best_ev = ev;
        free(hdrs);
        free(body);

        memmove(ctx->rx.data, ctx->rx.data + total_msg, ctx->rx.len - total_msg);
        ctx->rx.len -= total_msg;
        ctx->rx.data[ctx->rx.len] = '\0';
    }

    if (ctx->call_state == CALL_RINGING && now_ms() >= ctx->answer_at_ms) {
        send_200_invite(ctx);
        if (ev_priority(SIP_EV_INCOMING_ANSWERED) > ev_priority(best_ev)) {
            best_ev = SIP_EV_INCOMING_ANSWERED;
        }
    }

    return best_ev;
}

void sip_set_tx_hook(sip_ctx_t *ctx, sip_tx_hook_t hook, void *userdata) {
    ctx->tx_hook = hook;
    ctx->tx_hook_ud = userdata;
}

sip_event_type_t sip_feed(sip_ctx_t *ctx, const char *msg) {
    const char *end = strstr(msg, "\r\n\r\n");
    if (!end) return SIP_EV_NONE;
    size_t n = (size_t)(end - msg);
    char *hdrs = malloc(n + 1);
    if (!hdrs) return SIP_EV_NONE;
    memcpy(hdrs, msg, n);
    hdrs[n] = '\0';
    sip_event_type_t ev = handle_sip_message(ctx, hdrs, end + 4);
    free(hdrs);
    return ev;
}

void sip_rtp_note_seq(sip_rtp_stats_t *st, uint16_t seq) {
    st->rx++;
    if (!st->seen) {
        st->seen = true;
        st->last_seq = seq;
        return;
    }
    uint16_t delta = (uint16_t)(seq - st->last_seq);
    if (delta == 0) {            /* duplicate */
        st->rx--;
    } else if (delta < 0x8000) { /* forward: delta-1 packets skipped */
        st->lost += (uint32_t)(delta - 1);
        st->last_seq = seq;
    } else if (st->lost > 0) {   /* a late packet we had counted as lost */
        st->lost--;
    }
}

void sip_get_rtp_stats(const sip_ctx_t *ctx, sip_rtp_stats_t *out) {
    if (out) *out = ctx ? ctx->rtp_stats : (sip_rtp_stats_t){0};
}

int sip_recv_rtp_pcm(sip_ctx_t *ctx, int16_t *pcm_out, size_t max_samples) {
    if (!ctx || ctx->rtp_fd < 0 || ctx->call_state != CALL_ACTIVE || !pcm_out || max_samples < 160) {
        return 0;
    }
    uint8_t pkt[1500];
    struct sockaddr_in src = {0};
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(ctx->rtp_fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&src, &slen);
    size_t plen = 0;
    const uint8_t *payload = rtp_payload(pkt, n, ctx->call.rtp_pt, &plen);
    if (!payload) return 0;

    /* Validate source IP before symmetric RTP port update */
    if (!ctx->peer_rtp_valid || src.sin_addr.s_addr == ctx->peer_rtp.sin_addr.s_addr) {
        ctx->peer_rtp = src;
        ctx->peer_rtp_valid = true;
    } else {
        return 0;
    }
    sip_rtp_note_seq(&ctx->rtp_stats, (uint16_t)((pkt[2] << 8) | pkt[3]));

    if (ctx->call.codec == SIP_CODEC_PCMU) {
        size_t samples = plen > max_samples ? max_samples : plen;
        ulaw_to_pcm16_buf(payload, pcm_out, samples);
        return (int)samples;
    }
    if (ctx->call.codec == SIP_CODEC_PCMA) {
        size_t samples = plen > max_samples ? max_samples : plen;
        alaw_to_pcm16_buf(payload, pcm_out, samples);
        return (int)samples;
    }
    if (ctx->call.codec == SIP_CODEC_AMR) {
        int frames = amr_decode_rtp(ctx->amr, payload, plen, pcm_out, max_samples / 160);
        return frames > 0 ? frames * 160 : 0;
    }
    return 0;
}

bool sip_send_rtp_pcm(sip_ctx_t *ctx, const int16_t pcm160[160]) {
    if (!ctx || ctx->rtp_fd < 0 || !ctx->peer_rtp_valid || ctx->call_state != CALL_ACTIVE) return false;
    uint8_t pkt[256];
    rtp_header(pkt, ctx->call.rtp_pt, ctx->rtp_seq, ctx->rtp_ts, ctx->rtp_ssrc);

    size_t plen = 0;
    if (ctx->call.codec == SIP_CODEC_PCMU) {
        pcm16_to_ulaw_buf(pcm160, pkt + 12, 160);
        plen = 160;
    } else if (ctx->call.codec == SIP_CODEC_PCMA) {
        pcm16_to_alaw_buf(pcm160, pkt + 12, 160);
        plen = 160;
    } else if (ctx->call.codec == SIP_CODEC_AMR) {
        int n = amr_encode_rtp(ctx->amr, pcm160, pkt + 12, sizeof(pkt) - 12);
        if (n <= 0) return false;
        plen = (size_t)n;
    } else {
        return false;
    }

    ctx->rtp_seq++;
    ctx->rtp_ts += 160;
    ctx->rtp_stats.tx++;
    ssize_t sent = sendto(ctx->rtp_fd, pkt, 12 + plen, 0,
                          (struct sockaddr *)&ctx->peer_rtp, sizeof(ctx->peer_rtp));
    return sent == (ssize_t)(12 + plen);
}

void sip_hangup(sip_ctx_t *ctx) {
    if (!ctx || ctx->call_state == CALL_IDLE) return;
    if (ctx->call_state == CALL_RINGING) {
        send_simple_response(ctx, 486, "Busy Here", ctx->inv_via, ctx->inv_from,
                             ctx->inv_to_with_tag, ctx->call.sip_call_id, ctx->inv_cseq, NULL);
        close_call_media(ctx);
        return;
    }
    const char *target = ctx->inv_contact[0] ? ctx->inv_contact : ctx->cfg->sip_proxy;
    char branch[32]; rand_hex(branch, 10);
    ctx->local_cseq++;

    strbuf_t sb;
    strbuf_init(&sb, 1024);
    strbuf_appendf(&sb,
                   "BYE %s SIP/2.0\r\n"
                   "Via: SIP/2.0/TLS %s:%d;rport;branch=z9hG4bKPj%s;alias\r\n"
                   "Max-Forwards: 70\r\n"
                   "From: %s\r\n"
                   "To: %s\r\n"
                   "Call-ID: %s\r\n"
                   "CSeq: %d BYE\r\n"
                   "User-Agent: %s\r\n",
                   target, ctx->local_ip, ctx->local_port, branch,
                   ctx->inv_to_with_tag, ctx->inv_from,
                   ctx->call.sip_call_id, ctx->local_cseq,
                   ctx->cfg->sip_user_agent);
    if (ctx->inv_record_route[0]) {
        strbuf_appendf(&sb, "Route: %s\r\n", ctx->inv_record_route);
    }
    strbuf_append_lit(&sb, "Content-Length: 0\r\n\r\n");
    sip_send_msg(ctx, sb.data, sb.len);
    strbuf_free(&sb);
    close_call_media(ctx);
}

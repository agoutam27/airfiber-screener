/* The outbound leg to the owner's mobile. Included by sip.c, whose static helpers it uses. */

static dial_phase_t dial_done_phase(dial_phase_t phase, dial_phase_t otherwise) {
    return phase == DIAL_CANCELLING ? DIAL_IDLE : otherwise;
}

static void dial_close_media(dial_leg_t *d) {
    if (d->rtp_fd >= 0) { close(d->rtp_fd); d->rtp_fd = -1; }
    d->peer_rtp_valid = false;
    d->session_refresh_ms = 0;
}

/* One request on the second leg. `to` is whichever form of the To header this request needs. */
static bool dial_send(sip_ctx_t *ctx, const char *method, const char *uri, const char *branch,
                      const char *to, int cseq, const char *route, const char *extra, const char *body) {
    dial_leg_t *d = &ctx->dial;
    strbuf_t sb;
    strbuf_init(&sb, 1536);
    strbuf_appendf(&sb,
                   "%s %s SIP/2.0\r\n"
                   "Via: SIP/2.0/TLS %s:%d;rport;branch=%s;alias\r\n",
                   method, uri, ctx->local_ip, ctx->local_port, branch);
    if (route && *route) strbuf_appendf(&sb, "Route: %s\r\n", route);
    strbuf_appendf(&sb,
                   "Max-Forwards: 70\r\n"
                   "From: %s\r\n"
                   "To: %s\r\n"
                   "Call-ID: %s\r\n"
                   "CSeq: %d %s\r\n"
                   "User-Agent: %s\r\n",
                   d->from, to, d->call_id, cseq, method, ctx->cfg->sip_user_agent);
    if (d->auth[0] && (strcmp(method, "INVITE") == 0 || strcmp(method, "ACK") == 0))
        strbuf_appendf(&sb, "%s\r\n", d->auth);
    if (extra) strbuf_append(&sb, extra, strlen(extra));
    if (body && *body) {
        strbuf_appendf(&sb, "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n%s", strlen(body), body);
    } else {
        strbuf_append_lit(&sb, "Content-Length: 0\r\n\r\n");
    }
    bool sent = sip_send_msg(ctx, sb.data, sb.len);
    strbuf_free(&sb);
    return sent;
}

static void dial_new_branch(char *out, size_t cap) {
    char r[24];
    rand_hex(r, 10);
    snprintf(out, cap, "z9hG4bKPj%s", r);
}

/* The route used before the dialog has one of its own. */
static void dial_proxy_route(const sip_ctx_t *ctx, char *out, size_t cap) {
    out[0] = '\0';
    if (ctx->has_proxy) snprintf(out, cap, "<sip:%s:%d;transport=tls;lr>", ctx->proxy_host, ctx->proxy_port);
}

static void dial_contact_header(const sip_ctx_t *ctx, char *out, size_t cap) {
    if (ctx->cfg->sip_instance_id[0]) {
        snprintf(out, cap, "Contact: <sip:%s@%s:%d;transport=TLS;ob>;+sip.instance=\"%s\"\r\n",
                 ctx->user_part, ctx->local_ip, ctx->local_port, ctx->cfg->sip_instance_id);
    } else {
        snprintf(out, cap, "Contact: <sip:%s@%s:%d;transport=TLS;ob>\r\n",
                 ctx->user_part, ctx->local_ip, ctx->local_port);
    }
}

static bool dial_send_invite(sip_ctx_t *ctx) {
    dial_leg_t *d = &ctx->dial;
    char route[192], contact[384], extra[640];
    dial_proxy_route(ctx, route, sizeof(route));
    dial_contact_header(ctx, contact, sizeof(contact));
    snprintf(extra, sizeof(extra),
             "%sAllow: INVITE, ACK, BYE, CANCEL, UPDATE, OPTIONS, PRACK\r\n"
             "Supported: 100rel, timer\r\n"
             "Session-Expires: 1800\r\n",
             contact);
    dial_new_branch(d->branch, sizeof(d->branch));
    d->invite_cseq = ++d->cseq;
    d->provisional = false;
    return dial_send(ctx, "INVITE", d->uri, d->branch, d->to, d->invite_cseq, route, extra, d->local_sdp);
}

/* CANCEL and BYE must reach the box or the owner's phone keeps ringing (or stays on a dead
 * line), so one that cannot be sent is remembered until the connection is back. */
static void dial_send_cancel(sip_ctx_t *ctx) {
    dial_leg_t *d = &ctx->dial;
    char route[192];
    dial_proxy_route(ctx, route, sizeof(route));
    if (!dial_send(ctx, "CANCEL", d->uri, d->branch, d->to, d->invite_cseq, route, NULL, NULL)) {
        d->unsent = DIAL_UNSENT_CANCEL;
    }
}

/* ACK for a 2xx is a request of its own inside the dialog. */
static void dial_send_ack(sip_ctx_t *ctx) {
    dial_leg_t *d = &ctx->dial;
    char branch[32];
    dial_new_branch(branch, sizeof(branch));
    dial_send(ctx, "ACK", d->target[0] ? d->target : d->uri, branch, d->peer_to, d->invite_cseq, d->route, NULL, NULL);
}

static bool dial_send_in_dialog(sip_ctx_t *ctx, const char *method, const char *extra) {
    dial_leg_t *d = &ctx->dial;
    char branch[32];
    dial_new_branch(branch, sizeof(branch));
    return dial_send(ctx, method, d->target[0] ? d->target : d->uri, branch, d->peer_to, ++d->cseq, d->route,
                     extra, NULL);
}

static void dial_send_bye(sip_ctx_t *ctx) {
    if (!dial_send_in_dialog(ctx, "BYE", NULL)) ctx->dial.unsent = DIAL_UNSENT_BYE;
}

static void dial_refresh(sip_ctx_t *ctx) {
    dial_leg_t *d = &ctx->dial;
    char extra[96];
    snprintf(extra, sizeof(extra), "Supported: timer\r\nSession-Expires: %d;refresher=uac\r\n", d->session_expires_sec);
    dial_send_in_dialog(ctx, "UPDATE", extra);
    d->session_refresh_ms = now_ms() + (uint64_t)(d->session_expires_sec / 2) * 1000ULL;
}

/* Take the first G.711 codec and the media address from the answer. */
static bool dial_parse_answer(dial_leg_t *d, const char *sdp) {
    char ip[64] = {0};
    int port = 0, pt = -1;
    bool in_audio = false, seen_media = false;
    for (const char *p = sdp; *p; ) {
        size_t len = strcspn(p, "\r\n");
        char line[256];
        size_t n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        if (strncmp(line, "m=", 2) == 0) {
            seen_media = true;
            in_audio = strncmp(line, "m=audio ", 8) == 0 && port == 0;
            if (in_audio) {
                char *tok = line + 8;
                port = (int)strtol(tok, &tok, 10);
                while (*tok == ' ') tok++;
                tok += strcspn(tok, " "); /* skip RTP/AVP */
                while (pt < 0) {
                    while (*tok == ' ') tok++;
                    if (!isdigit((unsigned char)*tok)) break;
                    int v = (int)strtol(tok, &tok, 10);
                    if (v == 0 || v == 8) pt = v;
                }
            }
        } else if (strncmp(line, "c=IN IP4 ", 9) == 0 && (in_audio || !seen_media)) {
            str_lcpy(ip, line + 9, sizeof(ip));
            str_trim(ip);
        }
        p += len;
        p += strspn(p, "\r\n");
    }
    if (!ip[0] || port <= 0 || pt < 0) return false;
    struct sockaddr_in peer = {0};
    peer.sin_family = AF_INET;
    peer.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &peer.sin_addr) != 1) return false;
    d->peer_rtp = peer;
    d->peer_rtp_valid = true;
    d->pt = pt;
    return true;
}

/* Remember where later requests go: the peer's Contact and the reversed Record-Route set. */
static void dial_learn_dialog(sip_ctx_t *ctx, const char *hdrs) {
    dial_leg_t *d = &ctx->dial;
    extract_header(hdrs, "To", d->peer_to, sizeof(d->peer_to));
    char contact[256] = {0};
    if (extract_header(hdrs, "Contact", contact, sizeof(contact))) {
        extract_angle_uri(contact, d->target, sizeof(d->target));
    }
    char rr[768] = {0};
    extract_all_lines_named(hdrs, "Record-Route", false, rr, sizeof(rr));
    if (!rr[0]) return;
    char *entries[12];
    int count = 0;
    for (char *p = rr; *p && count < 12; ) {
        while (*p == ' ') p++;
        entries[count++] = p;
        char *end = (char *)contact_entry_end(p);
        if (!*end) break;
        *end = '\0';
        p = end + 1;
    }
    size_t pos = 0;
    d->route[0] = '\0';
    for (int i = count - 1; i >= 0; i--) {
        int n = snprintf(d->route + pos, sizeof(d->route) - pos, "%s%s", pos ? ", " : "", entries[i]);
        if (n > 0 && pos + (size_t)n < sizeof(d->route)) pos += (size_t)n;
        else { d->route[pos] = '\0'; break; } /* cut off at the end, never a hole or half an entry */
    }
}

static bool dial_answer_challenge(sip_ctx_t *ctx, int code, const char *hdrs) {
    dial_leg_t *d = &ctx->dial;
    char chal[512] = {0};
    if (!extract_header(hdrs, code == 401 ? "WWW-Authenticate" : "Proxy-Authenticate", chal, sizeof(chal))) {
        return false;
    }
    char realm[128], nonce[128], qop[64], opaque[128];
    parse_auth_param(chal, "realm", realm, sizeof(realm));
    parse_auth_param(chal, "nonce", nonce, sizeof(nonce));
    parse_auth_param(chal, "qop", qop, sizeof(qop));
    parse_auth_param(chal, "opaque", opaque, sizeof(opaque));
    if (!realm[0]) str_lcpy(realm, ctx->cfg->sip_realm, sizeof(realm));

    char cnonce[17], resp[33];
    rand_hex(cnonce, 8);
    bool use_qop = str_casestr(qop, "auth") != NULL;
    sip_compute_digest(ctx->cfg->sip_username, realm, ctx->cfg->sip_password, "INVITE", d->uri, nonce,
                       use_qop ? "auth" : "", "00000001", cnonce, resp);
    int n = snprintf(d->auth, sizeof(d->auth),
                     "%s: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\", algorithm=MD5",
                     code == 401 ? "Authorization" : "Proxy-Authorization",
                     ctx->cfg->sip_username, realm, nonce, d->uri, resp);
    if (n < 0 || (size_t)n >= sizeof(d->auth)) return false;
    if (use_qop) {
        size_t cur = strlen(d->auth);
        snprintf(d->auth + cur, sizeof(d->auth) - cur, ", qop=auth, nc=00000001, cnonce=\"%s\"", cnonce);
    }
    if (opaque[0]) {
        size_t cur = strlen(d->auth);
        snprintf(d->auth + cur, sizeof(d->auth) - cur, ", opaque=\"%s\"", opaque);
    }
    return true;
}

static void dial_on_response(sip_ctx_t *ctx, int code, const char *hdrs, const char *body) {
    dial_leg_t *d = &ctx->dial;
    char cseq[64] = {0};
    extract_header(hdrs, "CSeq", cseq, sizeof(cseq));
    if (atoi(cseq) != d->invite_cseq) return; /* a late answer to an INVITE we already replaced */

    if (code < 200) {
        d->provisional = true;
        if (d->phase == DIAL_CANCELLING && d->cancel_wanted) {
            d->cancel_wanted = false;
            dial_send_cancel(ctx);
            return;
        }
        if (d->phase != DIAL_CALLING) return;
        if (body && *body) dial_parse_answer(d, body);
        char rseq[32] = {0}, require[128] = {0};
        extract_header(hdrs, "Require", require, sizeof(require));
        if (extract_header(hdrs, "RSeq", rseq, sizeof(rseq)) && str_casestr(require, "100rel")) {
            long r = strtol(rseq, NULL, 10);
            if (r != d->rseq) {
                d->rseq = r;
                dial_learn_dialog(ctx, hdrs);
                char extra[64];
                snprintf(extra, sizeof(extra), "RAck: %ld %d INVITE\r\n", r, d->invite_cseq);
                dial_send_in_dialog(ctx, "PRACK", extra);
            }
        }
        return;
    }

    if (code < 300) {
        if (d->phase == DIAL_ANSWERED) { dial_send_ack(ctx); return; } /* retransmitted 200 */
        if (d->phase != DIAL_CALLING && d->phase != DIAL_CANCELLING) return;
        dial_learn_dialog(ctx, hdrs);
        if (body && *body) dial_parse_answer(d, body);
        dial_send_ack(ctx);
        if (d->phase == DIAL_CANCELLING || !d->peer_rtp_valid) {
            /* answered after we gave up, or with nothing we can play: hang straight up */
            dial_send_bye(ctx);
            d->phase = dial_done_phase(d->phase, DIAL_FAILED);
            dial_close_media(d);
            return;
        }
        d->phase = DIAL_ANSWERED;
        char se[64] = {0};
        d->session_expires_sec = 0;
        if (extract_header(hdrs, "Session-Expires", se, sizeof(se)) && str_casestr(se, "refresher=uac")) {
            d->session_expires_sec = atoi(se);
        }
        d->session_refresh_ms = d->session_expires_sec >= 30
                                    ? now_ms() + (uint64_t)(d->session_expires_sec / 2) * 1000ULL : 0;
        LOGI(LT_SIP, "The owner answered (codec=%s)", d->pt == 8 ? "PCMA" : "PCMU");
        return;
    }

    /* A final refusal is acknowledged on the INVITE's own transaction. */
    if (d->phase != DIAL_CALLING && d->phase != DIAL_CANCELLING) return;
    char to[320] = {0}, route[192];
    extract_header(hdrs, "To", to, sizeof(to));
    dial_proxy_route(ctx, route, sizeof(route));
    dial_send(ctx, "ACK", d->uri, d->branch, to[0] ? to : d->to, d->invite_cseq, route, NULL, NULL);
    if ((code == 401 || code == 407) && d->phase == DIAL_CALLING && !d->auth_tried) {
        d->auth_tried = true;
        if (dial_answer_challenge(ctx, code, hdrs)) {
            dial_send_invite(ctx);
            return;
        }
    }
    if (d->phase == DIAL_CALLING) LOGW(LT_SIP, "Ringing the owner failed (SIP %d)", code);
    d->phase = dial_done_phase(d->phase, DIAL_FAILED);
    dial_close_media(d);
}

/* A 2xx for an INVITE we no longer track: an earlier, cancelled ring was answered after all.
 * The response carries everything needed to acknowledge it and hang up. */
static void dial_hangup_stray(sip_ctx_t *ctx, const char *hdrs) {
    dial_leg_t current = ctx->dial;
    dial_leg_t *d = &ctx->dial;
    memset(d, 0, sizeof(*d));
    d->rtp_fd = -1;
    char cseq[64] = {0};
    extract_header(hdrs, "CSeq", cseq, sizeof(cseq));
    d->invite_cseq = d->cseq = atoi(cseq);
    extract_header(hdrs, "From", d->from, sizeof(d->from));
    extract_header(hdrs, "Call-ID", d->call_id, sizeof(d->call_id));
    extract_header(hdrs, "To", d->to, sizeof(d->to));
    extract_angle_uri(d->to, d->uri, sizeof(d->uri));
    dial_learn_dialog(ctx, hdrs);
    LOGI(LT_SIP, "A cancelled call to the owner was answered late; hanging it up");
    dial_send_ack(ctx);
    dial_send_in_dialog(ctx, "BYE", NULL);
    *d = current;
}

/* Requests the other side sends inside the second leg's dialog. */
static void dial_on_request(sip_ctx_t *ctx, const char *first, const char *body, const char *vias,
                            const char *from, const char *to, const char *call_id, const char *cseq) {
    dial_leg_t *d = &ctx->dial;
    if (strncmp(first, "ACK ", 4) == 0) return;
    const char *sdp = NULL;
    char contact[384] = {0};
    if (strncmp(first, "INVITE ", 7) == 0) { /* the other side renegotiates */
        if (body && *body) dial_parse_answer(d, body);
        dial_contact_header(ctx, contact, sizeof(contact));
        sdp = d->local_sdp;
    }
    strbuf_t sb;
    strbuf_init(&sb, 1024);
    strbuf_appendf(&sb, "SIP/2.0 200 OK\r\n%sFrom: %s\r\nTo: %s\r\nCall-ID: %s\r\nCSeq: %s\r\nUser-Agent: %s\r\n%s",
                   vias, from, to, call_id, cseq, ctx->cfg->sip_user_agent, contact);
    if (sdp) {
        strbuf_appendf(&sb, "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n%s", strlen(sdp), sdp);
    } else {
        strbuf_append_lit(&sb, "Content-Length: 0\r\n\r\n");
    }
    sip_send_msg(ctx, sb.data, sb.len);
    strbuf_free(&sb);
    if (strncmp(first, "BYE ", 4) == 0) {
        if (d->phase == DIAL_ANSWERED) d->phase = DIAL_ENDED;
        dial_close_media(d);
    }
}

bool sip_dial(sip_ctx_t *ctx, const char *number) {
    if (!ctx || !number || !*number || ctx->call_state != CALL_ACTIVE) return false;
    dial_leg_t *d = &ctx->dial;
    if (d->phase == DIAL_CALLING || d->phase == DIAL_ANSWERED) return false;
    if (d->phase == DIAL_CANCELLING && now_ms() - d->cancelled_ms < DIAL_CANCEL_WAIT_MS) return false;

    char domain[128] = {0};
    if (!sip_parse_uri_hostport(ctx->cfg->sip_identity, domain, sizeof(domain), NULL, 0)) return false;

    memset(d, 0, sizeof(*d));
    d->rtp_fd = bind_udp(&d->rtp_port);
    if (d->rtp_fd < 0) return false;
    d->rtp_seq = 1;
    d->rtp_ts = 160;
    uint32_t ssrc = fast_rand32();
    d->rtp_ssrc = ssrc ? ssrc : 0x87654321U;

    char tag[17], cid[33];
    rand_hex(tag, 8);
    rand_hex(cid, 16);
    str_lcpy(d->call_id, cid, sizeof(d->call_id));
    snprintf(d->uri, sizeof(d->uri), "sip:%s@%s", number, domain);
    snprintf(d->from, sizeof(d->from), "%s;tag=%s", ctx->id_uri_bracketed, tag);
    snprintf(d->to, sizeof(d->to), "<%s>", d->uri);
    str_lcpy(d->peer_to, d->to, sizeof(d->peer_to));
    d->cseq = 100;
    snprintf(d->local_sdp, sizeof(d->local_sdp),
             "v=0\r\no=- %u 1 IN IP4 %s\r\ns=airfiber-c\r\nc=IN IP4 %s\r\nt=0 0\r\n"
             "m=audio %d RTP/AVP 8 0 101\r\na=rtpmap:8 PCMA/8000\r\na=rtpmap:0 PCMU/8000\r\n"
             "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\n"
             "a=ptime:20\r\na=sendrecv\r\n",
             (unsigned)(now_ms() / 1000), ctx->local_ip, ctx->local_ip, d->rtp_port);
    d->phase = DIAL_CALLING;
    if (!dial_send_invite(ctx)) {
        d->phase = DIAL_IDLE;
        dial_close_media(d);
        return false;
    }
    return true;
}

void sip_dial_hangup(sip_ctx_t *ctx) {
    if (!ctx) return;
    dial_leg_t *d = &ctx->dial;
    switch (d->phase) {
    case DIAL_CALLING:
        d->phase = DIAL_CANCELLING;
        d->cancelled_ms = now_ms();
        if (d->provisional) {
            dial_send_cancel(ctx);
        } else {
            d->cancel_wanted = true;
            /* with no connection, no 1xx will come to trigger it: send on reconnect instead */
            if (!ctx->tls && !ctx->tx_hook) d->unsent = DIAL_UNSENT_CANCEL;
        }
        break;
    case DIAL_ANSWERED:
        dial_send_bye(ctx);
        d->phase = DIAL_IDLE;
        break;
    case DIAL_CANCELLING:
        return;
    default:
        d->phase = DIAL_IDLE;
        break;
    }
    dial_close_media(d);
}

void sip_dial_resend(sip_ctx_t *ctx) {
    if (!ctx) return;
    dial_leg_t *d = &ctx->dial;
    dial_unsent_t what = d->unsent;
    if (what == DIAL_UNSENT_NONE) return;
    d->unsent = DIAL_UNSENT_NONE; /* set again if this attempt fails too */
    if (what == DIAL_UNSENT_CANCEL) {
        d->cancel_wanted = false;
        dial_send_cancel(ctx);
    } else {
        dial_send_bye(ctx);
    }
}

sip_dial_state_t sip_dial_state(const sip_ctx_t *ctx) {
    if (!ctx) return SIP_DIAL_IDLE;
    switch (ctx->dial.phase) {
    case DIAL_CALLING:  return SIP_DIAL_CALLING;
    case DIAL_ANSWERED: return SIP_DIAL_ANSWERED;
    case DIAL_FAILED:   return SIP_DIAL_FAILED;
    case DIAL_ENDED:    return SIP_DIAL_ENDED;
    default:            return SIP_DIAL_IDLE;
    }
}

int sip_dial_rtp_fd(const sip_ctx_t *ctx) { return ctx ? ctx->dial.rtp_fd : -1; }

int sip_dial_recv_pcm(sip_ctx_t *ctx, int16_t *pcm_out, size_t max_samples) {
    if (!ctx || ctx->dial.rtp_fd < 0 || !pcm_out || max_samples < 160) return 0;
    dial_leg_t *d = &ctx->dial;
    uint8_t pkt[1500];
    struct sockaddr_in src = {0};
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(d->rtp_fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&src, &slen);
    /* Decode by what arrived: after a re-INVITE the other side may use either G.711 flavour. */
    int pt = n >= 12 ? pkt[1] & 0x7F : -1;
    if (pt != 0 && pt != 8) return 0;
    size_t plen = 0;
    const uint8_t *payload = rtp_payload(pkt, n, pt, &plen);
    if (!payload) return 0;
    if (d->peer_rtp_valid && src.sin_addr.s_addr != d->peer_rtp.sin_addr.s_addr) return 0;
    d->peer_rtp = src;
    d->peer_rtp_valid = true;
    size_t samples = plen > max_samples ? max_samples : plen;
    if (pt == 8) alaw_to_pcm16_buf(payload, pcm_out, samples);
    else ulaw_to_pcm16_buf(payload, pcm_out, samples);
    return (int)samples;
}

bool sip_dial_send_pcm(sip_ctx_t *ctx, const int16_t pcm160[160]) {
    if (!ctx || ctx->dial.rtp_fd < 0 || !ctx->dial.peer_rtp_valid || ctx->dial.phase != DIAL_ANSWERED) return false;
    dial_leg_t *d = &ctx->dial;
    uint8_t pkt[12 + 160];
    rtp_header(pkt, d->pt, d->rtp_seq, d->rtp_ts, d->rtp_ssrc);
    if (d->pt == 8) pcm16_to_alaw_buf(pcm160, pkt + 12, 160);
    else pcm16_to_ulaw_buf(pcm160, pkt + 12, 160);
    d->rtp_seq++;
    d->rtp_ts += 160;
    return sendto(d->rtp_fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&d->peer_rtp, sizeof(d->peer_rtp)) ==
           (ssize_t)sizeof(pkt);
}

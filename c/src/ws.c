#include "ws.h"
#include "http.h"
#include "tls.h"
#include "util.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WS_MAX_MSG (512 * 1024)
#define WS_INIT_RX (16 * 1024)

struct ws_conn {
    tls_conn_t *tls;
    uint8_t *rx;
    size_t rx_head;
    size_t rx_len;
    size_t rx_cap;
    strbuf_t frag;
    uint8_t frag_opcode;
    bool in_frag;
    bool closed;
    bool peer_closed; /* the server sent a CLOSE frame (as opposed to the link just dropping) */
    int close_code;   /* from that CLOSE frame, 0 if it carried none */
    char close_reason[96];
};

bool ws_compute_accept(const char *client_key_b64, char *out_b64, size_t out_cap) {
    static const char magic[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    if (!client_key_b64 || !out_b64 || out_cap < 32) return false;
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%s%s", client_key_b64, magic);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    uint8_t sha[20];
    sha1_digest(buf, (size_t)n, sha);
    return base64_encode(sha, sizeof(sha), out_b64, out_cap) > 0;
}

size_t ws_build_frame(uint8_t opcode, bool masked, const uint8_t mask[4],
                      const uint8_t *payload, size_t len, uint8_t *out, size_t out_cap) {
    size_t hdr = 2;
    if (len >= 126 && len <= 65535) hdr += 2;
    else if (len > 65535) hdr += 8;
    if (masked) hdr += 4;
    if (hdr + len > out_cap) return 0;

    out[0] = (uint8_t)(0x80 | (opcode & 0x0F));
    uint8_t mbit = masked ? 0x80 : 0x00;
    if (len < 126) {
        out[1] = (uint8_t)(mbit | len);
    } else if (len <= 65535) {
        out[1] = (uint8_t)(mbit | 126);
        out[2] = (uint8_t)((len >> 8) & 0xFF);
        out[3] = (uint8_t)(len & 0xFF);
    } else {
        out[1] = (uint8_t)(mbit | 127);
        for (int i = 0; i < 8; i++) {
            out[2 + i] = (uint8_t)(((uint64_t)len >> ((7 - i) * 8)) & 0xFF);
        }
    }
    size_t pos = hdr - (masked ? 4 : 0);
    if (masked) {
        memcpy(out + pos, mask, 4);
        pos += 4;
        for (size_t i = 0; i < len; i++) {
            out[pos + i] = payload[i] ^ mask[i & 3];
        }
    } else if (len > 0) {
        memcpy(out + pos, payload, len);
    }
    return hdr + len;
}

static bool ws_send_frame_timeout(ws_conn_t *ws, uint8_t opcode, const uint8_t *data, size_t len, int timeout_ms) {
    if (!ws || !ws->tls || ws->closed) return false;
    uint32_t r = fast_rand32();
    uint8_t mask[4] = {
        (uint8_t)(r & 0xFF), (uint8_t)((r >> 8) & 0xFF),
        (uint8_t)((r >> 16) & 0xFF), (uint8_t)((r >> 24) & 0xFF)
    };
    uint8_t stack_frame[1536];
    if (len + 16 <= sizeof(stack_frame)) {
        size_t flen = ws_build_frame(opcode, true, mask, data, len, stack_frame, sizeof(stack_frame));
        return flen > 0 && tls_write_all(ws->tls, stack_frame, flen, timeout_ms);
    }
    uint8_t *frame = malloc(len + 16);
    if (!frame) return false;
    size_t flen = ws_build_frame(opcode, true, mask, data, len, frame, len + 16);
    bool ok = flen > 0 && tls_write_all(ws->tls, frame, flen, timeout_ms);
    free(frame);
    return ok;
}

static bool verify_ws_handshake(const char *hdrs, const char *client_key_b64) {
    if (strncmp(hdrs, "HTTP/1.1 101 ", 13) != 0 && strncmp(hdrs, "HTTP/1.0 101 ", 13) != 0) {
        return false;
    }
    char expected[64];
    if (!ws_compute_accept(client_key_b64, expected, sizeof(expected))) return false;

    const char *p = hdrs;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > 21 && str_ncasecmp(p, "Sec-WebSocket-Accept:", 21) == 0) {
            const char *v = p + 21;
            while (v < p + llen && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)((p + llen) - v);
            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            return vlen == strlen(expected) && memcmp(v, expected, vlen) == 0;
        }
        if (!eol) break;
        p = eol + 2;
    }
    return false;
}

bool ws_peer_closed(const ws_conn_t *ws) {
    return ws && ws->peer_closed;
}

int ws_close_info(const ws_conn_t *ws, const char **reason) {
    if (reason) *reason = ws ? ws->close_reason : "";
    return ws ? ws->close_code : 0;
}

/* "HTTP/1.1 429 Too Many Requests" -> 429, or 0 if it does not look like a status line. */
static int parse_http_status(const char *hdr) {
    if (strncmp(hdr, "HTTP/", 5) != 0) return 0;
    const char *sp = strchr(hdr, ' ');
    if (!sp) return 0;
    int code = atoi(sp + 1);
    return code >= 100 && code <= 599 ? code : 0;
}

ws_conn_t *ws_connect(const char *wss_url, const char *extra_headers, int timeout_ms) {
    return ws_connect_status(wss_url, extra_headers, timeout_ms, NULL);
}

ws_conn_t *ws_connect_status(const char *wss_url, const char *extra_headers, int timeout_ms, int *http_status) {
    if (http_status) *http_status = 0;
    https_url_t u;
    if (!parse_https_url(wss_url, &u)) return NULL;

    /* One clock for the whole upgrade: connect, send and read the reply share timeout_ms. */
    uint64_t overall = now_ms() + (uint64_t)timeout_ms;
    tls_conn_t *tls = tls_connect(u.host, u.port, true, timeout_ms, -1);
    if (!tls) return NULL;

    uint8_t key_raw[16];
    if (!rand_bytes(key_raw, sizeof(key_raw))) {
        LOGE(LT_NET, "Failed to generate WebSocket key entropy");
        tls_close(tls);
        return NULL;
    }
    char key_b64[32];
    base64_encode(key_raw, sizeof(key_raw), key_b64, sizeof(key_b64));

    char host_hdr[300];
    if (u.port != 443) snprintf(host_hdr, sizeof(host_hdr), "%s:%d", u.host, u.port);
    else str_lcpy(host_hdr, u.host, sizeof(host_hdr));

    strbuf_t req;
    strbuf_init(&req, 512);
    strbuf_appendf(&req,
                   "GET %s HTTP/1.1\r\n"
                   "Host: %s\r\n"
                   "Upgrade: websocket\r\n"
                   "Connection: Upgrade\r\n"
                   "Sec-WebSocket-Key: %s\r\n"
                   "Sec-WebSocket-Version: 13\r\n",
                   u.path, host_hdr, key_b64);
    if (extra_headers && *extra_headers) strbuf_append(&req, extra_headers, strlen(extra_headers));
    strbuf_append_lit(&req, "\r\n");

    int left = (int)(overall > now_ms() ? overall - now_ms() : 0);
    bool sent = left > 0 && tls_write_all(tls, req.data, req.len, left);
    strbuf_free(&req);
    if (!sent) { tls_close(tls); return NULL; }

    uint8_t buf[4096];
    size_t got = 0;
    uint64_t deadline = overall;
    char *hdr_end = NULL;
    while (got < sizeof(buf) - 1) {
        bool eof = false;
        int n = tls_read(tls, buf + got, sizeof(buf) - 1 - got, &eof);
        if (n > 0) {
            got += (size_t)n;
            buf[got] = '\0';
            hdr_end = strstr((char *)buf, "\r\n\r\n");
            if (hdr_end) break;
            continue;
        }
        if (eof || n < 0) { tls_close(tls); return NULL; }
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0 || tls_wait_read(tls, rem, -1) <= 0) { tls_close(tls); return NULL; }
    }
    if (!hdr_end) { tls_close(tls); return NULL; }
    *hdr_end = '\0';
    int status = parse_http_status((const char *)buf);
    if (http_status) *http_status = status;
    if (!verify_ws_handshake((char *)buf, key_b64)) {
        LOGE(LT_NET, "WebSocket handshake with %s failed (http=%d)", u.host, status);
        tls_close(tls);
        return NULL;
    }

    ws_conn_t *ws = calloc(1, sizeof(ws_conn_t));
    if (!ws) { tls_close(tls); return NULL; }
    ws->tls = tls;
    ws->rx_cap = WS_INIT_RX;
    ws->rx = malloc(ws->rx_cap);
    if (!ws->rx) { tls_close(tls); free(ws); return NULL; }
    strbuf_init(&ws->frag, 2048);

    size_t leftover = got - (size_t)((uint8_t *)hdr_end + 4 - buf);
    if (leftover > 0) {
        if (leftover > ws->rx_cap) {
            uint8_t *nb = realloc(ws->rx, leftover);
            if (!nb) { tls_close(tls); strbuf_free(&ws->frag); free(ws->rx); free(ws); return NULL; }
            ws->rx = nb;
            ws->rx_cap = leftover;
        }
        memcpy(ws->rx, hdr_end + 4, leftover);
        ws->rx_len = leftover;
    }
    return ws;
}

int ws_fd(const ws_conn_t *ws) {
    return ws ? tls_fd(ws->tls) : -1;
}

bool ws_has_pending(const ws_conn_t *ws) {
    if (!ws || ws->closed) return false;
    return ws->rx_len > ws->rx_head || tls_pending(ws->tls) > 0;
}

bool ws_send_text(ws_conn_t *ws, const char *text, size_t len) {
    return ws_send_frame_timeout(ws, WS_OP_TEXT, (const uint8_t *)text, len, 5000);
}

bool ws_send_binary(ws_conn_t *ws, const uint8_t *data, size_t len) {
    return ws_send_frame_timeout(ws, WS_OP_BINARY, data, len, 5000);
}

static void compact_rx(ws_conn_t *ws) {
    if (ws->rx_head == 0) return;
    size_t rem = ws->rx_len - ws->rx_head;
    if (rem > 0) memmove(ws->rx, ws->rx + ws->rx_head, rem);
    ws->rx_head = 0;
    ws->rx_len = rem;
}

static bool ensure_rx_space(ws_conn_t *ws, size_t extra) {
    if (ws->rx_cap - ws->rx_len >= extra) return true;
    compact_rx(ws);
    if (ws->rx_cap - ws->rx_len >= extra) return true;
    size_t ncap = ws->rx_cap;
    while (ncap - ws->rx_len < extra) {
        if (ncap >= WS_MAX_MSG + 16384) return false;
        ncap *= 2;
    }
    uint8_t *nb = realloc(ws->rx, ncap);
    if (!nb) return false;
    ws->rx = nb;
    ws->rx_cap = ncap;
    return true;
}

int ws_poll_recv(ws_conn_t *ws, uint8_t *opcode_out, char **out_msg, size_t *out_len) {
    if (!ws || ws->closed) return -1;
    *out_msg = NULL;
    *out_len = 0;

    /* Release a burst-grown buffer once drained. Safe here: no frame
     * pointers into ws->rx exist between calls. */
    if (ws->rx_head == ws->rx_len && ws->rx_cap > WS_INIT_RX * 4) {
        uint8_t *shrunk = realloc(ws->rx, WS_INIT_RX);
        if (shrunk) { ws->rx = shrunk; ws->rx_cap = WS_INIT_RX; }
        ws->rx_head = ws->rx_len = 0;
    }

    /* Drain available TLS data without blocking */
    for (int iter = 0; iter < 16; iter++) {
        if (!ensure_rx_space(ws, 8192)) return -1;
        bool eof = false;
        int n = tls_read(ws->tls, ws->rx + ws->rx_len, ws->rx_cap - ws->rx_len, &eof);
        if (n > 0) {
            ws->rx_len += (size_t)n;
            if (tls_pending(ws->tls) == 0 && ws->rx_len - ws->rx_head >= 65536) break;
            continue;
        }
        if (eof || n < 0) { ws->closed = true; break; }
        break;
    }

    while (ws->rx_len - ws->rx_head >= 2) {
        const uint8_t *p = ws->rx + ws->rx_head;
        size_t avail = ws->rx_len - ws->rx_head;
        bool fin = (p[0] & 0x80) != 0;
        uint8_t op = p[0] & 0x0F;
        bool masked = (p[1] & 0x80) != 0;
        uint64_t plen = p[1] & 0x7F;
        size_t pos = 2;
        if (plen == 126) {
            if (avail < 4) break;
            plen = ((uint64_t)p[2] << 8) | p[3];
            pos = 4;
        } else if (plen == 127) {
            if (avail < 10) break;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | p[2 + i];
            pos = 10;
        }
        if (masked) pos += 4;
        if (plen > WS_MAX_MSG) return -1;
        if (avail < pos + plen) break;

        const uint8_t *payload = p + pos;
        uint8_t *unmasked = NULL;
        if (masked && plen > 0) {
            const uint8_t *m = p + pos - 4;
            unmasked = malloc((size_t)plen);
            if (!unmasked) return -1;
            for (size_t i = 0; i < plen; i++) unmasked[i] = payload[i] ^ m[i & 3];
            payload = unmasked;
        }

        size_t frame_total = pos + (size_t)plen;
        /* payload/p point into ws->rx: never realloc it while they are live.
         * Oversized-buffer shrinking happens at the top of the next call. */
        ws->rx_head += frame_total;
        if (ws->rx_head == ws->rx_len) ws->rx_head = ws->rx_len = 0;

        if (op == WS_OP_PING) {
            ws_send_frame_timeout(ws, WS_OP_PONG, payload, (size_t)plen, 1000);
        } else if (op == WS_OP_CLOSE) {
            if (plen >= 2) {
                ws->close_code = (payload[0] << 8) | payload[1];
                size_t rl = (size_t)plen - 2 < sizeof(ws->close_reason) - 1 ? (size_t)plen - 2 : sizeof(ws->close_reason) - 1;
                for (size_t i = 0; i < rl; i++) {
                    unsigned char c = payload[2 + i];
                    ws->close_reason[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
                }
                ws->close_reason[rl] = '\0';
            }
            free(unmasked);
            ws->closed = true;
            ws->peer_closed = true;
            return -1;
        } else if (op == WS_OP_PONG) {
            /* ignore */
        } else if (op == WS_OP_TEXT || op == WS_OP_BINARY || op == WS_OP_CONT) {
            if (op == WS_OP_CONT && !ws->in_frag) {
                free(unmasked);
                return -1;
            }
            if (op != WS_OP_CONT && ws->in_frag) {
                free(unmasked);
                return -1;
            }
            if (!ws->in_frag && fin) {
                /* Unfragmented fast path: allocate exact message once, skip ws->frag */
                char *msg = malloc((size_t)plen + 1);
                if (!msg) { free(unmasked); return -1; }
                if (plen > 0) memcpy(msg, payload, (size_t)plen);
                msg[plen] = '\0';
                *out_msg = msg;
                *out_len = (size_t)plen;
                if (opcode_out) *opcode_out = op;
                free(unmasked);
                return 1;
            }
            if (op != WS_OP_CONT) {
                ws->frag.len = 0;
                ws->frag_opcode = op;
                ws->in_frag = true;
            }
            if (ws->frag.len + (size_t)plen > WS_MAX_MSG ||
                (plen > 0 && !strbuf_append(&ws->frag, (const char *)payload, (size_t)plen))) {
                free(unmasked);
                return -1;
            }
            if (fin) {
                ws->in_frag = false;
                char *msg = malloc(ws->frag.len + 1);
                if (!msg) { free(unmasked); return -1; }
                if (ws->frag.len > 0 && ws->frag.data) memcpy(msg, ws->frag.data, ws->frag.len);
                msg[ws->frag.len] = '\0';
                *out_msg = msg;
                *out_len = ws->frag.len;
                if (opcode_out) *opcode_out = ws->frag_opcode;
                ws->frag.len = 0;
                free(unmasked);
                return 1;
            }
        }
        free(unmasked);
    }

    return ws->closed ? -1 : 0;
}

void ws_close(ws_conn_t *ws) {
    if (!ws) return;
    if (!ws->closed && ws->tls) {
        uint8_t mask[4] = {0, 0, 0, 0};
        uint8_t close_frame[6];
        size_t n = ws_build_frame(WS_OP_CLOSE, true, mask, NULL, 0, close_frame, sizeof(close_frame));
        if (n > 0) tls_write_all(ws->tls, close_frame, n, 1000);
    }
    tls_close(ws->tls);
    free(ws->rx);
    strbuf_free(&ws->frag);
    free(ws);
}

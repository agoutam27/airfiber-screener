#include "http.h"
#include "tls.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool parse_https_url(const char *url, https_url_t *out) {
    if (!url || !out) return false;
    memset(out, 0, sizeof(*out));
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) {
        p += 8;
        out->port = 443;
    } else if (strncmp(p, "wss://", 6) == 0) {
        p += 6;
        out->port = 443;
    } else {
        return false;
    }
    const char *slash = strchr(p, '/');
    const char *qmark = strchr(p, '?');
    const char *host_end = p + strlen(p);
    if (slash && slash < host_end) host_end = slash;
    if (qmark && qmark < host_end) host_end = qmark;

    const char *colon = memchr(p, ':', (size_t)(host_end - p));
    if (colon) {
        size_t hlen = (size_t)(colon - p);
        if (hlen == 0 || hlen >= sizeof(out->host)) return false;
        memcpy(out->host, p, hlen);
        out->host[hlen] = '\0';
        int pt = atoi(colon + 1);
        if (pt <= 0 || pt > 65535) return false;
        out->port = pt;
    } else {
        size_t hlen = (size_t)(host_end - p);
        if (hlen == 0 || hlen >= sizeof(out->host)) return false;
        memcpy(out->host, p, hlen);
        out->host[hlen] = '\0';
    }

    if (*host_end == '/') {
        str_lcpy(out->path, host_end, sizeof(out->path));
    } else if (*host_end == '?') {
        snprintf(out->path, sizeof(out->path), "/%s", host_end);
    } else {
        str_lcpy(out->path, "/", sizeof(out->path));
    }
    return true;
}

bool http_decode_chunked(const char *in, size_t in_len, char *out, size_t out_cap, size_t *out_len) {
    size_t pos = 0, w = 0;
    while (pos < in_len) {
        const char *crlf = NULL;
        for (size_t i = pos; i + 1 < in_len; i++) {
            if (in[i] == '\r' && in[i + 1] == '\n') { crlf = in + i; break; }
        }
        if (!crlf) return false;
        size_t line_len = (size_t)(crlf - (in + pos));
        char hexbuf[32];
        if (line_len == 0 || line_len >= sizeof(hexbuf)) return false;
        memcpy(hexbuf, in + pos, line_len);
        hexbuf[line_len] = '\0';
        char *semi = strchr(hexbuf, ';');
        if (semi) *semi = '\0';

        /* Require at least one valid hex digit */
        char *endp = NULL;
        size_t chunk_sz = 0;
        if (!isxdigit((unsigned char)hexbuf[0])) return false;
        unsigned long long parsed = strtoull(hexbuf, &endp, 16);
        while (*endp == ' ' || *endp == '\t') endp++;
        if (*endp != '\0' || parsed > 16ULL * 1024ULL * 1024ULL) return false;
        chunk_sz = (size_t)parsed;

        pos = (size_t)(crlf - in) + 2;
        if (chunk_sz == 0) {
            if (out && out_cap > 0) out[w] = '\0';
            if (out_len) *out_len = w;
            return true;
        }
        if (in_len - pos < 2 || chunk_sz > in_len - pos - 2) return false;
        if (in[pos + chunk_sz] != '\r' || in[pos + chunk_sz + 1] != '\n') return false;
        if (out && out_cap > 0 && w < out_cap - 1) {
            size_t copy = chunk_sz;
            if (copy > (out_cap - 1) - w) copy = (out_cap - 1) - w;
            memcpy(out + w, in + pos, copy);
            w += copy;
        }
        pos += chunk_sz + 2;
    }
    return false;
}

static void parse_resp_headers(const char *hdrs, size_t hdr_len,
                               bool *is_chunked, long long *content_length,
                               char *location_out, size_t loc_cap) {
    *is_chunked = false;
    *content_length = -1;
    if (location_out && loc_cap > 0) location_out[0] = '\0';

    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    /* Skip status line */
    const char *eol = strstr(p, "\r\n");
    if (!eol || eol >= end) return;
    p = eol + 2;

    while (p < end) {
        eol = strstr(p, "\r\n");
        size_t llen = (eol && eol < end) ? (size_t)(eol - p) : (size_t)(end - p);
        const char *colon = memchr(p, ':', llen);
        if (colon) {
            size_t klen = (size_t)(colon - p);
            while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t')) klen--;
            const char *v = colon + 1;
            const char *vend = p + llen;
            while (v < vend && (*v == ' ' || *v == '\t')) v++;
            size_t vlen = (size_t)(vend - v);

            if (klen == 8 && str_ncasecmp(p, "Location", 8) == 0 && location_out && loc_cap > 0) {
                size_t copy = vlen < loc_cap - 1 ? vlen : loc_cap - 1;
                memcpy(location_out, v, copy);
                location_out[copy] = '\0';
            } else if (klen == 17 && str_ncasecmp(p, "Transfer-Encoding", 17) == 0) {
                char tmp[128];
                size_t copy = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, v, copy);
                tmp[copy] = '\0';
                if (str_casestr(tmp, "chunked")) *is_chunked = true;
            } else if (klen == 14 && str_ncasecmp(p, "Content-Length", 14) == 0) {
                char tmp[32];
                size_t copy = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
                memcpy(tmp, v, copy);
                tmp[copy] = '\0';
                *content_length = strtoll(tmp, NULL, 10);
            }
        }
        if (!eol || eol >= end) break;
        p = eol + 2;
    }
}

static int http_once(const char *method, const char *url, const char *bearer_or_null,
                     const char *body, size_t body_len,
                     http_stream_cb_t stream_cb, void *stream_ud,
                     char *resp_buf, size_t resp_cap, size_t *resp_len,
                     char *location_out, size_t loc_cap,
                     int timeout_ms, int cancel_fd) {
    https_url_t u;
    if (!parse_https_url(url, &u)) return -1;

    tls_conn_t *c = tls_connect(u.host, u.port, true, timeout_ms, cancel_fd);
    if (!c) return -1;

    char host_hdr[300];
    if (u.port != 443) snprintf(host_hdr, sizeof(host_hdr), "%s:%d", u.host, u.port);
    else str_lcpy(host_hdr, u.host, sizeof(host_hdr));

    strbuf_t req;
    strbuf_init(&req, 512);
    strbuf_appendf(&req, "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n",
                   method, u.path, host_hdr);
    if (bearer_or_null && *bearer_or_null) {
        strbuf_appendf(&req, "Authorization: Bearer %s\r\n", bearer_or_null);
    }
    bool is_post = strcmp(method, "POST") == 0;
    if (is_post) {
        strbuf_appendf(&req, "Content-Type: application/json\r\nContent-Length: %zu\r\n", body_len);
    }
    strbuf_append_lit(&req, "\r\n");

    bool ok = tls_write_all(c, req.data, req.len, timeout_ms);
    strbuf_free(&req);
    if (!ok) { tls_close(c); return -1; }

    if (is_post && body_len > 0) {
        if (stream_cb) {
            if (!stream_cb(c, timeout_ms, stream_ud)) { tls_close(c); return -1; }
        } else if (body) {
            if (!tls_write_all(c, body, body_len, timeout_ms)) { tls_close(c); return -1; }
        }
    }

    size_t max_raw = (resp_cap > 0 ? resp_cap : 4096) + 8192;
    strbuf_t raw;
    strbuf_init(&raw, 4096);
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    char tmp[2048];
    bool transport_ok = false;

    while (raw.len < max_raw) {
        bool eof = false;
        int n = tls_read(c, tmp, sizeof(tmp), &eof);
        if (n > 0) {
            if (!strbuf_append(&raw, tmp, (size_t)n)) break;
            continue;
        }
        if (eof) { transport_ok = true; break; }
        if (n < 0) break;

        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0) break;
        int wr = tls_wait_read(c, rem, cancel_fd);
        if (wr <= 0) break;
    }
    tls_close(c);

    if (raw.len == 0) { strbuf_free(&raw); return -1; }
    const char *hdr_end = strstr(raw.data, "\r\n\r\n");
    if (!hdr_end) { strbuf_free(&raw); return -1; }

    int status = -1;
    const char *sp = strchr(raw.data, ' ');
    if (sp && sp < hdr_end) status = atoi(sp + 1);

    size_t hdr_len = (size_t)(hdr_end - raw.data);
    bool is_chunked = false;
    long long expected_cl = -1;
    parse_resp_headers(raw.data, hdr_len, &is_chunked, &expected_cl, location_out, loc_cap);

    const char *resp_body = hdr_end + 4;
    size_t resp_body_len = raw.len - (size_t)(resp_body - raw.data);

    if (expected_cl >= 0 && resp_body_len < (size_t)expected_cl && !is_chunked) {
        strbuf_free(&raw);
        return -1;
    }
    if (!is_chunked && expected_cl < 0 && !transport_ok && !(status >= 300 && status < 400)) {
        strbuf_free(&raw);
        return -1;
    }

    if (resp_buf && resp_cap > 0) {
        if (is_chunked) {
            if (!http_decode_chunked(resp_body, resp_body_len, resp_buf, resp_cap, resp_len)) {
                strbuf_free(&raw);
                return -1;
            }
        } else {
            size_t copy = resp_body_len < resp_cap - 1 ? resp_body_len : resp_cap - 1;
            memcpy(resp_buf, resp_body, copy);
            resp_buf[copy] = '\0';
            if (resp_len) *resp_len = copy;
        }
    }

    strbuf_free(&raw);
    return status;
}

/* A redirect that still carries a body or bearer token may only stay on the same host or go to a
 * Google host (Apps Script answers with a hop to script.googleusercontent.com). */
static bool host_is_google(const char *h) {
    static const char *const sfx[] = { ".google.com", ".googleusercontent.com" };
    size_t hl = strlen(h);
    for (size_t i = 0; i < sizeof(sfx) / sizeof(sfx[0]); i++) {
        size_t sl = strlen(sfx[i]);
        if (hl > sl && strcasecmp(h + hl - sl, sfx[i]) == 0) return true;
    }
    return false;
}

static bool redirect_target_ok(const char *cur_url, const char *loc) {
    https_url_t a, b;
    if (!parse_https_url(cur_url, &a) || !parse_https_url(loc, &b)) return false;
    return strcasecmp(a.host, b.host) == 0 || host_is_google(b.host);
}

static int http_exec_redirects(const char *url, const char *bearer_or_null,
                               const char *body, size_t body_len,
                               http_stream_cb_t stream_cb, void *stream_ud,
                               char *resp_buf, size_t resp_cap, size_t *resp_len,
                               int timeout_ms, bool follow_redirects, int cancel_fd) {
    char cur_url[2048];
    char loc[2048];
    str_lcpy(cur_url, url, sizeof(cur_url));
    const char *method = "POST";

    for (int hop = 0; hop < 5; hop++) {
        loc[0] = '\0';
        int status = http_once(method, cur_url, bearer_or_null, body, body_len,
                               stream_cb, stream_ud,
                               resp_buf, resp_cap, resp_len, loc, sizeof(loc),
                               timeout_ms, cancel_fd);
        if (!follow_redirects || status < 300 || status >= 400 || !loc[0]) {
            return status;
        }
        if (status == 301 || status == 302 || status == 303) {
            method = "GET";
            bearer_or_null = NULL;
            body = NULL;
            body_len = 0;
            stream_cb = NULL;
            stream_ud = NULL;
        }
        if (loc[0] != '/' && (body || bearer_or_null || stream_cb) && !redirect_target_ok(cur_url, loc)) {
            /* A 307/308 would replay the POST body (keys, call data) to wherever Location says. */
            return -1;
        }
        if (loc[0] == '/') {
            https_url_t u;
            if (!parse_https_url(cur_url, &u)) return -1;
            if (u.port != 443) snprintf(cur_url, sizeof(cur_url), "https://%s:%d%s", u.host, u.port, loc);
            else snprintf(cur_url, sizeof(cur_url), "https://%s%s", u.host, loc);
        } else {
            str_lcpy(cur_url, loc, sizeof(cur_url));
        }
    }
    return -1;
}

int http_post_json(const char *url, const char *bearer_or_null,
                   const char *json_body, size_t body_len,
                   char *resp_buf, size_t resp_cap, size_t *resp_len,
                   int timeout_ms, bool follow_redirects, int cancel_fd) {
    return http_exec_redirects(url, bearer_or_null, json_body, body_len, NULL, NULL,
                               resp_buf, resp_cap, resp_len,
                               timeout_ms, follow_redirects, cancel_fd);
}

int http_post_stream(const char *url, size_t content_len,
                     http_stream_cb_t write_cb, void *userdata,
                     char *resp_buf, size_t resp_cap, size_t *resp_len,
                     int timeout_ms, bool follow_redirects, int cancel_fd) {
    return http_exec_redirects(url, NULL, NULL, content_len, write_cb, userdata,
                               resp_buf, resp_cap, resp_len,
                               timeout_ms, follow_redirects, cancel_fd);
}

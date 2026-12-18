#ifndef SCREENER_HTTP_H
#define SCREENER_HTTP_H

#include "tls.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char host[256];
    int port;
    char path[1536];
} https_url_t;

bool parse_https_url(const char *url, https_url_t *out);
bool http_decode_chunked(const char *in, size_t in_len, char *out, size_t out_cap, size_t *out_len);

/* Returns HTTP status code (e.g. 200), or -1 on transport/parse/cancel failure. */
int http_post_json(const char *url, const char *bearer_or_null,
                   const char *json_body, size_t body_len,
                   char *resp_buf, size_t resp_cap, size_t *resp_len,
                   int timeout_ms, bool follow_redirects, int cancel_fd);

typedef bool (*http_stream_cb_t)(tls_conn_t *tls, int timeout_ms, void *userdata);

/* Stream a JSON POST body directly to TLS without materializing it in a single buffer. */
int http_post_stream(const char *url, size_t content_len,
                     http_stream_cb_t write_cb, void *userdata,
                     char *resp_buf, size_t resp_cap, size_t *resp_len,
                     int timeout_ms, bool follow_redirects, int cancel_fd);

#endif

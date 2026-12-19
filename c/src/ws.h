#ifndef SCREENER_WS_H
#define SCREENER_WS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    WS_OP_CONT   = 0x0,
    WS_OP_TEXT   = 0x1,
    WS_OP_BINARY = 0x2,
    WS_OP_CLOSE  = 0x8,
    WS_OP_PING   = 0x9,
    WS_OP_PONG   = 0xA,
} ws_opcode_t;

typedef struct ws_conn ws_conn_t;

ws_conn_t *ws_connect(const char *wss_url, const char *extra_headers, int timeout_ms);
/* Same, and reports the HTTP status of the upgrade reply (0 if there was none), e.g. 429 when over quota. */
ws_conn_t *ws_connect_status(const char *wss_url, const char *extra_headers, int timeout_ms, int *http_status);
/* True once the server has sent a CLOSE frame. */
bool ws_peer_closed(const ws_conn_t *ws);
/* The close code (0 if none) and a printable copy of the reason from the server's CLOSE frame. */
int ws_close_info(const ws_conn_t *ws, const char **reason);
int ws_fd(const ws_conn_t *ws);
bool ws_has_pending(const ws_conn_t *ws);
bool ws_send_text(ws_conn_t *ws, const char *text, size_t len);
bool ws_send_binary(ws_conn_t *ws, const uint8_t *data, size_t len);

/* Build/parse low-level RFC 6455 helpers (exposed for unit tests). */
size_t ws_build_frame(uint8_t opcode, bool masked, const uint8_t mask[4],
                      const uint8_t *payload, size_t len, uint8_t *out, size_t out_cap);
bool ws_compute_accept(const char *client_key_b64, char *out_b64, size_t out_cap);

/*
 * Non-blocking read/parse of next complete message.
 * Returns:
 *   1 if a complete TEXT or BINARY message was placed in *out_msg (*out_len bytes, NUL-terminated),
 *   0 if no complete message is ready yet,
 *  -1 on close or error.
 */
int ws_poll_recv(ws_conn_t *ws, uint8_t *opcode_out, char **out_msg, size_t *out_len);

void ws_close(ws_conn_t *ws);

#endif

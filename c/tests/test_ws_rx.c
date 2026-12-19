/*
 * Regression tests for ws_poll_recv() using a stub TLS layer.
 *
 * ws.c is #included so the test can build a ws_conn_t without a real
 * handshake. This binary must NOT link a real tls_*.c backend: the stubs
 * below provide every symbol from tls.h. Build with ASan to catch
 * use-after-free of frame payloads (see `make test`).
 */
#include "../src/ws.c"

#include <assert.h>
#include <stdio.h>

/* ---- stub TLS: serves bytes from a feed buffer, records writes ---- */

static uint8_t *g_feed;
static size_t g_feed_len;
static size_t g_feed_pos;
static uint8_t g_last_write[512];
static size_t g_last_write_len;

static void feed_reset(void) {
    free(g_feed);
    g_feed = NULL;
    g_feed_len = g_feed_pos = 0;
    g_last_write_len = 0;
}

static void feed_frame(uint8_t first_byte, const uint8_t *payload, size_t len) {
    /* Unmasked server->client frame; first_byte carries FIN + opcode. */
    uint8_t hdr[10];
    size_t h = 0;
    hdr[h++] = first_byte;
    if (len < 126) {
        hdr[h++] = (uint8_t)len;
    } else if (len <= 65535) {
        hdr[h++] = 126;
        hdr[h++] = (uint8_t)(len >> 8);
        hdr[h++] = (uint8_t)len;
    } else {
        hdr[h++] = 127;
        for (int i = 0; i < 8; i++) hdr[h++] = (uint8_t)((uint64_t)len >> ((7 - i) * 8));
    }
    uint8_t *nb = realloc(g_feed, g_feed_len + h + len);
    assert(nb);
    g_feed = nb;
    memcpy(g_feed + g_feed_len, hdr, h);
    if (len) memcpy(g_feed + g_feed_len + h, payload, len);
    g_feed_len += h + len;
}

tls_conn_t *tls_connect(const char *h, int p, bool v, int t, int c) { (void)h; (void)p; (void)v; (void)t; (void)c; return NULL; }
int tls_fd(const tls_conn_t *c) { (void)c; return -1; }
int tls_pending(const tls_conn_t *c) { (void)c; return (int)(g_feed_len - g_feed_pos); }
bool tls_local_addr(const tls_conn_t *c, char *ip, size_t cap, int *port) { (void)c; (void)ip; (void)cap; (void)port; return false; }
int tls_wait_read(tls_conn_t *c, int t, int cancel) { (void)c; (void)t; (void)cancel; return 0; }
bool tls_global_init(void) { return true; }
void tls_global_cleanup(void) {}
const char *tls_version_str(void) { return "stub"; }
void tls_close(tls_conn_t *c) { (void)c; }

int tls_read(tls_conn_t *c, void *buf, size_t len, bool *eof) {
    (void)c;
    *eof = false;
    size_t avail = g_feed_len - g_feed_pos;
    if (avail == 0) return 0;
    size_t n = avail < len ? avail : len;
    memcpy(buf, g_feed + g_feed_pos, n);
    g_feed_pos += n;
    return (int)n;
}

bool tls_write_all(tls_conn_t *c, const void *buf, size_t len, int timeout_ms) {
    (void)c; (void)timeout_ms;
    assert(len <= sizeof(g_last_write));
    memcpy(g_last_write, buf, len);
    g_last_write_len = len;
    return true;
}

/* ---- helpers ---- */

static ws_conn_t *make_ws(void) {
    ws_conn_t *ws = calloc(1, sizeof(*ws));
    assert(ws);
    ws->tls = (tls_conn_t *)(void *)ws; /* opaque token; stubs never dereference it */
    ws->rx = malloc(WS_INIT_RX);
    assert(ws->rx);
    ws->rx_cap = WS_INIT_RX;
    return ws;
}

static void free_ws(ws_conn_t *ws) {
    free(ws->rx);
    strbuf_free(&ws->frag);
    free(ws);
}

static uint8_t *pattern(size_t n, uint8_t seed) {
    uint8_t *p = malloc(n);
    assert(p);
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(seed + i * 31);
    return p;
}

/* Poll until a message is delivered (bounded). */
static int poll_msg(ws_conn_t *ws, uint8_t *op, char **msg, size_t *len) {
    for (int i = 0; i < 64; i++) {
        int r = ws_poll_recv(ws, op, msg, len);
        if (r != 0) return r;
    }
    return 0;
}

/* ---- tests ---- */

/* One frame larger than 64 KB that consumes the rx buffer exactly. */
static void test_large_single_frame(void) {
    feed_reset();
    ws_conn_t *ws = make_ws();
    size_t n = 100 * 1024;
    uint8_t *data = pattern(n, 7);
    feed_frame(0x80 | WS_OP_BINARY, data, n);

    uint8_t op = 0;
    char *msg = NULL;
    size_t len = 0;
    assert(poll_msg(ws, &op, &msg, &len) == 1);
    assert(op == WS_OP_BINARY);
    assert(len == n);
    assert(memcmp(msg, data, n) == 0);
    assert(msg[n] == '\0');
    free(msg);
    free(data);
    free_ws(ws);
    feed_reset();
}

/* Many 4 KB frames delivered back to back (streaming audio shape). */
static void test_many_frames_burst(void) {
    feed_reset();
    ws_conn_t *ws = make_ws();
    size_t chunk = 4096;
    int count = 40;
    uint8_t *data = pattern(chunk, 3);
    for (int i = 0; i < count; i++) feed_frame(0x80 | WS_OP_TEXT, data, chunk);

    int got = 0;
    while (got < count) {
        uint8_t op = 0;
        char *msg = NULL;
        size_t len = 0;
        int r = poll_msg(ws, &op, &msg, &len);
        assert(r == 1);
        assert(len == chunk);
        assert(memcmp(msg, data, chunk) == 0);
        free(msg);
        got++;
    }
    free(data);
    free_ws(ws);
    feed_reset();
}

/* Big frame, then a PING that exactly drains the buffer: pong must echo payload. */
static void test_ping_after_large_frame(void) {
    feed_reset();
    ws_conn_t *ws = make_ws();
    size_t n = 100 * 1024;
    uint8_t *data = pattern(n, 11);
    feed_frame(0x80 | WS_OP_BINARY, data, n);
    const uint8_t ping_payload[8] = {'p', 'i', 'n', 'g', '-', 'd', 'a', 't'};
    feed_frame(0x80 | WS_OP_PING, ping_payload, sizeof(ping_payload));

    uint8_t op = 0;
    char *msg = NULL;
    size_t len = 0;
    assert(poll_msg(ws, &op, &msg, &len) == 1);
    assert(len == n);
    free(msg);

    /* Drain the ping; no message is produced, but a PONG must be written. */
    for (int i = 0; i < 8; i++) assert(ws_poll_recv(ws, &op, &msg, &len) == 0);
    assert(g_last_write_len > 0);
    assert((g_last_write[0] & 0x0F) == WS_OP_PONG);
    size_t plen = g_last_write[1] & 0x7F;
    assert(plen == sizeof(ping_payload));
    /* ws_send_frame_timeout masks client frames: payload follows 4-byte mask. */
    const uint8_t *mask = g_last_write + 2;
    for (size_t i = 0; i < plen; i++) {
        assert((uint8_t)(g_last_write[6 + i] ^ mask[i & 3]) == ping_payload[i]);
    }
    free(data);
    free_ws(ws);
    feed_reset();
}

/* Large fragmented message whose final fragment exactly drains the buffer. */
static void test_large_fragmented_message(void) {
    feed_reset();
    ws_conn_t *ws = make_ws();
    size_t n1 = 100 * 1024, n2 = 10;
    uint8_t *a = pattern(n1, 5);
    uint8_t *b = pattern(n2, 9);
    feed_frame(WS_OP_TEXT, a, n1);      /* FIN=0 */
    feed_frame(0x80 | WS_OP_CONT, b, n2); /* FIN=1 */

    uint8_t op = 0;
    char *msg = NULL;
    size_t len = 0;
    assert(poll_msg(ws, &op, &msg, &len) == 1);
    assert(op == WS_OP_TEXT);
    assert(len == n1 + n2);
    assert(memcmp(msg, a, n1) == 0);
    assert(memcmp(msg + n1, b, n2) == 0);
    free(msg);
    free(a);
    free(b);
    free_ws(ws);
    feed_reset();
}

/* After draining a big burst the oversized rx buffer is eventually released. */
static void test_rx_buffer_shrinks_after_drain(void) {
    feed_reset();
    ws_conn_t *ws = make_ws();
    size_t n = 100 * 1024;
    uint8_t *data = pattern(n, 1);
    feed_frame(0x80 | WS_OP_BINARY, data, n);
    uint8_t op = 0;
    char *msg = NULL;
    size_t len = 0;
    assert(poll_msg(ws, &op, &msg, &len) == 1);
    free(msg);
    assert(ws_poll_recv(ws, &op, &msg, &len) == 0);
    assert(ws->rx_cap <= WS_INIT_RX * 4);
    assert(ws->rx_head == 0 && ws->rx_len == 0);
    free(data);
    free_ws(ws);
    feed_reset();
}

static void test_close_frame_code_and_reason(void) {
    feed_reset();
    ws_conn_t *ws = make_ws();
    assert(!ws_peer_closed(ws));
    const uint8_t close_payload[] = {0x03, 0xF0, 'q', 'u', 'o', 't', 'a', ' ', 0x01, 'x'}; /* 1008, "quota ?x" */
    feed_frame(0x80 | WS_OP_CLOSE, close_payload, sizeof(close_payload));
    uint8_t op = 0;
    char *msg = NULL;
    size_t len = 0;
    assert(ws_poll_recv(ws, &op, &msg, &len) == -1);
    assert(ws_peer_closed(ws));
    const char *reason = NULL;
    assert(ws_close_info(ws, &reason) == 1008);
    assert(strcmp(reason, "quota ?x") == 0); /* control bytes are made printable */
    free_ws(ws);

    /* a bare close (no payload) and a link that just drops are told apart */
    feed_reset();
    ws = make_ws();
    feed_frame(0x80 | WS_OP_CLOSE, NULL, 0);
    assert(ws_poll_recv(ws, &op, &msg, &len) == -1);
    assert(ws_peer_closed(ws) && ws_close_info(ws, &reason) == 0 && reason[0] == '\0');
    free_ws(ws);
}

int main(void) {
    test_large_single_frame();
    test_many_frames_burst();
    test_ping_after_large_frame();
    test_large_fragmented_message();
    test_rx_buffer_shrinks_after_drain();
    test_close_frame_code_and_reason();
    printf("ws_poll_recv stub-TLS tests passed.\n");
    return 0;
}

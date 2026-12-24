/*
 * Tests for the Telegram getUpdates handling (process_updates / scan_update_id).
 *
 * telegram.c is #included to reach its static helpers. This binary links no
 * real tls_*.c backend: the stubs below satisfy tls.h and fail every network
 * call, so nothing here may depend on a successful API request (test updates
 * therefore omit callback_query "id", which suppresses answerCallbackQuery).
 */
#include "../src/telegram.c"

#include <assert.h>
#include <stdio.h>

tls_conn_t *tls_connect(const char *h, int p, bool v, int t, int c) { (void)h; (void)p; (void)v; (void)t; (void)c; return NULL; }
int tls_fd(const tls_conn_t *c) { (void)c; return -1; }
int tls_pending(const tls_conn_t *c) { (void)c; return 0; }
bool tls_local_addr(const tls_conn_t *c, char *ip, size_t cap, int *port) { (void)c; (void)ip; (void)cap; (void)port; return false; }
int tls_wait_read(tls_conn_t *c, int t, int cancel) { (void)c; (void)t; (void)cancel; return -1; }
bool tls_global_init(void) { return true; }
void tls_global_cleanup(void) {}
const char *tls_version_str(void) { return "stub"; }
void tls_close(tls_conn_t *c) { (void)c; }
int tls_read(tls_conn_t *c, void *b, size_t l, bool *eof) { (void)c; (void)b; (void)l; *eof = true; return 0; }
bool tls_write_all(tls_conn_t *c, const void *b, size_t l, int t) { (void)c; (void)b; (void)l; (void)t; return false; }

#define OWNER 4242LL

static void bot_init(tg_bot_t *bot) {
    memset(bot, 0, sizeof(*bot));
    pthread_mutex_init(&bot->mu, NULL);
    bot->chat_id = OWNER;
    str_lcpy(bot->active_call_id, "call-1", sizeof(bot->active_call_id));
    bot->active_msg_id = 77;
}

/* Build a getUpdates body for one callback_query with `text_len` bytes of message text. */
static char *make_update(long long update_id, long long from_id, long long chat_id,
                         const char *data, size_t text_len, bool escaped) {
    size_t cap = text_len * 6 + 512;
    char *buf = malloc(cap);
    assert(buf);
    size_t n = (size_t)snprintf(buf, cap,
        "{\"ok\":true,\"result\":[{\"update_id\":%lld,\"callback_query\":{"
        "\"from\":{\"id\":%lld},\"data\":\"%s\",\"message\":{\"message_id\":77,"
        "\"chat\":{\"id\":%lld},\"text\":\"",
        update_id, from_id, data, chat_id);
    for (size_t i = 0; i < text_len; i++) {
        if (escaped) n += (size_t)snprintf(buf + n, cap - n, "\\u0939");
        else buf[n++] = 'a';
    }
    n += (size_t)snprintf(buf + n, cap - n, "\"}}}]}");
    return buf;
}

static void test_scan_update_id(void) {
    long long id = 0;
    assert(scan_update_id("{\"ok\":true,\"result\":[{\"update_id\":987654321,\"call", &id));
    assert(id == 987654321);
    assert(scan_update_id("{\"result\":[{\"update_id\": 5}", &id) && id == 5);
    assert(!scan_update_id("{\"ok\":true,\"result\":[]}", &id));
    assert(!scan_update_id("{\"update_id\":\"x\"}", &id));
    /* Escaped quotes inside user text must not look like the key. */
    assert(!scan_update_id("\"text\":\"\\\"update_id\\\":9\"", &id));
}

static void test_valid_update_advances_and_hangs_up(void) {
    tg_bot_t bot;
    bot_init(&bot);
    char *body = make_update(100, OWNER, OWNER, "hangup:call-1", 20, false);
    long long offset = 0;
    assert(process_updates(&bot, body, &offset));
    assert(offset == 101);
    assert(strcmp(bot.hangup_call_id, "call-1") == 0);
    free(body);
}

/* Update from someone else: offset advances, no hangup recorded. */
static void test_foreign_update_ignored(void) {
    tg_bot_t bot;
    bot_init(&bot);
    char *body = make_update(200, OWNER + 1, OWNER, "hangup:call-1", 20, false);
    long long offset = 0;
    assert(process_updates(&bot, body, &offset));
    assert(offset == 201);
    assert(bot.hangup_call_id[0] == '\0');
    free(body);
}

/* ~24 KB escaped body (4096 Devanagari chars) parses and is handled in full. */
static void test_large_escaped_update(void) {
    tg_bot_t bot;
    bot_init(&bot);
    char *body = make_update(300, OWNER, OWNER, "hangup:call-1", 4096, true);
    assert(strlen(body) > 8192 && strlen(body) < TG_POLL_RESP_CAP);
    long long offset = 0;
    assert(process_updates(&bot, body, &offset));
    assert(offset == 301);
    assert(strcmp(bot.hangup_call_id, "call-1") == 0);
    free(body);
}

/* Regression: a body truncated at the old 8 KB cap fails to parse. The offset
 * must still move past the update, otherwise the poll loop re-fetches it forever. */
static void test_truncated_body_skips_update(void) {
    tg_bot_t bot;
    bot_init(&bot);
    char *body = make_update(400, OWNER, OWNER, "hangup:call-1", 4096, true);
    body[8191] = '\0';
    long long offset = 0;
    assert(!process_updates(&bot, body, &offset));
    assert(offset == 401);
    assert(bot.hangup_call_id[0] == '\0');
    free(body);
}

/* Offset never moves backwards, and unrecoverable garbage leaves it alone. */
static void test_offset_monotonic_and_garbage(void) {
    tg_bot_t bot;
    bot_init(&bot);
    long long offset = 1000;
    char *body = make_update(400, OWNER, OWNER, "hangup:call-1", 100, true);
    body[300] = '\0';
    assert(!process_updates(&bot, body, &offset));
    assert(offset == 1000);
    free(body);

    offset = 55;
    assert(!process_updates(&bot, "not json at all", &offset));
    assert(offset == 55);
}

/* Take call: only the owner, only the live card, only when the feature is on. */
static void test_take_call_button(void) {
    tg_bot_t bot;
    bot_init(&bot);
    long long offset = 0;
    char *body = make_update(500, OWNER, OWNER, "take:call-1", 20, false);
    assert(process_updates(&bot, body, &offset));
    assert(!tg_take_pickup(&bot, "call-1")); /* feature off */

    tg_set_take_enabled(&bot, true);
    assert(process_updates(&bot, body, &offset));
    assert(!tg_take_hangup(&bot, "call-1"));
    assert(!tg_take_pickup(&bot, "call-2"));
    assert(tg_take_pickup(&bot, "call-1"));
    assert(!tg_take_pickup(&bot, "call-1")); /* one tap, one action */
    free(body);

    body = make_update(501, OWNER + 1, OWNER, "take:call-1", 20, false);
    assert(process_updates(&bot, body, &offset));
    assert(!tg_take_pickup(&bot, "call-1"));
    free(body);

    strbuf_t kb;
    strbuf_init(&kb, 256);
    append_keyboard(&kb, "call-1", true);
    assert(strstr(kb.data, "take:call-1") && strstr(kb.data, "hangup:call-1"));
    kb.len = 0;
    append_keyboard(&kb, "call-1", false);
    assert(!strstr(kb.data, "take:") && strstr(kb.data, "hangup:call-1"));
    strbuf_free(&kb);
}

int main(void) {
    test_take_call_button();
    test_scan_update_id();
    test_valid_update_advances_and_hangs_up();
    test_foreign_update_ignored();
    test_large_escaped_update();
    test_truncated_body_skips_update();
    test_offset_monotonic_and_garbage();
    printf("telegram getUpdates tests passed.\n");
    return 0;
}

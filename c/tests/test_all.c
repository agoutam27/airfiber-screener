#include "ai.h"
#include "audio.h"
#include "config.h"
#include "http.h"
#include "failover.h"
#include "health.h"
#include "json.h"
#include "log.h"
#include "sip.h"
#include "handoff.h"
#include "stats.h"
#include "util.h"
#include "ws.h"

#include <assert.h>
#include <sys/stat.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_md5_and_digest(void) {
    char hex[33];
    md5_hex("", 0, hex);
    assert(strcmp(hex, "d41d8cd98f00b204e9800998ecf8427e") == 0);
    md5_hex("abc", 3, hex);
    assert(strcmp(hex, "900150983cd24fb0d6963f7d28e17f72") == 0);

    uint8_t sha[20];
    sha1_digest("abc", 3, sha);
    static const uint8_t exp_sha[20] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
        0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d
    };
    assert(memcmp(sha, exp_sha, 20) == 0);

    /* RFC 2617 / 2069 MD5 digest test */
    char resp[33];
    sip_compute_digest("Mufasa", "testrealm@host.com", "Circle Of Life",
                       "GET", "/dir/index.html", "dcd98b7102dd2f0e8b11d0f600bfb0c093",
                       "auth", "00000001", "0a4f113b", resp);
    assert(strcmp(resp, "6629fae49393a05397450978507c4ef1") == 0);
}

static void test_base64(void) {
    const char *src = "hello JioFiber";
    char enc[64];
    size_t elen = base64_encode((const uint8_t *)src, strlen(src), enc, sizeof(enc));
    assert(elen > 0);
    uint8_t dec[64];
    size_t dlen = base64_decode(enc, elen, dec, sizeof(dec));
    assert(dlen == strlen(src));
    assert(memcmp(dec, src, dlen) == 0);
}

static void test_json_roundtrip(void) {
    const char *raw =
        "{\"ok\":true,\"n\":42,\"arr\":[1,\"\\u0905\\u0916\\u093f\\u0932\\u0947\\u0936\"],"
        "\"nested\":{\"msg\":\"line1\\nline2\"}}";
    jval_t *doc = json_parse(raw, strlen(raw));
    assert(doc != NULL);
    assert(json_get_bool(doc, "ok", false) == true);
    assert((int)json_get_num(doc, "n", 0) == 42);
    const jval_t *arr = json_get(doc, "arr");
    assert(arr && arr->type == JSON_ARRAY && arr->u.arr.count == 2);
    const jval_t *hi = json_at(arr, 1);
    assert(hi && hi->type == JSON_STRING);
    assert(strcmp(hi->u.str, "\xe0\xa4\x85\xe0\xa4\x96\xe0\xa4\xbf\xe0\xa4\xb2\xe0\xa5\x87\xe0\xa4\xb6") == 0); /* अखिलेश */
    const jval_t *nested = json_get(doc, "nested");
    assert(strcmp(json_get_str(nested, "msg"), "line1\nline2") == 0);
    json_free(doc);

    strbuf_t sb;
    strbuf_init(&sb, 128);
    strbuf_append(&sb, "{", 1);
    jbuf_append_kv_str(&sb, "a", "hello\n\"world\"", false);
    jbuf_append_kv_int(&sb, "b", 123, true);
    jbuf_append_kv_bool(&sb, "c", false, true);
    strbuf_append(&sb, "}", 1);
    jval_t *rt = json_parse(sb.data, sb.len);
    assert(rt != NULL);
    assert(strcmp(json_get_str(rt, "a"), "hello\n\"world\"") == 0);
    assert((int)json_get_num(rt, "b", 0) == 123);
    assert(json_get_bool(rt, "c", true) == false);
    json_free(rt);
    strbuf_free(&sb);
}

static void test_g711_and_resamplers(void) {
    for (int i = -30000; i <= 30000; i += 500) {
        int16_t s = (int16_t)i;
        int16_t du = ulaw_to_pcm16(pcm16_to_ulaw(s));
        int16_t da = alaw_to_pcm16(pcm16_to_alaw(s));
        assert(abs((int)du - (int)s) < 1200);
        assert(abs((int)da - (int)s) < 1200);
    }

    int16_t in24[6] = {300, 600, 900, -300, -600, -900};
    int16_t out8[2] = {0};
    assert(resample_24k_to_8k(in24, 6, out8, 2) == 2);
    assert(out8[0] == 600 && out8[1] == -600);

    int16_t in16[4] = {100, 300, -200, -400};
    assert(resample_16k_to_8k(in16, 4, out8, 2) == 2);
    assert(out8[0] == 200 && out8[1] == -300);
}

static void test_amr_rfc4867_roundtrip(void) {
#ifdef HAVE_AMR
    int16_t pcm[160], out[320];
    for (int i = 0; i < 160; i++) {
        pcm[i] = (int16_t)(8000.0 * sin(2.0 * 3.14159265 * 440.0 * i / 8000.0));
    }
    for (int oa = 0; oa <= 1; oa++) {
        amr_codec_t *c = amr_codec_create(oa == 1, 7);
        assert(c != NULL);
        uint8_t rtp[64];
        int len = amr_encode_rtp(c, pcm, rtp, sizeof(rtp));
        assert(len == (oa ? 33 : 32));
        memset(out, 0, sizeof(out));
        assert(amr_decode_rtp(c, rtp, (size_t)len, out, 1) == 1);
        int64_t energy = 0;
        for (int i = 0; i < 160; i++) energy += abs((int)out[i]);
        assert(energy > 10000);
        amr_codec_destroy(c);
    }

    /* Multi-frame (F=1, 2 frames) octet-aligned decode + CMR mode_mask check */
    amr_codec_t *c = amr_codec_create(true, 7);
    assert(c != NULL);
    uint8_t rtp1[64], rtp2[64], multi[65];
    assert(amr_encode_rtp(c, pcm, rtp1, sizeof(rtp1)) == 33);
    assert(amr_encode_rtp(c, pcm, rtp2, sizeof(rtp2)) == 33);
    multi[0] = 0xF0;
    multi[1] = (uint8_t)(rtp1[1] | 0x80);
    multi[2] = (uint8_t)(rtp2[1] & 0x7F);
    memcpy(multi + 3, rtp1 + 2, 31);
    memcpy(multi + 34, rtp2 + 2, 31);
    memset(out, 0, sizeof(out));
    assert(amr_decode_rtp(c, multi, sizeof(multi), out, 2) == 2);
    int64_t e1 = 0, e2 = 0;
    for (int i = 0; i < 160; i++) e1 += abs((int)out[i]);
    for (int i = 160; i < 320; i++) e2 += abs((int)out[i]);
    assert(e1 > 10000 && e2 > 10000);

    amr_codec_set_mode_mask(c, (uint8_t)(1U << 7));
    multi[0] = 0x30; /* CMR=3 disallowed by mask */
    assert(amr_decode_rtp(c, multi, sizeof(multi), out, 2) == 2);
    assert(amr_encode_rtp(c, pcm, rtp1, sizeof(rtp1)) == 33);

    amr_codec_set_mode_mask(c, (uint8_t)((1U << 3) | (1U << 7)));
    assert(amr_decode_rtp(c, multi, sizeof(multi), out, 2) == 2);
    assert(amr_encode_rtp(c, pcm, rtp1, sizeof(rtp1)) == 19); /* mode 3: 17 + 2 */
    amr_codec_destroy(c);
#endif
}

static void test_ulaw_wav_recorder(void) {
    ulaw_rec_t rec;
    assert(ulaw_rec_init(&rec, 2));
    int16_t rx[160], tx[160];
    for (int i = 0; i < 160; i++) { rx[i] = 1000; tx[i] = 500; }
    ulaw_rec_append_mix(&rec, rx, tx, 160);
    size_t sz = 0;
    const uint8_t *wav = ulaw_rec_finalize_wav(&rec, &sz);
    assert(wav != NULL && sz == 58 + 160);
    assert(memcmp(wav, "RIFF", 4) == 0 && memcmp(wav + 8, "WAVEfmt ", 8) == 0);
    assert(wav[20] == 7 && wav[21] == 0); /* WAVE_FORMAT_MULAW */
    ulaw_rec_free(&rec);
}

static void test_sip_and_http_helpers(void) {
    char num[64];
    sip_extract_caller_number("\"Test Caller\" <sip:+919876543210@ims.example;user=phone>", num, sizeof(num));
    assert(strcmp(num, "+919876543210") == 0);
    sip_extract_caller_number("<tel:+911100001234>", num, sizeof(num));
    assert(strcmp(num, "+911100001234") == 0);
    sip_extract_caller_number("", num, sizeof(num));
    assert(strcmp(num, "unknown") == 0);

    char host[128];
    int port = 0;
    assert(sip_parse_uri_hostport("sip:jiofiber.local.html:5068;transport=tls;lr", host, sizeof(host), &port, 5061));
    assert(strcmp(host, "jiofiber.local.html") == 0 && port == 5068);
    assert(sip_parse_uri_hostport("<sip:192.168.31.1:5068;transport=tls>;lr", host, sizeof(host), &port, 5061));
    assert(strcmp(host, "192.168.31.1") == 0 && port == 5068);

    https_url_t u;
    assert(parse_https_url("https://script.google.com/macros/s/abc/exec", &u));
    assert(strcmp(u.host, "script.google.com") == 0 && u.port == 443);
    assert(strcmp(u.path, "/macros/s/abc/exec") == 0);

    const char *chunked = "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\n\r\n";
    char c_out[32];
    size_t c_len = 0;
    assert(http_decode_chunked(chunked, strlen(chunked), c_out, sizeof(c_out), &c_len));
    assert(c_len == 11 && strcmp(c_out, "hello world") == 0);
    const char *bad_hex = "ZZ\r\nab\r\n0\r\n\r\n";
    assert(!http_decode_chunked(bad_hex, strlen(bad_hex), c_out, sizeof(c_out), &c_len));
    const char *huge_hex = "FFFFFFFF\r\nab\r\n0\r\n\r\n";
    assert(!http_decode_chunked(huge_hex, strlen(huge_hex), c_out, sizeof(c_out), &c_len));
}

static void test_ws_frame_builder(void) {
    char accept[64];
    assert(ws_compute_accept("dGhlIHNhbXBsZSBub25jZQ==", accept, sizeof(accept)));
    assert(strcmp(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0);

    const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
    uint8_t out[32];
    size_t n = ws_build_frame(WS_OP_TEXT, true, mask, (const uint8_t *)"hi", 2, out, sizeof(out));
    assert(n == 8);
    assert(out[0] == 0x81 && out[1] == 0x82);
    assert((out[6] ^ mask[0]) == 'h' && (out[7] ^ mask[1]) == 'i');
}

static void test_utf8_and_protocol_builders(void) {
    /* "अखिलेश" = 6 Devanagari chars = 18 UTF-8 bytes */
    const char *hi = "\xe0\xa4\x85\xe0\xa4\x96\xe0\xa4\xbf\xe0\xa4\xb2\xe0\xa5\x87\xe0\xa4\xb6";
    assert(utf8_clamp_end(hi, 7) == 6);
    assert(utf8_clamp_end(hi, 18) == 18);
    const char *tail = utf8_tail_start(hi, strlen(hi), 7);
    assert(strcmp(tail, "\xe0\xa5\x87\xe0\xa4\xb6") == 0);

    screener_config_t cfg;
    config_init_defaults(&cfg);
    str_lcpy(cfg.owner_name, "Rohan", sizeof(cfg.owner_name));
    str_lcpy(cfg.sip_identity, "sip:+910000000000@ims.example", sizeof(cfg.sip_identity));
    str_lcpy(cfg.sip_registrar, "sip:ims.example;transport=tls", sizeof(cfg.sip_registrar));
    str_lcpy(cfg.sip_proxy, "<sip:192.168.31.1:5068>;lr", sizeof(cfg.sip_proxy));
    str_lcpy(cfg.sip_username, "user@ims.example", sizeof(cfg.sip_username));
    str_lcpy(cfg.sip_password, "secret", sizeof(cfg.sip_password));
    str_lcpy(cfg.sip_instance_id, "<00000000-0000-1000-8000-000000000001>", sizeof(cfg.sip_instance_id));
    assert(config_render_prompt(&cfg, "Assistant of {OWNER_NAME}"));

    sip_ctx_t *sip = sip_create(&cfg);
    assert(sip != NULL);
    strbuf_t reg;
    strbuf_init(&reg, 1024);
    assert(sip_build_register_msg(sip, NULL, &reg));
    assert(strstr(reg.data, "Allow: INVITE, ACK, BYE, CANCEL, UPDATE, OPTIONS\r\n") != NULL);
    assert(strstr(reg.data, "+sip.instance=\"<00000000-0000-1000-8000-000000000001>\"") != NULL);
    assert(strstr(reg.data, "Route: <sip:192.168.31.1:5068;transport=tls;lr>\r\n") != NULL);
    strbuf_free(&reg);
    sip_destroy(sip);

    strbuf_t setup;
    strbuf_init(&setup, 2048);
    str_lcpy(cfg.provider, "openai", sizeof(cfg.provider));
    assert(ai_build_setup_json(&cfg, &setup));
    jval_t *oj = json_parse(setup.data, setup.len);
    assert(oj != NULL);
    assert(strcmp(json_get_str(oj, "type"), "session.update") == 0);
    json_free(oj);

    setup.len = 0;
    setup.data[0] = '\0';
    str_lcpy(cfg.provider, "gemini", sizeof(cfg.provider));
    assert(ai_build_setup_json(&cfg, &setup));
    jval_t *gj = json_parse(setup.data, setup.len);
    assert(gj != NULL);
    assert(json_get(gj, "setup") != NULL);
    json_free(gj);
    strbuf_free(&setup);
    config_free(&cfg);
}

static void test_config_and_prompt(void) {
    screener_config_t cfg;
    config_init_defaults(&cfg);
    str_lcpy(cfg.owner_name, "Rohan", sizeof(cfg.owner_name));
    assert(config_render_prompt(&cfg, "Assistant of {OWNER_NAME} / {OWNER_NAME_HI}"));
    assert(strcmp(cfg.prompt, "Assistant of Rohan / Rohan") == 0);

    str_lcpy(cfg.owner_name_hi, "\xe0\xa4\xb0\xe0\xa5\x8b\xe0\xa4\xb9\xe0\xa4\xa8", sizeof(cfg.owner_name_hi));
    assert(config_render_prompt(&cfg, "Assistant of {OWNER_NAME} / {OWNER_NAME_HI}"));
    assert(strcmp(cfg.prompt, "Assistant of Rohan / \xe0\xa4\xb0\xe0\xa5\x8b\xe0\xa4\xb9\xe0\xa4\xa8") == 0);

    char err[128];
    assert(!config_validate(&cfg, MODE_RUN, err, sizeof(err)));
    config_free(&cfg);
}

/* ---- logging ---- */

static void take_output(FILE *f, char *buf, size_t cap) {
    fflush(f);
    rewind(f);
    size_t n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    rewind(f);
    if (ftruncate(fileno(f), 0) != 0) abort();
}

static void test_log_parsing(void) {
    log_level_t l;
    uint32_t m = 7;
    assert(log_parse_level("DEBUG", &l) && l == LOG_DEBUG);
    assert(log_parse_level("  warn ", &l) && l == LOG_WARN);
    assert(log_parse_level("error", &l) && l == LOG_ERROR);
    assert(!log_parse_level("verbose", &l));
    assert(!log_parse_level("", &l));
    assert(!log_parse_level("info debug", &l));

    assert(log_parse_topics("all", &m) && m == LOG_TOPICS_ALL);
    assert(!(LOG_TOPICS_ALL & LOG_BIT(LT_PII)) && !(LOG_TOPICS_ALL & LOG_BIT(LT_WIRE)));
    assert(log_parse_topics("AI, perf", &m) && m == (LOG_BIT(LT_AI) | LOG_BIT(LT_PERF)));
    assert(log_parse_topics("all,wire", &m) && (m & LOG_BIT(LT_WIRE)) && (m & LOG_BIT(LT_SIP)));
    assert(log_parse_topics("none", &m) && m == 0);
    m = 7;
    assert(!log_parse_topics("ai,bogus", &m) && m == 7);
    assert(!log_parse_topics("", &m) && m == 7);
    assert(!log_parse_topics("averyveryverylongtopicname", &m));
}

static void test_log_rate_limit(void) {
    log_rl_t rl = {0};
    uint32_t sup = 99;
    assert(log_rl_allow(&rl, 1000, 500, &sup) && sup == 0);
    assert(!log_rl_allow(&rl, 1200, 500, &sup));
    assert(!log_rl_allow(&rl, 1400, 500, &sup));
    assert(log_rl_allow(&rl, 1500, 500, &sup) && sup == 2);
    assert(!log_rl_allow(&rl, 1600, 500, &sup));
    assert(log_rl_allow(&rl, 2100, 500, &sup) && sup == 1);
    assert(log_rl_for("api.telegram.org") == log_rl_for("api.telegram.org"));
}

static void test_log_levels_topics_scrub_recorder(void) {
    char out[4096];
    FILE *f = tmpfile();
    assert(f);
    log_set_sink(f);
    log_enable_ring(true);
    log_configure(LOG_INFO, LOG_TOPICS_ALL);
    log_add_secret("sk-1234567890abcdef");
    log_add_secret("short"); /* too short: ignored */

    /* console: INFO and up; DEBUG only in the recorder */
    LOGI(LT_CALL, "key=%s end", "sk-1234567890abcdef");
    LOGD(LT_AI, "debug-ai quiet");
    LOGD(LT_WIRE, "wire-line");
    LOGW(LT_SIP, "this is short");
    take_output(f, out, sizeof(out));
    assert(strstr(out, "I call: key=*** end"));
    assert(!strstr(out, "sk-1234567890abcdef"));
    assert(!strstr(out, "debug-ai"));
    assert(strstr(out, "W sip: this is short"));
    assert(out[0] == '[');

    char tail[4096];
    log_recorder_tail(tail, sizeof(tail));
    assert(strstr(tail, "debug-ai quiet"));           /* recorder keeps DEBUG */
    assert(!strstr(tail, "wire-line"));               /* ...but never the opt-in topics */
    assert(!strstr(tail, "sk-1234567890abcdef"));

    /* mark: only lines after it */
    log_recorder_mark();
    LOGI(LT_CALL, "after-mark");
    take_output(f, out, sizeof(out));
    log_recorder_tail(tail, sizeof(tail));
    assert(strstr(tail, "after-mark") && !strstr(tail, "debug-ai quiet"));

    /* quiet console still records */
    log_configure(LOG_WARN, LOG_TOPICS_ALL);
    LOGI(LT_CALL, "info-while-quiet");
    take_output(f, out, sizeof(out));
    assert(out[0] == '\0');
    log_recorder_tail(tail, sizeof(tail));
    assert(strstr(tail, "info-while-quiet"));

    /* debug level: only the chosen topics reach the console */
    log_configure(LOG_DEBUG, LOG_BIT(LT_AI));
    LOGD(LT_SIP, "sip-debug");
    LOGD(LT_AI, "ai-debug");
    take_output(f, out, sizeof(out));
    assert(strstr(out, "ai-debug") && !strstr(out, "sip-debug"));
    log_configure(LOG_DEBUG, LOG_TOPICS_ALL | LOG_BIT(LT_WIRE));
    LOGD(LT_WIRE, "wire-on");
    take_output(f, out, sizeof(out));
    assert(strstr(out, "wire-on"));

    /* rate-limited line shows the suppressed count */
    log_configure(LOG_INFO, LOG_TOPICS_ALL);
    log_rl_t rl = {0};
    for (int i = 0; i < 4; i++) LOG_RL(LOG_WARN, &rl, 3600000, LT_NET, "flappy");
    take_output(f, out, sizeof(out));
    assert(strstr(out, "flappy") && !strstr(out, "suppressed"));
    rl.next_ms = 0; /* interval over */
    LOG_RL(LOG_WARN, &rl, 3600000, LT_NET, "flappy");
    take_output(f, out, sizeof(out));
    assert(strstr(out, "flappy (+3 suppressed)"));

    /* recorder dump prints markers when the console is not at DEBUG */
    log_recorder_mark();
    LOGD(LT_AI, "dump-me");
    take_output(f, out, sizeof(out));
    log_recorder_dump(2048);
    take_output(f, out, sizeof(out));
    assert(strstr(out, "--- recorder") && strstr(out, "dump-me") && strstr(out, "--- end recorder ---"));

    /* wrap: far more than 32 KB written, tail still starts on a whole line */
    log_recorder_mark();
    for (int i = 0; i < 1500; i++) LOGI(LT_CALL, "filler line number %d padding padding padding", i);
    take_output(f, out, sizeof(out));
    char small[200];
    size_t n = log_recorder_tail(small, sizeof(small));
    assert(n > 0 && n < sizeof(small) && small[0] == '[' && small[n - 1] == '\n');
    assert(strstr(small, "filler line number 1499"));
    char *big = malloc(40000);
    assert(big);
    n = log_dump_ring(big, 40000);
    assert(n > 20000 && n <= 32768 && big[0] == '[');
    free(big);

    log_set_sink(NULL);
    fclose(f);
    log_enable_ring(false);
    log_configure(LOG_INFO, LOG_TOPICS_ALL);
}

static void test_mask_number(void) {
    char o[32];
    log_mask_number("+919876543210", o, sizeof(o));
    assert(strcmp(o, "+*********210") == 0);
    log_mask_number("anonymous", o, sizeof(o));
    assert(strcmp(o, "anonymous") == 0);
    log_mask_number("1234", o, sizeof(o));
    assert(strcmp(o, "1234") == 0);
    log_mask_number("", o, sizeof(o));
    assert(o[0] == '\0');
    log_mask_number("+919876543210", o, 4);
    assert(strlen(o) == 3);

    const char *num = "+919876543210";
    char buf[32];
    assert(strcmp(log_number(num, buf, sizeof(buf)), "+*********210") == 0);
    log_configure(LOG_INFO, LOG_TOPICS_ALL | LOG_BIT(LT_PII));
    assert(log_number(num, buf, sizeof(buf)) == num);
    log_configure(LOG_INFO, LOG_TOPICS_ALL);
}

static void test_stats_summary(void) {
    call_stats_t s;
    stats_init(&s);
    s.cpu_start_ms = 1000;
    str_lcpy(s.end, "completed", sizeof(s.end));
    str_lcpy(s.cat, "spam", sizeof(s.cat));
    str_lcpy(s.from, "*******210", sizeof(s.from));
    str_lcpy(s.codec, "PCMU", sizeof(s.codec));
    str_lcpy(s.ai, "openai", sizeof(s.ai));
    stats_note_conn(&s, 1840, true);
    s.answer_lag_ms = 40;
    stats_note_reply(&s, 2300);
    stats_note_reply(&s, 1200);
    stats_note_stall(&s, 410);
    stats_note_stall(&s, 150);
    s.rtp_rx = 2110; s.rtp_tx = 2115; s.rtp_lost = 4;
    s.aimsg_n = 812; s.aimsg_max_ms = 35; s.aisend_max_ms = 12;
    s.tg_calls = 4; s.tg_errors = 0; s.tg_max_ms = 900;
    stats_finalize(&s, 42300, 1000 + 15651);
    assert(s.cpu_pct == 37);

    char line[512];
    size_t n = stats_format_summary(&s, line, sizeof(line));
    const char *want =
        "CALL end=completed dur=42.3s cat=spam from=*******210 codec=PCMU ai=openai conn=1840ms@ring "
        "answerlag=40ms first=2300ms replies=2 lat=1750/2300ms stall=2/410ms cpu=37% rtp=2110/2115/4 "
        "aimsg=812/35ms aisend=12ms tg=4/0/900ms";
    assert(strcmp(line, want) == 0 && n == strlen(want));

    char tiny[20];
    n = stats_format_summary(&s, tiny, sizeof(tiny));
    assert(n == sizeof(tiny) - 1 && strlen(tiny) == n);

    call_stats_t z;
    stats_init(&z);
    stats_finalize(&z, 500, 0);
    stats_format_summary(&z, line, sizeof(line));
    assert(strstr(line, "conn=- answerlag=- first=- replies=0 lat=- stall=0/0ms cpu=- "));

    assert(!stats_is_flagged(&z, false));
    assert(stats_is_flagged(&z, true));
    call_stats_t f = z;
    f.lat_max_ms = STATS_REPLY_WARN_MS + 1;
    assert(stats_is_flagged(&f, false));
    f = z; f.stall_max_ms = STATS_STALL_FLAG_MS + 1;
    assert(stats_is_flagged(&f, false));
    f = z; f.conn_ms = STATS_CONN_WARN_MS + 1;
    assert(stats_is_flagged(&f, false));
}

static void test_rtp_sequence_tracking(void) {
    sip_rtp_stats_t st = {0};
    sip_rtp_note_seq(&st, 65534);
    sip_rtp_note_seq(&st, 65535);
    sip_rtp_note_seq(&st, 0); /* wraps cleanly */
    sip_rtp_note_seq(&st, 1);
    assert(st.rx == 4 && st.lost == 0);
    sip_rtp_note_seq(&st, 4); /* 2 and 3 missing */
    assert(st.rx == 5 && st.lost == 2);
    sip_rtp_note_seq(&st, 3); /* 3 turns up late */
    assert(st.rx == 6 && st.lost == 1);
    sip_rtp_note_seq(&st, 4); /* duplicate */
    assert(st.rx == 6 && st.lost == 1);
}

static void test_config_log_keys(void) {
    char path[] = "/tmp/screener-test-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    const char *conf =
        "PROVIDER=openai\n"
        "OWNER_NAME=\n"           /* known key, empty value: not "unknown" */
        "LOG_LEVEL=debug\n"
        "LOG_TOPICS=ai,perf\n"
        "ALERT_SIP_AFTER=120\n"
        "HEARTBEAT_URL=https://example.invalid/x\n"
        "FOO_BAR=secretvalue\n"
        "PYTHON_ONLY=1\n";
    assert(write(fd, conf, strlen(conf)) == (ssize_t)strlen(conf));
    close(fd);

    screener_config_t cfg;
    config_load(&cfg, path);
    assert(strcmp(cfg.log_level, "debug") == 0);
    assert(strcmp(cfg.log_topics, "ai,perf") == 0);
    assert(cfg.alert_sip_after_s == 120);
    assert(strcmp(cfg.heartbeat_url, "https://example.invalid/x") == 0);
    assert(strcmp(cfg.heartbeat_name, "airfiber-screener") == 0);
    assert(cfg.unknown_keys == 2);
    assert(strcmp(cfg.first_unknown, "FOO_BAR") == 0);
    config_free(&cfg);
    unlink(path);
}

/* ---- AI provider fallback ---- */

static void test_failover_breaker(void) {
    failover_t f;
    failover_init(&f);
    assert(failover_primary_ok(&f, 1000));
    assert(!failover_clear(&f)); /* nothing to clear */

    const uint64_t three_h = 3ULL * 3600 * 1000;
    assert(failover_trip(&f, 1000, three_h));        /* first trip is news */
    assert(!failover_primary_ok(&f, 1000 + three_h - 1));
    assert(failover_primary_ok(&f, 1000 + three_h)); /* cool-down over: try the main provider again */

    assert(!failover_trip(&f, 5000 + three_h, three_h)); /* a failed retry is not news, but restarts the wait */
    assert(!failover_primary_ok(&f, 5000 + three_h + 1));
    assert(failover_primary_ok(&f, 5000 + 2 * three_h));

    assert(failover_clear(&f)); /* the main provider worked: "it's back" */
    assert(failover_primary_ok(&f, 0));
    assert(!failover_clear(&f));
}

static void test_failover_text_classifier(void) {
    /* refusals: quota, billing, keys, permission, policy close */
    assert(failover_is_rejection_text("You exceeded your current quota, please check your plan"));
    assert(failover_is_rejection_text("closed during setup (code=1011 reason=Resource has been exhausted: RESOURCE_EXHAUSTED)"));
    assert(failover_is_rejection_text("insufficient_quota"));
    assert(failover_is_rejection_text("Incorrect API key provided"));
    assert(failover_is_rejection_text("closed during setup (code=1008 reason=)"));
    assert(failover_is_rejection_text("PERMISSION_DENIED"));
    /* hiccups must not trip the 3 hour breaker */
    assert(!failover_is_rejection_text("closed during setup (code=1011 reason=Internal error)"));
    assert(!failover_is_rejection_text("closed during setup (code=1001 reason=going away)"));
    assert(!failover_is_rejection_text("closed during setup (code=0 reason=)"));
    assert(!failover_is_rejection_text("AI WebSocket closed"));
    assert(!failover_is_rejection_text("Gemini requested reconnection"));
    assert(!failover_is_rejection_text(""));
    assert(!failover_is_rejection_text(NULL));
    /* transient timeouts say "exceeded" too, but are not a refusal */
    assert(!failover_is_rejection_text("deadline exceeded"));
    assert(!failover_is_rejection_text("Timeout exceeded while waiting for the model"));
    assert(failover_is_rejection_text("You exceeded your current quota"));
}

static void test_failover_retry_needs_first_audio(void) {
    const uint64_t cd = 180ULL * 60000ULL;
    failover_t f;
    failover_init(&f);
    assert(failover_trip(&f, 1000, cd)); /* quota ran out: the owner got "refused" */

    /* cool-down over, the retry connects, then the provider refuses the first request */
    uint64_t t_retry = 1000 + cd;
    assert(failover_primary_ok(&f, t_retry));
    assert(failover_primary_connected(&f));       /* the call is on probation ... */
    assert(f.tripped);                            /* ... and connecting alone must not clear the breaker */
    assert(!failover_trip(&f, t_retry + 2000, cd)); /* late refusal: not a new trip, so no alert */
    assert(f.tripped && f.retry_at_ms == t_retry + 2000 + cd); /* full new cool-down */
    assert(!failover_primary_ok(&f, t_retry + 2000 + cd - 1));

    /* next retry connects and does speak: now it is back, once */
    uint64_t t2 = t_retry + 2000 + cd;
    assert(failover_primary_ok(&f, t2));
    assert(failover_primary_connected(&f));
    assert(failover_primary_spoke(&f));
    assert(!f.tripped);
    assert(!failover_primary_spoke(&f));          /* a healthy provider is not news on every call */
    assert(!failover_primary_connected(&f));      /* not tripped: no probation */
}

static void test_failover_post_call_decision(void) {
    /* normal call: only a refusal-like message, and only before the provider spoke */
    assert(failover_should_trip_after_call(false, true, false, "insufficient_quota"));
    assert(!failover_should_trip_after_call(false, true, false, "AI WebSocket closed"));
    assert(!failover_should_trip_after_call(false, true, false, ""));
    assert(!failover_should_trip_after_call(false, true, true, "insufficient_quota")); /* it spoke first */
    assert(!failover_should_trip_after_call(false, false, false, "insufficient_quota")); /* no error */
    /* retry of a tripped provider: any error before it spoke renews the cool-down, wording unknown or not */
    assert(failover_should_trip_after_call(true, true, false, "some wording we never saw"));
    assert(failover_should_trip_after_call(true, true, false, ""));
    assert(!failover_should_trip_after_call(true, true, true, "some wording we never saw")); /* it did speak */
    assert(!failover_should_trip_after_call(true, false, false, "")); /* caller hung up quietly */
}

static void test_openai_failure_text(void) {
    const char *js = "{\"response\":{\"status\":\"failed\",\"status_details\":{\"type\":\"failed\","
                     "\"error\":{\"type\":\"insufficient_quota\",\"code\":\"insufficient_quota\"}}}}";
    jval_t *doc = json_parse(js, strlen(js));
    assert(doc);
    char why[160];
    ai_openai_failure_text(json_get(doc, "response"), why, sizeof(why));
    assert(failover_is_rejection_text(why)); /* the breaker can tell this is a refusal */
    json_free(doc);

    const char *plain = "{\"response\":{\"status\":\"failed\"}}";
    doc = json_parse(plain, strlen(plain));
    ai_openai_failure_text(json_get(doc, "response"), why, sizeof(why));
    assert(strstr(why, "OpenAI response failed") && !failover_is_rejection_text(why));
    json_free(doc);
    ai_openai_failure_text(NULL, why, sizeof(why)); /* never crashes on a malformed reply */
    assert(strstr(why, "OpenAI response failed"));
}

static void test_failover_http_status(void) {
    assert(failover_http_is_rejection(401));
    assert(failover_http_is_rejection(403));
    assert(failover_http_is_rejection(429));
    assert(failover_http_is_rejection(400));
    assert(failover_http_is_rejection(404));
    assert(!failover_http_is_rejection(408)); /* request timeout, 409 conflict, 499 client closed: try again */
    assert(!failover_http_is_rejection(409));
    assert(!failover_http_is_rejection(499));
    assert(!failover_http_is_rejection(500));
    assert(!failover_http_is_rejection(503));
    assert(!failover_http_is_rejection(101));
    assert(!failover_http_is_rejection(0));
}

static void test_sip_register_own_expires(void) {
    /* Shape of a real answer: a phone app's push binding comes FIRST with a ~day-long expiry,
     * ours second with the 300 s we asked for. Reading the first one was the bug. */
    const char *two =
        "SIP/2.0 200 OK\r\n"
        "Contact: <sip:+910000000000@192.168.31.10:5061;pn-provider=apns;transport=tls>"
        ";+sip.instance=\"<00000000-0000-1000-8000-AAAAAAAAAAAA>\";reg-id=1;video;q=0.5;expires=76067\r\n"
        "Contact: <sip:+910000000000@192.168.31.252:33940;transport=TLS;ob>"
        ";+sip.instance=\"<00000000-0000-1000-8000-000000000001>\";reg-id=1;expires=300\r\n"
        "CSeq: 2 REGISTER\r\n";
    assert(sip_register_own_expires(two, "192.168.31.252", 33940) == 300);
    assert(sip_register_own_expires(two, "192.168.31.10", 5061) == 76067);
    assert(sip_register_own_expires(two, "192.168.31.252", 3394) == -1);   /* port prefix must not match */
    assert(sip_register_own_expires(two, "192.168.31.252", 40000) == -1);  /* ours is not listed */
    assert(sip_register_own_expires("SIP/2.0 200 OK\r\nContact: <sip:x@192.168.31.252:33940;ob>\r\n",
                                    "192.168.31.252", 33940) == -2);        /* listed, no expires= */
    assert(sip_register_own_expires(NULL, "1.2.3.4", 1) == -1);

    /* Comma-joined bindings on one line: take ours, not the neighbour's. */
    const char *joined =
        "Contact: <sip:a@192.168.31.10:5061;transport=tls>;q=0.5;expires=76067, "
        "<sip:a@192.168.31.252:33940;transport=TLS;ob>;expires=300\r\n";
    assert(sip_register_own_expires(joined, "192.168.31.252", 33940) == 300);
    assert(sip_register_own_expires(joined, "192.168.31.10", 5061) == 76067);
    /* Our binding removed, junk value, mixed case, compact header name. */
    assert(sip_register_own_expires("Contact: <sip:a@192.168.31.252:33940;ob>;expires=0\r\n", "192.168.31.252", 33940) == 0);
    assert(sip_register_own_expires("Contact: <sip:a@192.168.31.252:33940;ob>;expires=abc\r\n", "192.168.31.252", 33940) == -2);
    assert(sip_register_own_expires("Contact: <sip:a@192.168.31.252:33940;ob>;EXPIRES=120\r\n", "192.168.31.252", 33940) == 120);
    assert(sip_register_own_expires("m: <sip:a@192.168.31.252:33940;ob>;expires=90\r\n", "192.168.31.252", 33940) == 90);
    /* A longer address that merely ends with ours must not match. */
    assert(sip_register_own_expires("Contact: <sip:a@192.168.31.252:33940;ob>;expires=300\r\n", "2.168.31.252", 33940) == -1);
    /* A very long Contact line must not lose a trailing expires=. */
    {
        char big[3000];
        int n = snprintf(big, sizeof(big), "Contact: <sip:a@192.168.31.252:33940;ob>;x=");
        for (int i = 0; i < 1500; i++) big[n++] = 'a';
        n += snprintf(big + n, sizeof(big) - (size_t)n, ";expires=240\r\n");
        assert(sip_register_own_expires(big, "192.168.31.252", 33940) == 240);
    }
}

static void test_sip_register_refresh_seconds(void) {
    assert(sip_register_refresh_seconds(300) == 240);                 /* what Jio grants us */
    assert(sip_register_refresh_seconds(76067) == 240); /* a day-long grant must not stretch it */
    assert(sip_register_refresh_seconds(2000000000) == 240); /* no overflow */
    assert(sip_register_refresh_seconds(120) == 96);                  /* shorter grants are respected */
    assert(sip_register_refresh_seconds(20) == 16);                   /* the old 30 s floor was past expiry */
    assert(sip_register_refresh_seconds(1) == 10 && sip_register_refresh_seconds(0) == 10 &&
           sip_register_refresh_seconds(-5) == 10);                   /* never a busy loop */
}

static void test_sip_register_reply_timeout(void) {
    const uint64_t T = SIP_REGISTER_REPLY_TIMEOUT_MS;
    assert(!sip_register_reply_overdue(false, 0, 10 * T, true));          /* nothing outstanding */
    assert(!sip_register_reply_overdue(true, 1000, 1000 + T - 1, true));  /* still within the window */
    assert(sip_register_reply_overdue(true, 1000, 1000 + T, true));       /* answer is overdue */
    assert(!sip_register_reply_overdue(true, 1000, 1000 + 10 * T, false)); /* never cut a live call */
    assert(!sip_register_reply_overdue(true, 5000, 1000, true));          /* clock went backwards */
}

static void test_config_drive_key_and_file_mode(void) {
    char path[] = "/tmp/screener-dk-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    const char *conf =
        "PROVIDER=gemini\nGEMINI_API_KEY=k\nTELEGRAM_TOKEN=t\nTELEGRAM_CHAT_ID=1\n"
        "SIP_IDENTITY=sip:x@y\nSIP_REGISTRAR=sip:y\nSIP_USERNAME=u\nSIP_PASSWORD=p\n"
        "DRIVE_WEBHOOK_URL=https://script.google.com/macros/s/x/exec\n";
    assert(write(fd, conf, strlen(conf)) == (ssize_t)strlen(conf));
    close(fd);

    char err[200];
    screener_config_t cfg;
    chmod(path, 0644);
    config_load(&cfg, path);
    assert(cfg.loose_file_mode);
    assert(!config_validate(&cfg, MODE_RUN, err, sizeof(err)) && strstr(err, "DRIVE_KEY"));
    str_lcpy(cfg.drive_key, "short", sizeof(cfg.drive_key));
    assert(!config_validate(&cfg, MODE_RUN, err, sizeof(err)) && strstr(err, "DRIVE_KEY"));
    str_lcpy(cfg.drive_key, "0123456789abcdef", sizeof(cfg.drive_key));
    assert(config_validate(&cfg, MODE_RUN, err, sizeof(err)));
    config_free(&cfg);

    chmod(path, 0600);
    config_load(&cfg, path);
    assert(!cfg.loose_file_mode);
    config_free(&cfg);
    unlink(path);
}

static void test_config_fallback_and_greetings(void) {
    char path[] = "/tmp/screener-fb-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    const char *conf =
        "PROVIDER=gemini\n"
        "FALLBACK_PROVIDER=openai\n"
        "FALLBACK_RETRY_MINUTES=90\n"
        "GREETING=/a/default.wav\n"
        "GREETING_OPENAI=/a/openai.wav\n";
    assert(write(fd, conf, strlen(conf)) == (ssize_t)strlen(conf));
    close(fd);

    screener_config_t cfg;
    config_load(&cfg, path);
    assert(strcmp(cfg.fallback_provider, "openai") == 0);
    assert(cfg.fallback_retry_min == 90);
    assert(strcmp(cfg.greeting_openai, "/a/openai.wav") == 0);
    assert(cfg.greeting_gemini[0] == '\0' && strcmp(cfg.greeting, "/a/default.wav") == 0);
    assert(cfg.unknown_keys == 0);

    char err[160];
    screener_config_t d;
    config_init_defaults(&d);
    assert(d.fallback_provider[0] == '\0' && d.fallback_retry_min == 180); /* default: off, 3 hours */

    str_lcpy(cfg.fallback_provider, "gemini", sizeof(cfg.fallback_provider)); /* same as PROVIDER */
    assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "other provider"));
    str_lcpy(cfg.fallback_provider, "claude", sizeof(cfg.fallback_provider));
    assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "gemini, openai or empty"));
    str_lcpy(cfg.fallback_provider, "openai", sizeof(cfg.fallback_provider));
    cfg.fallback_retry_min = 0;
    assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "FALLBACK_RETRY_MINUTES"));
    cfg.fallback_retry_min = 180;
    assert(config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)));

    /* a run needs the fallback's key too */
    str_lcpy(cfg.sip_identity, "i", sizeof(cfg.sip_identity));
    str_lcpy(cfg.sip_registrar, "r", sizeof(cfg.sip_registrar));
    str_lcpy(cfg.sip_username, "u", sizeof(cfg.sip_username));
    str_lcpy(cfg.sip_password, "p", sizeof(cfg.sip_password));
    str_lcpy(cfg.gemini_api_key, "gk", sizeof(cfg.gemini_api_key));
    str_lcpy(cfg.telegram_token, "t", sizeof(cfg.telegram_token));
    cfg.telegram_chat_id = 1;
    assert(!config_validate(&cfg, MODE_RUN, err, sizeof(err)) && strstr(err, "API key"));
    str_lcpy(cfg.openai_api_key, "ok", sizeof(cfg.openai_api_key));
    assert(config_validate(&cfg, MODE_RUN, err, sizeof(err)));

    /* the setup message follows the provider asked for, not cfg.provider */
    config_init_defaults(&d);
    assert(config_render_prompt(&d, "p"));
    strbuf_t sb;
    strbuf_init(&sb, 1024);
    assert(ai_build_setup_json_for(&d, "openai", &sb));
    assert(strstr(sb.data, "session.update") != NULL && strcmp(d.provider, "gemini") == 0);
    assert(strstr(sb.data, d.openai_model) != NULL && strstr(sb.data, d.openai_voice) != NULL);
    assert(strstr(sb.data, d.gemini_model) == NULL);
    sb.len = 0;
    sb.data[0] = '\0';
    assert(ai_build_setup_json_for(&d, "gemini", &sb));
    assert(strstr(sb.data, "\"setup\"") != NULL);
    assert(strstr(sb.data, d.gemini_model) != NULL && strstr(sb.data, d.openai_model) == NULL);
    strbuf_free(&sb);
    config_free(&d);
    config_free(&cfg);
    unlink(path);
}

/* ---- health / alerts ---- */

static void test_health_file_and_verdicts(void) {
    char path[] = "/tmp/screener-health-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);

    health_file_t w = {0};
    w.pid = (long)getpid();
    w.ts = 1000;
    w.start_ts = 400;
    strcpy(w.state, "running");
    strcpy(w.sip, "registered");
    w.sip_since = 500;
    strcpy(w.last_call_end, "completed");
    assert(health_write(path, &w));
    health_file_t r;
    assert(health_read(path, &r));
    assert(r.pid == w.pid && r.ts == 1000 && r.start_ts == 400 && r.sip_since == 500);
    assert(strcmp(r.state, "running") == 0 && strcmp(r.sip, "registered") == 0);
    assert(strcmp(r.last_call_end, "completed") == 0);
    assert(!health_read("/tmp/definitely-not-there-screener", &r));

    /* the usual end reason is 24 characters long and must survive the round trip */
    strcpy(w.last_call_end, "caller_or_control_hangup");
    assert(health_write(path, &w));
    assert(health_read(path, &r) && strcmp(r.last_call_end, "caller_or_control_hangup") == 0);

    /* readable by the cron job even if it runs as another user, and no temp file left behind */
    struct stat sb;
    assert(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0644);
    DIR *dir = opendir("/tmp");
    assert(dir);
    const char *base = strrchr(path, '/') + 1;
    size_t blen = strlen(base);
    for (struct dirent *de; (de = readdir(dir)) != NULL;)
        assert(!(strncmp(de->d_name, base, blen) == 0 && de->d_name[blen] == '.'));
    closedir(dir);
    unlink(path);

    /* the watchdog answers 200 even when it refuses us */
    char why[48];
    assert(health_reply_accepted("{\"ok\":true}", why, sizeof(why)));
    assert(!health_reply_accepted("{\"ok\":false,\"error\":\"forbidden\"}", why, sizeof(why)) && strcmp(why, "forbidden") == 0);
    assert(!health_reply_accepted("<html>sign in</html>", why, sizeof(why)) && why[0] == '\0');
    assert(!health_reply_accepted("", why, sizeof(why)));
    assert(!health_reply_accepted(NULL, why, sizeof(why)));

    long t1 = health_now_s();
    assert(t1 > 0);
    assert(health_now_s() >= t1);

    char d[160];
    assert(health_judge(&w, true, true, 1010, d, sizeof(d)) == HEALTH_OK);
    assert(health_judge(&w, false, false, 1010, d, sizeof(d)) == HEALTH_SERVICE_DOWN);
    assert(health_judge(&w, true, false, 1010, d, sizeof(d)) == HEALTH_SERVICE_DOWN);
    assert(strstr(d, "crashed"));
    health_file_t stopped = w;
    strcpy(stopped.state, "stopped");
    assert(health_judge(&stopped, true, true, 1010, d, sizeof(d)) == HEALTH_SERVICE_DOWN);
    assert(strstr(d, "stopped"));
    assert(health_judge(&w, true, true, 1000 + HEALTH_STALE_SECS + 1, d, sizeof(d)) == HEALTH_SERVICE_HUNG);

    health_file_t nosip = w;
    strcpy(nosip.sip, "unregistered");
    nosip.sip_since = 1000;
    nosip.ts = 1000 + HEALTH_SIP_GRACE_SECS - 1;
    assert(health_judge(&nosip, true, true, 1000 + HEALTH_SIP_GRACE_SECS - 1, d, sizeof(d)) == HEALTH_OK); /* grace */
    nosip.ts = 1300;
    assert(health_judge(&nosip, true, true, 1000 + 300, d, sizeof(d)) == HEALTH_SIP_DOWN);
    assert(strstr(d, "5 min"));

    /* a file that survived a reboot (the clock restarted) and whose pid was reused is not a live service */
    health_file_t old = w;
    old.ts = 90000;
    old.sip_since = 89000;
    assert(health_judge(&old, true, true, 600, d, sizeof(d)) == HEALTH_SERVICE_DOWN);
    assert(strstr(d, "restart"));
    old = w;
    old.sip_since = 700; /* only the SIP timestamp is from before the restart */
    assert(health_judge(&old, true, true, 1010, d, sizeof(d)) == HEALTH_OK); /* sanity: 700 < now */
    old.sip_since = 5000;
    assert(health_judge(&old, true, true, 1010, d, sizeof(d)) == HEALTH_SERVICE_DOWN);

    assert(health_pid_alive((long)getpid()));
    assert(!health_pid_alive(0));

    char body[640];
    size_t n = health_build_payload(body, sizeof(body), "mi3c", "k3y", HEALTH_SIP_DOWN, "quote \" test", &nosip, 1500);
    assert(n > 0 && n == strlen(body));
    jval_t *doc = json_parse(body, n);
    assert(doc);
    assert(strcmp(json_get_str(doc, "status"), "sip_down") == 0);
    assert(strcmp(json_get_str(doc, "key"), "k3y") == 0);
    assert(strcmp(json_get_str(doc, "name"), "mi3c") == 0);
    assert(strcmp(json_get_str(doc, "detail"), "quote \" test") == 0);
    assert(json_get_int64(doc, "uptime_s", -1) == 1100);
    json_free(doc);
    assert(health_build_payload(body, 10, "n", "k", HEALTH_OK, "x", &w, 1) == 0); /* too small */
}

static void test_sip_watch(void) {
    sip_watch_t w;
    uint64_t out = 0;
    sip_watch_init(&w, 1000);
    /* registers quickly: no alert, nothing to recover */
    assert(sip_watch_update(&w, true, 2000, 300000, &out) == SIPW_NONE);

    /* goes down, alert only after the threshold, only once */
    assert(sip_watch_update(&w, false, 10000, 300000, &out) == SIPW_NONE);
    assert(sip_watch_update(&w, false, 200000, 300000, &out) == SIPW_NONE);
    assert(sip_watch_update(&w, false, 310000, 300000, &out) == SIPW_LOST && out == 300000);
    assert(sip_watch_update(&w, false, 400000, 300000, &out) == SIPW_NONE);
    /* back: one recovery message with the outage length */
    assert(sip_watch_update(&w, true, 700000, 300000, &out) == SIPW_RECOVERED && out == 690000);
    assert(sip_watch_update(&w, true, 710000, 300000, &out) == SIPW_NONE);

    /* a short blip never alerts or "recovers" */
    assert(sip_watch_update(&w, false, 800000, 300000, &out) == SIPW_NONE);
    assert(sip_watch_update(&w, true, 830000, 300000, &out) == SIPW_NONE);

    /* never registers at all: alerted from start-up */
    sip_watch_init(&w, 0);
    assert(sip_watch_update(&w, false, 299999, 300000, &out) == SIPW_NONE);
    assert(sip_watch_update(&w, false, 300000, 300000, &out) == SIPW_LOST);

    /* alerts off */
    sip_watch_init(&w, 0);
    assert(sip_watch_update(&w, false, 99999999, 0, &out) == SIPW_NONE);
}

/* ---- handoff: state machine and the second SIP leg ---- */

static void test_handoff_state_machine(void) {
    int16_t tone[160];
    handoff_ringback(0, tone);
    assert(tone[0] == 0 && tone[5] == 2500 && tone[15] == -2500);
    handoff_ringback(1000, tone); /* the quiet part of the cadence */
    for (int i = 0; i < 160; i++) assert(tone[i] == 0);

    handoff_t h;
    handoff_init(&h, false);
    assert(!handoff_request_auto(&h));
    handoff_request_button(&h);
    assert(handoff_step(&h, SIP_DIAL_IDLE, 0, 1800) == HANDOFF_ACT_NONE); /* disabled: nothing happens */

    handoff_init(&h, true);
    assert(handoff_request_auto(&h));
    assert(handoff_step(&h, SIP_DIAL_IDLE, 1000, 1800) == HANDOFF_ACT_DIAL);
    handoff_dialled(&h, true, 1000, 15);
    assert(h.state == HANDOFF_RINGING);
    assert(handoff_request_auto(&h)); /* already ringing */
    assert(handoff_step(&h, SIP_DIAL_CALLING, 15999, 1800) == HANDOFF_ACT_NONE);
    assert(handoff_step(&h, SIP_DIAL_CALLING, 16000, 1800) == HANDOFF_ACT_GIVE_UP);
    assert(!handoff_request_auto(&h)); /* the AI gets one attempt per call */
    handoff_request_button(&h);        /* the owner may still take it */
    assert(handoff_step(&h, SIP_DIAL_IDLE, 20000, 1800) == HANDOFF_ACT_DIAL);
    handoff_dialled(&h, true, 20000, 15);
    assert(handoff_step(&h, SIP_DIAL_ANSWERED, 21000, 1800) == HANDOFF_ACT_BRIDGE);
    assert(handoff_step(&h, SIP_DIAL_ANSWERED, 22000, 1800) == HANDOFF_ACT_NONE);
    handoff_request_button(&h);
    assert(handoff_step(&h, SIP_DIAL_ANSWERED, 23000, 1800) == HANDOFF_ACT_NONE);
    assert(handoff_step(&h, SIP_DIAL_ENDED, 24000, 1800) == HANDOFF_ACT_END);

    /* declined, and the bridged-call cap */
    handoff_init(&h, true);
    handoff_request_button(&h);
    assert(handoff_step(&h, SIP_DIAL_IDLE, 0, 30) == HANDOFF_ACT_DIAL);
    handoff_dialled(&h, true, 0, 15);
    assert(handoff_step(&h, SIP_DIAL_FAILED, 100, 30) == HANDOFF_ACT_GIVE_UP);
    handoff_request_button(&h);
    assert(handoff_step(&h, SIP_DIAL_FAILED, 200, 30) == HANDOFF_ACT_DIAL);
    handoff_dialled(&h, false, 200, 15); /* could not be started */
    assert(h.state == HANDOFF_IDLE);
    handoff_request_button(&h);
    assert(handoff_step(&h, SIP_DIAL_IDLE, 300, 30) == HANDOFF_ACT_DIAL);
    handoff_dialled(&h, true, 300, 15);
    assert(handoff_step(&h, SIP_DIAL_ANSWERED, 400, 30) == HANDOFF_ACT_BRIDGE);
    assert(handoff_step(&h, SIP_DIAL_ANSWERED, 30400, 30) == HANDOFF_ACT_END);
}

typedef struct {
    char msg[32][4096];
    int n;
} tx_log_t;

static bool tx_down; /* simulate a dead connection */

static bool tx_record(void *ud, const char *msg, size_t len) {
    tx_log_t *t = ud;
    if (tx_down) return false;
    assert(t->n < 32 && len < sizeof(t->msg[0]));
    memcpy(t->msg[t->n], msg, len);
    t->msg[t->n][len] = '\0';
    t->n++;
    return true;
}

/* The one sent message starting with `method `, searched from the newest. */
static const char *tx_last(const tx_log_t *t, const char *method) {
    size_t n = strlen(method);
    for (int i = t->n - 1; i >= 0; i--) {
        if (strncmp(t->msg[i], method, n) == 0 && t->msg[i][n] == ' ') return t->msg[i];
    }
    return NULL;
}

static void header_of(const char *msg, const char *name, char *out, size_t cap) {
    char key[64];
    snprintf(key, sizeof(key), "\r\n%s: ", name);
    const char *p = strstr(msg, key);
    assert(p != NULL);
    p += strlen(key);
    size_t n = strcspn(p, "\r\n");
    assert(n < cap);
    memcpy(out, p, n);
    out[n] = '\0';
}

/* A response to the INVITE `inv` as the Jio side would send it. */
static void feed_response(sip_ctx_t *sip, const char *inv, const char *status, const char *extra, const char *sdp) {
    char via[256], from[320], to[320], cid[128], cseq[64], msg[2048];
    header_of(inv, "Via", via, sizeof(via));
    header_of(inv, "From", from, sizeof(from));
    header_of(inv, "To", to, sizeof(to));
    header_of(inv, "Call-ID", cid, sizeof(cid));
    header_of(inv, "CSeq", cseq, sizeof(cseq));
    snprintf(msg, sizeof(msg),
             "SIP/2.0 %s\r\nVia: %s\r\nFrom: %s\r\nTo: %s;tag=peer1\r\nCall-ID: %s\r\nCSeq: %s\r\n%s"
             "Content-Length: %zu\r\n\r\n%s",
             status, via, from, to, cid, cseq, extra ? extra : "", sdp ? strlen(sdp) : (size_t)0, sdp ? sdp : "");
    assert(sip_feed(sip, msg) == SIP_EV_NONE);
}

static sip_event_type_t feed_peer_request(sip_ctx_t *sip, const char *inv, const char *method) {
    char from[320], to[320], cid[128], msg[1024];
    header_of(inv, "From", from, sizeof(from));
    header_of(inv, "To", to, sizeof(to));
    header_of(inv, "Call-ID", cid, sizeof(cid));
    snprintf(msg, sizeof(msg),
             "%s sip:us@10.0.0.1 SIP/2.0\r\nVia: SIP/2.0/TLS 192.168.31.1:5068;branch=z9hG4bKpeer\r\n"
             "From: %s;tag=peer1\r\nTo: %s\r\nCall-ID: %s\r\nCSeq: 7 %s\r\nContent-Length: 0\r\n\r\n",
             method, to, from, cid, method);
    return sip_feed(sip, msg);
}

static const char *ANSWER_SDP =
    "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
    "m=audio 40000 RTP/AVP 8 101\r\na=rtpmap:8 PCMA/8000\r\n";

static void test_sip_dial_leg(void) {
    screener_config_t cfg;
    config_init_defaults(&cfg);
    str_lcpy(cfg.sip_identity, "sip:+910000000000@ims.example", sizeof(cfg.sip_identity));
    str_lcpy(cfg.sip_registrar, "sip:ims.example;transport=tls", sizeof(cfg.sip_registrar));
    str_lcpy(cfg.sip_proxy, "<sip:192.168.31.1:5068>;lr", sizeof(cfg.sip_proxy));
    str_lcpy(cfg.sip_username, "user@ims.example", sizeof(cfg.sip_username));
    str_lcpy(cfg.sip_password, "secret", sizeof(cfg.sip_password));
    cfg.sip_answer_delay_ms = 0;

    static tx_log_t tx;
    tx.n = 0;
    sip_ctx_t *sip = sip_create(&cfg);
    assert(sip != NULL);
    sip_set_tx_hook(sip, tx_record, &tx);

    assert(!sip_dial(sip, "+910000000001")); /* no incoming call to hand over */

    const char *inbound_fmt =
        "INVITE sip:us@10.0.0.1 SIP/2.0\r\nVia: SIP/2.0/TLS 192.168.31.1:5068;branch=z9hG4bKin\r\n"
        "From: <sip:+919999999999@ims.example>;tag=c1\r\nTo: <sip:+910000000000@ims.example>\r\n"
        "Call-ID: inbound-1\r\nCSeq: 1 INVITE\r\nContent-Type: application/sdp\r\n\r\n%s";
    char inbound[1024];
    snprintf(inbound, sizeof(inbound), inbound_fmt, ANSWER_SDP);
    assert(sip_feed(sip, inbound) == SIP_EV_INCOMING_ANSWERED);

    assert(sip_dial(sip, "+910000000001"));
    assert(sip_dial_state(sip) == SIP_DIAL_CALLING);
    assert(!sip_dial(sip, "+910000000001")); /* one leg at a time */
    static char inv[4096];
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    assert(strncmp(inv, "INVITE sip:+910000000001@ims.example SIP/2.0\r\n", 46) == 0);
    assert(strstr(inv, "Route: <sip:192.168.31.1:5068;transport=tls;lr>\r\n"));
    assert(strstr(inv, "m=audio ") && strstr(inv, "RTP/AVP 8 0 101\r\n"));
    assert(!strstr(inv, "m=text") && !strstr(inv, "AMR"));

    /* reliable 183 with the answer: PRACK it, over the reversed Record-Route set */
    const char *rr = "Require: 100rel\r\nRSeq: 1\r\nRecord-Route: <sip:p1;lr>, <sip:p2;lr>\r\n"
                     "Contact: <sip:owner@192.168.31.1:5068;transport=tls>\r\n";
    feed_response(sip, inv, "183 Session Progress", rr, ANSWER_SDP);
    const char *prack = tx_last(&tx, "PRACK");
    assert(prack && strstr(prack, "RAck: 1 101 INVITE\r\n"));
    assert(strstr(prack, "Route: <sip:p2;lr>, <sip:p1;lr>\r\n"));
    int sent = tx.n;
    feed_response(sip, inv, "183 Session Progress", rr, ANSWER_SDP);
    assert(tx.n == sent); /* a retransmitted 183 is not acknowledged twice */
    int16_t pcm[160] = {0};
    assert(!sip_dial_send_pcm(sip, pcm)); /* no audio to the owner before the answer */

    feed_response(sip, inv, "200 OK", "Record-Route: <sip:p1;lr>, <sip:p2;lr>\r\n"
                  "Contact: <sip:owner@192.168.31.1:5068;transport=tls>\r\n"
                  "Session-Expires: 1800;refresher=uas\r\n", NULL);
    assert(sip_dial_state(sip) == SIP_DIAL_ANSWERED);
    const char *ack = tx_last(&tx, "ACK");
    assert(ack && strncmp(ack, "ACK sip:owner@192.168.31.1:5068;transport=tls SIP/2.0", 53) == 0);
    assert(strstr(ack, "Route: <sip:p2;lr>, <sip:p1;lr>\r\n") && strstr(ack, "CSeq: 101 ACK\r\n"));
    assert(sip_dial_send_pcm(sip, pcm));
    assert(!tx_last(&tx, "UPDATE")); /* never narrow the codec list */

    /* a re-INVITE on this leg is ours to accept, not a second caller to reject */
    assert(feed_peer_request(sip, inv, "INVITE") == SIP_EV_NONE);
    assert(strncmp(tx.msg[tx.n - 1], "SIP/2.0 200 OK\r\n", 16) == 0 && strstr(tx.msg[tx.n - 1], "m=audio "));
    assert(feed_peer_request(sip, inv, "BYE") == SIP_EV_NONE); /* the incoming call stays up */
    assert(sip_dial_state(sip) == SIP_DIAL_ENDED);
    assert(sip_in_call(sip));

    /* cancel before any provisional response: CANCEL waits for the first one */
    tx.n = 0;
    assert(sip_dial(sip, "+910000000001"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    sip_dial_hangup(sip);
    assert(sip_dial_state(sip) == SIP_DIAL_IDLE && !tx_last(&tx, "CANCEL"));
    feed_response(sip, inv, "100 Trying", NULL, NULL);
    const char *cancel = tx_last(&tx, "CANCEL");
    assert(cancel && strstr(cancel, "CSeq: 101 CANCEL\r\n"));
    char v1[256], v2[256];
    header_of(inv, "Via", v1, sizeof(v1));
    header_of(cancel, "Via", v2, sizeof(v2));
    assert(strcmp(v1, v2) == 0); /* same branch as the INVITE */
    assert(!sip_dial(sip, "+910000000001")); /* wait for the cancelled INVITE to finish */
    feed_response(sip, inv, "487 Request Terminated", NULL, NULL);
    assert(tx_last(&tx, "ACK") && sip_dial_state(sip) == SIP_DIAL_IDLE);

    /* answered just as we gave up: acknowledge and hang up */
    tx.n = 0;
    assert(sip_dial(sip, "+910000000001"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    feed_response(sip, inv, "180 Ringing", NULL, NULL);
    sip_dial_hangup(sip);
    feed_response(sip, inv, "200 OK", NULL, ANSWER_SDP);
    assert(tx_last(&tx, "ACK") && tx_last(&tx, "BYE"));
    assert(sip_dial_state(sip) == SIP_DIAL_IDLE);

    /* challenged once, then refused */
    tx.n = 0;
    assert(sip_dial(sip, "+910000000001"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    feed_response(sip, inv, "407 Proxy Authentication Required",
                  "Proxy-Authenticate: Digest realm=\"ims.example\", nonce=\"abc\", qop=\"auth\"\r\n", NULL);
    assert(tx_last(&tx, "ACK"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    assert(strstr(inv, "Proxy-Authorization: Digest username=\"user@ims.example\""));
    assert(strstr(inv, "CSeq: 102 INVITE\r\n"));
    feed_response(sip, inv, "486 Busy Here", NULL, NULL);
    assert(sip_dial_state(sip) == SIP_DIAL_FAILED);

    /* the connection drops: the hang-up is sent once it is back */
    tx.n = 0;
    tx_down = true;
    assert(!sip_dial(sip, "+910000000001")); /* never left: no pretending to ring */
    assert(sip_dial_state(sip) == SIP_DIAL_IDLE);
    tx_down = false;
    assert(sip_dial(sip, "+910000000001"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    feed_response(sip, inv, "180 Ringing", NULL, NULL);
    tx_down = true;
    sip_dial_hangup(sip);
    assert(!tx_last(&tx, "CANCEL"));
    tx_down = false;
    sip_dial_resend(sip);
    assert(tx_last(&tx, "CANCEL"));
    feed_response(sip, inv, "487 Request Terminated", NULL, NULL);

    tx.n = 0;
    assert(sip_dial(sip, "+910000000001"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    feed_response(sip, inv, "200 OK", NULL, ANSWER_SDP);
    assert(sip_dial_state(sip) == SIP_DIAL_ANSWERED);
    tx_down = true;
    sip_dial_hangup(sip);
    tx_down = false;
    assert(!tx_last(&tx, "BYE"));
    sip_dial_resend(sip);
    assert(tx_last(&tx, "BYE"));
    int after = tx.n;
    sip_dial_resend(sip);
    assert(tx.n == after); /* once */

    /* an earlier ring answered after we had moved on: hang that one up, keep the current one */
    static char old_inv[4096];
    str_lcpy(old_inv, inv, sizeof(old_inv));
    tx.n = 0;
    assert(sip_dial(sip, "+910000000001"));
    feed_response(sip, old_inv, "200 OK", "Contact: <sip:late@192.168.31.1:5068;transport=tls>\r\n", ANSWER_SDP);
    char old_cid[128];
    header_of(old_inv, "Call-ID", old_cid, sizeof(old_cid));
    const char *stray = tx_last(&tx, "BYE");
    assert(stray && strstr(stray, old_cid) && strstr(stray, ";tag=peer1"));
    assert(strncmp(stray, "BYE sip:late@192.168.31.1:5068;transport=tls SIP/2.0", 52) == 0);
    assert(tx_last(&tx, "ACK") && strstr(tx_last(&tx, "ACK"), old_cid));
    assert(sip_dial_state(sip) == SIP_DIAL_CALLING);
    str_lcpy(inv, tx.msg[0], sizeof(inv));
    feed_response(sip, inv, "486 Busy Here", NULL, NULL);

    /* the caller hangs up while the owner's phone rings: cancel it */
    tx.n = 0;
    assert(sip_dial(sip, "+910000000001"));
    str_lcpy(inv, tx_last(&tx, "INVITE"), sizeof(inv));
    feed_response(sip, inv, "180 Ringing", NULL, NULL);
    assert(sip_feed(sip,
                    "BYE sip:us@10.0.0.1 SIP/2.0\r\nVia: SIP/2.0/TLS 192.168.31.1:5068;branch=z9hG4bKbye\r\n"
                    "From: <sip:+919999999999@ims.example>;tag=c1\r\nTo: <sip:+910000000000@ims.example>\r\n"
                    "Call-ID: inbound-1\r\nCSeq: 2 BYE\r\nContent-Length: 0\r\n\r\n") == SIP_EV_CALL_ENDED);
    assert(tx_last(&tx, "CANCEL"));
    assert(!sip_in_call(sip));

    sip_destroy(sip);
    config_free(&cfg);
}

static void test_handoff_config_and_prompt(void) {
    screener_config_t cfg;
    char err[200];
    config_init_defaults(&cfg);
    assert(cfg.handoff_ring_seconds == 15 && cfg.handoff_max_seconds == 1800);
    str_lcpy(cfg.owner_name, "Rohan", sizeof(cfg.owner_name));
    str_lcpy(cfg.owner_nicknames, "Sunny,Ro", sizeof(cfg.owner_nicknames));

    /* no number: the prompt and the tools stay as they were */
    assert(config_render_prompt(&cfg, "Assistant of {OWNER_NAME}"));
    assert(strcmp(cfg.prompt, "Assistant of Rohan") == 0);
    strbuf_t sb;
    strbuf_init(&sb, 2048);
    for (int i = 0; i < 2; i++) {
        sb.len = 0;
        assert(ai_build_setup_json_for(&cfg, i ? "openai" : "gemini", &sb));
        assert(!strstr(sb.data, "connect_owner"));
        jval_t *j = json_parse(sb.data, sb.len);
        assert(j);
        json_free(j);
    }

    str_lcpy(cfg.handoff_number, "+910000000001", sizeof(cfg.handoff_number));
    assert(config_render_prompt(&cfg, "Assistant of {OWNER_NAME}"));
    assert(strstr(cfg.prompt, "connect_owner") && strstr(cfg.prompt, "Sunny,Ro"));
    assert(strstr(cfg.prompt, "Rohan") && !strstr(cfg.prompt, "{OWNER_"));
    for (int i = 0; i < 2; i++) {
        sb.len = 0;
        assert(ai_build_setup_json_for(&cfg, i ? "openai" : "gemini", &sb));
        jval_t *j = json_parse(sb.data, sb.len);
        assert(j);
        json_free(j);
        assert(strstr(sb.data, "\"name\":\"connect_owner\""));
        assert(!strstr(sb.data, "+910000000001")); /* the number never reaches the AI provider */
    }
    cfg.owner_nicknames[0] = '\0';
    assert(config_render_prompt(&cfg, "x"));
    assert(strstr(cfg.prompt, "connect_owner") && !strstr(cfg.prompt, "use these names"));

    assert(config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)));
    const char *bad[] = {"9000000001", "+91 90000 00001", "+1234567", "+1234567890123456", "+91abc0000001"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        str_lcpy(cfg.handoff_number, bad[i], sizeof(cfg.handoff_number));
        assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "HANDOFF_NUMBER"));
    }
    str_lcpy(cfg.handoff_number, "+910000000001", sizeof(cfg.handoff_number));
    cfg.handoff_ring_seconds = 19;
    assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "HANDOFF_RING"));
    cfg.handoff_ring_seconds = 0;
    assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "HANDOFF_RING"));
    cfg.handoff_ring_seconds = 15;
    cfg.handoff_max_seconds = 3600;
    assert(!config_validate(&cfg, MODE_DOCTOR, err, sizeof(err)) && strstr(err, "HANDOFF_MAX"));

    /* tool replies and notes are valid JSON for both providers */
    for (int openai = 0; openai < 2; openai++) {
        for (int ok = 0; ok < 2; ok++) {
            sb.len = 0;
            ai_tool_response_json(openai, "c1", "connect_owner", ok, &sb);
            jval_t *j = json_parse(sb.data, sb.len);
            assert(j);
            json_free(j);
            assert(strstr(sb.data, "note"));
        }
        sb.len = 0;
        ai_tool_response_json(openai, "c1", "classify_call", true, &sb);
        assert(!strstr(sb.data, "note"));
        sb.len = 0;
        ai_note_json(openai, "the owner \"did not\" pick up\n", &sb);
        jval_t *j = json_parse(sb.data, sb.len);
        assert(j);
        json_free(j);
    }
    strbuf_free(&sb);
    config_free(&cfg);
}

int main(void) {
    test_handoff_state_machine();
    test_sip_dial_leg();
    test_handoff_config_and_prompt();
    test_md5_and_digest();
    test_base64();
    test_json_roundtrip();
    test_g711_and_resamplers();
    test_amr_rfc4867_roundtrip();
    test_ulaw_wav_recorder();
    test_sip_and_http_helpers();
    test_ws_frame_builder();
    test_config_and_prompt();
    test_utf8_and_protocol_builders();
    test_log_parsing();
    test_log_rate_limit();
    test_log_levels_topics_scrub_recorder();
    test_mask_number();
    test_stats_summary();
    test_rtp_sequence_tracking();
    test_config_log_keys();
    test_health_file_and_verdicts();
    test_sip_watch();
    test_failover_breaker();
    test_failover_text_classifier();
    test_failover_retry_needs_first_audio();
    test_failover_http_status();
    test_failover_post_call_decision();
    test_openai_failure_text();
    test_config_fallback_and_greetings();
    test_config_drive_key_and_file_mode();
    test_sip_register_reply_timeout();
    test_sip_register_own_expires();
    test_sip_register_refresh_seconds();
    printf("All native C unit tests passed.\n");
    return 0;
}

#include "ai.h"
#include "audio.h"
#include "config.h"
#include "http.h"
#include "json.h"
#include "sip.h"
#include "util.h"
#include "ws.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int main(void) {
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
    printf("All native C unit tests passed.\n");
    return 0;
}

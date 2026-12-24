#include "ai.h"
#include "failover.h"
#include "audio.h"
#include "json.h"
#include "stats.h"
#include "ws.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ai_client {
    bool is_openai;
    ws_conn_t *ws;
    ai_callbacks_t cbs;
    void *ud;

    /* Reusable decode scratch buffer + Gemini 24k->8k residual phase bytes */
    uint8_t *scratch;
    size_t scratch_cap;
    uint8_t gem_rem[6];
    size_t gem_rem_len;

    ai_stats_t stats;

    bool responding;  /* OpenAI: a response is being generated */
    bool reply_due;   /* a note arrived during it; ask for the reply when it finishes */
};

#define CONNECT_DESCRIPTION "Ring the owner's mobile and put this caller through. Only for a genuine caller."

static void append_tools_json(strbuf_t *sb, bool openai_format, bool connect) {
    static const char *props =
        "\"category\":{\"type\":\"string\",\"enum\":[\"spam\",\"job\",\"other\"]},"
        "\"caller_name\":{\"type\":\"string\",\"description\":\"Caller's name as they said it.\"},"
        "\"company\":{\"type\":\"string\",\"description\":\"Company or organisation, if any.\"},"
        "\"role\":{\"type\":\"string\",\"description\":\"Job title or position (job calls).\"},"
        "\"purpose\":{\"type\":\"string\",\"description\":\"Why they called, in a few words.\"},"
        "\"message\":{\"type\":\"string\",\"description\":\"Message for the owner in English.\"},"
        "\"callback\":{\"type\":\"string\",\"description\":\"Callback number or time.\"},"
        "\"urgency\":{\"type\":\"string\",\"description\":\"Any deadline or urgency.\"},"
        "\"language\":{\"type\":\"string\",\"enum\":[\"english\",\"hindi\",\"hinglish\"]},"
        "\"summary\":{\"type\":\"string\",\"description\":\"One-sentence English summary.\"}";
    static const char *req = "[\"category\",\"purpose\",\"language\",\"summary\"]";

    if (openai_format) {
        strbuf_appendf(sb,
                       "[{"
                       "\"type\":\"function\",\"name\":\"classify_call\","
                       "\"description\":\"Classify the call and record details collected so far. Call again whenever you learn more.\","
                       "\"parameters\":{\"type\":\"object\",\"properties\":{%s},\"required\":%s}"
                       "},{"
                       "\"type\":\"function\",\"name\":\"end_call\","
                       "\"description\":\"End the call after speaking a polite closing.\","
                       "\"parameters\":{\"type\":\"object\",\"properties\":{\"category\":{\"type\":\"string\",\"enum\":[\"spam\",\"job\",\"other\",\"other_language\"]}},\"required\":[\"category\"]}"
                       "}",
                       props, req);
        if (connect) {
            strbuf_appendf(sb,
                           ",{\"type\":\"function\",\"name\":\"connect_owner\",\"description\":\"%s\","
                           "\"parameters\":{\"type\":\"object\",\"properties\":{\"reason\":{\"type\":\"string\"}},"
                           "\"required\":[\"reason\"]}}",
                           CONNECT_DESCRIPTION);
        }
        strbuf_append_lit(sb, "]");
    } else {
        strbuf_appendf(sb,
                       "[{\"functionDeclarations\":[{"
                       "\"name\":\"classify_call\","
                       "\"description\":\"Classify the call and record details collected so far. Call again whenever you learn more.\","
                       "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{%s},\"required\":%s}"
                       "},{"
                       "\"name\":\"end_call\","
                       "\"description\":\"End the call after speaking a polite closing.\","
                       "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"category\":{\"type\":\"STRING\",\"enum\":[\"spam\",\"job\",\"other\",\"other_language\"]}},\"required\":[\"category\"]}"
                       "}",
                       props, req);
        if (connect) {
            strbuf_appendf(sb,
                           ",{\"name\":\"connect_owner\",\"description\":\"%s\","
                           "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"reason\":{\"type\":\"STRING\"}},"
                           "\"required\":[\"reason\"]}}",
                           CONNECT_DESCRIPTION);
        }
        strbuf_append_lit(sb, "]}]");
    }
}

bool ai_build_setup_json(const screener_config_t *cfg, strbuf_t *sb) {
    return cfg && ai_build_setup_json_for(cfg, cfg->provider, sb);
}

bool ai_build_setup_json_for(const screener_config_t *cfg, const char *provider, strbuf_t *sb) {
    if (!cfg || !provider || !sb) return false;
    if (strcmp(provider, "openai") == 0) {
        strbuf_append_lit(sb, "{\"type\":\"session.update\",\"session\":{\"type\":\"realtime\",\"model\":");
        jbuf_append_str(sb, cfg->openai_model);
        strbuf_append_lit(sb, ",\"instructions\":");
        jbuf_append_str(sb, cfg->prompt ? cfg->prompt : "");
        strbuf_append_lit(sb,
                          ",\"output_modalities\":[\"audio\"],"
                          "\"audio\":{\"input\":{\"format\":{\"type\":\"audio/pcmu\"},"
                          "\"transcription\":{\"model\":\"gpt-4o-transcribe\","
                          "\"prompt\":\"Indian phone call in English, Hindi, or Hinglish. "
                          "Transcribe Hindi in Devanagari script and English in Latin script. Never use Urdu or Arabic script.\"},"
                          "\"turn_detection\":{\"type\":\"server_vad\"}},"
                          "\"output\":{\"format\":{\"type\":\"audio/pcmu\"},\"voice\":");
        jbuf_append_str(sb, cfg->openai_voice[0] ? cfg->openai_voice : "cedar");
        strbuf_append_lit(sb, "}},\"tools\":");
        append_tools_json(sb, true, cfg->handoff_number[0] != '\0');
        return strbuf_append_lit(sb, ",\"tool_choice\":\"auto\"}}");
    }

    char model_path[128];
    snprintf(model_path, sizeof(model_path), "models/%s", cfg->gemini_model);
    strbuf_append_lit(sb, "{\"setup\":{\"model\":");
    jbuf_append_str(sb, model_path);
    strbuf_append_lit(sb, ",\"generationConfig\":{\"responseModalities\":[\"AUDIO\"]");
    if (cfg->gemini_voice[0]) {
        strbuf_append_lit(sb, ",\"speechConfig\":{\"voiceConfig\":{\"prebuiltVoiceConfig\":{\"voiceName\":");
        jbuf_append_str(sb, cfg->gemini_voice);
        strbuf_append_lit(sb, "}}}");
    }
    strbuf_append_lit(sb, "},\"systemInstruction\":{\"parts\":[{\"text\":");
    jbuf_append_str(sb, cfg->prompt ? cfg->prompt : "");
    strbuf_append_lit(sb, "}]},\"inputAudioTranscription\":{},\"outputAudioTranscription\":{},\"tools\":");
    append_tools_json(sb, false, cfg->handoff_number[0] != '\0');
    return strbuf_append_lit(sb, "}}");
}

static bool valid_category(const char *cat, bool allow_other_lang) {
    if (!cat) return false;
    if (strcmp(cat, "spam") == 0 || strcmp(cat, "job") == 0 || strcmp(cat, "other") == 0) return true;
    return allow_other_lang && strcmp(cat, "other_language") == 0;
}

/* Like str_lcpy, but never leaves half a multi-byte character at the end of the copy. */
static void copy_utf8(char *dst, const char *src, size_t cap) {
    if (cap == 0) return;
    size_t n = strlen(src);
    if (n >= cap) n = utf8_clamp_end(src, cap - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool extract_classify(const jval_t *args, call_classification_t *out) {
    if (!args || args->type != JSON_OBJECT) return false;
    const char *cat = json_get_str(args, "category");
    const char *sum = json_get_str(args, "summary");
    if (!valid_category(cat, false) || !sum || !*sum) return false;

    memset(out, 0, sizeof(*out));
    str_lcpy(out->category, cat, sizeof(out->category));
    copy_utf8(out->summary, sum, sizeof(out->summary));
    const char *s;
    if ((s = json_get_str(args, "caller_name")) != NULL) copy_utf8(out->caller_name, s, sizeof(out->caller_name));
    if ((s = json_get_str(args, "company")) != NULL)     copy_utf8(out->company, s, sizeof(out->company));
    if ((s = json_get_str(args, "role")) != NULL)        copy_utf8(out->role, s, sizeof(out->role));
    if ((s = json_get_str(args, "purpose")) != NULL)     copy_utf8(out->purpose, s, sizeof(out->purpose));
    if ((s = json_get_str(args, "message")) != NULL)     copy_utf8(out->message, s, sizeof(out->message));
    if ((s = json_get_str(args, "callback")) != NULL)    copy_utf8(out->callback, s, sizeof(out->callback));
    if ((s = json_get_str(args, "urgency")) != NULL)     copy_utf8(out->urgency, s, sizeof(out->urgency));
    if ((s = json_get_str(args, "language")) != NULL)    copy_utf8(out->language, s, sizeof(out->language));
    return true;
}

static bool wait_ws_json(ws_conn_t *ws, int timeout_ms, jval_t **out_doc) {
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (1) {
        uint8_t op = 0;
        char *msg = NULL;
        size_t len = 0;
        int r = ws_poll_recv(ws, &op, &msg, &len);
        if (r < 0) return false;
        if (r > 0) {
            jval_t *doc = json_parse(msg, len);
            free(msg);
            if (doc) { *out_doc = doc; return true; }
            return false;
        }
        /*
         * Always honour the deadline. Buffered bytes may only be half a frame, so do not
         * spin on them: poll briefly (it returns at once when the socket has more data).
         */
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if (rem <= 0) return false;
        int cap = ws_has_pending(ws) ? 20 : 100;
        struct pollfd pfd = { .fd = ws_fd(ws), .events = POLLIN };
        poll(&pfd, 1, rem > cap ? cap : rem);
    }
}

ai_client_t *ai_connect(const screener_config_t *cfg, const ai_callbacks_t *cbs, void *userdata) {
    return ai_connect_as(cfg, cfg->provider, cbs, userdata, 0, NULL);
}

/*
 * Connect to `provider` ("gemini" or "openai"). budget_ms caps the whole attempt (0 = the
 * usual 15 s connect + 20 s setup). On failure *why says whether the provider turned us
 * away (HTTP 4xx, an error in its setup reply, or it closing the socket on us) or whether
 * the network just did not work.
 */
ai_client_t *ai_connect_as(const screener_config_t *cfg, const char *provider, const ai_callbacks_t *cbs,
                           void *userdata, int budget_ms, ai_fail_t *why) {
    if (why) *why = AI_FAIL_NETWORK;
    bool is_openai = strcmp(provider, "openai") == 0;
    uint64_t t_start = now_ms();
    int connect_ms = 15000, setup_ms = 20000;
    if (budget_ms > 0) {
        if (connect_ms > budget_ms) connect_ms = budget_ms;
        if (setup_ms > budget_ms) setup_ms = budget_ms;
    }
    ws_conn_t *ws = NULL;
    int http = 0;

    if (is_openai) {
        char url[384], hdr[384];
        snprintf(url, sizeof(url), "wss://api.openai.com/v1/realtime?model=%s", cfg->openai_model);
        snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s\r\n", cfg->openai_api_key);
        ws = ws_connect_status(url, hdr, connect_ms, &http);
    } else {
        char url[512];
        snprintf(url, sizeof(url),
                 "wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=%s",
                 cfg->gemini_api_key);
        ws = ws_connect_status(url, NULL, connect_ms, &http);
    }
    if (!ws) {
        /* 4xx (bad key, quota, forbidden) is the provider saying no; 5xx, 408/409/499 or nothing is a bad moment */
        if (why && failover_http_is_rejection(http)) *why = AI_FAIL_REJECTED;
        return NULL;
    }

    strbuf_t sb;
    strbuf_init(&sb, 4096);
    bool built = ai_build_setup_json_for(cfg, provider, &sb);
    bool sent = built && ws_send_text(ws, sb.data, sb.len);
    strbuf_free(&sb);
    if (!sent) { ws_close(ws); return NULL; }

    uint64_t spent = now_ms() - t_start;
    uint64_t deadline = now_ms() + (uint64_t)setup_ms;
    if (budget_ms > 0) {
        uint64_t cap = spent < (uint64_t)budget_ms ? (uint64_t)budget_ms - spent : 0;
        if ((uint64_t)setup_ms > cap) deadline = now_ms() + cap;
    }
    bool ready = false;
    bool rejected = false;
    while (now_ms() < deadline) {
        int rem = (int)(deadline - now_ms());
        jval_t *doc = NULL;
        if (!wait_ws_json(ws, rem > 0 ? rem : 1, &doc)) {
            if (ws_peer_closed(ws)) {
                /* The provider closed on us. Its reason says whether that is a refusal (quota, key) or a hiccup. */
                const char *reason = "";
                int code = ws_close_info(ws, &reason);
                char what[160];
                snprintf(what, sizeof(what), "closed during setup (code=%d reason=%s)", code, reason);
                LOGW(LT_AI, "%s %s", provider, what);
                rejected = failover_is_rejection_text(what);
            }
            break;
        }
        if (is_openai) {
            const char *t = json_get_str(doc, "type");
            if (t && strcmp(t, "session.updated") == 0) { json_free(doc); ready = true; break; }
            if (t && strcmp(t, "error") == 0) {
                const jval_t *err = json_get(doc, "error");
                const char *emsg = json_get_str(err, "message");
                LOGE(LT_AI, "OpenAI rejected session: %.200s", emsg ? emsg : "unknown");
                rejected = true;
                json_free(doc);
                break;
            }
        } else {
            if (json_get(doc, "setupComplete") != NULL) { json_free(doc); ready = true; break; }
            const jval_t *err = json_get(doc, "error");
            if (err != NULL) {
                const char *emsg = json_get_str(err, "message");
                LOGE(LT_AI, "Gemini rejected setup: %.200s", emsg ? emsg : "unknown");
                rejected = true;
                json_free(doc);
                break;
            }
        }
        json_free(doc);
    }
    if (!ready) {
        if (why && rejected) *why = AI_FAIL_REJECTED;
        ws_close(ws);
        return NULL;
    }

    ai_client_t *ai = calloc(1, sizeof(ai_client_t));
    if (!ai) { ws_close(ws); return NULL; }
    ai->is_openai = is_openai;
    ai->ws = ws;
    if (cbs) ai->cbs = *cbs;
    ai->ud = userdata;
    if (why) *why = AI_FAIL_NONE;
    return ai;
}

const char *ai_provider_name(const ai_client_t *ai) {
    return ai ? (ai->is_openai ? "openai" : "gemini") : "-";
}

int ai_fd(const ai_client_t *ai) {
    return ai && ai->ws ? ws_fd(ai->ws) : -1;
}

bool ai_has_pending(const ai_client_t *ai) {
    return ai && ai->ws ? ws_has_pending(ai->ws) : false;
}

bool ai_send_audio(ai_client_t *ai, const int16_t *pcm8k, size_t samples) {
    if (!ai || !ai->ws || !pcm8k || samples == 0) return false;
    /* Process in chunks up to 800 samples (100 ms @ 8 kHz) */
    size_t off = 0;
    while (off < samples) {
        size_t chunk = samples - off;
        if (chunk > 800) chunk = 800;
        char b64[2200];
        if (ai->is_openai) {
            uint8_t ulaw[800];
            pcm16_to_ulaw_buf(pcm8k + off, ulaw, chunk);
            if (base64_encode(ulaw, chunk, b64, sizeof(b64)) == 0) return false;
            char msg[2400];
            int n = snprintf(msg, sizeof(msg),
                             "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}", b64);
            if (n <= 0 || (size_t)n >= sizeof(msg) || !ws_send_text(ai->ws, msg, (size_t)n)) return false;
        } else {
            uint8_t le[1600];
            for (size_t i = 0; i < chunk; i++) {
                le[i * 2] = (uint8_t)(pcm8k[off + i] & 0xFF);
                le[i * 2 + 1] = (uint8_t)((pcm8k[off + i] >> 8) & 0xFF);
            }
            if (base64_encode(le, chunk * 2, b64, sizeof(b64)) == 0) return false;
            char msg[2500];
            int n = snprintf(msg, sizeof(msg),
                             "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=8000\",\"data\":\"%s\"}}}",
                             b64);
            if (n <= 0 || (size_t)n >= sizeof(msg) || !ws_send_text(ai->ws, msg, (size_t)n)) return false;
        }
        off += chunk;
    }
    return true;
}

static uint8_t *ensure_scratch(ai_client_t *ai, size_t need) {
    if (need <= ai->scratch_cap) return ai->scratch;
    size_t ncap = need < 4096 ? 4096 : need;
    uint8_t *nb = realloc(ai->scratch, ncap);
    if (!nb) return NULL;
    ai->scratch = nb;
    ai->scratch_cap = ncap;
    return ai->scratch;
}

void ai_tool_response_json(bool openai, const char *id, const char *name, bool ok, strbuf_t *out) {
    const char *note = NULL;
    if (name && strcmp(name, "connect_owner") == 0) {
        note = ok ? "Ringing now. Ask the caller in one short sentence to hold, then stay silent until told what happened."
                  : "They cannot be reached now. Take a message and end the call.";
    }
    strbuf_t result;
    strbuf_init(&result, 192);
    strbuf_appendf(&result, "{\"ok\":%s", ok ? "true" : "false");
    if (note) {
        strbuf_append_lit(&result, ",\"note\":");
        jbuf_append_str(&result, note);
    }
    strbuf_append_lit(&result, "}");

    if (openai) {
        strbuf_append_lit(out, "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"function_call_output\",\"call_id\":");
        jbuf_append_str(out, id ? id : "");
        strbuf_append_lit(out, ",\"output\":");
        jbuf_append_str(out, result.data);
        strbuf_append_lit(out, "}}");
    } else {
        strbuf_append_lit(out, "{\"toolResponse\":{\"functionResponses\":[{\"id\":");
        jbuf_append_str(out, id ? id : "");
        strbuf_append_lit(out, ",\"name\":");
        jbuf_append_str(out, name ? name : "");
        strbuf_appendf(out, ",\"response\":%s}]}}", result.data);
    }
    strbuf_free(&result);
}

void ai_note_json(bool openai, const char *text, strbuf_t *out) {
    if (openai) {
        strbuf_append_lit(out, "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"message\",\"role\":\"system\","
                               "\"content\":[{\"type\":\"input_text\",\"text\":");
        jbuf_append_str(out, text);
        strbuf_append_lit(out, "}]}}");
    } else {
        strbuf_append_lit(out, "{\"realtimeInput\":{\"text\":");
        jbuf_append_str(out, text);
        strbuf_append_lit(out, "}}");
    }
}

bool ai_send_note(ai_client_t *ai, const char *text) {
    if (!ai || !ai->ws || !text) return false;
    strbuf_t sb;
    strbuf_init(&sb, 512);
    ai_note_json(ai->is_openai, text, &sb);
    bool ok = sb.data && ws_send_text(ai->ws, sb.data, sb.len);
    if (ok && ai->is_openai) {
        if (ai->responding) ai->reply_due = true;
        else ok = ws_send_text(ai->ws, "{\"type\":\"response.create\"}", 26);
    }
    strbuf_free(&sb);
    return ok;
}

static void handle_tool_call(ai_client_t *ai, const char *id, const char *name, const jval_t *args) {
    bool ok = false;
    if (name && strcmp(name, "classify_call") == 0) {
        call_classification_t cls;
        if (extract_classify(args, &cls)) {
            ok = true;
            if (ai->cbs.on_classified) ai->cbs.on_classified(ai->ud, &cls);
        }
    } else if (name && strcmp(name, "end_call") == 0) {
        const char *cat = json_get_str(args, "category");
        if (valid_category(cat, true)) {
            ok = true;
            if (ai->cbs.on_end_call) ai->cbs.on_end_call(ai->ud, cat);
        }
    } else if (name && strcmp(name, "connect_owner") == 0) {
        const char *reason = json_get_str(args, "reason");
        ok = ai->cbs.on_connect_owner && ai->cbs.on_connect_owner(ai->ud, reason ? reason : "");
    }

    strbuf_t sb;
    strbuf_init(&sb, 256);
    ai_tool_response_json(ai->is_openai, id, name, ok, &sb);
    ws_send_text(ai->ws, sb.data, sb.len);
    if (ai->is_openai && (!name || strcmp(name, "end_call") != 0)) {
        ws_send_text(ai->ws, "{\"type\":\"response.create\"}", 26);
    }
    strbuf_free(&sb);
}

void ai_openai_failure_text(const jval_t *response, char *out, size_t cap) {
    const jval_t *e = json_get(json_get(response, "status_details"), "error");
    const char *type = json_get_str(e, "type");
    const char *code = json_get_str(e, "code");
    const char *msg = json_get_str(e, "message");
    snprintf(out, cap, "OpenAI response failed (type=%s code=%s%s%s)", type ? type : "", code ? code : "",
             msg ? " message=" : "", msg ? msg : "");
}

static void handle_openai_msg(ai_client_t *ai, const jval_t *doc) {
    const char *kind = json_get_str(doc, "type");
    if (!kind) return;

    if (strcmp(kind, "response.output_audio.delta") == 0 || strcmp(kind, "response.audio.delta") == 0) {
        const char *delta = json_get_str(doc, "delta");
        if (delta && *delta && ai->cbs.on_audio) {
            size_t dlen = strlen(delta);
            size_t max_bytes = (dlen * 3) / 4 + 4;
            uint8_t *buf = ensure_scratch(ai, max_bytes + max_bytes * sizeof(int16_t) + 2);
            if (buf) {
                uint8_t *ulaw = buf;
                int16_t *pcm = (int16_t *)(buf + ((max_bytes + 1) & ~(size_t)1));
                size_t n = base64_decode(delta, dlen, ulaw, max_bytes);
                if (n > 0) {
                    ulaw_to_pcm16_buf(ulaw, pcm, n);
                    ai->cbs.on_audio(ai->ud, pcm, n);
                }
            }
        }
    } else if (strcmp(kind, "input_audio_buffer.speech_started") == 0) {
        if (ai->cbs.on_interrupted) ai->cbs.on_interrupted(ai->ud);
    } else if (strcmp(kind, "conversation.item.input_audio_transcription.completed") == 0) {
        const char *t = json_get_str(doc, "transcript");
        if (t && *t) LOGD(LT_AI, "AI event: caller transcript");
        if (t && *t && ai->cbs.on_transcript) ai->cbs.on_transcript(ai->ud, "caller", t);
    } else if (strcmp(kind, "response.output_audio_transcript.done") == 0 ||
               strcmp(kind, "response.audio_transcript.done") == 0) {
        const char *t = json_get_str(doc, "transcript");
        if (t && *t && ai->cbs.on_transcript) ai->cbs.on_transcript(ai->ud, "assistant", t);
    } else if (strcmp(kind, "response.function_call_arguments.done") == 0) {
        const char *name = json_get_str(doc, "name");
        const char *cid = json_get_str(doc, "call_id");
        const char *arg_s = json_get_str(doc, "arguments");
        jval_t *args = arg_s ? json_parse(arg_s, strlen(arg_s)) : NULL;
        handle_tool_call(ai, cid, name, args);
        json_free(args);
    } else if (strcmp(kind, "response.created") == 0) {
        ai->responding = true;
    } else if (strcmp(kind, "response.done") == 0) {
        ai->responding = false;
        if (ai->reply_due && ai->ws) {
            ai->reply_due = false;
            ws_send_text(ai->ws, "{\"type\":\"response.create\"}", 26);
        }
        const jval_t *resp = json_get(doc, "response");
        const char *st = json_get_str(resp, "status");
        if (st && strcmp(st, "failed") == 0) {
            char why[160];
            ai_openai_failure_text(resp, why, sizeof(why));
            if (ai->cbs.on_error) ai->cbs.on_error(ai->ud, why);
        } else if (ai->cbs.on_turn_complete) {
            ai->cbs.on_turn_complete(ai->ud);
        }
    } else if (strcmp(kind, "error") == 0) {
        const jval_t *err = json_get(doc, "error");
        const char *emsg = json_get_str(err, "message");
        const char *code = json_get_str(err, "code");
        /* Two tool calls in one turn each ask for a reply; the second ask is refused and harmless. */
        if (code && strcmp(code, "conversation_already_has_active_response") == 0) return;
        if (ai->cbs.on_error) ai->cbs.on_error(ai->ud, emsg ? emsg : "OpenAI realtime error");
    }
}

static void handle_gemini_msg(ai_client_t *ai, const jval_t *doc) {
    if (json_get(doc, "goAway") != NULL) {
        if (ai->cbs.on_error) ai->cbs.on_error(ai->ud, "Gemini requested reconnection");
        return;
    }

    const jval_t *sc = json_get(doc, "serverContent");
    if (sc && sc->type == JSON_OBJECT) {
        if (json_get_bool(sc, "interrupted", false)) {
            ai->gem_rem_len = 0;
            if (ai->cbs.on_interrupted) ai->cbs.on_interrupted(ai->ud);
        }
        const jval_t *mt = json_get(sc, "modelTurn");
        const jval_t *parts = json_get(mt, "parts");
        if (parts && parts->type == JSON_ARRAY) {
            for (size_t i = 0; i < parts->u.arr.count; i++) {
                const jval_t *part = json_at(parts, i);
                const jval_t *idata = json_get(part, "inlineData");
                const char *b64 = json_get_str(idata, "data");
                if (b64 && *b64 && ai->cbs.on_audio) {
                    size_t blen = strlen(b64);
                    size_t max_raw = (blen * 3) / 4 + 8 + 6;
                    uint8_t *raw = ensure_scratch(ai, max_raw + (max_raw / 6 + 4) * sizeof(int16_t));
                    if (raw) {
                        if (ai->gem_rem_len > 0) memcpy(raw, ai->gem_rem, ai->gem_rem_len);
                        size_t nbytes = ai->gem_rem_len +
                            base64_decode(b64, blen, raw + ai->gem_rem_len, max_raw - ai->gem_rem_len);
                        /* Downsample whole 6-byte triplets (3 x 24kHz PCM16 -> 1 x 8kHz PCM16) */
                        size_t usable = (nbytes / 6) * 6;
                        size_t n8 = usable / 6;
                        int16_t *pcm8 = (int16_t *)(raw + ((max_raw + 1) & ~(size_t)1));
                        for (size_t k = 0; k < n8; k++) {
                            const uint8_t *q = raw + k * 6;
                            int32_t s0 = (int16_t)(q[0] | (q[1] << 8));
                            int32_t s1 = (int16_t)(q[2] | (q[3] << 8));
                            int32_t s2 = (int16_t)(q[4] | (q[5] << 8));
                            int32_t sum = s0 + s1 + s2;
                            pcm8[k] = (int16_t)((sum * 21845 + (sum >= 0 ? 32768 : -32768)) >> 16);
                        }
                        ai->gem_rem_len = nbytes - usable;
                        if (ai->gem_rem_len > 0) memcpy(ai->gem_rem, raw + usable, ai->gem_rem_len);
                        if (n8 > 0) { ai->cbs.on_audio(ai->ud, pcm8, n8); }
                    }
                }
            }
        }

        const jval_t *in_t = json_get(sc, "inputTranscription");
        const char *txt = json_get_str(in_t, "text");
        if (txt && *txt) LOGD(LT_AI, "AI event: caller transcript");
        if (txt && *txt && ai->cbs.on_transcript) ai->cbs.on_transcript(ai->ud, "caller", txt);

        const jval_t *out_t = json_get(sc, "outputTranscription");
        txt = json_get_str(out_t, "text");
        if (txt && *txt && ai->cbs.on_transcript) ai->cbs.on_transcript(ai->ud, "assistant", txt);

        if (json_get_bool(sc, "turnComplete", false) && ai->cbs.on_turn_complete) {
            ai->cbs.on_turn_complete(ai->ud);
        }
    }

    const jval_t *tc = json_get(doc, "toolCall");
    const jval_t *fcs = json_get(tc, "functionCalls");
    if (fcs && fcs->type == JSON_ARRAY) {
        for (size_t i = 0; i < fcs->u.arr.count; i++) {
            const jval_t *call = json_at(fcs, i);
            const char *id = json_get_str(call, "id");
            const char *name = json_get_str(call, "name");
            const jval_t *args = json_get(call, "args");
            handle_tool_call(ai, id, name, args);
        }
    }
}

bool ai_poll(ai_client_t *ai) {
    if (!ai || !ai->ws) return false;
    while (1) {
        uint8_t op = 0;
        char *msg = NULL;
        size_t len = 0;
        int r = ws_poll_recv(ai->ws, &op, &msg, &len);
        if (r < 0) {
            if (ai->cbs.on_error) {
                char why[160] = "AI WebSocket closed";
                if (ws_peer_closed(ai->ws)) {
                    const char *reason = "";
                    int code = ws_close_info(ai->ws, &reason);
                    snprintf(why, sizeof(why), "AI WebSocket closed (code=%d reason=%s)", code, reason);
                }
                ai->cbs.on_error(ai->ud, why);
            }
            return false;
        }
        if (r == 0) break;
        if (op == WS_OP_TEXT || op == WS_OP_BINARY) {
            uint64_t t0 = now_ms();
            jval_t *doc = json_parse(msg, len);
            if (doc) {
                if (ai->is_openai) handle_openai_msg(ai, doc);
                else handle_gemini_msg(ai, doc);
                json_free(doc);
            }
            uint32_t took = (uint32_t)(now_ms() - t0);
            ai->stats.msgs++;
            if (took > ai->stats.max_msg_ms) ai->stats.max_msg_ms = took;
            if (took > STATS_AIMSG_DEBUG_MS) {
                LOGD(LT_PERF, "Slow AI message: %zu bytes took %u ms", len, took);
            }
        }
        free(msg);
    }
    return true;
}

const ai_stats_t *ai_get_stats(const ai_client_t *ai) {
    static const ai_stats_t zero;
    return ai ? &ai->stats : &zero;
}

void ai_close(ai_client_t *ai) {
    if (!ai) return;
    ws_close(ai->ws);
    free(ai->scratch);
    free(ai);
}

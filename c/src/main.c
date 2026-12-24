#include "ai.h"
#include "audio.h"
#include "config.h"
#include "drive.h"
#include "failover.h"
#include "handoff.h"
#include "health.h"
#include "http.h"
#include "sip.h"
#include "stats.h"
#include "telegram.h"
#include "tls.h"
#include "util.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

typedef struct {
    ringbuf_t tx_ring;
    ringbuf_t rx_rec_ring;
    strbuf_t transcript;
    char last_speaker[16];
    bool transcript_dirty;
    call_classification_t cls;
    bool classified;
    bool pending_end;
    bool ai_done;
    bool ai_error;
    char end_reason[32];
    char provider[16];        /* the AI provider this call actually used */
    char ai_error_text[160];  /* why the AI session failed, if it did (from the provider) */
    bool probation;           /* the main provider connected while tripped; not "back" until it speaks */
    bool ai_spoke;            /* the AI produced audio on this call */

    call_stats_t st;
    uint64_t last_voice_ms;   /* last time the caller was heard (while the AI was quiet) */
    bool awaiting_reply;      /* caller spoke; waiting for the AI's first audio */

    handoff_t handoff;
    ringbuf_t owner_ring;     /* bridged: caller audio on its way to the owner */
    bool bridged;             /* the owner joined this call */
    bool hold_note_due;       /* the owner tapped Take call, so the AI has not been told yet */
} active_call_ctx_t;

/* One greeting recording per provider (index 0 = gemini, 1 = openai); either may be empty. */
typedef struct {
    int16_t *pcm;
    size_t n;
} greeting_t;

typedef struct {
    greeting_t by_provider[2];
} greetings_t;

static const char *greeting_path(const screener_config_t *cfg, const char *provider) {
    const char *own = strcmp(provider, "openai") == 0 ? cfg->greeting_openai : cfg->greeting_gemini;
    return own[0] ? own : cfg->greeting;
}

static const greeting_t *greeting_for(const greetings_t *gs, const char *provider) {
    if (!gs) return NULL;
    return &gs->by_provider[strcmp(provider, "openai") == 0 ? 1 : 0];
}

static void greetings_free(greetings_t *gs) {
    for (int i = 0; i < 2; i++) { free(gs->by_provider[i].pcm); gs->by_provider[i] = (greeting_t){0}; }
}

static active_call_ctx_t *call_ctx_create(bool with_rec) {
    active_call_ctx_t *c = calloc(1, sizeof(active_call_ctx_t));
    if (!c) return NULL;
    if (!ringbuf_init(&c->tx_ring, 8000 * 16 * sizeof(int16_t))) { free(c); return NULL; }
    if (with_rec && !ringbuf_init(&c->rx_rec_ring, 8000 * 2 * sizeof(int16_t))) {
        ringbuf_free(&c->tx_ring);
        free(c);
        return NULL;
    }
    if (!ringbuf_init(&c->owner_ring, 8000 * sizeof(int16_t))) {
        ringbuf_free(&c->tx_ring);
        ringbuf_free(&c->rx_rec_ring);
        free(c);
        return NULL;
    }
    strbuf_init(&c->transcript, 1024);
    stats_init(&c->st);
    str_lcpy(c->end_reason, "caller_or_control_hangup", sizeof(c->end_reason));
    return c;
}

static void call_ctx_destroy(active_call_ctx_t *c) {
    if (!c) return;
    ringbuf_free(&c->tx_ring);
    ringbuf_free(&c->rx_rec_ring);
    ringbuf_free(&c->owner_ring);
    strbuf_free(&c->transcript);
    free(c);
}

static void cb_audio(void *ud, const int16_t *pcm8k, size_t samples) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    c->ai_spoke = true;
    if (c->awaiting_reply) {
        /* first audio since the caller stopped talking: this is the delay they feel */
        uint64_t now = now_ms();
        c->awaiting_reply = false;
        if (now - c->last_voice_ms < 30000) {
            uint32_t lat = (uint32_t)(now - c->last_voice_ms);
            stats_note_reply(&c->st, lat);
            LOGD(LT_AI, "Reply #%u started %u ms after the caller stopped talking", c->st.replies, lat);
            if (lat > STATS_REPLY_WARN_MS) {
                static log_rl_t rl;
                LOG_RL(LOG_WARN, &rl, 10000, LT_PERF, "Slow reply: %u ms from caller silence to AI audio", lat);
            }
        }
    }
    ringbuf_write(&c->tx_ring, pcm8k, samples * sizeof(int16_t));
}

static void cb_interrupted(void *ud) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    ringbuf_clear(&c->tx_ring);
}

static void cb_transcript(void *ud, const char *speaker, const char *text) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    if (!text || !*text || !speaker) return;
    if (strcmp(c->last_speaker, speaker) == 0 && c->transcript.len > 0) {
        char last = c->transcript.data[c->transcript.len - 1];
        if (last != ' ' && last != '\n' && text[0] != ' ' &&
            text[0] != '.' && text[0] != ',' && text[0] != '?' && text[0] != '!') {
            strbuf_append_lit(&c->transcript, " ");
        }
        strbuf_append(&c->transcript, text, strlen(text));
    } else {
        if (c->transcript.len > 0) strbuf_append_lit(&c->transcript, "\n");
        strbuf_appendf(&c->transcript, "%s: %s", speaker, text);
        str_lcpy(c->last_speaker, speaker, sizeof(c->last_speaker));
    }
    c->transcript_dirty = true;
}

static void cb_classified(void *ud, const call_classification_t *cls) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    c->cls = *cls;
    c->classified = true;
}

static void cb_end_call(void *ud, const char *category) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    if (!c->classified && category && *category) {
        str_lcpy(c->cls.category, category, sizeof(c->cls.category));
    }
    c->pending_end = true;
}

static void cb_turn_complete(void *ud) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    if (c->pending_end) {
        str_lcpy(c->end_reason, "completed", sizeof(c->end_reason));
        c->ai_done = true;
    }
}

static void cb_error(void *ud, const char *reason) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    LOGE(LT_AI, "AI session error: %.200s", reason ? reason : "unknown");
    str_lcpy(c->ai_error_text, reason ? reason : "", sizeof(c->ai_error_text));
    str_lcpy(c->end_reason, "error", sizeof(c->end_reason));
    c->ai_error = true;
    c->ai_done = true;
}

static bool cb_connect_owner(void *ud, const char *reason) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
    (void)reason; /* may quote the caller; not logged */
    bool ok = handoff_request_auto(&c->handoff);
    LOGI(LT_CALL, "AI asked to connect the owner%s", ok ? "" : ": not possible");
    return ok;
}

static ai_callbacks_t make_ai_cbs(void) {
    ai_callbacks_t cbs = {
        .on_audio = cb_audio,
        .on_interrupted = cb_interrupted,
        .on_transcript = cb_transcript,
        .on_classified = cb_classified,
        .on_end_call = cb_end_call,
        .on_turn_complete = cb_turn_complete,
        .on_error = cb_error,
        .on_connect_owner = cb_connect_owner,
    };
    return cbs;
}

/* ai_connect blocks the event loop (DNS + TCP + TLS + provider setup), so time it. */
static ai_client_t *timed_ai_connect(const screener_config_t *cfg, const char *provider, int budget_ms,
                                     const ai_callbacks_t *cbs, active_call_ctx_t *ctx, bool at_ring,
                                     ai_fail_t *why, uint64_t waiting_since_ms) {
    uint64_t t0 = now_ms();
    ai_client_t *ai = ai_connect_as(cfg, provider, cbs, ctx, budget_ms, why);
    uint32_t ms = (uint32_t)(now_ms() - t0);
    LOGD(LT_AI, "AI connect to %s (%s) %s in %u ms", provider, at_ring ? "during ring" : "on answer",
         ai ? "ok" : "FAILED", ms);
    if (ai) {
        str_lcpy(ctx->provider, provider, sizeof(ctx->provider));
        /* the caller waited for every attempt, including failed ones before this one */
        ms = (uint32_t)(now_ms() - (waiting_since_ms ? waiting_since_ms : t0));
        stats_note_conn(&ctx->st, ms, at_ring);
        if (ms > STATS_CONN_WARN_MS) {
            LOGW(LT_PERF, "AI connect took %u ms (the call loop waits for it)", ms);
        }
    }
    return ai;
}

/*
 * Send one batch of caller audio to the AI and remember the slowest send. A failed send
 * means the AI link is gone (each attempt already waited up to 5 s), so end the call
 * instead of retrying on every RTP packet.
 */
static bool timed_ai_send(active_call_ctx_t *ctx, ai_client_t *ai, const int16_t *pcm, size_t n) {
    uint64_t t0 = now_ms();
    bool ok = ai_send_audio(ai, pcm, n);
    uint32_t ms = (uint32_t)(now_ms() - t0);
    if (ms > ctx->st.aisend_max_ms) ctx->st.aisend_max_ms = ms;
    if (!ok && !ctx->ai_error) {
        LOGW(LT_AI, "Sending audio to the AI failed after %u ms; ending the call", ms);
        str_lcpy(ctx->end_reason, "ai_send_failed", sizeof(ctx->end_reason));
        ctx->ai_error = true;
        ctx->ai_done = true;
    }
    return ok;
}

static bool has_voice(const int16_t *pcm, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int v = pcm[i];
        if (v > STATS_VOICE_PEAK || v < -STATS_VOICE_PEAK) return true;
    }
    return false;
}

/* CLI flag beats environment/config file beats default. Bad values warn and fall back. */
static void configure_logging(const screener_config_t *cfg, int verbosity) {
    log_level_t level = LOG_INFO;
    uint32_t topics = LOG_TOPICS_ALL;
    bool bad_level = false, bad_topics = false;

    if (cfg->log_level[0] && !log_parse_level(cfg->log_level, &level)) {
        level = LOG_INFO;
        bad_level = true;
    }
    if (cfg->log_topics[0] && !log_parse_topics(cfg->log_topics, &topics)) {
        topics = LOG_TOPICS_ALL;
        bad_topics = true;
    }
    if (verbosity < 0) level = LOG_WARN;
    if (verbosity >= 1) level = LOG_DEBUG;
    if (verbosity >= 2) topics |= LOG_BIT(LT_WIRE);
    log_configure(level, topics);

    if (bad_level) LOGW(LT_CALL, "LOG_LEVEL '%.16s' not recognised (use error, warn, info or debug); using info", cfg->log_level);
    if (bad_topics) LOGW(LT_CALL, "LOG_TOPICS '%.40s' not recognised; using all", cfg->log_topics);
    if (cfg->loose_file_mode) {
        LOGW(LT_CALL, "Config file is readable by other users but holds every key and password; run: chmod 600 <config file>");
    }
    if (cfg->unknown_keys > 0) {
        LOGI(LT_CALL, "Config: ignored %d unknown key%s (first: %s)", cfg->unknown_keys,
             cfg->unknown_keys == 1 ? "" : "s", cfg->first_unknown);
    }
}

/* ---- health: status file for the heartbeat command, plus the SIP-lost Telegram alert ---- */

/*
 * An alert is sent once per attempt. If Telegram does not accept it (no internet is the
 * usual reason, and it is also the usual reason SIP drops), it is tried again every
 * ALERT_RETRY_MS until it goes through or ALERT_MAX_ATTEMPTS is used up.
 */
#define ALERT_RETRY_MS 60000ULL
#define ALERT_MAX_ATTEMPTS 30

enum { ALERT_STARTED = 0, ALERT_SIP_LOST, ALERT_SIP_BACK, ALERT_AI_SWITCHED, ALERT_AI_BACK, ALERT_SLOTS };

typedef struct {
    bool active;
    char text[200];
    uint32_t seq;            /* the queued attempt we are waiting on; 0 = none in flight */
    int attempts;
    uint64_t retry_at_ms;
} alert_slot_t;

typedef struct {
    bool enabled;
    char path[200];
    health_file_t f;
    sip_watch_t watch;
    uint64_t next_write_ms;
    bool dirty;
    alert_slot_t alert[ALERT_SLOTS];
} health_ctx_t;

static health_ctx_t g_health;

static void alert_try(alert_slot_t *a, tg_bot_t *bot, uint64_t now) {
    a->attempts++;
    a->seq = tg_notify_text(bot, a->text);
    a->retry_at_ms = now + ALERT_RETRY_MS;
}

static void alert_arm(alert_slot_t *a, tg_bot_t *bot, const char *text) {
    memset(a, 0, sizeof(*a));
    a->active = true;
    str_lcpy(a->text, text, sizeof(a->text));
    alert_try(a, bot, now_ms());
}

/* Called every loop: notices when an attempt was delivered or failed, and retries. */
static void alert_poll(int slot, tg_bot_t *bot, uint64_t now) {
    alert_slot_t *a = &g_health.alert[slot];
    if (!a->active) return;
    if (a->seq) {
        int st = tg_alert_status(bot, a->seq);
        if (st == 0) return;
        a->seq = 0;
        if (st > 0) {
            a->active = false;
            /* Only now may the heartbeat tell the watchdog that we already told you. */
            if (slot == ALERT_SIP_LOST) {
                g_health.f.sip_alerted = 1;
                g_health.dirty = true;
            }
            return;
        }
        static log_rl_t rl;
        LOG_RL(LOG_WARN, &rl, 600000, LT_TG, "Telegram alert not delivered; will retry");
    }
    if (a->attempts >= ALERT_MAX_ATTEMPTS) { a->active = false; return; }
    if (now >= a->retry_at_ms) alert_try(a, bot, now);
}

static void health_flush(void) {
    g_health.f.ts = health_now_s();
    if (!health_write(g_health.path, &g_health.f)) {
        static log_rl_t rl;
        LOG_RL(LOG_WARN, &rl, 600000, LT_CALL, "Cannot write status file %s", g_health.path);
    }
    g_health.dirty = false;
    g_health.next_write_ms = now_ms() + (uint64_t)HEALTH_WRITE_SECS * 1000ULL;
}

/* Router uptime in minutes from /proc/uptime, or -1. */
static long router_uptime_min(void) {
    FILE *fp = fopen("/proc/uptime", "r");
    if (!fp) return -1;
    double up = -1;
    if (fscanf(fp, "%lf", &up) != 1) up = -1;
    fclose(fp);
    return up < 0 ? -1 : (long)(up / 60.0);
}

static void health_start(const screener_config_t *cfg, tg_bot_t *bot) {
    str_lcpy(g_health.path, cfg->status_file, sizeof(g_health.path));
    health_file_t prev;
    bool had_prev = health_read(g_health.path, &prev);
    /* "running" with a different pid means the last process never got to say goodbye */
    bool crashed = had_prev && strcmp(prev.state, "running") == 0 && prev.pid != (long)getpid();

    memset(&g_health.f, 0, sizeof(g_health.f));
    long now = health_now_s();
    g_health.f.pid = (long)getpid();
    g_health.f.start_ts = now;
    str_lcpy(g_health.f.state, "running", sizeof(g_health.f.state));
    str_lcpy(g_health.f.sip, "unregistered", sizeof(g_health.f.sip));
    g_health.f.sip_since = now;
    sip_watch_init(&g_health.watch, now_ms());
    g_health.enabled = true;
    health_flush();

    if (bot) {
        char msg[200];
        long up = router_uptime_min();
        int n = snprintf(msg, sizeof(msg), "%s", crashed
                         ? "\xE2\x9A\xA0\xEF\xB8\x8F Screener restarted after an unexpected exit (crash or kill)."
                         : "\xE2\x96\xB6\xEF\xB8\x8F Screener started.");
        if (up >= 0 && n > 0 && (size_t)n < sizeof(msg)) snprintf(msg + n, sizeof(msg) - (size_t)n, " Router up for %ld min.", up);
        alert_arm(&g_health.alert[ALERT_STARTED], bot, msg);
    }
}

static void health_tick(const screener_config_t *cfg, sip_ctx_t *sip, tg_bot_t *bot) {
    if (!g_health.enabled) return;
    uint64_t now = now_ms();
    bool reg = sip_is_registered(sip);

    uint64_t outage_ms = 0;
    sipw_event_t ev = sip_watch_update(&g_health.watch, reg, now,
                                       (uint64_t)cfg->alert_sip_after_s * 1000ULL, &outage_ms);
    if (ev == SIPW_LOST) {
        LOGW(LT_SIP, "SIP has not been registered for %llu min", (unsigned long long)(outage_ms / 60000ULL));
        if (bot) {
            char msg[200];
            snprintf(msg, sizeof(msg),
                     "\xE2\x9A\xA0\xEF\xB8\x8F SIP registration lost %llu min ago. Calls are not being screened. Still retrying.",
                     (unsigned long long)(outage_ms / 60000ULL));
            alert_arm(&g_health.alert[ALERT_SIP_LOST], bot, msg);
        }
    } else if (ev == SIPW_RECOVERED) {
        LOGI(LT_SIP, "SIP registered again after %llu min", (unsigned long long)(outage_ms / 60000ULL));
        if (bot) {
            char msg[120];
            snprintf(msg, sizeof(msg), "\xE2\x9C\x85 SIP registered again after %llu min. Calls are being screened.",
                     (unsigned long long)(outage_ms / 60000ULL));
            alert_arm(&g_health.alert[ALERT_SIP_BACK], bot, msg);
        }
        g_health.alert[ALERT_SIP_LOST].active = false; /* an unsent "lost" alert is stale now */
        g_health.f.sip_alerted = 0;
        g_health.dirty = true;
    }

    if (bot) {
        for (int i = 0; i < ALERT_SLOTS; i++) alert_poll(i, bot, now);
    }

    bool was_reg = strcmp(g_health.f.sip, "registered") == 0;
    if (reg != was_reg) {
        str_lcpy(g_health.f.sip, reg ? "registered" : "unregistered", sizeof(g_health.f.sip));
        g_health.f.sip_since = health_now_s();
        g_health.dirty = true;
    }
    if (g_health.dirty || now >= g_health.next_write_ms) health_flush();
}

static void health_note_call(const char *end_reason, bool flagged) {
    if (!g_health.enabled) return;
    str_lcpy(g_health.f.last_call_end, end_reason, sizeof(g_health.f.last_call_end));
    g_health.f.last_call_flagged = flagged ? 1 : 0;
    g_health.dirty = true;
}

static void health_stop(void) {
    if (!g_health.enabled) return;
    str_lcpy(g_health.f.state, "stopped", sizeof(g_health.f.state));
    health_flush();
    g_health.enabled = false;
}

static int run_heartbeat(const screener_config_t *cfg) {
    if (!cfg->heartbeat_url[0]) {
        fprintf(stderr, "HEARTBEAT_URL is not set; nothing to report to (see docs/ALERTS.md)\n");
        return 2;
    }
    health_file_t f;
    bool have = health_read(cfg->status_file, &f);
    long now = health_now_s();
    char detail[160];
    health_verdict_t v = health_judge(&f, have, have && health_pid_alive(f.pid), now, detail, sizeof(detail));

    char body[640];
    size_t n = health_build_payload(body, sizeof(body), cfg->heartbeat_name, cfg->heartbeat_key, v, detail, &f, now);
    if (n == 0) return 1;
    char resp[256];
    int status = http_post_json(cfg->heartbeat_url, NULL, body, n, resp, sizeof(resp), NULL, 20000, true, -1);
    /* Apps Script answers 200 even when it rejects us (wrong key), so read the verdict. */
    char why[48] = "";
    bool accepted = status >= 200 && status < 300 && health_reply_accepted(resp, why, sizeof(why));
    if (accepted) {
        LOGD(LT_NET, "Heartbeat sent: %s (%s)", health_verdict_name(v), detail);
        return 0;
    }
    if (status >= 200 && status < 300) {
        LOGW(LT_NET, "Heartbeat was rejected by the watchdog (%s). Check that HEARTBEAT_KEY matches the script's HEARTBEAT_KEY and that HEARTBEAT_URL is the Web app URL",
             why[0] ? why : "unexpected reply");
    } else {
        LOGW(LT_NET, "Heartbeat could not be delivered (http=%d); status was %s", status, health_verdict_name(v));
    }
    return 1;
}

/* ---- AI provider with automatic fallback ---- */

static failover_t g_failover;
static uint64_t g_last_connect_fail_ms; /* when connect_ai last failed completely */

static const char *provider_label(const char *p) {
    return strcmp(p, "openai") == 0 ? "OpenAI" : "Gemini";
}

/* The main provider refused us: remember it, and tell the owner once per trip. */
static void trip_primary(const screener_config_t *cfg, tg_bot_t *bot, const char *why) {
    const char *primary = cfg->provider;
    const char *fallback = cfg->fallback_provider;
    if (!failover_trip(&g_failover, now_ms(), (uint64_t)cfg->fallback_retry_min * 60000ULL)) {
        /* a retry that failed again: not news, but the wait starts over */
        LOGW(LT_AI, "%s still refuses us (%.100s); using %s for another %d min",
             provider_label(primary), why, provider_label(fallback), cfg->fallback_retry_min);
        return;
    }
    LOGW(LT_AI, "%s turned us away (%.100s); using %s for the next %d min",
         provider_label(primary), why, provider_label(fallback), cfg->fallback_retry_min);
    if (!bot) return;
    char msg[220];
    snprintf(msg, sizeof(msg),
             "\xE2\x9A\xA0\xEF\xB8\x8F %s refused the connection (quota, key or limit). Calls now use %s; %s is tried again in %d min.",
             provider_label(primary), provider_label(fallback), provider_label(primary), cfg->fallback_retry_min);
    g_health.alert[ALERT_AI_BACK].active = false; /* an unsent "back" message is stale now */
    alert_arm(&g_health.alert[ALERT_AI_SWITCHED], bot, msg);
}

/* The main provider spoke on a call it was retried on: it really is back, so tell the owner. */
static void primary_confirmed(const screener_config_t *cfg, tg_bot_t *bot) {
    if (!failover_primary_spoke(&g_failover)) return;
    LOGI(LT_AI, "%s is working again", provider_label(cfg->provider));
    if (!bot) return;
    char msg[160];
    snprintf(msg, sizeof(msg), "\xE2\x9C\x85 %s is working again. Calls use it as before.", provider_label(cfg->provider));
    g_health.alert[ALERT_AI_SWITCHED].active = false; /* an unsent "refused" message is stale now */
    alert_arm(&g_health.alert[ALERT_AI_BACK], bot, msg);
}

/*
 * Connect to the AI. With FALLBACK_PROVIDER set: if the main provider turns us away
 * (quota, key, limit) we remember that for FALLBACK_RETRY_MINUTES and use the fallback
 * straight away on later calls, then try the main one again. A plain network failure
 * only moves this one call to the fallback. Never switches in the middle of a call.
 */
static ai_client_t *connect_ai(const screener_config_t *cfg, const ai_callbacks_t *cbs,
                               active_call_ctx_t *ctx, bool at_ring, tg_bot_t *bot) {
    const char *primary = cfg->provider;
    const char *fallback = cfg->fallback_provider[0] ? cfg->fallback_provider : NULL;
    if (!fallback) return timed_ai_connect(cfg, primary, 0, cbs, ctx, at_ring, NULL, 0);

    /* The call loop waits for us. If we already failed at ring a moment ago, do not repeat the full wait. */
    uint64_t t_begin = now_ms();
    bool retry_soon = g_last_connect_fail_ms && t_begin - g_last_connect_fail_ms < 15000;
    const int budget_ms = retry_soon ? 4000 : 12000;
    bool primary_first = failover_primary_ok(&g_failover, t_begin);
    const char *order[2] = { primary_first ? primary : fallback, primary_first ? fallback : primary };

    for (int i = 0; i < 2; i++) {
        const char *prov = order[i];
        bool is_primary = strcmp(prov, primary) == 0;
        ai_fail_t why = AI_FAIL_NONE;
        ai_client_t *ai = timed_ai_connect(cfg, prov, budget_ms, cbs, ctx, at_ring, &why, t_begin);
        if (ai) {
            g_last_connect_fail_ms = 0;
            if (is_primary && failover_primary_connected(&g_failover)) {
                /* Accepting the connection proves nothing (no credit still connects): stay tripped until it speaks. */
                LOGI(LT_AI, "%s accepted the connection again; waiting for it to speak before calling it back",
                     provider_label(primary));
                ctx->probation = true;
            } else if (!is_primary) {
                if (primary_first) LOGI(LT_AI, "Using %s for this call (%s did not connect)", provider_label(prov), provider_label(primary));
                else LOGI(LT_AI, "Using %s (%s is paused after refusing us)", provider_label(prov), provider_label(primary));
            }
            return ai;
        }
        if (is_primary && why == AI_FAIL_REJECTED) {
            trip_primary(cfg, bot, "refused the connection");
        } else if (!is_primary && why == AI_FAIL_REJECTED) {
            /* A dead spare is invisible until the day it is needed; say so now. */
            static log_rl_t rl_fb;
            LOG_RL(LOG_WARN, &rl_fb, 3600000, LT_AI,
                   "The fallback provider %s refused the connection (check its API key and quota)", provider_label(prov));
        }
    }
    g_last_connect_fail_ms = now_ms();
    return NULL;
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: airfiber-screener [-c config_path] [-q|-v|-vv] <doctor|echo|run|heartbeat>\n"
            "  -q       quiet: warnings and errors only\n"
            "  -v       verbose: DEBUG lines for every topic (see LOG_TOPICS)\n"
            "  -vv      like -v plus raw SIP headers (they contain phone numbers)\n"
            "  doctor   Check config, TLS, AMR codec, and greeting WAV\n"
            "  echo     SIP answer + greeting + audio echo test (no AI/Telegram)\n"
            "  run      Full AI call screener (SIP + AI + Telegram + optional Drive)\n"
            "  heartbeat  Report health to the outside watcher (run from cron; see docs/ALERTS.md)\n");
}

static int run_doctor(const screener_config_t *cfg, bool loaded) {
    printf("Config loaded: %s\n", loaded ? "yes" : "no (using defaults)");
    printf("TLS backend:   %s\n", tls_version_str());
#ifdef HAVE_AMR
    printf("AMR-NB codec:  available (libopencore-amrnb)\n");
#else
    printf("AMR-NB codec:  disabled (G.711 PCMU/PCMA only)\n");
#endif
    printf("Provider:      %s (%s)\n", cfg->provider,
           strcmp(cfg->provider, "openai") == 0 ? cfg->openai_model : cfg->gemini_model);
    printf("Owner name:    %s\n", cfg->owner_name);
    printf("SIP codec:     %s\n", cfg->sip_codec);
    printf("Drive webhook: %s (audio=%s, logs=%s)\n",
           !cfg->drive_webhook_url[0] ? "off" : cfg->drive_key[0] ? "configured" : "configured, DRIVE_KEY MISSING",
           cfg->drive_upload_audio ? "yes" : "no",
           cfg->drive_upload_logs ? "yes" : "no");

    if (cfg->fallback_provider[0]) {
        bool fo = strcmp(cfg->fallback_provider, "openai") == 0;
        printf("Fallback:      %s (%s, voice %s) after %s turns us away; main provider retried after %d min\n",
               cfg->fallback_provider, fo ? cfg->openai_model : cfg->gemini_model,
               fo ? cfg->openai_voice : cfg->gemini_voice, cfg->provider, cfg->fallback_retry_min);
    } else {
        printf("Fallback:      none (set FALLBACK_PROVIDER to switch when the main provider is out of quota)\n");
    }
    static const char *const provs[2] = { "gemini", "openai" };
    bool any_greeting = false;
    for (int i = 0; i < 2; i++) {
        if (strcmp(provs[i], cfg->provider) != 0 && strcmp(provs[i], cfg->fallback_provider) != 0) continue;
        const char *path = greeting_path(cfg, provs[i]);
        if (!path[0]) continue;
        any_greeting = true;
        int16_t *samples = NULL;
        size_t count = 0;
        if (load_greeting_pcm8k(path, &samples, &count)) {
            printf("Greeting (%s): %s (%llu.%02llus @ 8kHz OK)\n", provs[i], path,
                   (unsigned long long)(count / 8000ULL),
                   (unsigned long long)(((count % 8000ULL) * 100ULL) / 8000ULL));
            free(samples);
        } else {
            printf("Greeting (%s): FAILED to load %s\n", provs[i], path);
        }
    }
    if (!any_greeting) printf("Greeting WAV:  not set\n");

    if (cfg->handoff_number[0]) {
        char masked[32];
        log_mask_number(cfg->handoff_number, masked, sizeof(masked));
        printf("Call handoff:  ring %s for %ds, connected calls capped at %ds, nicknames %s\n", masked,
               cfg->handoff_ring_seconds, cfg->handoff_max_seconds, cfg->owner_nicknames[0] ? "set" : "not set");
    } else {
        printf("Call handoff:  off (set HANDOFF_NUMBER to have calls put through to your mobile)\n");
    }

    char err[256] = {0};
    if (config_validate(cfg, MODE_RUN, err, sizeof(err))) {
        printf("Live run cfg:  valid\n");
    } else {
        printf("Live run cfg:  incomplete (%s)\n", err);
    }
    return 0;
}

#define HOLD_NOTE "The owner asked to take this call and their phone is ringing. Ask the caller in one short " \
                  "sentence, in their language, to hold for a moment, then stay silent until told what happened."
#define NO_ANSWER_NOTE "The owner did not pick up. Tell the caller in one short sentence, in their language, that the " \
                       "owner cannot be reached right now. Take a message if you do not have one, then end the call."
/* How long the AI gets to take a message after nobody picked up. */
#define AFTER_HANDOFF_MS 45000ULL
/* Audio queued between the two legs beyond this is dropped, to keep the delay down. */
#define BRIDGE_QUEUE_BYTES (1600 * sizeof(int16_t))

static void note_ai_stats(active_call_ctx_t *ctx, const ai_client_t *ai) {
    if (!ai) return;
    const ai_stats_t *as = ai_get_stats(ai);
    ctx->st.aimsg_n = as->msgs;
    ctx->st.aimsg_max_ms = as->max_msg_ms;
}

static void bridge_queue(ringbuf_t *rb, const int16_t *pcm, int samples) {
    ringbuf_write(rb, pcm, (size_t)samples * sizeof(int16_t));
    while (ringbuf_avail(rb) > BRIDGE_QUEUE_BYTES) {
        int16_t skip[160];
        if (ringbuf_read(rb, skip, sizeof(skip)) == 0) break;
    }
}

/* Nobody picked up: stop ringing and let the AI finish with the caller. False = the call was hung up. */
static bool give_caller_back(active_call_ctx_t *ctx, sip_ctx_t *sip, ai_client_t *ai, uint64_t *deadline_ms) {
    sip_dial_hangup(sip);
    LOGI(LT_CALL, "The owner did not take the call");
    if (ai && !ctx->ai_error) {
        ctx->pending_end = false;
        ctx->ai_done = false;
        if (*deadline_ms < now_ms() + AFTER_HANDOFF_MS) *deadline_ms = now_ms() + AFTER_HANDOFF_MS;
        if (ai_send_note(ai, NO_ANSWER_NOTE)) return true;
    }
    str_lcpy(ctx->end_reason, "handoff_no_answer", sizeof(ctx->end_reason));
    sip_hangup(sip);
    return false;
}

static void handle_active_call(const screener_config_t *cfg, sip_ctx_t *sip,
                               tg_bot_t *bot, run_mode_t mode,
                               const greetings_t *greetings,
                               active_call_ctx_t *pre_ctx, ai_client_t *pre_ai, int32_t answer_lag_ms) {
    const sip_call_info_t *info = sip_active_call(sip);
    char call_id[64];
    char caller[96];
    str_lcpy(call_id, info->call_id, sizeof(call_id));
    str_lcpy(caller, info->caller, sizeof(caller));
    const sip_codec_t call_codec = info->codec;

    bool rec_want = (mode == MODE_RUN && cfg->drive_webhook_url[0] && cfg->drive_upload_audio);
    active_call_ctx_t *ctx = pre_ctx ? pre_ctx : call_ctx_create(rec_want);
    if (!ctx) {
        if (pre_ai) ai_close(pre_ai);
        sip_hangup(sip);
        return;
    }

    uint64_t call_start_ms = now_ms();
    uint64_t deadline_ms = call_start_ms + (uint64_t)cfg->max_call_seconds * 1000ULL;

    ulaw_rec_t rec;
    bool rec_on = rec_want && ulaw_rec_init(&rec, cfg->max_call_seconds);

    handoff_init(&ctx->handoff, mode == MODE_RUN && cfg->handoff_number[0]);
    uint64_t ring_started_ms = 0;
    uint64_t last_tx_audio_ms = 0;

    if (!pre_ctx) log_recorder_mark();
    if (answer_lag_ms >= 0) ctx->st.answer_lag_ms = answer_lag_ms;
    if (bot) {
        tg_stats_t discard;
        tg_take_stats(bot, &discard); /* only count Telegram traffic from this call */
    }

    if (mode == MODE_RUN && bot) tg_notify_start(bot, call_id, caller);

    ai_client_t *ai = pre_ai;
    if (mode == MODE_RUN && !ai) {
        ai_callbacks_t cbs = make_ai_cbs();
        ai = connect_ai(cfg, &cbs, ctx, false, bot);
        if (!ai) {
            LOGE(LT_CALL, "Failed to connect to any AI provider; hanging up");
            str_lcpy(ctx->end_reason, "ai_connect_failed", sizeof(ctx->end_reason));
            sip_hangup(sip);
            goto finish;
        }
    }

    /* The greeting is recorded in one provider's voice, so play the one that matches who speaks next. */
    const char *voice_provider = ai ? ai_provider_name(ai) : cfg->provider;
    const greeting_t *gr = greeting_for(greetings, voice_provider);
    const int16_t *greeting = gr ? gr->pcm : NULL;
    size_t greeting_samples = gr ? gr->n : 0;
    if (greeting && greeting_samples > 0) {
        if (cfg->greeting_delay_ms > 0) {
            size_t sil_samples = (size_t)cfg->greeting_delay_ms * 8;
            int16_t zeros[160] = {0};
            while (sil_samples > 0) {
                size_t chunk = sil_samples > 160 ? 160 : sil_samples;
                ringbuf_write(&ctx->tx_ring, zeros, chunk * sizeof(int16_t));
                sil_samples -= chunk;
            }
        }
        ringbuf_write(&ctx->tx_ring, greeting, greeting_samples * sizeof(int16_t));
    }

    uint64_t next_tick_ms = now_ms() + 20;
    uint64_t next_tg_ms = now_ms() + 2000;
    bool greeting_draining = (greeting && greeting_samples > 0);
    bool draining_end = false;

    int16_t ai_batch[800];
    size_t ai_batch_len = 0;
    uint64_t last_ai_send_ms = now_ms();

    uint64_t last_loop_ms = 0;
    while (!g_stop && sip_in_call(sip)) {
        uint64_t now = now_ms();
        /* The loop polls for at most 20 ms, so a much longer gap means something blocked it. */
        if (last_loop_ms && now - last_loop_ms > STATS_STALL_DEBUG_MS) {
            uint32_t gap = (uint32_t)(now - last_loop_ms);
            stats_note_stall(&ctx->st, gap);
            LOGD(LT_PERF, "Event loop stalled %u ms", gap);
            if (gap > STATS_STALL_WARN_MS) {
                static log_rl_t rl;
                LOG_RL(LOG_WARN, &rl, 10000, LT_PERF, "Event loop stalled %u ms (audio may glitch)", gap);
            }
        }
        last_loop_ms = now;
        health_tick(cfg, sip, bot);
        if (ctx->handoff.state == HANDOFF_IDLE && now >= deadline_ms) {
            LOGD(LT_CALL, "Call reached max duration (%ds); hanging up", cfg->max_call_seconds);
            str_lcpy(ctx->end_reason, "hard_cap", sizeof(ctx->end_reason));
            sip_hangup(sip);
            break;
        }

        if (mode == MODE_RUN && bot && tg_take_hangup(bot, call_id)) {
            LOGD(LT_CALL, "Remote Hang Up requested via Telegram");
            str_lcpy(ctx->end_reason, "telegram_hangup", sizeof(ctx->end_reason));
            sip_hangup(sip);
            break;
        }

        if (mode == MODE_RUN && bot && tg_take_pickup(bot, call_id) && ctx->handoff.state == HANDOFF_IDLE) {
            LOGI(LT_CALL, "Take call requested via Telegram");
            handoff_request_button(&ctx->handoff);
            ctx->hold_note_due = true;
        }

        /* While the owner is being rung or is talking, the AI no longer decides when the call ends. */
        bool handing_off = ctx->handoff.state != HANDOFF_IDLE || ctx->handoff.pending;
        if (handing_off) draining_end = false;

        if (ctx->ai_done && !draining_end && !handing_off) {
            if (ctx->ai_error || ringbuf_avail(&ctx->tx_ring) == 0) {
                sip_hangup(sip);
                break;
            }
            draining_end = true;
        }
        if (draining_end && !handing_off && ringbuf_avail(&ctx->tx_ring) == 0) {
            sip_hangup(sip);
            break;
        }

        if (mode == MODE_RUN && bot && ctx->transcript_dirty && now >= next_tg_ms) {
            tg_notify_update(bot, call_id, caller, ctx->transcript.data);
            ctx->transcript_dirty = false;
            next_tg_ms = now + 2000;
        }

        struct pollfd pfds[4];
        int nfds = 0;
        int s_idx = -1, r_idx = -1, a_idx = -1, d_idx = -1;
        int dfd = sip_dial_rtp_fd(sip);
        int sfd = sip_tls_fd(sip);
        int rfd = sip_rtp_fd(sip);
        int afd = ai ? ai_fd(ai) : -1;
        if (sfd >= 0) { s_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = sfd, .events = POLLIN, .revents = 0 }; }
        if (rfd >= 0) { r_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = rfd, .events = POLLIN, .revents = 0 }; }
        if (afd >= 0) { a_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = afd, .events = POLLIN, .revents = 0 }; }
        if (dfd >= 0) { d_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = dfd, .events = POLLIN, .revents = 0 }; }

        int wait_ms = (sip_has_pending(sip) || (ai && ai_has_pending(ai)))
                          ? 0
                          : (int)(next_tick_ms > now ? next_tick_ms - now : 0);
        if (wait_ms > 20) wait_ms = 20;
        if (nfds > 0) poll(pfds, (nfds_t)nfds, wait_ms);
        else sleep_ms(wait_ms);

        if ((s_idx >= 0 && pfds[s_idx].revents) || sip_has_pending(sip) || now_ms() >= next_tick_ms) {
            if (sip_poll(sip) == SIP_EV_CALL_ENDED || !sip_in_call(sip)) break;
        }

        /* Drain inbound RTP packets (supports multi-frame packets up to 80 ms) */
        if (r_idx >= 0 && (pfds[r_idx].revents & POLLIN)) {
            int16_t rx_buf[640];
            int n_samp;
            while ((!ctx->ai_error || ctx->handoff.state != HANDOFF_IDLE) &&
                   (n_samp = sip_recv_rtp_pcm(sip, rx_buf, 640)) > 0) {
                if (ctx->handoff.state == HANDOFF_BRIDGED) {
                    bridge_queue(&ctx->owner_ring, rx_buf, n_samp);
                    continue; /* the owner's conversation is neither recorded nor sent to the AI */
                }
                if (rec_on) ringbuf_write(&ctx->rx_rec_ring, rx_buf, (size_t)n_samp * sizeof(int16_t));
                if (greeting_draining && ringbuf_avail(&ctx->tx_ring) == 0) {
                    greeting_draining = false;
                }
                /* a waiting caller is not sent to the AI, which was told to stay silent */
                if (!greeting_draining && !draining_end && ctx->handoff.state == HANDOFF_IDLE) {
                    if (mode == MODE_ECHO) {
                        ringbuf_write(&ctx->tx_ring, rx_buf, (size_t)n_samp * sizeof(int16_t));
                    } else if (ai) {
                        if (ringbuf_avail(&ctx->tx_ring) == 0 && has_voice(rx_buf, (size_t)n_samp)) {
                            ctx->last_voice_ms = now_ms();
                            ctx->awaiting_reply = true;
                        }
                        int off = 0;
                        while (off < n_samp && !ctx->ai_error) {
                            size_t space = 800 - ai_batch_len;
                            size_t take = (size_t)(n_samp - off);
                            if (take > space) take = space;
                            memcpy(ai_batch + ai_batch_len, rx_buf + off, take * sizeof(int16_t));
                            ai_batch_len += take;
                            off += (int)take;
                            if (ai_batch_len == 800) {
                                timed_ai_send(ctx, ai, ai_batch, ai_batch_len);
                                ai_batch_len = 0;
                                last_ai_send_ms = now_ms();
                            }
                        }
                    }
                }
            }
        }

        if (ai && !ctx->ai_error && ai_batch_len > 0 && now_ms() - last_ai_send_ms >= 100) {
            timed_ai_send(ctx, ai, ai_batch, ai_batch_len);
            ai_batch_len = 0;
            last_ai_send_ms = now_ms();
        }

        if (ai && ((a_idx >= 0 && pfds[a_idx].revents) || ai_has_pending(ai))) {
            if (!ai_poll(ai)) {
                ctx->ai_done = true;
                ctx->ai_error = true;
            }
        }
        if (ai && ctx->ai_error && ctx->handoff.state != HANDOFF_IDLE) {
            /* a dead session would keep waking the loop; the owner's phone is still ringing */
            note_ai_stats(ctx, ai);
            ai_close(ai);
            ai = NULL;
        }
        if (ctx->probation && ctx->ai_spoke) {
            ctx->probation = false;
            primary_confirmed(cfg, bot);
        }

        if (d_idx >= 0 && (pfds[d_idx].revents & POLLIN)) {
            int16_t rx_buf[640];
            int n_samp;
            while ((n_samp = sip_dial_recv_pcm(sip, rx_buf, 640)) > 0) {
                /* before the answer this is the network's ringing, which the caller does not need */
                if (ctx->handoff.state == HANDOFF_BRIDGED) bridge_queue(&ctx->tx_ring, rx_buf, n_samp);
            }
        }

        switch (handoff_step(&ctx->handoff, sip_dial_state(sip), now_ms(), cfg->handoff_max_seconds)) {
        case HANDOFF_ACT_DIAL: {
            bool dialled = sip_dial(sip, cfg->handoff_number);
            handoff_dialled(&ctx->handoff, dialled, now_ms(), cfg->handoff_ring_seconds);
            ctx->awaiting_reply = false;
            ai_batch_len = 0;
            if (dialled) {
                LOGI(LT_CALL, "Ringing the owner");
                ring_started_ms = now_ms();
                last_tx_audio_ms = ring_started_ms;
                if (ctx->hold_note_due && ai && !ctx->ai_error) ai_send_note(ai, HOLD_NOTE);
            } else {
                LOGW(LT_CALL, "Could not ring the owner");
                give_caller_back(ctx, sip, ai, &deadline_ms);
            }
            ctx->hold_note_due = false;
            break;
        }
        case HANDOFF_ACT_BRIDGE:
            LOGI(LT_CALL, "Owner connected; leaving the call to them");
            note_ai_stats(ctx, ai);
            if (ai) { ai_close(ai); ai = NULL; }
            ai_batch_len = 0;
            ringbuf_clear(&ctx->tx_ring);
            ringbuf_clear(&ctx->owner_ring);
            ctx->bridged = true;
            ctx->ai_done = false;
            greeting_draining = false;
            str_lcpy(ctx->end_reason, "bridged", sizeof(ctx->end_reason));
            if (bot) tg_notify_connected(bot, call_id, caller, ctx->transcript.data);
            ctx->transcript_dirty = false;
            break;
        case HANDOFF_ACT_GIVE_UP:
            give_caller_back(ctx, sip, ai, &deadline_ms);
            break;
        case HANDOFF_ACT_END:
            if (sip_dial_state(sip) == SIP_DIAL_ANSWERED) { /* still talking: the cap ran out */
                str_lcpy(ctx->end_reason, "handoff_cap", sizeof(ctx->end_reason));
            }
            sip_hangup(sip);
            break;
        case HANDOFF_ACT_NONE:
            break;
        }
        if (!sip_in_call(sip)) break;

        /* Send 20 ms outbound RTP tick */
        now = now_ms();
        while (now >= next_tick_ms) {
            int16_t tx_pcm[160] = {0};
            size_t got = ringbuf_read(&ctx->tx_ring, tx_pcm, sizeof(tx_pcm));
            if (got < sizeof(tx_pcm)) {
                memset((uint8_t *)tx_pcm + got, 0, sizeof(tx_pcm) - got);
                if (greeting_draining && got == 0) greeting_draining = false;
            }
            if (ctx->handoff.state == HANDOFF_RINGING) {
                /* ring for the caller once the AI has finished asking them to hold */
                if (got > 0) last_tx_audio_ms = now;
                else if (now - last_tx_audio_ms >= 1000) handoff_ringback(now - ring_started_ms, tx_pcm);
            }
            sip_send_rtp_pcm(sip, tx_pcm);
            if (ctx->handoff.state == HANDOFF_BRIDGED) {
                int16_t out[160] = {0};
                ringbuf_read(&ctx->owner_ring, out, sizeof(out));
                sip_dial_send_pcm(sip, out);
            } else if (rec_on) {
                int16_t rx_tick[160] = {0};
                size_t rgot = ringbuf_read(&ctx->rx_rec_ring, rx_tick, sizeof(rx_tick));
                ulaw_rec_append_mix(&rec, rgot > 0 ? rx_tick : NULL, tx_pcm, 160);
            }
            next_tick_ms += 20;
            if (now > next_tick_ms && (now - next_tick_ms) > 200) next_tick_ms = now + 20;
        }
    }

    if (g_stop && sip_in_call(sip)) {
        str_lcpy(ctx->end_reason, "shutdown", sizeof(ctx->end_reason));
        sip_hangup(sip);
    }

finish:
    {
        /* grab counters before the AI client and Telegram stats go away */
        sip_rtp_stats_t rs;
        sip_get_rtp_stats(sip, &rs);
        ctx->st.rtp_rx = rs.rx;
        ctx->st.rtp_tx = rs.tx;
        ctx->st.rtp_lost = rs.lost;
        note_ai_stats(ctx, ai);
        if (bot) {
            tg_stats_t ts;
            tg_take_stats(bot, &ts);
            ctx->st.tg_calls = ts.calls;
            ctx->st.tg_errors = ts.errors;
            ctx->st.tg_max_ms = ts.max_ms;
        }
    }
    if (ai) ai_close(ai);
    ringbuf_free(&ctx->tx_ring);
    ringbuf_free(&ctx->rx_rec_ring);

    uint64_t dur_ms = now_ms() - call_start_ms;
    const char *cat = ctx->cls.category[0] ? ctx->cls.category : "unclassified";
    const char *sum = ctx->cls.summary[0] ? ctx->cls.summary : "No summary captured.";
    char bridged_sum[600];
    if (ctx->bridged) {
        snprintf(bridged_sum, sizeof(bridged_sum), "Connected to your phone. %s",
                 ctx->cls.summary[0] ? ctx->cls.summary : "");
        sum = bridged_sum;
    }

    {
        /* one line that says how the call went; WARN + recorder dump when something looked off */
        call_stats_t *st = &ctx->st;
        str_lcpy(st->end, ctx->end_reason, sizeof(st->end));
        str_lcpy(st->cat, cat, sizeof(st->cat));
        log_mask_number(caller, st->from, sizeof(st->from));
        if (log_topic_enabled(LT_PII)) str_lcpy(st->from, caller, sizeof(st->from));
        str_lcpy(st->codec, call_codec == SIP_CODEC_AMR ? "AMR" : (call_codec == SIP_CODEC_PCMU ? "PCMU" : "PCMA"),
                 sizeof(st->codec));
        str_lcpy(st->ai, mode == MODE_RUN && ctx->provider[0] ? ctx->provider : "-", sizeof(st->ai));
        stats_finalize(st, dur_ms, stats_cpu_ms());

        char line[512];
        stats_format_summary(st, line, sizeof(line));
        /*
         * A provider can accept the connection and then refuse the first request (no credit, quota).
         * That never shows up at connect time, so learn it here: the main provider errored with a
         * refusal before it said a word. Network drops and our own send failures do not count, unless it
         * was the retry of a tripped provider (see failover_should_trip_after_call). A provider that spoke
         * first (even unprompted) is not tripped here; the next call finds out.
         */
        if (mode == MODE_RUN && cfg->fallback_provider[0] && strcmp(ctx->provider, cfg->provider) == 0 &&
            failover_should_trip_after_call(ctx->probation, ctx->ai_error, ctx->ai_spoke, ctx->ai_error_text)) {
            trip_primary(cfg, bot, ctx->ai_error_text[0] ? ctx->ai_error_text : "failed before it said a word");
        }
        bool abnormal = (ctx->ai_error && !ctx->bridged) || strcmp(ctx->end_reason, "ai_connect_failed") == 0;
        bool flagged = stats_is_flagged(st, abnormal);
        health_note_call(ctx->end_reason, flagged);
        if (flagged) {
            LOGW(LT_CALL, "%s", line);
            log_recorder_dump(4096);
        } else {
            LOGI(LT_CALL, "%s", line);
        }
    }

    if (mode == MODE_RUN && bot) {
        tg_notify_finish(bot, call_id, caller, cat, sum, ctx->classified ? &ctx->cls : NULL);
    }

    if (mode == MODE_RUN && cfg->drive_webhook_url[0]) {
        uint8_t *wav_owned = NULL;
        size_t wav_len = 0;
        if (rec_on) {
            ulaw_rec_finalize_wav(&rec, &wav_len);
            wav_owned = rec.buf;
            rec.buf = NULL;
        }
        char *tx_owned = ctx->transcript.data;
        ctx->transcript.data = NULL;
        drive_upload_async(cfg, call_id, caller, cat, sum,
                           ctx->classified ? &ctx->cls : NULL,
                           tx_owned, ctx->end_reason, dur_ms, wav_owned, wav_len);
    } else if (rec_on) {
        ulaw_rec_free(&rec);
    }

    call_ctx_destroy(ctx);
}

int main(int argc, char **argv) {
    const char *cfg_path = NULL;
    int verbosity = 0; /* -1 = -q, 1 = -v, 2 = -vv */
    int idx = 1;
    while (idx < argc && argv[idx][0] == '-') {
        if (strcmp(argv[idx], "-c") == 0 && idx + 1 < argc) {
            cfg_path = argv[++idx];
            idx++;
        } else if (strcmp(argv[idx], "-v") == 0) {
            verbosity = 1;
            idx++;
        } else if (strcmp(argv[idx], "-vv") == 0) {
            verbosity = 2;
            idx++;
        } else if (strcmp(argv[idx], "-q") == 0) {
            verbosity = -1;
            idx++;
        } else {
            print_usage();
            return 2;
        }
    }
    if (idx >= argc) {
        print_usage();
        return 2;
    }

    const char *cmd = argv[idx];
    run_mode_t mode;
    if (strcmp(cmd, "doctor") == 0) mode = MODE_DOCTOR;
    else if (strcmp(cmd, "echo") == 0) mode = MODE_ECHO;
    else if (strcmp(cmd, "run") == 0) mode = MODE_RUN;
    else if (strcmp(cmd, "heartbeat") == 0) mode = MODE_HEARTBEAT;
    else {
        print_usage();
        return 2;
    }

    tls_global_init();

    screener_config_t cfg;
    bool loaded = config_load(&cfg, cfg_path);
    configure_logging(&cfg, verbosity);
    if (mode == MODE_DOCTOR) {
        int rc = run_doctor(&cfg, loaded);
        config_free(&cfg);
        tls_global_cleanup();
        return rc;
    }
    log_add_secret(cfg.heartbeat_url);
    log_add_secret(cfg.heartbeat_key);
    if (mode == MODE_HEARTBEAT) {
        int rc = (cfg_path && !loaded) ? 1 : run_heartbeat(&cfg);
        config_free(&cfg);
        tls_global_cleanup();
        return rc;
    }
    if ((cfg_path && !loaded) || !cfg.prompt) {
        fprintf(stderr, "Failed to load config or prompt\n");
        config_free(&cfg);
        tls_global_cleanup();
        return 1;
    }

    /* The recorder is cheap (32 KB) and explains a bad call after the fact; keep it on. */
    log_enable_ring(true);
    log_add_secret(cfg.gemini_api_key);
    log_add_secret(cfg.openai_api_key);
    log_add_secret(cfg.telegram_token);
    log_add_secret(cfg.sip_password);
    log_add_secret(cfg.drive_webhook_url);
    log_add_secret(cfg.drive_key);
    log_add_secret(cfg.handoff_number);
    size_t hn = strlen(cfg.handoff_number);
    if (hn > 10) log_add_secret(cfg.handoff_number + hn - 10); /* SIP headers may name it without +91 */

    char err[256] = {0};
    if (!config_validate(&cfg, mode, err, sizeof(err))) {
        fprintf(stderr, "Configuration error: %s\n", err);
        config_free(&cfg);
        tls_global_cleanup();
        return 1;
    }

    greetings_t greetings = {0};
    {
        static const char *const provs[2] = { "gemini", "openai" };
        for (int i = 0; i < 2; i++) {
            /* a provider that can never answer (not PROVIDER, not FALLBACK_PROVIDER) needs no greeting */
            if (strcmp(provs[i], cfg.provider) != 0 && strcmp(provs[i], cfg.fallback_provider) != 0) continue;
            const char *path = greeting_path(&cfg, provs[i]);
            if (!path[0]) continue;
            if (!load_greeting_pcm8k(path, &greetings.by_provider[i].pcm, &greetings.by_provider[i].n)) {
                fprintf(stderr, "Failed to load greeting WAV (need 8k mu-law or 8k/16k mono PCM16): %s\n", path);
                greetings_free(&greetings);
                config_free(&cfg);
                tls_global_cleanup();
                return 1;
            }
            size_t n = greetings.by_provider[i].n;
            LOGI(LT_CALL, "Loaded %s greeting %s (%llu.%02llus @ 8kHz)", provs[i], path,
                 (unsigned long long)(n / 8000ULL), (unsigned long long)(((n % 8000ULL) * 100ULL) / 8000ULL));
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    sip_ctx_t *sip = sip_create(&cfg);
    if (!sip) {
        fprintf(stderr, "Failed to allocate SIP client\n");
        greetings_free(&greetings);
        config_free(&cfg);
        tls_global_cleanup();
        return 1;
    }
    if (!sip_start(sip)) {
        LOGW(LT_CALL, "Initial SIP connect failed; will keep retrying every 5s");
    }

    failover_init(&g_failover);
    tg_bot_t *bot = (mode == MODE_RUN) ? tg_start(cfg.telegram_token, cfg.telegram_chat_id) : NULL;
    if (mode == MODE_RUN) health_start(&cfg, bot);
    tg_set_take_enabled(bot, cfg.handoff_number[0] != '\0');
    LOGI(LT_CALL, "Started in %s mode. Waiting for SIP registration...", cmd);

    active_call_ctx_t *pre_ctx = NULL;
    ai_client_t *pre_ai = NULL;
    uint64_t ring_start_ms = 0;

    while (!g_stop) {
        int sfd = sip_tls_fd(sip);
        int wait_ms = sip_has_pending(sip) ? 0 : sip_next_timeout_ms(sip);
        if (sfd >= 0) {
            struct pollfd pfd = { .fd = sfd, .events = POLLIN, .revents = 0 };
            poll(&pfd, 1, wait_ms);
        } else {
            sleep_ms(wait_ms > 500 ? 500 : wait_ms);
        }

        sip_event_type_t ev = sip_poll(sip);
        health_tick(&cfg, sip, bot);
        if (ev == SIP_EV_INCOMING_RINGING) {
            ring_start_ms = now_ms();
            log_recorder_mark();
        }
        if (ev == SIP_EV_INCOMING_RINGING && mode == MODE_RUN && !pre_ai) {
            bool rec_want = (cfg.drive_webhook_url[0] && cfg.drive_upload_audio);
            pre_ctx = call_ctx_create(rec_want);
            if (pre_ctx) {
                ai_callbacks_t cbs = make_ai_cbs();
                pre_ai = connect_ai(&cfg, &cbs, pre_ctx, true, bot);
                if (!pre_ai) LOGW(LT_CALL, "AI pre-connect during ring failed; will retry on answer");
            }
        } else if (ev == SIP_EV_CALL_ENDED) {
            if (pre_ai) { ai_close(pre_ai); pre_ai = NULL; }
            if (pre_ctx) { call_ctx_destroy(pre_ctx); pre_ctx = NULL; }
        } else if (ev == SIP_EV_INCOMING_ANSWERED) {
            active_call_ctx_t *c = pre_ctx;
            ai_client_t *a = pre_ai;
            pre_ctx = NULL;
            pre_ai = NULL;
            /* How much later than SIP_ANSWER_DELAY we picked up: a blocked loop shows up here. */
            int32_t lag = -1;
            if (ring_start_ms) {
                int64_t over = (int64_t)(now_ms() - ring_start_ms) - cfg.sip_answer_delay_ms;
                lag = over > 0 ? (int32_t)over : 0;
            }
            handle_active_call(&cfg, sip, bot, mode, &greetings, c, a, lag);
            ring_start_ms = 0;
        }
    }

    LOGI(LT_CALL, "Shutting down...");
    health_stop();
    if (pre_ai) ai_close(pre_ai);
    if (pre_ctx) call_ctx_destroy(pre_ctx);
    if (bot) tg_stop(bot);
    /* procd gives us about 5 s after SIGTERM; leave room for the rest of the cleanup */
    if (!drive_wait_idle(3500)) LOGW(LT_NET, "Shutting down while a Drive upload is still running; it is lost");
    sip_destroy(sip);
    greetings_free(&greetings);
    config_free(&cfg);
    log_enable_ring(false);
    tls_global_cleanup();
    return 0;
}

#include "ai.h"
#include "audio.h"
#include "config.h"
#include "drive.h"
#include "sip.h"
#include "telegram.h"
#include "tls.h"
#include "util.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
} active_call_ctx_t;

static active_call_ctx_t *call_ctx_create(bool with_rec) {
    active_call_ctx_t *c = calloc(1, sizeof(active_call_ctx_t));
    if (!c) return NULL;
    if (!ringbuf_init(&c->tx_ring, 8000 * 16 * sizeof(int16_t))) { free(c); return NULL; }
    if (with_rec && !ringbuf_init(&c->rx_rec_ring, 8000 * 2 * sizeof(int16_t))) {
        ringbuf_free(&c->tx_ring);
        free(c);
        return NULL;
    }
    strbuf_init(&c->transcript, 1024);
    str_lcpy(c->end_reason, "caller_or_control_hangup", sizeof(c->end_reason));
    return c;
}

static void call_ctx_destroy(active_call_ctx_t *c) {
    if (!c) return;
    ringbuf_free(&c->tx_ring);
    ringbuf_free(&c->rx_rec_ring);
    strbuf_free(&c->transcript);
    free(c);
}

static void cb_audio(void *ud, const int16_t *pcm8k, size_t samples) {
    active_call_ctx_t *c = (active_call_ctx_t *)ud;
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
    log_msg(LOG_ERROR, "AI session error: %s", reason ? reason : "unknown");
    str_lcpy(c->end_reason, "error", sizeof(c->end_reason));
    c->ai_error = true;
    c->ai_done = true;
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
    };
    return cbs;
}

static void print_usage(void) {
    fprintf(stderr,
            "Usage: airfiber-screener [-c config_path] [-v] <doctor|echo|run>\n"
            "  doctor   Check config, TLS, AMR codec, and greeting WAV\n"
            "  echo     SIP answer + greeting + audio echo test (no AI/Telegram)\n"
            "  run      Full AI call screener (SIP + AI + Telegram + optional Drive)\n");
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
           cfg->drive_webhook_url[0] ? "configured" : "off",
           cfg->drive_upload_audio ? "yes" : "no",
           cfg->drive_upload_logs ? "yes" : "no");

    if (cfg->greeting[0]) {
        int16_t *samples = NULL;
        size_t count = 0;
        if (load_greeting_pcm8k(cfg->greeting, &samples, &count)) {
            printf("Greeting WAV:  %s (%llu.%02llus @ 8kHz OK)\n", cfg->greeting,
                   (unsigned long long)(count / 8000ULL),
                   (unsigned long long)(((count % 8000ULL) * 100ULL) / 8000ULL));
            free(samples);
        } else {
            printf("Greeting WAV:  FAILED to load %s\n", cfg->greeting);
        }
    } else {
        printf("Greeting WAV:  not set\n");
    }

    char err[256] = {0};
    if (config_validate(cfg, MODE_RUN, err, sizeof(err))) {
        printf("Live run cfg:  valid\n");
    } else {
        printf("Live run cfg:  incomplete (%s)\n", err);
    }
    return 0;
}

static void handle_active_call(const screener_config_t *cfg, sip_ctx_t *sip,
                               tg_bot_t *bot, run_mode_t mode,
                               const int16_t *greeting, size_t greeting_samples,
                               active_call_ctx_t *pre_ctx, ai_client_t *pre_ai) {
    const sip_call_info_t *info = sip_active_call(sip);
    char call_id[64];
    char caller[96];
    str_lcpy(call_id, info->call_id, sizeof(call_id));
    str_lcpy(caller, info->caller, sizeof(caller));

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

    if (mode == MODE_RUN && bot) tg_notify_start(bot, call_id, caller);

    ai_client_t *ai = pre_ai;
    if (mode == MODE_RUN && !ai) {
        ai_callbacks_t cbs = make_ai_cbs();
        ai = ai_connect(cfg, &cbs, ctx);
        if (!ai) {
            log_msg(LOG_ERROR, "Failed to connect AI provider (%s); hanging up", cfg->provider);
            str_lcpy(ctx->end_reason, "ai_connect_failed", sizeof(ctx->end_reason));
            sip_hangup(sip);
            goto finish;
        }
    }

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

    while (!g_stop && sip_in_call(sip)) {
        uint64_t now = now_ms();
        if (now >= deadline_ms) {
            log_msg(LOG_INFO, "Call reached max duration (%ds); hanging up", cfg->max_call_seconds);
            str_lcpy(ctx->end_reason, "hard_cap", sizeof(ctx->end_reason));
            sip_hangup(sip);
            break;
        }

        if (mode == MODE_RUN && bot && tg_take_hangup(bot, call_id)) {
            log_msg(LOG_INFO, "Remote Hang Up requested via Telegram");
            str_lcpy(ctx->end_reason, "telegram_hangup", sizeof(ctx->end_reason));
            sip_hangup(sip);
            break;
        }

        if (ctx->ai_done && !draining_end) {
            if (ctx->ai_error || ringbuf_avail(&ctx->tx_ring) == 0) {
                sip_hangup(sip);
                break;
            }
            draining_end = true;
        }
        if (draining_end && ringbuf_avail(&ctx->tx_ring) == 0) {
            sip_hangup(sip);
            break;
        }

        if (mode == MODE_RUN && bot && ctx->transcript_dirty && now >= next_tg_ms) {
            tg_notify_update(bot, call_id, caller, ctx->transcript.data);
            ctx->transcript_dirty = false;
            next_tg_ms = now + 2000;
        }

        struct pollfd pfds[3];
        int nfds = 0;
        int s_idx = -1, r_idx = -1, a_idx = -1;
        int sfd = sip_tls_fd(sip);
        int rfd = sip_rtp_fd(sip);
        int afd = ai ? ai_fd(ai) : -1;
        if (sfd >= 0) { s_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = sfd, .events = POLLIN, .revents = 0 }; }
        if (rfd >= 0) { r_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = rfd, .events = POLLIN, .revents = 0 }; }
        if (afd >= 0) { a_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = afd, .events = POLLIN, .revents = 0 }; }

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
            while ((n_samp = sip_recv_rtp_pcm(sip, rx_buf, 640)) > 0) {
                if (rec_on) ringbuf_write(&ctx->rx_rec_ring, rx_buf, (size_t)n_samp * sizeof(int16_t));
                if (greeting_draining && ringbuf_avail(&ctx->tx_ring) == 0) {
                    greeting_draining = false;
                }
                if (!greeting_draining && !draining_end) {
                    if (mode == MODE_ECHO) {
                        ringbuf_write(&ctx->tx_ring, rx_buf, (size_t)n_samp * sizeof(int16_t));
                    } else if (ai) {
                        int off = 0;
                        while (off < n_samp) {
                            size_t space = 800 - ai_batch_len;
                            size_t take = (size_t)(n_samp - off);
                            if (take > space) take = space;
                            memcpy(ai_batch + ai_batch_len, rx_buf + off, take * sizeof(int16_t));
                            ai_batch_len += take;
                            off += (int)take;
                            if (ai_batch_len == 800) {
                                ai_send_audio(ai, ai_batch, ai_batch_len);
                                ai_batch_len = 0;
                                last_ai_send_ms = now_ms();
                            }
                        }
                    }
                }
            }
        }

        if (ai && ai_batch_len > 0 && now_ms() - last_ai_send_ms >= 100) {
            ai_send_audio(ai, ai_batch, ai_batch_len);
            ai_batch_len = 0;
            last_ai_send_ms = now_ms();
        }

        if (ai && ((a_idx >= 0 && pfds[a_idx].revents) || ai_has_pending(ai))) {
            if (!ai_poll(ai)) {
                ctx->ai_done = true;
                ctx->ai_error = true;
            }
        }

        /* Send 20 ms outbound RTP tick */
        now = now_ms();
        while (now >= next_tick_ms) {
            int16_t tx_pcm[160] = {0};
            size_t got = ringbuf_read(&ctx->tx_ring, tx_pcm, sizeof(tx_pcm));
            if (got < sizeof(tx_pcm)) {
                memset((uint8_t *)tx_pcm + got, 0, sizeof(tx_pcm) - got);
                if (greeting_draining && got == 0) greeting_draining = false;
            }
            sip_send_rtp_pcm(sip, tx_pcm);
            if (rec_on) {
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
    if (ai) ai_close(ai);
    ringbuf_free(&ctx->tx_ring);
    ringbuf_free(&ctx->rx_rec_ring);

    uint64_t dur_ms = now_ms() - call_start_ms;
    const char *cat = ctx->cls.category[0] ? ctx->cls.category : "unclassified";
    const char *sum = ctx->cls.summary[0] ? ctx->cls.summary : "No summary captured.";

    log_msg(LOG_INFO, "Call ended: caller=%s category=%s reason=%s duration=%llu.%01llus",
            caller, cat, ctx->end_reason,
            (unsigned long long)(dur_ms / 1000ULL),
            (unsigned long long)((dur_ms % 1000ULL) / 100ULL));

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
    bool verbose = false;
    int idx = 1;
    while (idx < argc && argv[idx][0] == '-') {
        if (strcmp(argv[idx], "-c") == 0 && idx + 1 < argc) {
            cfg_path = argv[++idx];
            idx++;
        } else if (strcmp(argv[idx], "-v") == 0) {
            verbose = true;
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
    else {
        print_usage();
        return 2;
    }

    if (verbose) log_set_level(LOG_DEBUG);
    tls_global_init();

    screener_config_t cfg;
    bool loaded = config_load(&cfg, cfg_path);
    if (mode == MODE_DOCTOR) {
        int rc = run_doctor(&cfg, loaded);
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

    log_enable_ring(cfg.drive_webhook_url[0] && cfg.drive_upload_logs);

    char err[256] = {0};
    if (!config_validate(&cfg, mode, err, sizeof(err))) {
        fprintf(stderr, "Configuration error: %s\n", err);
        config_free(&cfg);
        tls_global_cleanup();
        return 1;
    }

    int16_t *greeting = NULL;
    size_t greeting_samples = 0;
    if (cfg.greeting[0]) {
        if (!load_greeting_pcm8k(cfg.greeting, &greeting, &greeting_samples)) {
            fprintf(stderr, "Failed to load greeting WAV (need 8k mu-law or 8k/16k mono PCM16): %s\n",
                    cfg.greeting);
            config_free(&cfg);
            tls_global_cleanup();
            return 1;
        }
        log_msg(LOG_INFO, "Loaded greeting %s (%llu.%02llus @ 8kHz)", cfg.greeting,
                (unsigned long long)(greeting_samples / 8000ULL),
                (unsigned long long)(((greeting_samples % 8000ULL) * 100ULL) / 8000ULL));
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    sip_ctx_t *sip = sip_create(&cfg);
    if (!sip) {
        fprintf(stderr, "Failed to allocate SIP client\n");
        free(greeting);
        config_free(&cfg);
        tls_global_cleanup();
        return 1;
    }
    if (!sip_start(sip)) {
        log_msg(LOG_WARN, "Initial SIP connect failed; will keep retrying every 5s");
    }

    tg_bot_t *bot = (mode == MODE_RUN) ? tg_start(cfg.telegram_token, cfg.telegram_chat_id) : NULL;
    log_msg(LOG_INFO, "Started in %s mode. Waiting for SIP registration...", cmd);

    active_call_ctx_t *pre_ctx = NULL;
    ai_client_t *pre_ai = NULL;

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
        if (ev == SIP_EV_INCOMING_RINGING && mode == MODE_RUN && !pre_ai) {
            bool rec_want = (cfg.drive_webhook_url[0] && cfg.drive_upload_audio);
            pre_ctx = call_ctx_create(rec_want);
            if (pre_ctx) {
                ai_callbacks_t cbs = make_ai_cbs();
                pre_ai = ai_connect(&cfg, &cbs, pre_ctx);
                if (!pre_ai) log_msg(LOG_WARN, "AI pre-connect during ring failed; will retry on answer");
            }
        } else if (ev == SIP_EV_CALL_ENDED) {
            if (pre_ai) { ai_close(pre_ai); pre_ai = NULL; }
            if (pre_ctx) { call_ctx_destroy(pre_ctx); pre_ctx = NULL; }
        } else if (ev == SIP_EV_INCOMING_ANSWERED) {
            active_call_ctx_t *c = pre_ctx;
            ai_client_t *a = pre_ai;
            pre_ctx = NULL;
            pre_ai = NULL;
            handle_active_call(&cfg, sip, bot, mode, greeting, greeting_samples, c, a);
        }
    }

    log_msg(LOG_INFO, "Shutting down...");
    if (pre_ai) ai_close(pre_ai);
    if (pre_ctx) call_ctx_destroy(pre_ctx);
    if (bot) tg_stop(bot);
    sip_destroy(sip);
    free(greeting);
    config_free(&cfg);
    log_enable_ring(false);
    tls_global_cleanup();
    return 0;
}

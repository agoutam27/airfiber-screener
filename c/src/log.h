#ifndef SCREENER_LOG_H
#define SCREENER_LOG_H

/*
 * Logging: four levels, a handful of topics, and a small in-RAM "recorder".
 *
 *  - ERROR / WARN / INFO always show up (subject to LOG_LEVEL).
 *  - DEBUG lines only show up for topics that are switched on (LOG_TOPICS).
 *  - The recorder keeps the last ~32 KB of everything (DEBUG included, except
 *    the opt-in topics) in RAM even while the console stays quiet, so a bad
 *    call can be explained after the fact. It never touches flash.
 *  - Secrets registered with log_add_secret() are scrubbed from every line.
 *  - Never log per-packet or per-audio-chunk events; bump a counter instead.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    LOG_ERROR = 0,
    LOG_WARN = 1,
    LOG_INFO = 2,
    LOG_DEBUG = 3,
} log_level_t;

typedef enum {
    LT_CALL = 0, /* call lifecycle, summaries, config */
    LT_SIP,      /* registration, INVITE/BYE handling */
    LT_RTP,      /* media: periodic packet counters only */
    LT_AI,       /* OpenAI / Gemini session */
    LT_TG,       /* Telegram */
    LT_NET,      /* TLS, WebSocket, HTTP, Drive upload */
    LT_PERF,     /* timing: stalls, slow handlers */
    LT_WIRE,     /* opt-in: raw SIP headers (contain phone numbers) */
    LT_PII,      /* opt-in: unmasked phone numbers, transcript text */
    LT_COUNT
} log_topic_t;

#define LOG_BIT(t) (1u << (t))
/* What "all" means. WIRE and PII are never part of it. */
#define LOG_TOPICS_ALL (LOG_BIT(LT_CALL) | LOG_BIT(LT_SIP) | LOG_BIT(LT_RTP) | LOG_BIT(LT_AI) | \
                        LOG_BIT(LT_TG) | LOG_BIT(LT_NET) | LOG_BIT(LT_PERF))

/* ---- configuration ---- */
bool log_parse_level(const char *s, log_level_t *out);
/* "all", "none", or a comma/space separated list ("ai,perf,wire"). Returns false and
 * leaves *mask alone if any token is unknown. */
bool log_parse_topics(const char *s, uint32_t *mask);
void log_configure(log_level_t level, uint32_t topics);
log_level_t log_get_level(void);
bool log_topic_enabled(log_topic_t t);

/* ---- emitting ---- */
bool log_wanted(log_level_t level, log_topic_t topic);
void log_emit(log_level_t level, log_topic_t topic, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
void log_emit_rl(log_level_t level, log_topic_t topic, uint32_t suppressed, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

#define LOGE(topic, ...) do { if (log_wanted(LOG_ERROR, (topic))) log_emit(LOG_ERROR, (topic), __VA_ARGS__); } while (0)
#define LOGW(topic, ...) do { if (log_wanted(LOG_WARN, (topic))) log_emit(LOG_WARN, (topic), __VA_ARGS__); } while (0)
#define LOGI(topic, ...) do { if (log_wanted(LOG_INFO, (topic))) log_emit(LOG_INFO, (topic), __VA_ARGS__); } while (0)
#define LOGD(topic, ...) do { if (log_wanted(LOG_DEBUG, (topic))) log_emit(LOG_DEBUG, (topic), __VA_ARGS__); } while (0)

/* Rate-limited: at most one line per interval per limiter, with "(+N suppressed)". Declare
 * the limiter `static` at the call site. */
typedef struct {
    uint64_t next_ms;
    uint32_t suppressed;
} log_rl_t;

/* A limiter picked by hashing `key` (e.g. a host name), so one noisy host cannot hide another. */
log_rl_t *log_rl_for(const char *key);
bool log_rl_allow(log_rl_t *rl, uint64_t now_ms, uint32_t interval_ms, uint32_t *suppressed);

#define LOG_RL(level, rl, interval_ms, topic, ...)                                              \
    do {                                                                                        \
        uint32_t rl_sup_ = 0;                                                                   \
        if (log_wanted((level), (topic)) && log_rl_allow((rl), now_ms(), (interval_ms), &rl_sup_)) \
            log_emit_rl((level), (topic), rl_sup_, __VA_ARGS__);                                \
    } while (0)

/* ---- privacy ---- */
/* Up to 8 secrets of 8+ chars; every emitted line has them replaced with "***". */
void log_add_secret(const char *secret);
/* Masks all but the last 3 digits ("+919876543210" -> "+*********210"). Strings with fewer
 * than 5 digits ("anonymous") are copied as is. */
void log_mask_number(const char *in, char *out, size_t cap);
/* Returns `in` untouched when the "pii" topic is on, otherwise a masked copy in buf. */
const char *log_number(const char *in, char *buf, size_t cap);

/* ---- recorder (in-RAM ring) ---- */
void log_enable_ring(bool enable);
void log_recorder_mark(void);                      /* remember "now" as the start of a call */
size_t log_recorder_tail(char *out, size_t cap);   /* whole lines logged since the mark (newest kept) */
/* Write the newest `max_bytes` of this call's recorder lines to the console between markers.
 * Does nothing when the console already shows DEBUG. */
void log_recorder_dump(size_t max_bytes);
size_t log_dump_ring(char *out, size_t cap);       /* last cap-1 bytes of the ring */

/* Tests: redirect output (also forces the non-tty format). NULL restores stderr. */
void log_set_sink(FILE *f);

#endif

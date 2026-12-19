#include "log.h"
#include "util.h"

#include <ctype.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG_RING_SIZE (32 * 1024)
#define LOG_MAX_SECRETS 16
#define LOG_SECRET_MIN 8
#define LOG_SECRET_CAP 256
#define LOG_LINE_MAX 1024

/* DEBUG lines of these topics go into the recorder even when the console is quiet. */
#define LOG_RECORDER_TOPICS LOG_TOPICS_ALL

static const char *const g_topic_names[LT_COUNT] = {
    "call", "sip", "rtp", "ai", "tg", "net", "perf", "wire", "pii",
};

static log_level_t g_level = LOG_INFO;
static uint32_t g_topics = LOG_TOPICS_ALL;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static FILE *g_sink = NULL;     /* NULL = stderr */
static int g_tty = -1;          /* -1 = not probed yet */
static uint64_t g_start_ms = 0; /* uptime stamps count from the first log call */

static char *g_ring = NULL;
static uint64_t g_ring_total = 0; /* bytes ever written to the ring */
static uint64_t g_ring_mark = 0;

static char g_secrets[LOG_MAX_SECRETS][LOG_SECRET_CAP];
static size_t g_secret_len[LOG_MAX_SECRETS];
static int g_secret_n = 0;

/* ------------------------------------------------------------------ config */

bool log_parse_level(const char *s, log_level_t *out) {
    if (!s || !out) return false;
    char buf[16];
    size_t n = 0;
    while (*s && isspace((unsigned char)*s)) s++;
    while (*s && !isspace((unsigned char)*s) && n < sizeof(buf) - 1) buf[n++] = (char)tolower((unsigned char)*s++);
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s) return false;
    buf[n] = '\0';
    if (strcmp(buf, "error") == 0 || strcmp(buf, "err") == 0) *out = LOG_ERROR;
    else if (strcmp(buf, "warn") == 0 || strcmp(buf, "warning") == 0) *out = LOG_WARN;
    else if (strcmp(buf, "info") == 0) *out = LOG_INFO;
    else if (strcmp(buf, "debug") == 0) *out = LOG_DEBUG;
    else return false;
    return true;
}

bool log_parse_topics(const char *s, uint32_t *mask) {
    if (!s || !mask) return false;
    uint32_t m = 0;
    bool any = false;
    const char *p = s;
    while (*p) {
        while (*p && (*p == ',' || isspace((unsigned char)*p))) p++;
        if (!*p) break;
        char tok[16];
        size_t n = 0;
        while (*p && *p != ',' && !isspace((unsigned char)*p)) {
            if (n < sizeof(tok) - 1) tok[n] = (char)tolower((unsigned char)*p);
            n++;
            p++;
        }
        if (n >= sizeof(tok)) return false;
        tok[n] = '\0';
        any = true;
        if (strcmp(tok, "all") == 0) { m |= LOG_TOPICS_ALL; continue; }
        if (strcmp(tok, "none") == 0) continue;
        bool found = false;
        for (int i = 0; i < LT_COUNT; i++) {
            if (strcmp(tok, g_topic_names[i]) == 0) { m |= LOG_BIT(i); found = true; break; }
        }
        if (!found) return false;
    }
    if (!any) return false;
    *mask = m;
    return true;
}

void log_configure(log_level_t level, uint32_t topics) {
    g_level = level;
    g_topics = topics;
    /* settle these now, at startup, so threads never race to do it */
    if (g_tty < 0) g_tty = (g_sink == NULL && isatty(2)) ? 1 : 0;
    if (g_start_ms == 0) g_start_ms = now_ms();
}

log_level_t log_get_level(void) { return g_level; }

bool log_topic_enabled(log_topic_t t) { return (g_topics & LOG_BIT(t)) != 0; }

/* ------------------------------------------------------------------ recorder */

void log_enable_ring(bool enable) {
    pthread_mutex_lock(&g_mu);
    if (enable && !g_ring) {
        g_ring = calloc(1, LOG_RING_SIZE);
        g_ring_total = 0;
        g_ring_mark = 0;
    } else if (!enable && g_ring) {
        free(g_ring);
        g_ring = NULL;
        g_ring_total = 0;
        g_ring_mark = 0;
    }
    pthread_mutex_unlock(&g_mu);
}

static void ring_append(const char *s, size_t len) {
    if (!g_ring) return;
    size_t pos = (size_t)(g_ring_total % LOG_RING_SIZE);
    for (size_t i = 0; i < len; i++) {
        g_ring[pos++] = s[i];
        if (pos >= LOG_RING_SIZE) pos = 0;
    }
    g_ring_total += len;
}

/* Copy the newest `take` bytes (take <= LOG_RING_SIZE, take <= g_ring_total). Lock held. */
static void ring_copy_last(char *out, size_t take) {
    size_t end = (size_t)(g_ring_total % LOG_RING_SIZE);
    size_t start = (end + LOG_RING_SIZE - take) % LOG_RING_SIZE;
    size_t first = LOG_RING_SIZE - start;
    if (first >= take) {
        memcpy(out, g_ring + start, take);
    } else {
        memcpy(out, g_ring + start, first);
        memcpy(out + first, g_ring, take - first);
    }
}

void log_recorder_mark(void) {
    pthread_mutex_lock(&g_mu);
    g_ring_mark = g_ring_total;
    pthread_mutex_unlock(&g_mu);
}

/* Newest `cap-1` bytes of [since, now), starting on a line boundary when the front was cut. */
static size_t ring_tail_since(uint64_t since, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    pthread_mutex_lock(&g_mu);
    if (!g_ring || g_ring_total <= since) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    uint64_t avail = g_ring_total - since;
    if (avail > LOG_RING_SIZE) avail = LOG_RING_SIZE;
    size_t take = avail < cap - 1 ? (size_t)avail : cap - 1;
    ring_copy_last(out, take);
    out[take] = '\0';
    size_t n = take;
    if (take < g_ring_total - since) {
        /* front was cut: drop the partial first line */
        char *nl = memchr(out, '\n', take);
        if (nl) {
            n = take - (size_t)(nl + 1 - out);
            memmove(out, nl + 1, n);
            out[n] = '\0';
        }
    }
    pthread_mutex_unlock(&g_mu);
    return n;
}

size_t log_recorder_tail(char *out, size_t cap) { return ring_tail_since(g_ring_mark, out, cap); }

size_t log_dump_ring(char *out, size_t cap) { return ring_tail_since(0, out, cap); }

void log_recorder_dump(size_t max_bytes) {
    if (g_level >= LOG_DEBUG || max_bytes == 0) return;
    char *buf = malloc(max_bytes + 1);
    if (!buf) return;
    size_t n = log_recorder_tail(buf, max_bytes + 1);
    if (n > 0) {
        pthread_mutex_lock(&g_mu);
        FILE *out = g_sink ? g_sink : stderr;
        fputs("--- recorder: what led up to this ---\n", out);
        fwrite(buf, 1, n, out);
        fputs("--- end recorder ---\n", out);
        pthread_mutex_unlock(&g_mu);
    }
    free(buf);
}

/* ------------------------------------------------------------------ privacy */

void log_add_secret(const char *secret) {
    if (!secret) return;
    size_t len = strlen(secret);
    if (len < LOG_SECRET_MIN || len >= LOG_SECRET_CAP) return;
    pthread_mutex_lock(&g_mu);
    bool dup = false;
    for (int i = 0; i < g_secret_n; i++) {
        if (g_secret_len[i] == len && memcmp(g_secrets[i], secret, len) == 0) { dup = true; break; }
    }
    if (!dup && g_secret_n < LOG_MAX_SECRETS) {
        memcpy(g_secrets[g_secret_n], secret, len + 1);
        g_secret_len[g_secret_n] = len;
        g_secret_n++;
    }
    pthread_mutex_unlock(&g_mu);
}

/* Replace every occurrence of every secret in s[0..*len) with "***". Lock held. */
static void scrub_secrets(char *s, size_t *len) {
    for (int i = 0; i < g_secret_n; i++) {
        size_t sl = g_secret_len[i];
        char *p = s;
        while (*len >= sl && (p = strstr(p, g_secrets[i])) != NULL) {
            size_t tail = *len - (size_t)(p - s) - sl;
            memmove(p + 3, p + sl, tail + 1);
            memcpy(p, "***", 3);
            *len = *len - sl + 3;
            p += 3;
        }
    }
}

void log_mask_number(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!in) { out[0] = '\0'; return; }
    size_t digits = 0;
    for (const char *p = in; *p; p++) if (isdigit((unsigned char)*p)) digits++;
    if (digits < 5) { str_lcpy(out, in, cap); return; }
    size_t seen = 0, o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (isdigit((unsigned char)*p)) {
            seen++;
            out[o++] = (digits - seen < 3) ? *p : '*';
        } else {
            out[o++] = *p;
        }
    }
    out[o] = '\0';
}

const char *log_number(const char *in, char *buf, size_t cap) {
    if (!in) return "";
    if (log_topic_enabled(LT_PII)) return in;
    log_mask_number(in, buf, cap);
    return buf;
}

/* ------------------------------------------------------------------ emit */

bool log_wanted(log_level_t level, log_topic_t topic) {
    if (level <= LOG_INFO) return g_ring != NULL || level <= g_level;
    if (level > LOG_DEBUG) return false;
    if (g_level >= LOG_DEBUG && (g_topics & LOG_BIT(topic))) return true;
    return g_ring != NULL && (LOG_RECORDER_TOPICS & LOG_BIT(topic));
}

static void vemit(log_level_t level, log_topic_t topic, uint32_t suppressed, const char *fmt, va_list ap) {
    static const char lvl_ch[] = {'E', 'W', 'I', 'D'};

    bool to_console = level <= g_level && (level < LOG_DEBUG || (g_topics & LOG_BIT(topic)));
    bool to_ring = g_ring != NULL && (level < LOG_DEBUG || (LOG_RECORDER_TOPICS & LOG_BIT(topic)));
    if (!to_console && !to_ring) return;

    if (g_tty < 0) g_tty = (g_sink == NULL && isatty(2)) ? 1 : 0;
    if (g_start_ms == 0) g_start_ms = now_ms();

    char line[LOG_LINE_MAX];
    int prefix;
    if (g_tty == 1) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tm;
        localtime_r(&ts.tv_sec, &tm);
        prefix = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03ld %c %s: ", tm.tm_hour, tm.tm_min,
                          tm.tm_sec, ts.tv_nsec / 1000000L, lvl_ch[level], g_topic_names[topic]);
    } else {
        /* syslog already stamps the date; uptime gives the millisecond timing it lacks */
        uint64_t up = now_ms() - g_start_ms;
        prefix = snprintf(line, sizeof(line), "[%llu.%03llu] %c %s: ", (unsigned long long)(up / 1000),
                          (unsigned long long)(up % 1000), lvl_ch[level], g_topic_names[topic]);
    }
    if (prefix < 0) return;

    int body = vsnprintf(line + prefix, sizeof(line) - (size_t)prefix - 2, fmt, ap);
    if (body < 0) return;
    size_t total = (size_t)prefix + (size_t)body;
    if (total > sizeof(line) - 2) total = sizeof(line) - 2;
    if (suppressed > 0) {
        int extra = snprintf(line + total, sizeof(line) - total - 1, " (+%u suppressed)", suppressed);
        if (extra > 0) total += (size_t)extra;
        if (total > sizeof(line) - 2) total = sizeof(line) - 2;
    }

    pthread_mutex_lock(&g_mu);
    size_t body_len = total - (size_t)prefix;
    scrub_secrets(line + prefix, &body_len);
    total = (size_t)prefix + body_len;
    line[total++] = '\n';
    line[total] = '\0';
    if (to_console) fwrite(line, 1, total, g_sink ? g_sink : stderr);
    if (to_ring) ring_append(line, total);
    pthread_mutex_unlock(&g_mu);
}

void log_emit(log_level_t level, log_topic_t topic, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vemit(level, topic, 0, fmt, ap);
    va_end(ap);
}

void log_emit_rl(log_level_t level, log_topic_t topic, uint32_t suppressed, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vemit(level, topic, suppressed, fmt, ap);
    va_end(ap);
}

bool log_rl_allow(log_rl_t *rl, uint64_t now, uint32_t interval_ms, uint32_t *suppressed) {
    bool ok;
    pthread_mutex_lock(&g_mu);
    if (now >= rl->next_ms) {
        if (suppressed) *suppressed = rl->suppressed;
        rl->suppressed = 0;
        rl->next_ms = now + interval_ms;
        ok = true;
    } else {
        rl->suppressed++;
        ok = false;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

log_rl_t *log_rl_for(const char *key) {
    static log_rl_t slots[8];
    uint32_t h = 2166136261u;
    for (const char *p = key ? key : ""; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return &slots[h % 8];
}

void log_set_sink(FILE *f) {
    g_sink = f;
    g_tty = f ? 0 : -1;
}

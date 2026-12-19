#ifndef SCREENER_STATS_H
#define SCREENER_STATS_H

/*
 * Cheap per-call counters. Hot paths only bump numbers here; one summary line is
 * written at the end of the call (see docs/TROUBLESHOOTING.md for what each field means).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Thresholds for the WARN lines and the "flagged call" recorder dump. */
#define STATS_STALL_DEBUG_MS 100   /* loop gap worth a DEBUG perf line */
#define STATS_STALL_WARN_MS 250    /* loop gap worth a (rate-limited) WARN */
#define STATS_STALL_FLAG_MS 500    /* worst gap that flags a call */
#define STATS_CONN_WARN_MS 4000    /* AI connect time worth a WARN / flag */
#define STATS_REPLY_WARN_MS 4000   /* reply latency worth a WARN / flag */
#define STATS_AIMSG_DEBUG_MS 100   /* AI message handling worth a DEBUG perf line */
#define STATS_REPLY_GAP_MS 600     /* AI silence that separates one reply from the next */
#define STATS_VOICE_PEAK 1000      /* |sample| above this counts as the caller speaking */

typedef struct {
    /* identity (filled in at the end) */
    char end[24];
    char cat[24];
    char from[48];  /* already masked */
    char codec[8];
    char ai[8];
    uint64_t dur_ms;

    /* AI connect */
    int32_t conn_ms;       /* -1 = never connected */
    bool conn_at_ring;
    int32_t answer_lag_ms; /* answered later than SIP_ANSWER_DELAY by this much; -1 = unknown */

    /* reply latency: last caller voice -> first AI audio of the reply */
    uint32_t replies;
    int32_t first_ms;      /* -1 = no reply yet */
    uint64_t lat_sum_ms;
    uint32_t lat_max_ms;

    /* event loop */
    uint32_t stall_n;
    uint32_t stall_max_ms;

    /* process CPU while the call ran */
    uint64_t cpu_start_ms;
    int cpu_pct;           /* -1 = unknown */

    /* media */
    uint32_t rtp_rx, rtp_tx, rtp_lost;

    /* AI session */
    uint32_t aimsg_n, aimsg_max_ms;
    uint32_t aisend_max_ms;

    /* Telegram during the call */
    uint32_t tg_calls, tg_errors, tg_max_ms;
} call_stats_t;

void stats_init(call_stats_t *s);
void stats_note_stall(call_stats_t *s, uint32_t gap_ms);
void stats_note_reply(call_stats_t *s, uint32_t latency_ms);
void stats_note_conn(call_stats_t *s, uint32_t ms, bool at_ring);
/* Fill dur_ms and cpu_pct. cpu_now_ms is user+system CPU of the process (stats_cpu_ms()). */
void stats_finalize(call_stats_t *s, uint64_t dur_ms, uint64_t cpu_now_ms);
uint64_t stats_cpu_ms(void);

/* True when the call deserves the recorder dump and a WARN instead of INFO. */
bool stats_is_flagged(const call_stats_t *s, bool abnormal_end);

/* One line, no trailing newline. Returns the length written (truncated to cap-1). */
size_t stats_format_summary(const call_stats_t *s, char *out, size_t cap);

#endif

#include "stats.h"

#include <stdio.h>
#include <string.h>
#include <sys/resource.h>

void stats_init(call_stats_t *s) {
    memset(s, 0, sizeof(*s));
    s->conn_ms = -1;
    s->answer_lag_ms = -1;
    s->first_ms = -1;
    s->cpu_pct = -1;
    s->cpu_start_ms = stats_cpu_ms();
}

void stats_note_stall(call_stats_t *s, uint32_t gap_ms) {
    s->stall_n++;
    if (gap_ms > s->stall_max_ms) s->stall_max_ms = gap_ms;
}

void stats_note_reply(call_stats_t *s, uint32_t latency_ms) {
    if (s->replies == 0) s->first_ms = (int32_t)latency_ms;
    s->replies++;
    s->lat_sum_ms += latency_ms;
    if (latency_ms > s->lat_max_ms) s->lat_max_ms = latency_ms;
}

void stats_note_conn(call_stats_t *s, uint32_t ms, bool at_ring) {
    s->conn_ms = (int32_t)ms;
    s->conn_at_ring = at_ring;
}

uint64_t stats_cpu_ms(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    uint64_t ms = (uint64_t)ru.ru_utime.tv_sec * 1000ULL + (uint64_t)ru.ru_utime.tv_usec / 1000ULL;
    ms += (uint64_t)ru.ru_stime.tv_sec * 1000ULL + (uint64_t)ru.ru_stime.tv_usec / 1000ULL;
    return ms;
}

void stats_finalize(call_stats_t *s, uint64_t dur_ms, uint64_t cpu_now_ms) {
    s->dur_ms = dur_ms;
    if (dur_ms >= 1000 && cpu_now_ms >= s->cpu_start_ms) {
        s->cpu_pct = (int)(((cpu_now_ms - s->cpu_start_ms) * 100ULL) / dur_ms);
    } else {
        s->cpu_pct = -1;
    }
}

bool stats_is_flagged(const call_stats_t *s, bool abnormal_end) {
    return abnormal_end || s->lat_max_ms > STATS_REPLY_WARN_MS || s->stall_max_ms > STATS_STALL_FLAG_MS ||
           s->conn_ms > STATS_CONN_WARN_MS;
}

size_t stats_format_summary(const call_stats_t *s, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    char conn[24], lag[24], first[24], lat[32], cpu[16];
    if (s->conn_ms >= 0) snprintf(conn, sizeof(conn), "%dms@%s", s->conn_ms, s->conn_at_ring ? "ring" : "answer");
    else snprintf(conn, sizeof(conn), "-");
    if (s->answer_lag_ms >= 0) snprintf(lag, sizeof(lag), "%dms", s->answer_lag_ms);
    else snprintf(lag, sizeof(lag), "-");
    if (s->first_ms >= 0) snprintf(first, sizeof(first), "%dms", s->first_ms);
    else snprintf(first, sizeof(first), "-");
    if (s->replies > 0) snprintf(lat, sizeof(lat), "%llu/%ums", (unsigned long long)(s->lat_sum_ms / s->replies), s->lat_max_ms);
    else snprintf(lat, sizeof(lat), "-");
    if (s->cpu_pct >= 0) snprintf(cpu, sizeof(cpu), "%d%%", s->cpu_pct);
    else snprintf(cpu, sizeof(cpu), "-");

    int n = snprintf(out, cap,
                     "CALL end=%s dur=%llu.%llus cat=%s from=%s codec=%s ai=%s conn=%s answerlag=%s "
                     "first=%s replies=%u lat=%s stall=%u/%ums cpu=%s rtp=%u/%u/%u aimsg=%u/%ums "
                     "aisend=%ums tg=%u/%u/%ums",
                     s->end[0] ? s->end : "-", (unsigned long long)(s->dur_ms / 1000ULL),
                     (unsigned long long)((s->dur_ms % 1000ULL) / 100ULL), s->cat[0] ? s->cat : "-",
                     s->from[0] ? s->from : "-", s->codec[0] ? s->codec : "-", s->ai[0] ? s->ai : "-", conn,
                     lag, first, s->replies, lat, s->stall_n, s->stall_max_ms, cpu, s->rtp_rx, s->rtp_tx,
                     s->rtp_lost, s->aimsg_n, s->aimsg_max_ms, s->aisend_max_ms, s->tg_calls, s->tg_errors,
                     s->tg_max_ms);
    if (n < 0) { out[0] = '\0'; return 0; }
    if ((size_t)n >= cap) return cap - 1;
    return (size_t)n;
}

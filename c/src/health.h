#ifndef SCREENER_HEALTH_H
#define SCREENER_HEALTH_H

/*
 * Health reporting.
 *
 * The daemon keeps a tiny status file in RAM (/tmp) up to date. A separate
 * `heartbeat` command, run from cron, reads it, works out what is wrong (if
 * anything) and tells an outside watcher. Because that command is not part of the
 * daemon, it still reports when the daemon has crashed or been stopped; and when
 * the whole router is down the missing heartbeat is itself the signal.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HEALTH_DEFAULT_FILE "/tmp/airfiber-screener.status"
#define HEALTH_STALE_SECS 120     /* status file not refreshed for this long = hung */
#define HEALTH_SIP_GRACE_SECS 120 /* SIP unregistered this long before the heartbeat says so */
#define HEALTH_WRITE_SECS 30      /* how often the daemon refreshes the file */

typedef struct {
    long pid;
    long ts;            /* health_now_s() at the last write */
    long start_ts;
    char state[12];     /* "running" or "stopped" (clean shutdown) */
    char sip[16];       /* "registered" or "unregistered" */
    long sip_since;     /* health_now_s() when `sip` last changed */
    int sip_alerted;    /* 1 = the daemon already sent a Telegram alert for this outage */
    char last_call_end[32];
    int last_call_flagged;
} health_file_t;

/*
 * Seconds on the monotonic clock (seconds since boot on Linux). The router has no
 * battery clock and steps its wall clock when NTP syncs, so every timestamp in the
 * status file uses this instead; the daemon and `heartbeat` share the same boot.
 */
long health_now_s(void);

bool health_write(const char *path, const health_file_t *f); /* atomic: temp file + rename */
bool health_read(const char *path, health_file_t *f);

typedef enum {
    HEALTH_OK = 0,
    HEALTH_SIP_DOWN,
    HEALTH_SERVICE_DOWN,
    HEALTH_SERVICE_HUNG,
} health_verdict_t;

const char *health_verdict_name(health_verdict_t v);

/* Decide what is wrong. `detail` gets a short human sentence (no secrets). */
health_verdict_t health_judge(const health_file_t *f, bool file_ok, bool pid_alive, long now,
                              char *detail, size_t cap);

/* JSON body for the watcher. Returns length (0 on failure). */
size_t health_build_payload(char *out, size_t cap, const char *name, const char *key,
                            health_verdict_t v, const char *detail, const health_file_t *f, long now);

/*
 * Did the watchdog accept the heartbeat? It answers HTTP 200 even when it refuses one
 * (wrong key), so the body has to say {"ok":true}. `why` gets its "error" text, if any.
 */
bool health_reply_accepted(const char *resp, char *why, size_t why_cap);

bool health_pid_alive(long pid);

/* ---- SIP outage tracking (decides when to send the Telegram alert) ---- */
typedef enum { SIPW_NONE = 0, SIPW_LOST, SIPW_RECOVERED } sipw_event_t;

typedef struct {
    uint64_t since_ms; /* when the current outage started */
    bool in_outage;
    bool alerted;
} sip_watch_t;

/* Starts in "outage" so a SIP that never registers is reported too. */
void sip_watch_init(sip_watch_t *w, uint64_t now_ms);
/* after_ms == 0 turns alerts off. *outage_ms is set for LOST / RECOVERED. */
sipw_event_t sip_watch_update(sip_watch_t *w, bool registered, uint64_t now_ms, uint64_t after_ms,
                              uint64_t *outage_ms);

#endif

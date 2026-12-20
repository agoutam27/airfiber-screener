#include "health.h"
#include "json.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

long health_now_s(void) {
    return (long)(now_ms() / 1000ULL);
}

bool health_write(const char *path, const health_file_t *f) {
    /* mkstemp: a name nobody else can pre-create or point at another file with a symlink */
    char tmp[300];
    if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp)) return false;
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    (void)fchmod(fd, 0644); /* mkstemp makes it 0600; the heartbeat may run as another user */
    FILE *fp = fdopen(fd, "w");
    if (!fp) { close(fd); unlink(tmp); return false; }
    fprintf(fp, "pid=%ld\nts=%ld\nstart_ts=%ld\nstate=%s\nsip=%s\nsip_since=%ld\nsip_alerted=%d\n"
                "last_call_end=%s\nlast_call_flagged=%d\n",
            f->pid, f->ts, f->start_ts, f->state, f->sip, f->sip_since, f->sip_alerted,
            f->last_call_end, f->last_call_flagged);
    bool ok = fflush(fp) == 0 && ferror(fp) == 0;
    if (fclose(fp) != 0) ok = false;
    if (!ok) { unlink(tmp); return false; }
    if (rename(tmp, path) != 0) { unlink(tmp); return false; }
    return true;
}

bool health_read(const char *path, health_file_t *f) {
    memset(f, 0, sizeof(*f));
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    char line[128];
    bool got_pid = false;
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line;
        char *v = str_trim(eq + 1);
        if (strcmp(k, "pid") == 0) { f->pid = atol(v); got_pid = true; }
        else if (strcmp(k, "ts") == 0) f->ts = atol(v);
        else if (strcmp(k, "start_ts") == 0) f->start_ts = atol(v);
        else if (strcmp(k, "state") == 0) str_lcpy(f->state, v, sizeof(f->state));
        else if (strcmp(k, "sip") == 0) str_lcpy(f->sip, v, sizeof(f->sip));
        else if (strcmp(k, "sip_since") == 0) f->sip_since = atol(v);
        else if (strcmp(k, "sip_alerted") == 0) f->sip_alerted = atoi(v);
        else if (strcmp(k, "last_call_end") == 0) str_lcpy(f->last_call_end, v, sizeof(f->last_call_end));
        else if (strcmp(k, "last_call_flagged") == 0) f->last_call_flagged = atoi(v);
    }
    fclose(fp);
    return got_pid;
}

bool health_reply_accepted(const char *resp, char *why, size_t why_cap) {
    if (why && why_cap) why[0] = '\0';
    jval_t *doc = resp ? json_parse(resp, strlen(resp)) : NULL;
    if (!doc) return false;
    bool ok = json_get_bool(doc, "ok", false);
    const char *err = json_get_str(doc, "error");
    if (err && why && why_cap) str_lcpy(why, err, why_cap);
    json_free(doc);
    return ok;
}

bool health_pid_alive(long pid) {
    if (pid <= 0) return false;
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}

const char *health_verdict_name(health_verdict_t v) {
    switch (v) {
    case HEALTH_OK: return "ok";
    case HEALTH_SIP_DOWN: return "sip_down";
    case HEALTH_SERVICE_DOWN: return "service_down";
    case HEALTH_SERVICE_HUNG: return "service_hung";
    }
    return "ok";
}

health_verdict_t health_judge(const health_file_t *f, bool file_ok, bool pid_alive, long now,
                              char *detail, size_t cap) {
    if (!file_ok) {
        snprintf(detail, cap, "no status file: the service is not running (or never started)");
        return HEALTH_SERVICE_DOWN;
    }
    if (strcmp(f->state, "stopped") == 0) {
        snprintf(detail, cap, "the service was stopped");
        return HEALTH_SERVICE_DOWN;
    }
    if (!pid_alive) {
        snprintf(detail, cap, "the process is gone (crashed or killed)");
        return HEALTH_SERVICE_DOWN;
    }
    if (f->ts > now || f->sip_since > now) {
        /* The clock restarts at boot, so a file dated in the future is from before one (and its pid was reused). */
        snprintf(detail, cap, "the status file is from before the last restart; the service is not running");
        return HEALTH_SERVICE_DOWN;
    }
    if (now - f->ts > HEALTH_STALE_SECS) {
        snprintf(detail, cap, "no activity for %ld s; the process is alive but not responding", now - f->ts);
        return HEALTH_SERVICE_HUNG;
    }
    if (strcmp(f->sip, "registered") != 0 && now - f->sip_since >= HEALTH_SIP_GRACE_SECS) {
        long mins = (now - f->sip_since) / 60;
        snprintf(detail, cap, "SIP has not been registered for %ld min; calls are not being answered", mins);
        return HEALTH_SIP_DOWN;
    }
    snprintf(detail, cap, "running, SIP registered");
    return HEALTH_OK;
}

size_t health_build_payload(char *out, size_t cap, const char *name, const char *key,
                            health_verdict_t v, const char *detail, const health_file_t *f, long now) {
    strbuf_t sb;
    strbuf_init(&sb, 256);
    strbuf_append_lit(&sb, "{");
    jbuf_append_kv_str(&sb, "key", key ? key : "", false);
    jbuf_append_kv_str(&sb, "name", name && *name ? name : "airfiber-screener", true);
    jbuf_append_kv_str(&sb, "status", health_verdict_name(v), true);
    jbuf_append_kv_str(&sb, "detail", detail ? detail : "", true);
    jbuf_append_kv_int(&sb, "uptime_s", f && f->start_ts > 0 && now >= f->start_ts ? now - f->start_ts : 0, true);
    jbuf_append_kv_int(&sb, "sip_alerted", f ? f->sip_alerted : 0, true);
    jbuf_append_kv_str(&sb, "last_call", f ? f->last_call_end : "", true);
    jbuf_append_kv_int(&sb, "last_call_flagged", f ? f->last_call_flagged : 0, true);
    strbuf_append_lit(&sb, "}");
    size_t n = 0;
    if (sb.len < cap) {
        memcpy(out, sb.data, sb.len + 1);
        n = sb.len;
    }
    strbuf_free(&sb);
    return n;
}

void sip_watch_init(sip_watch_t *w, uint64_t now_ms) {
    w->since_ms = now_ms;
    w->in_outage = true;
    w->alerted = false;
}

sipw_event_t sip_watch_update(sip_watch_t *w, bool registered, uint64_t now_ms, uint64_t after_ms,
                              uint64_t *outage_ms) {
    if (registered) {
        sipw_event_t ev = SIPW_NONE;
        if (w->alerted) {
            if (outage_ms) *outage_ms = now_ms - w->since_ms;
            ev = SIPW_RECOVERED;
        }
        w->in_outage = false;
        w->alerted = false;
        return ev;
    }
    if (!w->in_outage) {
        w->in_outage = true;
        w->since_ms = now_ms;
    }
    if (!w->alerted && after_ms > 0 && now_ms - w->since_ms >= after_ms) {
        w->alerted = true;
        if (outage_ms) *outage_ms = now_ms - w->since_ms;
        return SIPW_LOST;
    }
    return SIPW_NONE;
}

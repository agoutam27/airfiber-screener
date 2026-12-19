#include "drive.h"
#include "http.h"
#include "json.h"
#include "util.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *prefix;
    size_t prefix_len;
    const uint8_t *wav_bytes;
    size_t wav_len;
    const char *mid;
    size_t mid_len;
    const char *logs_escaped_json; /* JSON string literal including quotes */
    size_t logs_len;
    const char *suffix;
    size_t suffix_len;
} drive_stream_t;

static bool drive_stream_cb(tls_conn_t *tls, int timeout_ms, void *ud) {
    drive_stream_t *ds = (drive_stream_t *)ud;
    if (ds->prefix_len > 0 && !tls_write_all(tls, ds->prefix, ds->prefix_len, timeout_ms)) return false;

    if (ds->wav_bytes && ds->wav_len > 0) {
        /* Stream base64 in 3 KB -> 4 KB stack chunks (zero extra heap!) */
        char b64[4096 + 4];
        size_t off = 0;
        while (off < ds->wav_len) {
            size_t chunk = ds->wav_len - off;
            if (chunk > 3072) chunk = 3072;
            size_t elen = base64_encode(ds->wav_bytes + off, chunk, b64, sizeof(b64));
            if (elen == 0 || !tls_write_all(tls, b64, elen, timeout_ms)) return false;
            off += chunk;
        }
    }

    if (ds->mid_len > 0 && !tls_write_all(tls, ds->mid, ds->mid_len, timeout_ms)) return false;
    if (ds->logs_len > 0 && !tls_write_all(tls, ds->logs_escaped_json, ds->logs_len, timeout_ms)) return false;
    if (ds->suffix_len > 0 && !tls_write_all(tls, ds->suffix, ds->suffix_len, timeout_ms)) return false;
    return true;
}

bool drive_upload_call(const screener_config_t *cfg,
                       const char *call_id, const char *caller,
                       const char *category, const char *summary,
                       const call_classification_t *cls,
                       const char *transcript, const char *end_reason,
                       uint64_t duration_ms,
                       const uint8_t *wav_bytes, size_t wav_len) {
    if (!cfg || !cfg->drive_webhook_url[0]) return false;

    strbuf_t prefix;
    strbuf_init(&prefix, 2048);
    strbuf_append_lit(&prefix, "{");
    jbuf_append_kv_str(&prefix, "key", cfg->drive_key, false);
    jbuf_append_kv_str(&prefix, "call_id", call_id ? call_id : "", true);
    jbuf_append_kv_str(&prefix, "caller", caller ? caller : "", true);
    jbuf_append_kv_str(&prefix, "category", category ? category : "unclassified", true);
    jbuf_append_kv_str(&prefix, "summary", summary ? summary : "", true);
    jbuf_append_kv_str(&prefix, "end_reason", end_reason ? end_reason : "", true);
    strbuf_appendf(&prefix, ",\"duration_seconds\":%llu.%02llu",
                   (unsigned long long)(duration_ms / 1000ULL),
                   (unsigned long long)((duration_ms % 1000ULL) / 10ULL));

    strbuf_append_lit(&prefix, ",\"details\":{");
    if (cls) {
        jbuf_append_kv_str(&prefix, "caller_name", cls->caller_name, false);
        jbuf_append_kv_str(&prefix, "company", cls->company, true);
        jbuf_append_kv_str(&prefix, "role", cls->role, true);
        jbuf_append_kv_str(&prefix, "purpose", cls->purpose, true);
        jbuf_append_kv_str(&prefix, "message", cls->message, true);
        jbuf_append_kv_str(&prefix, "callback", cls->callback, true);
        jbuf_append_kv_str(&prefix, "urgency", cls->urgency, true);
        jbuf_append_kv_str(&prefix, "language", cls->language, true);
    }
    strbuf_append_lit(&prefix, "}");
    jbuf_append_kv_str(&prefix, "transcript", transcript ? transcript : "", true);

    bool has_audio = (cfg->drive_upload_audio && wav_bytes && wav_len > 0);
    size_t b64_total = 0;
    const char *mid = "";
    if (has_audio) {
        b64_total = ((wav_len + 2) / 3) * 4;
        strbuf_append_lit(&prefix, ",\"audio_filename\":\"call_ulaw.wav\",\"audio_wav_b64\":\"");
        mid = "\"";
    }

    strbuf_t logs_json;
    strbuf_init(&logs_json, 16);
    /* With the "pii" topic on, the ring holds unmasked numbers; never ship those off the device. */
    bool logs_wanted = cfg->drive_upload_logs;
    if (logs_wanted && log_topic_enabled(LT_PII)) {
        static log_rl_t rl_pii;
        LOG_RL(LOG_WARN, &rl_pii, 3600000, LT_NET,
               "Not attaching logs to the Drive upload: LOG_TOPICS includes pii, so they hold phone numbers");
        logs_wanted = false;
    }
    if (logs_wanted) {
        char *logs = malloc(32768);
        if (logs) {
            log_dump_ring(logs, 32768);
            strbuf_append_lit(&logs_json, ",\"logs\":");
            jbuf_append_str(&logs_json, logs);
            free(logs);
        }
    }

    drive_stream_t ds = {
        .prefix = prefix.data,
        .prefix_len = prefix.len,
        .wav_bytes = has_audio ? wav_bytes : NULL,
        .wav_len = has_audio ? wav_len : 0,
        .mid = mid,
        .mid_len = strlen(mid),
        .logs_escaped_json = logs_json.data,
        .logs_len = logs_json.len,
        .suffix = "}",
        .suffix_len = 1,
    };
    size_t total_len = ds.prefix_len + b64_total + ds.mid_len + ds.logs_len + ds.suffix_len;

    char resp[512] = {0};
    int status = http_post_stream(cfg->drive_webhook_url, total_len,
                                  drive_stream_cb, &ds,
                                  resp, sizeof(resp), NULL, 30000, true, -1);

    strbuf_free(&prefix);
    strbuf_free(&logs_json);

    if (status >= 200 && status < 300) {
        LOGD(LT_NET, "Uploaded call %s to Drive webhook", call_id);
        return true;
    }
    LOGW(LT_NET, "Drive webhook upload failed (http=%d)", status);
    return false;
}

typedef struct {
    char webhook_url[512];
    bool upload_audio;
    bool upload_logs;
    char call_id[64];
    char caller[96];
    char category[32];
    char summary[512];
    call_classification_t cls;
    bool has_cls;
    char *transcript;
    char end_reason[32];
    uint64_t duration_ms;
    uint8_t *wav_bytes;
    size_t wav_len;
} drive_async_job_t;

/* Uploads in flight, so shutdown can wait for them instead of pulling TLS and logging out from under them. */
static pthread_mutex_t g_up_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_up_cv = PTHREAD_COND_INITIALIZER;
static int g_up_running;

static void upload_done(void) {
    pthread_mutex_lock(&g_up_mu);
    g_up_running--;
    pthread_cond_broadcast(&g_up_cv);
    pthread_mutex_unlock(&g_up_mu);
}

bool drive_wait_idle(int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_up_mu);
    while (g_up_running > 0) {
        if (pthread_cond_timedwait(&g_up_cv, &g_up_mu, &ts) != 0) break;
    }
    bool idle = g_up_running == 0;
    pthread_mutex_unlock(&g_up_mu);
    return idle;
}

static void *drive_worker(void *arg) {
    drive_async_job_t *j = (drive_async_job_t *)arg;
    screener_config_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    str_lcpy(tmp.drive_webhook_url, j->webhook_url, sizeof(tmp.drive_webhook_url));
    tmp.drive_upload_audio = j->upload_audio;
    tmp.drive_upload_logs = j->upload_logs;

    drive_upload_call(&tmp, j->call_id, j->caller, j->category, j->summary,
                      j->has_cls ? &j->cls : NULL,
                      j->transcript, j->end_reason, j->duration_ms,
                      j->wav_bytes, j->wav_len);

    free(j->transcript);
    free(j->wav_bytes);
    free(j);
    upload_done();
    return NULL;
}

void drive_upload_async(const screener_config_t *cfg,
                        const char *call_id, const char *caller,
                        const char *category, const char *summary,
                        const call_classification_t *cls,
                        char *transcript_owned, const char *end_reason,
                        uint64_t duration_ms,
                        uint8_t *wav_owned, size_t wav_len) {
    if (!cfg || !cfg->drive_webhook_url[0]) {
        free(transcript_owned);
        free(wav_owned);
        return;
    }
    drive_async_job_t *j = calloc(1, sizeof(drive_async_job_t));
    if (!j) {
        free(transcript_owned);
        free(wav_owned);
        return;
    }
    str_lcpy(j->webhook_url, cfg->drive_webhook_url, sizeof(j->webhook_url));
    j->upload_audio = cfg->drive_upload_audio;
    j->upload_logs = cfg->drive_upload_logs;
    str_lcpy(j->call_id, call_id, sizeof(j->call_id));
    str_lcpy(j->caller, caller, sizeof(j->caller));
    str_lcpy(j->category, category, sizeof(j->category));
    str_lcpy(j->summary, summary, sizeof(j->summary));
    if (cls) { j->cls = *cls; j->has_cls = true; }
    j->transcript = transcript_owned;
    str_lcpy(j->end_reason, end_reason, sizeof(j->end_reason));
    j->duration_ms = duration_ms;
    j->wav_bytes = wav_owned;
    j->wav_len = wav_len;

    pthread_mutex_lock(&g_up_mu);
    g_up_running++;
    pthread_mutex_unlock(&g_up_mu);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_t thr;
    if (pthread_create(&thr, &attr, drive_worker, j) != 0) {
        pthread_attr_destroy(&attr);
        drive_worker(j);
        return;
    }
    pthread_attr_destroy(&attr);
}

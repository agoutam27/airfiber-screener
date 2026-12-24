#include "telegram.h"
#include "http.h"
#include "json.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TG_ALERT_SLOTS 8

typedef enum {
    TG_JOB_START = 0,
    TG_JOB_UPDATE,
    TG_JOB_FINISH,
    TG_JOB_ALERT,
} tg_job_type_t;

typedef struct tg_job {
    tg_job_type_t type;
    char call_id[64];
    char caller[96];
    char category[32];
    char *text;
    call_classification_t *cls;
    bool connected;     /* TG_JOB_UPDATE: the owner is on the call, so no Take call button */
    uint32_t alert_seq; /* TG_JOB_ALERT: id the caller can ask about */
    struct tg_job *next;
} tg_job_t;

struct tg_bot {
    char token[128];
    long long chat_id;

    pthread_mutex_t mu;
    pthread_cond_t cond;
    pthread_cond_t stop_cond;
    int stop_pipe[2];
    bool stopping;

    char active_call_id[64];
    long long active_msg_id;
    char hangup_call_id[64];
    bool take_enabled;          /* offer Take call on the live card */
    char pickup_call_id[64];    /* the owner tapped Take call */

    tg_job_t *q_head;
    tg_job_t *q_tail;
    int q_count;

    pthread_t send_thr;
    pthread_t poll_thr;
    bool send_started;
    bool poll_started;

    /* requests made since the last tg_take_stats(); guarded by mu */
    tg_stats_t stats;

    /* Outcome of the most recent alerts (tg_notify_text), indexed by seq % size; guarded by mu */
    uint32_t alert_next_seq;
    struct { uint32_t seq; int res; } alert_res[TG_ALERT_SLOTS]; /* res: 0 pending, 1 sent, -1 failed */
};

static bool tg_api(tg_bot_t *bot, const char *method, const char *json_body,
                   char *resp, size_t resp_cap, int timeout_ms, int cancel_fd) {
    if (resp && resp_cap > 0) resp[0] = '\0';
    char url[256];
    snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/%s", bot->token, method);
    uint64_t t0 = now_ms();
    int status = http_post_json(url, NULL, json_body, strlen(json_body),
                                resp, resp_cap, NULL, timeout_ms, false, cancel_fd);
    uint32_t took = (uint32_t)(now_ms() - t0);
    bool ok = (status >= 200 && status < 300) ||
              (status == 400 && strcmp(method, "editMessageText") == 0 && resp &&
               strstr(resp, "message is not modified"));
    /* getUpdates is a ~45 s long poll; its duration says nothing about CPU load or latency. */
    if (strcmp(method, "getUpdates") != 0) {
        LOGD(LT_TG, "Telegram %s took %u ms (http=%d)", method, took, status);
        pthread_mutex_lock(&bot->mu);
        bot->stats.calls++;
        if (!ok) bot->stats.errors++;
        if (took > bot->stats.max_ms) bot->stats.max_ms = took;
        pthread_mutex_unlock(&bot->mu);
    }
    if (ok) return true;
    if (cancel_fd >= 0) {
        pthread_mutex_lock(&bot->mu);
        bool stopping = bot->stopping;
        pthread_mutex_unlock(&bot->mu);
        if (stopping) return false;
    }
    /* Offline, every retry would log this; once a minute is plenty. */
    static log_rl_t rl_fail;
    LOG_RL(LOG_WARN, &rl_fail, 60000, LT_TG, "Telegram %s failed (http=%d)", method, status);
    return false;
}

static void append_card_text(strbuf_t *sb, const char *caller, const char *transcript) {
    strbuf_t txt;
    strbuf_init(&txt, 512);
    strbuf_appendf(&txt, "Incoming call: %.200s", caller ? caller : "unknown");
    if (transcript && *transcript) {
        size_t tlen = strlen(transcript);
        size_t max_t = (txt.len + 2 < 4000) ? (4000 - txt.len - 2) : 0;
        const char *start = utf8_tail_start(transcript, tlen, max_t);
        strbuf_append_lit(&txt, "\n\n");
        strbuf_append(&txt, start, strlen(start));
    }
    jbuf_append_str(sb, txt.data);
    strbuf_free(&txt);
}

static void append_detail_line(strbuf_t *sb, const char *label, const char *val) {
    if (val && *val) strbuf_appendf(sb, "\n%s: %s", label, val);
}

/* The buttons under a live call card. */
static void append_keyboard(strbuf_t *sb, const char *call_id, bool take) {
    strbuf_append_lit(sb, ",\"reply_markup\":{\"inline_keyboard\":[[");
    if (take) strbuf_appendf(sb, "{\"text\":\"Take call\",\"callback_data\":\"take:%s\"},", call_id);
    strbuf_appendf(sb, "{\"text\":\"Hang Up\",\"callback_data\":\"hangup:%s\"}]]}}", call_id);
}

static void process_job(tg_bot_t *bot, const tg_job_t *job) {
    char resp[1024] = {0};
    strbuf_t sb;
    strbuf_init(&sb, 1024);

    if (job->type == TG_JOB_START) {
        strbuf_appendf(&sb, "{\"chat_id\":%lld,\"text\":", bot->chat_id);
        append_card_text(&sb, job->caller, "");
        append_keyboard(&sb, job->call_id, bot->take_enabled);
        if (tg_api(bot, "sendMessage", sb.data, resp, sizeof(resp), 20000, -1)) {
            jval_t *doc = json_parse(resp, strlen(resp));
            if (doc) {
                const jval_t *res = json_get(doc, "result");
                long long mid = json_get_int64(res, "message_id", 0);
                if (mid > 0) {
                    pthread_mutex_lock(&bot->mu);
                    str_lcpy(bot->active_call_id, job->call_id, sizeof(bot->active_call_id));
                    bot->active_msg_id = mid;
                    pthread_mutex_unlock(&bot->mu);
                }
                json_free(doc);
            }
        }
    } else if (job->type == TG_JOB_UPDATE) {
        pthread_mutex_lock(&bot->mu);
        long long mid = (strcmp(bot->active_call_id, job->call_id) == 0) ? bot->active_msg_id : 0;
        bool take = bot->take_enabled && !job->connected;
        pthread_mutex_unlock(&bot->mu);
        if (mid > 0) {
            strbuf_appendf(&sb, "{\"chat_id\":%lld,\"message_id\":%lld,\"text\":", bot->chat_id, mid);
            append_card_text(&sb, job->caller, job->text);
            append_keyboard(&sb, job->call_id, take);
            tg_api(bot, "editMessageText", sb.data, resp, sizeof(resp), 20000, -1);
        }
    } else if (job->type == TG_JOB_ALERT) {
        strbuf_appendf(&sb, "{\"chat_id\":%lld,\"text\":", bot->chat_id);
        jbuf_append_str(&sb, job->text ? job->text : "");
        strbuf_append_lit(&sb, "}");
        bool sent = sb.data && tg_api(bot, "sendMessage", sb.data, resp, sizeof(resp), 20000, -1);
        pthread_mutex_lock(&bot->mu);
        if (bot->alert_res[job->alert_seq % TG_ALERT_SLOTS].seq == job->alert_seq)
            bot->alert_res[job->alert_seq % TG_ALERT_SLOTS].res = sent ? 1 : -1;
        pthread_mutex_unlock(&bot->mu);
    } else if (job->type == TG_JOB_FINISH) {
        pthread_mutex_lock(&bot->mu);
        long long mid = (strcmp(bot->active_call_id, job->call_id) == 0) ? bot->active_msg_id : 0;
        if (mid > 0) {
            bot->active_call_id[0] = '\0';
            bot->active_msg_id = 0;
        }
        pthread_mutex_unlock(&bot->mu);

        strbuf_t card;
        strbuf_init(&card, 1024);
        strbuf_appendf(&card, "Call ended: %s\nCategory: %s\n%s",
                       job->caller,
                       job->category[0] ? job->category : "unclassified",
                       (job->text && *job->text) ? job->text : "No summary captured.");
        if (job->cls) {
            append_detail_line(&card, "Caller name", job->cls->caller_name);
            append_detail_line(&card, "Company", job->cls->company);
            append_detail_line(&card, "Role", job->cls->role);
            append_detail_line(&card, "Purpose", job->cls->purpose);
            append_detail_line(&card, "Message", job->cls->message);
            append_detail_line(&card, "Callback", job->cls->callback);
            append_detail_line(&card, "Urgency", job->cls->urgency);
            append_detail_line(&card, "Language", job->cls->language);
        }
        size_t clamped = utf8_clamp_end(card.data, 4096);
        card.data[clamped] = '\0';
        card.len = clamped;

        if (mid > 0) {
            strbuf_appendf(&sb, "{\"chat_id\":%lld,\"message_id\":%lld,\"text\":", bot->chat_id, mid);
            jbuf_append_str(&sb, card.data);
            strbuf_append_lit(&sb, ",\"reply_markup\":{\"inline_keyboard\":[]}}");
            tg_api(bot, "editMessageText", sb.data, resp, sizeof(resp), 20000, -1);
        } else {
            strbuf_appendf(&sb, "{\"chat_id\":%lld,\"text\":", bot->chat_id);
            jbuf_append_str(&sb, card.data);
            strbuf_append_lit(&sb, "}");
            tg_api(bot, "sendMessage", sb.data, resp, sizeof(resp), 20000, -1);
        }
        strbuf_free(&card);
    }
    strbuf_free(&sb);
}

static void *send_worker(void *arg) {
    tg_bot_t *bot = (tg_bot_t *)arg;
    while (1) {
        pthread_mutex_lock(&bot->mu);
        while (!bot->stopping && !bot->q_head) {
            pthread_cond_wait(&bot->cond, &bot->mu);
        }
        if (bot->stopping && !bot->q_head) {
            pthread_mutex_unlock(&bot->mu);
            break;
        }
        tg_job_t *job = bot->q_head;
        bot->q_head = job->next;
        if (!bot->q_head) bot->q_tail = NULL;
        bot->q_count--;
        pthread_mutex_unlock(&bot->mu);

        process_job(bot, job);
        free(job->text);
        free(job->cls);
        free(job);
    }
    return NULL;
}

void tg_take_stats(tg_bot_t *bot, tg_stats_t *out) {
    if (!bot || !out) return;
    pthread_mutex_lock(&bot->mu);
    *out = bot->stats;
    memset(&bot->stats, 0, sizeof(bot->stats));
    pthread_mutex_unlock(&bot->mu);
}

static void wait_backoff(tg_bot_t *bot, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&bot->mu);
    if (!bot->stopping) pthread_cond_timedwait(&bot->stop_cond, &bot->mu, &ts);
    pthread_mutex_unlock(&bot->mu);
}

/*
 * getUpdates is requested with limit=1 and a callback_query echoes the whole
 * original message (up to 4096 chars, each possibly escaped to 6 bytes), so
 * one update stays well under this cap.
 */
#define TG_POLL_RESP_CAP (48 * 1024)

/*
 * Pull the first "update_id" out of a getUpdates body, which may be truncated
 * or otherwise unparseable. The key is the first member of each update object,
 * so it precedes any user text; user text cannot match because its quotes are
 * escaped.
 */
static bool scan_update_id(const char *resp, long long *id_out) {
    static const char key[] = "\"update_id\"";
    const char *k = strstr(resp, key);
    if (!k) return false;
    k += sizeof(key) - 1;
    while (*k == ' ' || *k == ':') k++;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(k, &end, 10);
    if (end == k || errno != 0 || v < 0) return false;
    *id_out = v;
    return true;
}

/*
 * Handle one getUpdates response body, advancing *offset past every update seen.
 * Returns false if the body could not be parsed. In that case *offset is still
 * moved past the offending update when its id is recoverable, so the poll loop
 * never re-fetches the same poisoned update forever.
 */
static bool process_updates(tg_bot_t *bot, const char *resp, long long *offset) {
    jval_t *doc = json_parse(resp, strlen(resp));
    if (!doc) {
        long long uid;
        if (scan_update_id(resp, &uid) && uid + 1 > *offset) {
            LOGW(LT_TG, "Telegram getUpdates: skipping unparseable update %lld", uid);
            *offset = uid + 1;
        }
        return false;
    }
    const jval_t *arr = json_get(doc, "result");
    if (arr && arr->type == JSON_ARRAY) {
        for (size_t i = 0; i < arr->u.arr.count; i++) {
            const jval_t *upd = json_at(arr, i);
            long long uid = json_get_int64(upd, "update_id", 0);
            if (uid + 1 > *offset) *offset = uid + 1;

            const jval_t *cq = json_get(upd, "callback_query");
            if (!cq) continue;
            const jval_t *from = json_get(cq, "from");
            const jval_t *msg = json_get(cq, "message");
            const jval_t *chat = json_get(msg, "chat");
            long long from_id = json_get_int64(from, "id", 0);
            long long msg_chat_id = json_get_int64(chat, "id", 0);
            long long mid = json_get_int64(msg, "message_id", 0);
            const char *data = json_get_str(cq, "data");
            const char *qid = json_get_str(cq, "id");

            if (from_id != bot->chat_id || msg_chat_id != bot->chat_id || !data) continue;
            bool take = strncmp(data, "take:", 5) == 0;
            if (!take && strncmp(data, "hangup:", 7) != 0) continue;

            const char *cid = data + (take ? 5 : 7);
            bool matched = false;
            pthread_mutex_lock(&bot->mu);
            if ((!take || bot->take_enabled) && strcmp(bot->active_call_id, cid) == 0 && bot->active_msg_id == mid) {
                if (take) str_lcpy(bot->pickup_call_id, cid, sizeof(bot->pickup_call_id));
                else str_lcpy(bot->hangup_call_id, cid, sizeof(bot->hangup_call_id));
                matched = true;
            }
            pthread_mutex_unlock(&bot->mu);

            if (qid) {
                strbuf_t ans;
                strbuf_init(&ans, 128);
                strbuf_append_lit(&ans, "{\"callback_query_id\":");
                jbuf_append_str(&ans, qid);
                strbuf_appendf(&ans, ",\"text\":\"%s\"}",
                               !matched ? "Call already ended" : take ? "Ringing your phone" : "Call ended");
                char dummy[256];
                tg_api(bot, "answerCallbackQuery", ans.data, dummy, sizeof(dummy), 10000, -1);
                strbuf_free(&ans);
            }
        }
    }
    json_free(doc);
    return true;
}

static void *poll_worker(void *arg) {
    tg_bot_t *bot = (tg_bot_t *)arg;
    long long offset = 0;
    int backoff_ms = 1000;
    char *resp = malloc(TG_POLL_RESP_CAP);
    if (!resp) return NULL;

    while (1) {
        pthread_mutex_lock(&bot->mu);
        bool stop = bot->stopping;
        pthread_mutex_unlock(&bot->mu);
        if (stop) break;

        char req[160];
        snprintf(req, sizeof(req),
                 "{\"offset\":%lld,\"limit\":1,\"timeout\":45,\"allowed_updates\":[\"callback_query\"]}",
                 offset);
        if (!tg_api(bot, "getUpdates", req, resp, TG_POLL_RESP_CAP, 55000, bot->stop_pipe[0])) {
            pthread_mutex_lock(&bot->mu);
            bool stopping = bot->stopping;
            pthread_mutex_unlock(&bot->mu);
            if (stopping) break;
            wait_backoff(bot, backoff_ms);
            if (backoff_ms < 30000) backoff_ms *= 2;
            continue;
        }
        backoff_ms = 1000;

        if (!process_updates(bot, resp, &offset)) wait_backoff(bot, 1000);
    }
    free(resp);
    return NULL;
}

tg_bot_t *tg_start(const char *token, long long chat_id) {
    if (!token || !*token || chat_id <= 0) return NULL;
    tg_bot_t *bot = calloc(1, sizeof(tg_bot_t));
    if (!bot) return NULL;
    str_lcpy(bot->token, token, sizeof(bot->token));
    bot->chat_id = chat_id;
    bot->stop_pipe[0] = bot->stop_pipe[1] = -1;
    if (pipe(bot->stop_pipe) != 0) { free(bot); return NULL; }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(bot->stop_pipe[i], F_GETFL, 0);
        if (fl >= 0) fcntl(bot->stop_pipe[i], F_SETFL, fl | O_NONBLOCK);
    }

    pthread_mutex_init(&bot->mu, NULL);
    pthread_cond_init(&bot->cond, NULL);
    pthread_cond_init(&bot->stop_cond, NULL);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 128 * 1024);
    if (pthread_create(&bot->send_thr, &attr, send_worker, bot) == 0) {
        bot->send_started = true;
    }
    if (bot->send_started && pthread_create(&bot->poll_thr, &attr, poll_worker, bot) == 0) {
        bot->poll_started = true;
    }
    pthread_attr_destroy(&attr);

    if (!bot->send_started || !bot->poll_started) {
        tg_stop(bot);
        return NULL;
    }
    return bot;
}

static void enqueue_job(tg_bot_t *bot, tg_job_t *job) {
    if (!bot || !job) {
        if (job) { free(job->text); free(job->cls); free(job); }
        return;
    }
    pthread_mutex_lock(&bot->mu);
    /* Coalesce pending TG_JOB_UPDATE for the same call */
    if (job->type == TG_JOB_UPDATE) {
        for (tg_job_t *cur = bot->q_head; cur; cur = cur->next) {
            if (cur->type == TG_JOB_UPDATE && strcmp(cur->call_id, job->call_id) == 0) {
                free(cur->text);
                cur->text = job->text;
                cur->connected = cur->connected || job->connected;
                pthread_mutex_unlock(&bot->mu);
                free(job->cls);
                free(job);
                return;
            }
        }
        if (bot->q_count >= 8) {
            pthread_mutex_unlock(&bot->mu);
            free(job->text);
            free(job->cls);
            free(job);
            return;
        }
    }
    if (bot->q_tail) bot->q_tail->next = job;
    else bot->q_head = job;
    bot->q_tail = job;
    bot->q_count++;
    pthread_cond_signal(&bot->cond);
    pthread_mutex_unlock(&bot->mu);
}

void tg_notify_start(tg_bot_t *bot, const char *call_id, const char *caller) {
    if (!bot) return;
    tg_job_t *j = calloc(1, sizeof(tg_job_t));
    if (!j) return;
    j->type = TG_JOB_START;
    str_lcpy(j->call_id, call_id, sizeof(j->call_id));
    str_lcpy(j->caller, caller, sizeof(j->caller));
    enqueue_job(bot, j);
}

void tg_notify_update(tg_bot_t *bot, const char *call_id, const char *caller, const char *transcript) {
    if (!bot) return;
    tg_job_t *j = calloc(1, sizeof(tg_job_t));
    if (!j) return;
    j->type = TG_JOB_UPDATE;
    str_lcpy(j->call_id, call_id, sizeof(j->call_id));
    str_lcpy(j->caller, caller, sizeof(j->caller));
    j->text = transcript ? strdup(transcript) : NULL;
    enqueue_job(bot, j);
}

void tg_notify_connected(tg_bot_t *bot, const char *call_id, const char *caller, const char *transcript) {
    if (!bot) return;
    tg_job_t *j = calloc(1, sizeof(tg_job_t));
    if (!j) return;
    j->type = TG_JOB_UPDATE;
    j->connected = true;
    str_lcpy(j->call_id, call_id, sizeof(j->call_id));
    str_lcpy(j->caller, caller, sizeof(j->caller));
    strbuf_t text;
    strbuf_init(&text, 512);
    if (transcript && *transcript) strbuf_appendf(&text, "%s\n\n", transcript);
    strbuf_append_lit(&text, "Connected to your phone.");
    j->text = text.data ? strdup(text.data) : NULL;
    strbuf_free(&text);
    enqueue_job(bot, j);
}

void tg_notify_finish(tg_bot_t *bot, const char *call_id, const char *caller,
                      const char *category, const char *summary, const call_classification_t *cls) {
    if (!bot) return;
    tg_job_t *j = calloc(1, sizeof(tg_job_t));
    if (!j) return;
    j->type = TG_JOB_FINISH;
    str_lcpy(j->call_id, call_id, sizeof(j->call_id));
    str_lcpy(j->caller, caller, sizeof(j->caller));
    str_lcpy(j->category, category, sizeof(j->category));
    j->text = summary ? strdup(summary) : NULL;
    if (cls) {
        j->cls = malloc(sizeof(call_classification_t));
        if (j->cls) *j->cls = *cls;
    }
    enqueue_job(bot, j);
}

uint32_t tg_notify_text(tg_bot_t *bot, const char *text) {
    if (!bot || !text) return 0;
    tg_job_t *j = calloc(1, sizeof(tg_job_t));
    if (!j) return 0;
    j->type = TG_JOB_ALERT;
    j->text = strdup(text);
    if (!j->text) { free(j); return 0; }
    pthread_mutex_lock(&bot->mu);
    uint32_t seq = ++bot->alert_next_seq;
    if (seq == 0) seq = ++bot->alert_next_seq; /* 0 means "not queued" */
    bot->alert_res[seq % TG_ALERT_SLOTS].seq = seq;
    bot->alert_res[seq % TG_ALERT_SLOTS].res = 0;
    pthread_mutex_unlock(&bot->mu);
    j->alert_seq = seq;
    enqueue_job(bot, j);
    return seq;
}

int tg_alert_status(tg_bot_t *bot, uint32_t seq) {
    if (!bot || seq == 0) return -1;
    pthread_mutex_lock(&bot->mu);
    int res = bot->alert_res[seq % TG_ALERT_SLOTS].seq == seq ? bot->alert_res[seq % TG_ALERT_SLOTS].res : -1;
    pthread_mutex_unlock(&bot->mu);
    return res;
}

void tg_set_take_enabled(tg_bot_t *bot, bool enabled) {
    if (!bot) return;
    pthread_mutex_lock(&bot->mu);
    bot->take_enabled = enabled;
    pthread_mutex_unlock(&bot->mu);
}

bool tg_take_pickup(tg_bot_t *bot, const char *call_id) {
    if (!bot || !call_id) return false;
    bool hit = false;
    pthread_mutex_lock(&bot->mu);
    if (strcmp(bot->pickup_call_id, call_id) == 0) {
        bot->pickup_call_id[0] = '\0';
        hit = true;
    }
    pthread_mutex_unlock(&bot->mu);
    return hit;
}

bool tg_take_hangup(tg_bot_t *bot, const char *call_id) {
    if (!bot || !call_id) return false;
    bool hit = false;
    pthread_mutex_lock(&bot->mu);
    if (strcmp(bot->hangup_call_id, call_id) == 0) {
        bot->hangup_call_id[0] = '\0';
        hit = true;
    }
    pthread_mutex_unlock(&bot->mu);
    return hit;
}

void tg_stop(tg_bot_t *bot) {
    if (!bot) return;
    pthread_mutex_lock(&bot->mu);
    bot->stopping = true;
    pthread_cond_broadcast(&bot->cond);
    pthread_cond_broadcast(&bot->stop_cond);
    pthread_mutex_unlock(&bot->mu);

    if (bot->stop_pipe[1] >= 0) {
        char b = 1;
        ssize_t ign = write(bot->stop_pipe[1], &b, 1);
        (void)ign;
    }

    if (bot->send_started) pthread_join(bot->send_thr, NULL);
    if (bot->poll_started) pthread_join(bot->poll_thr, NULL);

    while (bot->q_head) {
        tg_job_t *j = bot->q_head;
        bot->q_head = j->next;
        free(j->text);
        free(j->cls);
        free(j);
    }
    if (bot->stop_pipe[0] >= 0) close(bot->stop_pipe[0]);
    if (bot->stop_pipe[1] >= 0) close(bot->stop_pipe[1]);
    pthread_cond_destroy(&bot->cond);
    pthread_cond_destroy(&bot->stop_cond);
    pthread_mutex_destroy(&bot->mu);
    free(bot);
}

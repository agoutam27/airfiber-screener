#ifndef SCREENER_TELEGRAM_H
#define SCREENER_TELEGRAM_H

#include "ai.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct tg_bot tg_bot_t;

typedef struct {
    uint32_t calls;   /* API requests (long-poll getUpdates excluded) */
    uint32_t errors;
    uint32_t max_ms;  /* slowest request */
} tg_stats_t;

tg_bot_t *tg_start(const char *token, long long chat_id);
void tg_stop(tg_bot_t *bot);

void tg_notify_start(tg_bot_t *bot, const char *call_id, const char *caller);
void tg_notify_update(tg_bot_t *bot, const char *call_id, const char *caller, const char *transcript);
void tg_notify_finish(tg_bot_t *bot, const char *call_id, const char *caller,
                      const char *category, const char *summary, const call_classification_t *cls);

/* Show a Take call button next to Hang Up on live call cards. Set once, before the first call. */
void tg_set_take_enabled(tg_bot_t *bot, bool enabled);
/* The card of a call that was just handed to the owner: says so and keeps only Hang Up. */
void tg_notify_connected(tg_bot_t *bot, const char *call_id, const char *caller, const char *transcript);

/*
 * Send a plain message (used for health alerts). Queued; never blocks. It is tried once.
 * Returns an id for tg_alert_status(), or 0 if it could not be queued.
 */
uint32_t tg_notify_text(tg_bot_t *bot, const char *text);

/* 0 = still waiting to be sent, 1 = Telegram accepted it, -1 = it failed (or the id is unknown). */
int tg_alert_status(tg_bot_t *bot, uint32_t seq);

/* Returns the counters gathered since the previous call, then resets them. */
void tg_take_stats(tg_bot_t *bot, tg_stats_t *out);

/* Returns true if the owner tapped Hang Up for this call_id (and clears it). */
bool tg_take_hangup(tg_bot_t *bot, const char *call_id);
/* Same for Take call. */
bool tg_take_pickup(tg_bot_t *bot, const char *call_id);

#endif

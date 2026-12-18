#ifndef SCREENER_TELEGRAM_H
#define SCREENER_TELEGRAM_H

#include "ai.h"
#include <stdbool.h>

typedef struct tg_bot tg_bot_t;

tg_bot_t *tg_start(const char *token, long long chat_id);
void tg_stop(tg_bot_t *bot);

void tg_notify_start(tg_bot_t *bot, const char *call_id, const char *caller);
void tg_notify_update(tg_bot_t *bot, const char *call_id, const char *caller, const char *transcript);
void tg_notify_finish(tg_bot_t *bot, const char *call_id, const char *caller,
                      const char *category, const char *summary, const call_classification_t *cls);

/* Returns true if the owner tapped Hang Up for this call_id (and clears it). */
bool tg_take_hangup(tg_bot_t *bot, const char *call_id);

#endif

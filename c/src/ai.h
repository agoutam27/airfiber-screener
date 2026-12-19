#ifndef SCREENER_AI_H
#define SCREENER_AI_H

#include "config.h"
#include "util.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char category[32];
    char summary[512];
    char caller_name[128];
    char company[128];
    char role[128];
    char purpose[256];
    char message[512];
    char callback[128];
    char urgency[128];
    char language[32];
} call_classification_t;

typedef struct {
    void (*on_audio)(void *userdata, const int16_t *pcm8k, size_t samples);
    void (*on_interrupted)(void *userdata);
    void (*on_transcript)(void *userdata, const char *speaker, const char *text);
    void (*on_classified)(void *userdata, const call_classification_t *cls);
    void (*on_end_call)(void *userdata, const char *category);
    void (*on_turn_complete)(void *userdata);
    void (*on_error)(void *userdata, const char *reason);
} ai_callbacks_t;

typedef struct ai_client ai_client_t;

typedef struct {
    uint32_t msgs;        /* messages handled */
    uint32_t max_msg_ms;  /* slowest parse + handle */
} ai_stats_t;

ai_client_t *ai_connect(const screener_config_t *cfg, const ai_callbacks_t *cbs, void *userdata);
int ai_fd(const ai_client_t *ai);
bool ai_has_pending(const ai_client_t *ai);
bool ai_send_audio(ai_client_t *ai, const int16_t *pcm8k, size_t samples);
bool ai_poll(ai_client_t *ai);
const ai_stats_t *ai_get_stats(const ai_client_t *ai);
void ai_close(ai_client_t *ai);

/* Exposed for unit tests */
bool ai_build_setup_json(const screener_config_t *cfg, strbuf_t *out);

#endif

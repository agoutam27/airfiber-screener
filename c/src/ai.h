#ifndef SCREENER_AI_H
#define SCREENER_AI_H

#include "config.h"
#include "json.h"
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
    /* The model wants the caller put through. Return false if that is not possible. May be NULL. */
    bool (*on_connect_owner)(void *userdata, const char *reason);
} ai_callbacks_t;

typedef struct ai_client ai_client_t;

typedef struct {
    uint32_t msgs;        /* messages handled */
    uint32_t max_msg_ms;  /* slowest parse + handle */
} ai_stats_t;

typedef enum {
    AI_FAIL_NONE = 0,
    AI_FAIL_NETWORK,   /* no answer, timeout, 5xx: a bad moment, not the provider's decision */
    AI_FAIL_REJECTED,  /* HTTP 4xx, an error in the setup reply, or closed on us: key, quota or model */
} ai_fail_t;

ai_client_t *ai_connect(const screener_config_t *cfg, const ai_callbacks_t *cbs, void *userdata);
/* Connect to a specific provider ("gemini" or "openai"); see ai.c for budget_ms and why. */
ai_client_t *ai_connect_as(const screener_config_t *cfg, const char *provider, const ai_callbacks_t *cbs,
                           void *userdata, int budget_ms, ai_fail_t *why);
const char *ai_provider_name(const ai_client_t *ai);
int ai_fd(const ai_client_t *ai);
bool ai_has_pending(const ai_client_t *ai);
bool ai_send_audio(ai_client_t *ai, const int16_t *pcm8k, size_t samples);
bool ai_poll(ai_client_t *ai);
/* Tell the model something that happened on the line, and have it act on it now. */
bool ai_send_note(ai_client_t *ai, const char *text);
const ai_stats_t *ai_get_stats(const ai_client_t *ai);
void ai_close(ai_client_t *ai);

/* Exposed for unit tests */
/* Text for an OpenAI "response.done" with status "failed": keeps the error type/code so the breaker can read it. */
void ai_openai_failure_text(const jval_t *response, char *out, size_t cap);
bool ai_build_setup_json(const screener_config_t *cfg, strbuf_t *out);
bool ai_build_setup_json_for(const screener_config_t *cfg, const char *provider, strbuf_t *out);
/* The reply to a tool call, and the message ai_send_note() sends. */
void ai_tool_response_json(bool openai, const char *id, const char *name, bool ok, strbuf_t *out);
void ai_note_json(bool openai, const char *text, strbuf_t *out);

#endif

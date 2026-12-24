#ifndef SCREENER_CONFIG_H
#define SCREENER_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    MODE_DOCTOR = 0,
    MODE_ECHO,
    MODE_RUN,
    MODE_HEARTBEAT,
} run_mode_t;

typedef struct {
    char provider[16];          /* "gemini" or "openai" */
    char fallback_provider[16]; /* "" = none; otherwise the other provider, used when `provider` turns us away */
    int fallback_retry_min;     /* how long to stay on the fallback before trying `provider` again */
    char owner_name[64];
    char owner_name_hi[64];

    char gemini_api_key[256];
    char gemini_model[64];
    char gemini_voice[64];

    char openai_api_key[256];
    char openai_model[64];
    char openai_voice[64];

    char telegram_token[128];
    long long telegram_chat_id;

    char sip_identity[128];
    char sip_registrar[128];
    char sip_proxy[128];
    char sip_username[128];
    char sip_password[128];
    char sip_realm[128];
    char sip_instance_id[128];
    char sip_user_agent[64];
    bool sip_verify_server;
    char sip_codec[16];         /* "auto", "amr", "pcmu", "pcma" */
    int sip_answer_delay_ms;

    char greeting[256];
    char greeting_gemini[256];  /* optional per-provider greeting; falls back to `greeting` */
    char greeting_openai[256];
    int greeting_delay_ms;
    char prompt_file[256];
    int max_call_seconds;

    char handoff_number[24];    /* "+91..." rung to take a call over; "" = no handoff at all */
    char owner_nicknames[128];  /* comma-separated; a caller using one is put through at once */
    int handoff_ring_seconds;
    int handoff_max_seconds;    /* cap on the call once the owner has joined */

    char drive_webhook_url[512];
    char drive_key[128];        /* shared secret the Apps Script checks (DRIVE_KEY script property) */
    bool drive_upload_audio;
    bool drive_upload_logs;

    int alert_sip_after_s;      /* Telegram alert when SIP stays unregistered this long; 0 = off */
    char heartbeat_url[512];    /* outside watcher (see docs/ALERTS.md); empty = no heartbeat */
    char heartbeat_key[128];
    char heartbeat_name[48];
    char status_file[200];

    char log_level[16];         /* "" = not set; see log_parse_level */
    char log_topics[64];        /* "" = not set; see log_parse_topics */
    int unknown_keys;           /* keys in the config file we do not recognise */
    bool loose_file_mode;       /* config file is readable by group/other (it holds every secret) */
    char first_unknown[32];

    char *prompt;               /* heap-allocated rendered prompt */
} screener_config_t;

void config_init_defaults(screener_config_t *cfg);
bool config_load(screener_config_t *cfg, const char *path);
bool config_render_prompt(screener_config_t *cfg, const char *template_text);
bool config_validate(const screener_config_t *cfg, run_mode_t mode, char *err, size_t err_cap);
void config_free(screener_config_t *cfg);

#endif

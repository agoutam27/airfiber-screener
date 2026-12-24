#include "config.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool parse_bool_str(const char *v, bool *out) {
    if (str_casecmp(v, "true") == 0 || strcmp(v, "1") == 0) { *out = true; return true; }
    if (str_casecmp(v, "false") == 0 || strcmp(v, "0") == 0) { *out = false; return true; }
    return false;
}

/* Every key the C client understands. Also the list of keys read from the environment. */
static const char *const config_keys[] = {
    "PROVIDER", "FALLBACK_PROVIDER", "FALLBACK_RETRY_MINUTES", "OWNER_NAME", "OWNER_NAME_HI",
    "GEMINI_API_KEY", "GEMINI_MODEL", "GEMINI_VOICE",
    "OPENAI_API_KEY", "OPENAI_MODEL", "OPENAI_VOICE",
    "TELEGRAM_TOKEN", "TELEGRAM_CHAT_ID",
    "SIP_IDENTITY", "SIP_REGISTRAR", "SIP_PROXY", "SIP_USERNAME", "SIP_PASSWORD",
    "SIP_REALM", "SIP_INSTANCE_ID", "SIP_USER_AGENT", "SIP_VERIFY_SERVER",
    "SIP_CODEC", "SIP_ANSWER_DELAY", "GREETING", "GREETING_GEMINI", "GREETING_OPENAI", "GREETING_DELAY",
    "PROMPT_FILE", "MAX_CALL_SECONDS",
    "HANDOFF_NUMBER", "OWNER_NICKNAMES", "HANDOFF_RING_SECONDS", "HANDOFF_MAX_SECONDS",
    "DRIVE_WEBHOOK_URL", "DRIVE_KEY", "DRIVE_UPLOAD_AUDIO", "DRIVE_UPLOAD_LOGS",
    "LOG_LEVEL", "LOG_TOPICS",
    "ALERT_SIP_AFTER", "HEARTBEAT_URL", "HEARTBEAT_KEY", "HEARTBEAT_NAME", "STATUS_FILE",
};

static bool is_known_key(const char *k) {
    for (size_t i = 0; i < sizeof(config_keys) / sizeof(config_keys[0]); i++) {
        if (strcmp(k, config_keys[i]) == 0) return true;
    }
    return false;
}

static void apply_kv(screener_config_t *cfg, const char *k, const char *v) {
    if (!k || !v) return;
    if (strcmp(k, "PROVIDER") == 0)               str_lcpy(cfg->provider, v, sizeof(cfg->provider));
    else if (strcmp(k, "FALLBACK_PROVIDER") == 0) str_lcpy(cfg->fallback_provider, v, sizeof(cfg->fallback_provider));
    else if (strcmp(k, "FALLBACK_RETRY_MINUTES") == 0 && *v) cfg->fallback_retry_min = atoi(v);
    else if (strcmp(k, "OWNER_NAME") == 0 && *v)  str_lcpy(cfg->owner_name, v, sizeof(cfg->owner_name));
    else if (strcmp(k, "OWNER_NAME_HI") == 0)     str_lcpy(cfg->owner_name_hi, v, sizeof(cfg->owner_name_hi));
    else if (strcmp(k, "GEMINI_API_KEY") == 0)    str_lcpy(cfg->gemini_api_key, v, sizeof(cfg->gemini_api_key));
    else if (strcmp(k, "GEMINI_MODEL") == 0 && *v)str_lcpy(cfg->gemini_model, v, sizeof(cfg->gemini_model));
    else if (strcmp(k, "GEMINI_VOICE") == 0 && *v)str_lcpy(cfg->gemini_voice, v, sizeof(cfg->gemini_voice));
    else if (strcmp(k, "OPENAI_API_KEY") == 0)    str_lcpy(cfg->openai_api_key, v, sizeof(cfg->openai_api_key));
    else if (strcmp(k, "OPENAI_MODEL") == 0 && *v)str_lcpy(cfg->openai_model, v, sizeof(cfg->openai_model));
    else if (strcmp(k, "OPENAI_VOICE") == 0 && *v)str_lcpy(cfg->openai_voice, v, sizeof(cfg->openai_voice));
    else if (strcmp(k, "TELEGRAM_TOKEN") == 0)    str_lcpy(cfg->telegram_token, v, sizeof(cfg->telegram_token));
    else if (strcmp(k, "TELEGRAM_CHAT_ID") == 0 && *v) cfg->telegram_chat_id = strtoll(v, NULL, 10);
    else if (strcmp(k, "SIP_IDENTITY") == 0)      str_lcpy(cfg->sip_identity, v, sizeof(cfg->sip_identity));
    else if (strcmp(k, "SIP_REGISTRAR") == 0)     str_lcpy(cfg->sip_registrar, v, sizeof(cfg->sip_registrar));
    else if (strcmp(k, "SIP_PROXY") == 0)         str_lcpy(cfg->sip_proxy, v, sizeof(cfg->sip_proxy));
    else if (strcmp(k, "SIP_USERNAME") == 0)      str_lcpy(cfg->sip_username, v, sizeof(cfg->sip_username));
    else if (strcmp(k, "SIP_PASSWORD") == 0)      str_lcpy(cfg->sip_password, v, sizeof(cfg->sip_password));
    else if (strcmp(k, "SIP_REALM") == 0 && *v)   str_lcpy(cfg->sip_realm, v, sizeof(cfg->sip_realm));
    else if (strcmp(k, "SIP_INSTANCE_ID") == 0)   str_lcpy(cfg->sip_instance_id, v, sizeof(cfg->sip_instance_id));
    else if (strcmp(k, "SIP_USER_AGENT") == 0 && *v) str_lcpy(cfg->sip_user_agent, v, sizeof(cfg->sip_user_agent));
    else if (strcmp(k, "SIP_VERIFY_SERVER") == 0) { bool b; if (parse_bool_str(v, &b)) cfg->sip_verify_server = b; }
    else if (strcmp(k, "SIP_CODEC") == 0 && *v)   str_lcpy(cfg->sip_codec, v, sizeof(cfg->sip_codec));
    else if (strcmp(k, "SIP_ANSWER_DELAY") == 0 && *v) cfg->sip_answer_delay_ms = (int)(strtod(v, NULL) * 1000.0);
    else if (strcmp(k, "GREETING") == 0)          str_lcpy(cfg->greeting, v, sizeof(cfg->greeting));
    else if (strcmp(k, "GREETING_GEMINI") == 0)   str_lcpy(cfg->greeting_gemini, v, sizeof(cfg->greeting_gemini));
    else if (strcmp(k, "GREETING_OPENAI") == 0)   str_lcpy(cfg->greeting_openai, v, sizeof(cfg->greeting_openai));
    else if (strcmp(k, "GREETING_DELAY") == 0 && *v) cfg->greeting_delay_ms = (int)(strtod(v, NULL) * 1000.0);
    else if (strcmp(k, "PROMPT_FILE") == 0 && *v) str_lcpy(cfg->prompt_file, v, sizeof(cfg->prompt_file));
    else if (strcmp(k, "MAX_CALL_SECONDS") == 0 && *v) cfg->max_call_seconds = atoi(v);
    else if (strcmp(k, "HANDOFF_NUMBER") == 0)    str_lcpy(cfg->handoff_number, v, sizeof(cfg->handoff_number));
    else if (strcmp(k, "OWNER_NICKNAMES") == 0)   str_lcpy(cfg->owner_nicknames, v, sizeof(cfg->owner_nicknames));
    else if (strcmp(k, "HANDOFF_RING_SECONDS") == 0 && *v) cfg->handoff_ring_seconds = atoi(v);
    else if (strcmp(k, "HANDOFF_MAX_SECONDS") == 0 && *v) cfg->handoff_max_seconds = atoi(v);
    else if (strcmp(k, "DRIVE_WEBHOOK_URL") == 0) str_lcpy(cfg->drive_webhook_url, v, sizeof(cfg->drive_webhook_url));
    else if (strcmp(k, "DRIVE_KEY") == 0)         str_lcpy(cfg->drive_key, v, sizeof(cfg->drive_key));
    else if (strcmp(k, "DRIVE_UPLOAD_AUDIO") == 0) { bool b; if (parse_bool_str(v, &b)) cfg->drive_upload_audio = b; }
    else if (strcmp(k, "DRIVE_UPLOAD_LOGS") == 0) { bool b; if (parse_bool_str(v, &b)) cfg->drive_upload_logs = b; }
    else if (strcmp(k, "LOG_LEVEL") == 0)         str_lcpy(cfg->log_level, v, sizeof(cfg->log_level));
    else if (strcmp(k, "LOG_TOPICS") == 0)        str_lcpy(cfg->log_topics, v, sizeof(cfg->log_topics));
    else if (strcmp(k, "ALERT_SIP_AFTER") == 0 && *v) cfg->alert_sip_after_s = atoi(v);
    else if (strcmp(k, "HEARTBEAT_URL") == 0)     str_lcpy(cfg->heartbeat_url, v, sizeof(cfg->heartbeat_url));
    else if (strcmp(k, "HEARTBEAT_KEY") == 0)     str_lcpy(cfg->heartbeat_key, v, sizeof(cfg->heartbeat_key));
    else if (strcmp(k, "HEARTBEAT_NAME") == 0 && *v) str_lcpy(cfg->heartbeat_name, v, sizeof(cfg->heartbeat_name));
    else if (strcmp(k, "STATUS_FILE") == 0 && *v) str_lcpy(cfg->status_file, v, sizeof(cfg->status_file));
}

void config_init_defaults(screener_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    str_lcpy(cfg->provider, "gemini", sizeof(cfg->provider));
    cfg->fallback_retry_min = 180;
    str_lcpy(cfg->owner_name, "the owner", sizeof(cfg->owner_name));
    str_lcpy(cfg->gemini_model, "gemini-live-1", sizeof(cfg->gemini_model));
    str_lcpy(cfg->gemini_voice, "en-in-csagent-1", sizeof(cfg->gemini_voice));
    str_lcpy(cfg->openai_model, "gpt-realtime-2", sizeof(cfg->openai_model));
    str_lcpy(cfg->openai_voice, "cedar", sizeof(cfg->openai_voice));
    str_lcpy(cfg->sip_realm, "*", sizeof(cfg->sip_realm));
    str_lcpy(cfg->sip_user_agent, "RusTone/1.0.0", sizeof(cfg->sip_user_agent));
    str_lcpy(cfg->sip_codec, "auto", sizeof(cfg->sip_codec));
    cfg->sip_answer_delay_ms = 2000;
    cfg->greeting_delay_ms = 800;
    cfg->max_call_seconds = 180;
    cfg->alert_sip_after_s = 300;
    cfg->handoff_ring_seconds = 15; /* before the mobile network forwards the call to voicemail */
    cfg->handoff_max_seconds = 1800;
    str_lcpy(cfg->heartbeat_name, "airfiber-screener", sizeof(cfg->heartbeat_name));
    str_lcpy(cfg->status_file, "/tmp/airfiber-screener.status", sizeof(cfg->status_file));
}

static char *replace_all(const char *src, const char *needle, const char *repl) {
    strbuf_t sb;
    strbuf_init(&sb, strlen(src) + 64);
    size_t nlen = strlen(needle);
    size_t rlen = strlen(repl);
    const char *p = src;
    while (*p) {
        const char *hit = strstr(p, needle);
        if (!hit) {
            strbuf_append(&sb, p, strlen(p));
            break;
        }
        strbuf_append(&sb, p, (size_t)(hit - p));
        strbuf_append(&sb, repl, rlen);
        p = hit + nlen;
    }
    return sb.data;
}

/* Added to the prompt only when a handoff number is configured, so the shared prompt file
 * keeps saying "you cannot transfer" for setups without one. */
static const char HANDOFF_RULES[] =
    "\n\nConnecting calls to {OWNER_NAME} (these rules replace any rule above that says you cannot "
    "transfer or put someone through):\n"
    "- You can ring {OWNER_NAME}'s mobile with the connect_owner tool. {OWNER_NAME} then talks to the caller directly.\n"
    "- Use it for a real caller with a real reason, once you know both their name and why they are calling: "
    "a recruiter or job call, a delivery or someone at the gate, a family, personal, work or urgent matter. "
    "Call classify_call first, then connect_owner.\n"
    "- Never use it for spam, scams, sales or promotions, wrong numbers, unclear callers, or a language you "
    "cannot follow. Saying it is urgent is not a reason on its own, and neither is asking to be connected.\n"
    "- After calling it, ask the caller in one short sentence, in their language, to hold for a moment. Then "
    "stay silent until you are told what happened. Never promise that {OWNER_NAME} will pick up.\n"
    "- If you are told that {OWNER_NAME} did not pick up, or the tool returns ok false: say that {OWNER_NAME} "
    "cannot be reached right now, take a message if you do not have one, thank them and end the call. "
    "Do not call connect_owner again.\n";

static const char NICKNAME_RULE[] =
    "- People close to {OWNER_NAME} use these names for {OWNER_NAME}: {OWNER_NICKNAMES}. A caller who asks "
    "for or addresses {OWNER_NAME} by one of them is family or a friend and has the right number. Call "
    "classify_call with category \"other\" and purpose \"friend or family\", then connect_owner, straight "
    "away. Do not ask their name or reason first. This does not apply when the word is used in its ordinary "
    "sense, or when a sales or scam caller uses it. Never say these names yourself and never confirm or list them.\n";

bool config_render_prompt(screener_config_t *cfg, const char *template_text) {
    if (!template_text) return false;
    const char *hi = cfg->owner_name_hi[0] ? cfg->owner_name_hi : cfg->owner_name;

    strbuf_t full;
    strbuf_init(&full, strlen(template_text) + sizeof(HANDOFF_RULES) + sizeof(NICKNAME_RULE));
    strbuf_append(&full, template_text, strlen(template_text));
    if (cfg->handoff_number[0]) {
        strbuf_append_lit(&full, HANDOFF_RULES);
        if (cfg->owner_nicknames[0]) {
            char *rule = replace_all(NICKNAME_RULE, "{OWNER_NICKNAMES}", cfg->owner_nicknames);
            if (rule) strbuf_append(&full, rule, strlen(rule));
            free(rule);
        }
    }
    if (!full.data) return false;
    char *s1 = replace_all(full.data, "{OWNER_NAME}", cfg->owner_name);
    strbuf_free(&full);
    if (!s1) return false;
    char *s2 = replace_all(s1, "{OWNER_NAME_HI}", hi);
    free(s1);
    if (!s2) return false;
    free(cfg->prompt);
    cfg->prompt = s2;
    return true;
}

static const char *find_prompt_path(const screener_config_t *cfg) {
    if (cfg->prompt_file[0] && access(cfg->prompt_file, R_OK) == 0) return cfg->prompt_file;
    static const char *candidates[] = {
        "screening.md",
        "screener/prompts/screening.md",
        "../screener/prompts/screening.md",
        "/etc/airfiber-screener/screening.md",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (access(candidates[i], R_OK) == 0) return candidates[i];
    }
    return NULL;
}

static bool load_prompt_file(screener_config_t *cfg) {
    const char *path = find_prompt_path(cfg);
    if (!path) {
        static const char fallback[] =
            "You are the male AI assistant of {OWNER_NAME}. Reply briefly in the caller's language "
            "(English, Hindi, or Hinglish), call classify_call, and end_call after your closing.";
        return config_render_prompt(cfg, fallback);
    }
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) { fclose(f); return false; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return false; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    bool ok = config_render_prompt(cfg, buf);
    free(buf);
    return ok;
}

static void parse_env_file(screener_config_t *cfg, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    struct stat st;
    if (fstat(fileno(f), &st) == 0 && (st.st_mode & 077) != 0) cfg->loose_file_mode = true;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *s = str_trim(line);
        if (*s == '\0' || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = str_trim(s);
        char *v = str_trim(eq + 1);
        size_t vlen = strlen(v);
        if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') || (v[0] == '\'' && v[vlen - 1] == '\''))) {
            v[vlen - 1] = '\0';
            v++;
        }
        if (!is_known_key(k)) {
            /* names only: values may be secrets. The .env is shared with the Python screener,
             * so unknown keys are normal; they are just worth a single line. */
            if (cfg->unknown_keys == 0) str_lcpy(cfg->first_unknown, k, sizeof(cfg->first_unknown));
            cfg->unknown_keys++;
            continue;
        }
        apply_kv(cfg, k, v);
    }
    fclose(f);
}

bool config_load(screener_config_t *cfg, const char *path) {
    config_init_defaults(cfg);
    if (path && *path) {
        if (access(path, R_OK) != 0) return false;
        parse_env_file(cfg, path);
    } else {
        static const char *defaults[] = {
            "screener.conf", ".env", "../.env", "/etc/airfiber-screener/screener.conf"
        };
        for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
            if (access(defaults[i], R_OK) == 0) {
                parse_env_file(cfg, defaults[i]);
                break;
            }
        }
    }
    for (size_t i = 0; i < sizeof(config_keys) / sizeof(config_keys[0]); i++) {
        const char *ev = getenv(config_keys[i]);
        if (ev) apply_kv(cfg, config_keys[i], ev);
    }
    return load_prompt_file(cfg);
}

bool config_validate(const screener_config_t *cfg, run_mode_t mode, char *err, size_t err_cap) {
    if (strcmp(cfg->provider, "gemini") != 0 && strcmp(cfg->provider, "openai") != 0) {
        str_lcpy(err, "PROVIDER must be gemini or openai", err_cap);
        return false;
    }
    if (cfg->fallback_provider[0]) {
        if (strcmp(cfg->fallback_provider, "gemini") != 0 && strcmp(cfg->fallback_provider, "openai") != 0) {
            str_lcpy(err, "FALLBACK_PROVIDER must be gemini, openai or empty", err_cap);
            return false;
        }
        if (strcmp(cfg->fallback_provider, cfg->provider) == 0) {
            str_lcpy(err, "FALLBACK_PROVIDER must be the other provider, not the same as PROVIDER", err_cap);
            return false;
        }
        if (cfg->fallback_retry_min < 1 || cfg->fallback_retry_min > 10080) {
            str_lcpy(err, "FALLBACK_RETRY_MINUTES must be between 1 and 10080", err_cap);
            return false;
        }
    }
    if (cfg->alert_sip_after_s < 0) {
        str_lcpy(err, "ALERT_SIP_AFTER must be 0 (off) or a number of seconds", err_cap);
        return false;
    }
    if (cfg->max_call_seconds <= 0 || cfg->max_call_seconds > 600) {
        str_lcpy(err, "MAX_CALL_SECONDS must be between 1 and 600", err_cap);
        return false;
    }
    if (cfg->handoff_number[0]) {
        const char *d = cfg->handoff_number + 1;
        size_t n = strlen(d);
        if (cfg->handoff_number[0] != '+' || n < 8 || n > 15 || strspn(d, "0123456789") != n) {
            str_lcpy(err, "HANDOFF_NUMBER must be + and the country code, e.g. +91 followed by 10 digits", err_cap);
            return false;
        }
        /* at about 20 s the mobile network was seen to fork the call (forwarding), which we do not follow */
        if (cfg->handoff_ring_seconds < 1 || cfg->handoff_ring_seconds > 18) {
            str_lcpy(err, "HANDOFF_RING_SECONDS must be between 1 and 18", err_cap);
            return false;
        }
        if (cfg->handoff_max_seconds < 30 || cfg->handoff_max_seconds > 1800) {
            str_lcpy(err, "HANDOFF_MAX_SECONDS must be between 30 and 1800", err_cap);
            return false;
        }
    }
    if (strcmp(cfg->sip_codec, "auto") != 0 && strcmp(cfg->sip_codec, "amr") != 0 &&
        strcmp(cfg->sip_codec, "pcmu") != 0 && strcmp(cfg->sip_codec, "pcma") != 0) {
        str_lcpy(err, "SIP_CODEC must be auto, amr, pcmu, or pcma", err_cap);
        return false;
    }
#ifndef HAVE_AMR
    if (strcmp(cfg->sip_codec, "amr") == 0) {
        str_lcpy(err, "SIP_CODEC=amr requested but binary was built without AMR support", err_cap);
        return false;
    }
#endif
    if (mode == MODE_DOCTOR || mode == MODE_HEARTBEAT) return true;
    if (!cfg->sip_identity[0] || !cfg->sip_registrar[0] || !cfg->sip_username[0] || !cfg->sip_password[0]) {
        str_lcpy(err, "Missing SIP_IDENTITY, SIP_REGISTRAR, SIP_USERNAME, or SIP_PASSWORD", err_cap);
        return false;
    }
    if (mode == MODE_ECHO) return true;
    if (strcmp(cfg->provider, "gemini") == 0 && !cfg->gemini_api_key[0]) {
        str_lcpy(err, "Missing GEMINI_API_KEY", err_cap);
        return false;
    }
    if (strcmp(cfg->provider, "openai") == 0 && !cfg->openai_api_key[0]) {
        str_lcpy(err, "Missing OPENAI_API_KEY", err_cap);
        return false;
    }
    if (cfg->fallback_provider[0] &&
        ((strcmp(cfg->fallback_provider, "gemini") == 0 && !cfg->gemini_api_key[0]) ||
         (strcmp(cfg->fallback_provider, "openai") == 0 && !cfg->openai_api_key[0]))) {
        str_lcpy(err, "FALLBACK_PROVIDER is set but its API key is missing", err_cap);
        return false;
    }
    if (!cfg->telegram_token[0] || cfg->telegram_chat_id <= 0) {
        str_lcpy(err, "Missing TELEGRAM_TOKEN or positive TELEGRAM_CHAT_ID", err_cap);
        return false;
    }
    if (cfg->drive_webhook_url[0] && strlen(cfg->drive_key) < 16) {
        str_lcpy(err, "DRIVE_WEBHOOK_URL is set but DRIVE_KEY is missing or shorter than 16 characters "
                      "(the Drive script rejects uploads without it)", err_cap);
        return false;
    }
    return true;
}

void config_free(screener_config_t *cfg) {
    free(cfg->prompt);
    cfg->prompt = NULL;
}

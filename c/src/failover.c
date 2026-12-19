#include "failover.h"

#include <ctype.h>
#include <string.h>

void failover_init(failover_t *f) {
    f->tripped = false;
    f->retry_at_ms = 0;
}

bool failover_primary_ok(const failover_t *f, uint64_t now_ms) {
    return !f->tripped || now_ms >= f->retry_at_ms;
}

bool failover_trip(failover_t *f, uint64_t now_ms, uint64_t cooldown_ms) {
    bool fresh = !f->tripped;
    f->tripped = true;
    f->retry_at_ms = now_ms + cooldown_ms; /* a failed retry starts a new full cool-down */
    return fresh;
}

bool failover_clear(failover_t *f) {
    bool was = f->tripped;
    f->tripped = false;
    f->retry_at_ms = 0;
    return was;
}

/* Case-insensitive substring search (strcasestr is not in strict C11). */
static bool contains_ci(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == n) return true;
    }
    return false;
}

bool failover_is_rejection_text(const char *text) {
    static const char *const words[] = {
        "quota", "exceeded", "billing", "insufficient", "resource_exhausted", "rate limit", "rate_limit",
        "api key", "api_key", "unauthor", "permission", "forbidden", "code=1008", /* 1008 = policy violation */
    };
    if (!text) return false;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (contains_ci(text, words[i])) return true;
    }
    return false;
}

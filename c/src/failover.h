#ifndef SCREENER_FAILOVER_H
#define SCREENER_FAILOVER_H

/*
 * Remembers that the main AI provider turned us away (quota, key, limit), so the next
 * calls go straight to the fallback instead of waiting for the main one to fail again.
 * After the cool-down the main provider is tried again on the next call.
 */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool tripped;
    uint64_t retry_at_ms; /* monotonic; the main provider is skipped until then */
} failover_t;

void failover_init(failover_t *f);

/* True when the main provider should be tried first (never tripped, or the cool-down is over). */
bool failover_primary_ok(const failover_t *f, uint64_t now_ms);

/* The main provider turned us away. Returns true if this is a new trip (not one already in force). */
bool failover_trip(failover_t *f, uint64_t now_ms, uint64_t cooldown_ms);

/* The main provider worked. Returns true if it had been tripped (so "it's back" is news). */
bool failover_clear(failover_t *f);

/*
 * Does this provider message (an error text, or "closed (code=N reason=...)") mean the
 * provider is refusing us (quota, billing, key, permission) rather than having a bad moment?
 */
bool failover_is_rejection_text(const char *text);

#endif

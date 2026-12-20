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
 * The main provider accepted a connection while tripped. Connecting proves nothing: a provider with no
 * credit accepts the connection and refuses the first request. So the breaker stays tripped and the call
 * is "on probation" (returns true). Call failover_primary_spoke() once it has produced audio on that call.
 */
bool failover_primary_connected(const failover_t *f);

/* The main provider spoke on a probation call, so it really is back. Returns true if that is news. */
bool failover_primary_spoke(failover_t *f);

/*
 * After a call on the main provider: did it refuse us, so the breaker should (re)trip? Only an error before
 * the provider said a word counts. A normal call needs a refusal-like message (network drops and our own send
 * failures do not count). A probation call counts on any such error: the provider has not proved itself yet,
 * and leaving the breaker tripped with an expired cool-down would send every later call to it first.
 */
bool failover_should_trip_after_call(bool probation, bool ai_error, bool ai_spoke, const char *error_text);

/* Does an HTTP status on the connection upgrade mean "refused"? 4xx does, except 408/409/499 (try again). */
bool failover_http_is_rejection(int status);

/*
 * Does this provider message (an error text, or "closed (code=N reason=...)") mean the
 * provider is refusing us (quota, billing, key, permission) rather than having a bad moment?
 */
bool failover_is_rejection_text(const char *text);

#endif

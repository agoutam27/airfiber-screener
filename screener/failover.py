"""Remembers that the main AI provider turned us away, so later calls go straight to the fallback.

Mirrors c/src/failover.c: after the cool-down the main provider is tried again on the next call.
"""
from __future__ import annotations

import time

# Words in a provider message that mean "we are refused" (quota, billing, key, permission)
# rather than "the provider had a bad moment".
REJECTION_WORDS = (
    'quota', 'billing', 'insufficient', 'resource_exhausted', 'rate limit', 'rate_limit',
    'api key', 'api_key', 'unauthor', 'permission', 'forbidden', 'code=1008',
)
POLICY_VIOLATION_CLOSE = 1008
# 4xx statuses that say "slow down" or "try again", not "we are refused".
TRANSIENT_CLIENT_ERRORS = (408, 409, 499)


class ProviderRejected(RuntimeError):
    """The provider refused us. Fixed text on purpose: provider messages can hold credentials."""


class AIConnectError(ConnectionError):
    """No AI provider accepted the connection."""


def is_rejection_text(text) -> bool:
    lowered = str(text or '').lower()
    return any(word in lowered for word in REJECTION_WORDS)


def classify_failure(exc: BaseException) -> bool:
    """True when `exc` means the provider is refusing us. Only the verdict leaves this function:
    the exception text is read for matching and never logged or stored."""
    if isinstance(exc, ProviderRejected):
        return True
    response = getattr(exc, 'response', None)
    for holder in (exc, response):
        for attr in ('status_code', 'code', 'status'):
            value = getattr(holder, attr, None)
            if isinstance(value, int) and not isinstance(value, bool):
                if 400 <= value < 500 and value not in TRANSIENT_CLIENT_ERRORS:
                    return True
                if value == POLICY_VIOLATION_CLOSE:
                    return True
    received = getattr(exc, 'rcvd', None)  # websockets.ConnectionClosed
    if getattr(received, 'code', None) == POLICY_VIOLATION_CLOSE:
        return True
    return is_rejection_text(exc) or is_rejection_text(getattr(received, 'reason', ''))


class Failover:
    def __init__(self, clock=time.monotonic):
        self._clock = clock
        self.tripped = False
        self.retry_at = 0.0

    def primary_ok(self) -> bool:
        """True when the main provider should be tried first (never tripped, or the cool-down is over)."""
        return not self.tripped or self._clock() >= self.retry_at

    def trip(self, cooldown_s: float) -> bool:
        """The main provider turned us away. True if this is a new trip, not one already in force."""
        fresh = not self.tripped
        self.tripped = True
        self.retry_at = self._clock() + cooldown_s  # a failed retry starts a new full cool-down
        return fresh

    def clear(self) -> bool:
        """The main provider worked. True if it had been tripped, so "it's back" is news."""
        was = self.tripped
        self.tripped = False
        self.retry_at = 0.0
        return was

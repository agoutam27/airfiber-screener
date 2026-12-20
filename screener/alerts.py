"""Telegram alerts that keep trying: no internet is the usual reason SIP drops, and the same reason
Telegram cannot be reached, so an alert is retried until it goes through (c/src/main.c does the same)."""
from __future__ import annotations

import asyncio
import logging

log = logging.getLogger(__name__)

RETRY_SECONDS = 60
MAX_ATTEMPTS = 30


class Alerts:
    """Named slots. Arming a slot replaces whatever that slot was still trying to deliver."""

    def __init__(self, bot, *, retry_seconds: float = RETRY_SECONDS, max_attempts: int = MAX_ATTEMPTS):
        self.bot = bot
        self.retry_seconds = retry_seconds
        self.max_attempts = max_attempts
        self._tasks: dict[str, asyncio.Task] = {}

    def arm(self, slot: str, text: str, on_delivered=None):
        self.cancel(slot)
        self._tasks[slot] = asyncio.create_task(self._deliver(slot, text, on_delivered))

    def cancel(self, slot: str):
        """Drop an alert that is no longer true (an unsent "lost" once we are back)."""
        task = self._tasks.pop(slot, None)
        if task is not None and not task.done():
            task.cancel()

    def pending(self, slot: str) -> bool:
        task = self._tasks.get(slot)
        return task is not None and not task.done()

    async def aclose(self):
        tasks = list(self._tasks.values())
        self._tasks.clear()
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)

    async def _deliver(self, slot, text, on_delivered):
        for attempt in range(1, self.max_attempts + 1):
            try:
                await self.bot.send_alert(text)
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                if attempt % 10 == 1:  # first failure, then every tenth: quiet when Telegram is down for long
                    log.warning('Telegram alert %r not delivered (%s); will retry', slot, type(exc).__name__)
                if attempt < self.max_attempts:
                    await asyncio.sleep(self.retry_seconds)
                continue
            if on_delivered is not None:
                on_delivered()
            return
        log.warning('Telegram alert %r given up after %d attempts', slot, self.max_attempts)

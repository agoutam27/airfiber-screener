"""Telegram Bot API control surface; never log token-bearing HTTP exceptions."""
from __future__ import annotations

import asyncio
from pathlib import Path
from typing import Awaitable, Callable

import httpx


class TelegramError(RuntimeError):
    """Sanitized API failure (no URL, credentials, or response text)."""


class TelegramBot:
    def __init__(self, token: str, chat_id: int, *, client: httpx.AsyncClient | None = None):
        self.chat_id = int(chat_id)
        if self.chat_id <= 0:
            raise ValueError("Telegram control requires a private user chat ID")
        self._base = f"https://api.telegram.org/bot{token}/"
        self._client = client or httpx.AsyncClient(timeout=40)
        self._owns_client = client is None
        self._closed = asyncio.Event()
        self._active: dict[str, int] = {}
        self._offset = 0

    async def _api(self, method: str, payload: dict, *, files=None):
        try:
            kwargs = {"json": payload} if files is None else {"data": payload, "files": files}
            response = await self._client.post(self._base + method, **kwargs)
            body = response.json()
            if not body.get("ok"):
                # Telegram considers identical edits an error; no state changed.
                if method == "editMessageText" and "message is not modified" in body.get("description", ""):
                    return True
                raise TelegramError(f"Telegram {method} failed ({body.get('error_code', response.status_code)})")
            response.raise_for_status()
            return body["result"]
        except (httpx.HTTPError, ValueError, KeyError):
            raise TelegramError(f"Telegram {method} request failed") from None

    @staticmethod
    def _controls(call_id: str) -> dict:
        data = f"hangup:{call_id}"
        if not call_id or len(data.encode()) > 64:
            raise ValueError("Call ID exceeds Telegram callback limit")
        return {"inline_keyboard": [[{"text": "Hang Up", "callback_data": data}]]}

    @staticmethod
    def _text(caller: str, transcript: str = "") -> str:
        heading = f"Incoming call: {caller}"[:500]
        # Plain text: callers cannot inject Telegram markup. Preserve newest transcript.
        return heading + ("\n\n" + transcript[-(4096 - len(heading) - 2):] if transcript else "")

    async def send_alert(self, text: str):
        """A plain message to the owner. Raises TelegramError when it was not delivered."""
        await self._api("sendMessage", {"chat_id": self.chat_id, "text": text[:4096]})

    async def start_call(self, call_id: str, caller: str) -> int:
        result = await self._api("sendMessage", {
            "chat_id": self.chat_id, "text": self._text(caller),
            "reply_markup": self._controls(call_id),
        })
        self._active[call_id] = result["message_id"]
        return result["message_id"]

    async def update_call(self, message_id: int, caller: str, transcript: str, call_id: str):
        if self._active.get(call_id) != message_id:
            return
        await self._api("editMessageText", {
            "chat_id": self.chat_id, "message_id": message_id,
            "text": self._text(caller, transcript), "reply_markup": self._controls(call_id),
        })

    async def finish_call(self, message_id: int, caller: str, category: str, summary: str,
                          recording: Path | None, details: dict | None = None):
        self._active = {key: value for key, value in self._active.items() if value != message_id}
        lines = [f"{key.replace('_', ' ').capitalize()}: {value}" for key, value in (details or {}).items()]
        text = "\n".join([f"Call ended: {caller}", f"Category: {category}", summary, *lines])
        await self._api("editMessageText", {
            "chat_id": self.chat_id, "message_id": message_id,
            "text": text[:4096],
            "reply_markup": {"inline_keyboard": []},
        })
        if recording is not None:
            with recording.open("rb") as audio:
                await self._api("sendVoice", {"chat_id": str(self.chat_id)},
                                files={"voice": (recording.name, audio, "audio/ogg")})

    async def _handle_update(self, update: dict, on_hangup: Callable[[str], Awaitable[bool]]):
        query = update.get("callback_query", {})
        message = query.get("message", {})
        if (query.get("from", {}).get("id") != self.chat_id
                or message.get("chat", {}).get("id") != self.chat_id):
            return
        data = query.get("data", "")
        if not isinstance(data, str) or not data.startswith("hangup:"):
            return
        call_id = data.removeprefix("hangup:")
        active = self._active.get(call_id) == message.get("message_id")
        ended = await on_hangup(call_id) if active else False
        await self._api("answerCallbackQuery", {
            "callback_query_id": query["id"],
            "text": "Call ended" if ended else "Call already ended",
        })

    async def run(self, on_hangup: Callable[[str], Awaitable[bool]]):
        delay = 1
        while not self._closed.is_set():
            try:
                updates = await self._api("getUpdates", {
                    "offset": self._offset, "timeout": 25,
                    "allowed_updates": ["callback_query"],
                })
                for update in updates:
                    self._offset = max(self._offset, update["update_id"] + 1)
                    await self._handle_update(update, on_hangup)
                delay = 1
            except TelegramError:
                try:
                    await asyncio.wait_for(self._closed.wait(), timeout=delay)
                except TimeoutError:
                    pass
                delay = min(delay * 2, 30)

    async def close(self):
        self._closed.set()
        if self._owns_client:
            await self._client.aclose()

import asyncio
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import AsyncMock

import httpx
from screener.telegram import TelegramBot, TelegramError


class TelegramTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.requests = []
        def respond(request):
            self.requests.append(request)
            result = [] if request.url.path.endswith("getUpdates") else {"message_id": 9}
            return httpx.Response(200, json={"ok": True, "result": result})
        self.client = httpx.AsyncClient(transport=httpx.MockTransport(respond))
        self.bot = TelegramBot("secret", 123, client=self.client)

    async def asyncTearDown(self):
        await self.bot.close()
        await self.client.aclose()

    def query(self, sender=123, chat=123, message_id=9, call_id="abc"):
        return {"callback_query": {"id": "q", "from": {"id": sender},
                "message": {"chat": {"id": chat}, "message_id": message_id},
                "data": f"hangup:{call_id}"}}

    async def test_callback_requires_both_owner_and_chat_and_live_message(self):
        await self.bot.start_call("abc", "+123")
        hangup = AsyncMock(return_value=True)
        await self.bot._handle_update(self.query(sender=555), hangup)
        await self.bot._handle_update(self.query(chat=555), hangup)
        self.assertEqual(len(self.requests), 1)
        await self.bot._handle_update(self.query(message_id=8), hangup)
        hangup.assert_not_awaited()
        await self.bot._handle_update(self.query(), hangup)
        hangup.assert_awaited_once_with("abc")

    async def test_live_card_plain_text_limit_and_finish_upload(self):
        await self.bot.start_call("abc", "<caller>")
        await self.bot.update_call(9, "<caller>", "x" * 5000, "abc")
        body = json.loads(self.requests[-1].content)
        self.assertEqual(len(body["text"]), 4096)
        self.assertNotIn("parse_mode", body)
        with tempfile.TemporaryDirectory() as directory:
            recording = Path(directory) / "call.ogg"
            recording.write_bytes(b"OggS-test")
            await self.bot.finish_call(9, "+123", "job", "Callback requested", recording)
        self.assertIn(b"OggS-test", self.requests[-1].content)
        self.assertIn("multipart/form-data", self.requests[-1].headers["content-type"])
        self.assertFalse(self.bot._active)

    async def test_finish_card_lists_details(self):
        await self.bot.start_call("abc", "+123")
        await self.bot.finish_call(9, "+123", "job", "Recruiter call", None,
                                   details={"caller_name": "Priya", "role": "Staff Engineer"})
        text = json.loads(self.requests[-1].content)["text"]
        self.assertIn("Caller name: Priya", text)
        self.assertIn("Role: Staff Engineer", text)

    async def test_alert_is_a_plain_message_and_failure_is_raised(self):
        await self.bot.send_alert("⚠️ SIP registration lost 5 min ago.")
        body = json.loads(self.requests[-1].content)
        self.assertEqual((body["chat_id"], body["text"]), (123, "⚠️ SIP registration lost 5 min ago."))
        self.assertNotIn("reply_markup", body)
        self.assertTrue(self.requests[-1].url.path.endswith("sendMessage"))
        async with httpx.AsyncClient(transport=httpx.MockTransport(
                lambda r: httpx.Response(200, json={"ok": False, "error_code": 400}))) as client:
            with self.assertRaises(TelegramError):
                await TelegramBot("secret", 123, client=client).send_alert("x")

    async def test_token_is_not_exposed_in_transport_error(self):
        async def fail(request):
            raise httpx.ConnectError(str(request.url), request=request)
        async with httpx.AsyncClient(transport=httpx.MockTransport(fail)) as client:
            bot = TelegramBot("secret-token", 123, client=client)
            with self.assertRaises(TelegramError) as error:
                await bot.start_call("abc", "caller")
            self.assertNotIn("secret-token", str(error.exception))
            self.assertTrue(error.exception.__suppress_context__)

    async def test_poll_advances_offset_and_recovers(self):
        handler = AsyncMock()
        self.bot._handle_update = handler
        count = 0
        async def api(method, payload):
            nonlocal count
            count += 1
            if count == 1:
                raise TelegramError("failed")
            if count == 2:
                return [{"update_id": 14}]
            self.assertEqual(payload["offset"], 15)
            self.bot._closed.set()
            return []
        self.bot._api = api
        await asyncio.wait_for(self.bot.run(AsyncMock()), timeout=3)
        handler.assert_awaited_once()

    async def test_callback_size_limit(self):
        with self.assertRaises(ValueError):
            await self.bot.start_call("x" * 64, "caller")

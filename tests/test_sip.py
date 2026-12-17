import asyncio
import unittest
from types import SimpleNamespace
from screener.sip import AudioBuffer, FRAME_BYTES, SipCall, caller_number


class CallerNumberTests(unittest.TestCase):
    def test_extracts_user_part_from_common_uri_shapes(self):
        cases = {
            '"Rahul" <sip:+919876543210@ims.example;user=phone>': '+919876543210',
            'sip:01100001234@10.0.0.1:5068;transport=tls': '01100001234',
            '<tel:+911100001234>': '+911100001234',
            'sips:anonymous@anonymous.invalid': 'anonymous',
            'garbage': 'garbage',
            '': 'unknown',
        }
        for uri, expected in cases.items():
            with self.subTest(uri=uri):
                self.assertEqual(caller_number(uri), expected)


class AudioBufferTests(unittest.TestCase):
    def test_bounded_capture_preserves_latest_frames(self):
        buf = AudioBuffer(2)
        for chunk in (b'a', b'b', b'c'):
            buf.capture(chunk)
        self.assertEqual(list(buf.incoming), [b'b', b'c'])

    def test_pcm_fragment_assembly_and_silence(self):
        buf = AudioBuffer()
        buf.write(b'x' * 100)
        buf.write(b'y' * 540)
        self.assertEqual(buf.playback(), b'x' * 100 + b'y' * 540)
        self.assertEqual(buf.playback(), bytes(FRAME_BYTES))

    def test_flush_clears_partial_and_queued_audio(self):
        buf = AudioBuffer()
        buf.write(b'x' * 700)
        buf.flush()
        self.assertFalse(buf.pending)
        self.assertEqual(buf.playback(), bytes(FRAME_BYTES))


class SipCallTests(unittest.IsolatedAsyncioTestCase):
    def make_call(self):
        native = SimpleNamespace(getInfo=lambda: SimpleNamespace(remoteUri='sip:test@example.test'))
        return SipCall(None, native)

    async def test_disconnect_unblocks_capture(self):
        call = self.make_call()
        reading = asyncio.create_task(call.read_audio())
        await asyncio.sleep(0)
        call.ended.set()
        with self.assertRaises(EOFError):
            await asyncio.wait_for(reading, .5)

    async def test_drain_pads_final_fragment(self):
        call = self.make_call()
        await call.write_audio(b'x' * 100)
        task = asyncio.create_task(call.drain())
        await asyncio.sleep(.01)
        self.assertEqual(call.audio.playback(), b'x' * 100 + bytes(540))
        await asyncio.wait_for(task, .5)

    async def test_invalid_pcm_rejected(self):
        with self.assertRaises(ValueError):
            await self.make_call().write_audio(b'x')

    async def test_close_cancels_handler_without_disconnect_callback(self):
        from unittest.mock import AsyncMock, patch
        from screener.sip import SipPhone
        phone = SipPhone(None)
        phone.active = SimpleNamespace(hangup=AsyncMock())
        destroyed = []
        phone.endpoint = SimpleNamespace(libDestroy=lambda: destroyed.append(True))
        async def handler():
            try:
                await asyncio.Event().wait()
            finally:
                # Simulate native cleanup waiting for an absent disconnect callback.
                try:
                    await asyncio.wait_for(asyncio.Event().wait(), .02)
                except TimeoutError:
                    pass
        task = asyncio.create_task(handler())
        phone.tasks.add(task)
        await asyncio.sleep(0)
        with patch('screener.sip.DISCONNECT_TIMEOUT', .01):
            await asyncio.wait_for(phone.close(), .2)
        self.assertTrue(task.cancelled())
        self.assertEqual(destroyed, [True])

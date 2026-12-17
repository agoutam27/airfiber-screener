import asyncio
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import AsyncMock, patch
import numpy as np

from screener.audio import Resampler, read_greeting
from screener.config import Config
from screener.controller import Controller
from screener.demo import DemoAI, DemoCall


class ControllerTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.config = Config(output_dir=Path(self.temp.name), max_call_seconds=1, greeting_delay=0)
        self.encoder = patch('screener.controller.encode_opus', new=AsyncMock(return_value=None))
        self.encoder.start()
        self.addCleanup(self.encoder.stop)

    async def test_scripted_calls_produce_artifacts_and_release_call(self):
        for category in ('spam', 'job', 'other'):
            with self.subTest(category=category):
                call = DemoCall()
                result = await Controller(self.config, lambda c: DemoAI(c, category)).handle(call)
                self.assertEqual(result['category'], category)
                self.assertEqual(result['end_reason'], 'completed')
                self.assertTrue(call.ended.is_set())
                self.assertTrue(call.played)
                artifact = self.config.output_dir / result['call_id'] / 'call.json'
                self.assertEqual(json.loads(artifact.read_text())['category'], category)
                self.assertIn('first_ai_audio_after_answer_seconds', result['metrics'])

    async def test_barge_in_flushes_without_ending_call(self):
        class InterruptedAI(DemoAI):
            async def events(self):
                yield {'type': 'audio', 'data': b'\1\0' * 2400}
                yield {'type': 'interrupted'}
                await asyncio.sleep(.05)
                async for event in super().events():
                    yield event
        call = DemoCall()
        result = await Controller(self.config, InterruptedAI).handle(call)
        self.assertEqual(result['category'], 'spam')
        self.assertEqual(result['end_reason'], 'completed')
        self.assertEqual(result['metrics']['interruptions'], 1)

    async def test_deadline_covers_provider_connection(self):
        class HungAI(DemoAI):
            async def __aenter__(self):
                await asyncio.sleep(60)
        self.config.max_call_seconds = .05
        call = DemoCall()
        result = await Controller(self.config, HungAI).handle(call)
        self.assertEqual(result['end_reason'], 'hard_cap')
        self.assertTrue(call.ended.is_set())
        self.assertFalse(call.answered)

    async def test_remote_disconnect_cancels_hung_provider_setup(self):
        class HungAI(DemoAI):
            async def __aenter__(self):
                await asyncio.sleep(60)
        call = DemoCall()
        controller = Controller(self.config, HungAI)
        task = asyncio.create_task(controller.handle(call))
        await asyncio.sleep(.02)
        await call.hangup()
        result = await asyncio.wait_for(task, .3)
        self.assertEqual(result['end_reason'], 'caller_or_control_hangup')
        self.assertFalse(result['answered'])
        self.assertLess(result['metrics']['duration_seconds'], .3)

    async def test_remote_disconnect_cancels_greeting_drain(self):
        class HungGreetingCall(DemoCall):
            async def drain(self):
                await asyncio.sleep(60)
        call = HungGreetingCall()
        controller = Controller(self.config, DemoAI)
        controller.greeting = b'\1\0' * 320
        task = asyncio.create_task(controller.handle(call))
        await asyncio.sleep(.02)
        await call.hangup()
        result = await asyncio.wait_for(task, .3)
        self.assertEqual(result['end_reason'], 'caller_or_control_hangup')
        self.assertTrue(result['answered'])

    async def test_classify_details_latest_call_wins_and_drops_unknown_or_blank(self):
        class DetailAI(DemoAI):
            async def events(self):
                yield {'type': 'tool', 'id': 'c1', 'name': 'classify_call', 'args': {
                    'category': 'job', 'summary': 'Recruiter', 'caller_name': 'Priya'}}
                yield {'type': 'tool', 'id': 'c2', 'name': 'classify_call', 'args': {
                    'category': 'job', 'summary': 'Priya from Example about a role',
                    'caller_name': 'Priya', 'company': 'Example Ltd', 'role': 'Staff Engineer',
                    'purpose': 'job opening', 'message': 'Call back', 'callback': '9123456780',
                    'language': 'hinglish', 'urgency': '  ', 'secret': 'ignored'}}
                yield {'type': 'tool', 'id': 'e', 'name': 'end_call', 'args': {'category': 'job'}}
                yield {'type': 'turn_complete'}
        result = await Controller(self.config, lambda c: DetailAI(c)).handle(DemoCall())
        self.assertEqual(result['details'], {
            'caller_name': 'Priya', 'company': 'Example Ltd', 'role': 'Staff Engineer',
            'purpose': 'job opening', 'message': 'Call back', 'callback': '9123456780',
            'language': 'hinglish'})
        self.assertEqual(result['summary'], 'Priya from Example about a role')

    async def test_bad_tool_does_not_end_or_classify_call(self):
        class BadAI(DemoAI):
            async def events(self):
                yield {'type': 'tool', 'id': 'bad', 'name': 'end_call', 'args': {'category': 'transfer'}}
                yield {'type': 'turn_complete'}
        ai = BadAI(self.config)
        call = DemoCall()
        result = await Controller(self.config, lambda _: ai).handle(call)
        self.assertEqual(ai.results, [{'ok': False}])
        self.assertEqual(result['category'], 'unclassified')
        self.assertTrue(call.ended.is_set())

    async def test_provider_error_releases_call(self):
        class FailingAI(DemoAI):
            async def events(self):
                raise ConnectionError('secret-provider-detail')
                yield
        call = DemoCall()
        result = await Controller(self.config, FailingAI).handle(call)
        self.assertTrue(call.ended.is_set())
        self.assertEqual(result['errors'], ['ConnectionError'])
        self.assertNotIn('secret-provider-detail', json.dumps(result))

    async def test_cancellation_releases_call_and_active_mapping(self):
        class NeverAI(DemoAI):
            async def events(self):
                await asyncio.sleep(60)
                yield
        call = DemoCall()
        controller = Controller(self.config, NeverAI)
        task = asyncio.create_task(controller.handle(call))
        await asyncio.sleep(.02)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        self.assertTrue(call.ended.is_set())
        self.assertEqual(controller.active, {})

    async def test_telegram_failure_preserves_local_artifacts(self):
        bot = AsyncMock()
        bot.start_call.side_effect = RuntimeError('private-url')
        result = await Controller(self.config, DemoAI, bot).handle(DemoCall())
        self.assertEqual(result['category'], 'spam')
        self.assertIn('telegram_start:RuntimeError', result['errors'])
        self.assertTrue((self.config.output_dir / result['call_id'] / 'call.wav').exists())


class AudioTests(unittest.TestCase):
    def test_resampler_chunk_boundaries_preserve_waveform(self):
        source = np.arange(2000, dtype='<i2').tobytes()
        whole = Resampler().process(source)
        split = Resampler()
        parts = b''.join(split.process(source[i:i+94]) for i in range(0, len(source), 94))
        self.assertEqual(whole, parts)

    def test_invalid_greeting_fails_before_call(self):
        import wave
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'wrong.wav'
            with wave.open(str(path), 'wb') as wav:
                wav.setnchannels(1)
                wav.setsampwidth(2)
                wav.setframerate(8000)
                wav.writeframes(b'\0' * 320)
            with self.assertRaisesRegex(ValueError, '16 kHz'):
                read_greeting(path)

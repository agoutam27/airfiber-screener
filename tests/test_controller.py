import asyncio
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import AsyncMock, patch
import numpy as np

from screener.audio import Resampler, read_greeting
from screener.config import Config
from screener.controller import Controller, mask_number
from screener.demo import DemoAI, DemoCall
from screener.failover import ProviderRejected


class ControllerBase(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.config = Config(output_dir=Path(self.temp.name), max_call_seconds=1, greeting_delay=0)
        self.encoder = patch('screener.controller.encode_opus', new=AsyncMock(return_value=None))
        self.encoder.start()
        self.addCleanup(self.encoder.stop)


class ControllerTests(ControllerBase):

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


class FakeAlerts:
    def __init__(self):
        self.armed, self.cancelled = [], []

    def arm(self, slot, text, on_delivered=None):
        self.armed.append((slot, text))

    def cancel(self, slot):
        self.cancelled.append(slot)


class FakeHealth:
    def __init__(self):
        self.calls = []

    def note_call(self, end_reason, flagged):
        self.calls.append((end_reason, flagged))


class EndReasonTests(ControllerBase):
    async def test_telegram_hangup_and_caller_hangup_are_told_apart(self):
        class QuietAI(DemoAI):
            async def events(self):
                await asyncio.sleep(60)
                yield
        for who, expected in (('telegram', 'telegram_hangup'), ('caller', 'caller_or_control_hangup')):
            with self.subTest(who=who):
                call, controller = DemoCall(), Controller(self.config, QuietAI)
                task = asyncio.create_task(controller.handle(call))
                await asyncio.sleep(.05)
                self.assertTrue(call.answered)
                if who == 'telegram':
                    self.assertTrue(await controller.hangup(next(iter(controller.active))))
                else:
                    await call.hangup()
                result = await asyncio.wait_for(task, 1)
                self.assertEqual(result['end_reason'], expected)
                self.assertEqual(controller._reasons, {})

    async def test_a_hangup_after_the_ai_finished_is_still_completed(self):
        call, controller = DemoCall(), Controller(self.config, DemoAI)
        result = await controller.handle(call)
        self.assertEqual(result['end_reason'], 'completed')
        self.assertFalse(await controller.hangup(result['call_id']))   # nothing left to hang up

    async def test_failed_audio_send_ends_the_call_with_its_own_reason(self):
        class DeafAI(DemoAI):
            async def send_audio(self, pcm):
                raise ConnectionError('socket closed')
            async def events(self):
                await asyncio.sleep(60)
                yield
        health = FakeHealth()
        call = DemoCall()
        result = await Controller(self.config, DeafAI, health=health).handle(call)
        self.assertEqual(result['end_reason'], 'ai_send_failed')
        self.assertEqual(result['errors'], ['ConnectionError'])
        self.assertTrue(call.ended.is_set())
        self.assertEqual(health.calls, [('ai_send_failed', True)])

    async def test_a_timeout_inside_the_call_is_an_error_not_the_hard_cap(self):
        class SlowMedia(DemoCall):
            async def answer(self):
                raise TimeoutError('no audio negotiated')
        self.config.max_call_seconds = 30
        health = FakeHealth()
        with self.assertLogs('screener.controller', 'WARNING') as logs:
            result = await Controller(self.config, DemoAI, health=health).handle(SlowMedia())
        self.assertEqual((result['end_reason'], result['errors']), ('error', ['TimeoutError']))
        self.assertEqual(health.calls, [('error', True)])
        self.assertIn('end=error', logs.output[0])

    async def test_one_summary_line_per_call_masks_the_number_and_feeds_the_heartbeat(self):
        health = FakeHealth()
        call = DemoCall()
        call.caller = '+919876543210'
        with self.assertLogs('screener.controller', 'INFO') as logs:
            result = await Controller(self.config, DemoAI, health=health).handle(call)
        self.assertEqual(len(logs.records), 1)
        line = logs.records[0].getMessage()
        self.assertTrue(line.startswith('CALL end=completed cat=spam ai=gemini '))
        self.assertIn('from=+*********210', line)
        self.assertNotIn('9876543', line)
        self.assertEqual(logs.records[0].levelname, 'INFO')
        self.assertEqual(health.calls, [('completed', False)])
        self.assertEqual(result['provider'], 'gemini')

    async def test_an_abnormal_call_is_logged_as_a_warning(self):
        class FailingAI(DemoAI):
            async def events(self):
                raise ConnectionError('x')
                yield
        with self.assertLogs('screener.controller', 'WARNING') as logs:
            await Controller(self.config, FailingAI).handle(DemoCall())
        self.assertIn('end=error', logs.output[0])

    def test_mask_number(self):
        self.assertEqual(mask_number('+919876543210'), '+*********210')
        self.assertEqual(mask_number('scripted test caller'), 'scripted test caller')
        self.assertEqual(mask_number('1234'), '1234')
        self.assertEqual(mask_number('sip:98765@x'), 'sip:**765@x')


class FallbackTests(ControllerBase):
    async def asyncSetUp(self):
        await super().asyncSetUp()
        self.made = []
        self.config.provider, self.config.fallback_provider = 'gemini', 'openai'
        self.config.fallback_retry_minutes = 180
        self.alerts = FakeAlerts()

    def factory(self, name, behaviour=None):
        """An AI factory that records every attempt and raises `behaviour` instead of connecting."""
        outer = self

        class AI(DemoAI):
            async def __aenter__(self):
                outer.made.append(name)
                if behaviour is not None:
                    raise behaviour
                return self
        return AI

    def controller(self, primary=None, fallback=None):
        return Controller(self.config, primary or self.factory('gemini'), None,
                          fallback_factory=fallback or self.factory('openai'), alerts=self.alerts)

    async def test_main_provider_is_used_when_it_works(self):
        result = await self.controller().handle(DemoCall())
        self.assertEqual((result['provider'], self.made, self.alerts.armed), ('gemini', ['gemini'], []))

    async def test_a_refusal_switches_this_and_later_calls_and_tells_the_owner_once(self):
        controller = self.controller(primary=self.factory('gemini', ProviderRejected('quota')))
        first = await controller.handle(DemoCall())
        second = await controller.handle(DemoCall())
        self.assertEqual((first['provider'], second['provider']), ('openai', 'openai'))
        self.assertEqual(self.made, ['gemini', 'openai', 'openai'])   # the second call never retries Gemini
        self.assertEqual(len(self.alerts.armed), 1)
        slot, text = self.alerts.armed[0]
        self.assertEqual(slot, 'ai_switched')
        self.assertIn('Gemini refused the connection', text)
        self.assertIn('Calls now use OpenAI', text)
        self.assertIn('tried again in 180 min', text)
        self.assertEqual((first['end_reason'], first['category']), ('completed', 'spam'))

    async def test_a_network_failure_moves_only_that_call(self):
        controller = self.controller(primary=self.factory('gemini', ConnectionError('reset')))
        first = await controller.handle(DemoCall())
        self.assertEqual(first['provider'], 'openai')
        self.assertFalse(controller.failover.tripped)
        await controller.handle(DemoCall())
        self.assertEqual(self.made, ['gemini', 'openai', 'gemini', 'openai'])   # Gemini is tried again
        self.assertEqual(self.alerts.armed, [])

    async def test_a_slow_provider_is_given_up_on_and_the_fallback_answers(self):
        class Hung(DemoAI):
            async def __aenter__(self):
                await asyncio.sleep(60)
        self.config.max_call_seconds = 5
        controller = self.controller(primary=Hung)
        with patch('screener.controller.CONNECT_BUDGET_SECONDS', .05):
            result = await controller.handle(DemoCall())
        self.assertEqual((result['provider'], result['end_reason']), ('openai', 'completed'))
        self.assertFalse(controller.failover.tripped)

    async def test_main_provider_is_tried_again_after_the_cooldown_and_the_owner_hears_it(self):
        controller = self.controller()
        controller.failover.trip(180 * 60)
        paused = await controller.handle(DemoCall())
        self.assertEqual(paused['provider'], 'openai')
        self.assertEqual(self.made, ['openai'])
        controller.failover.retry_at = 0   # cool-down over
        back = await controller.handle(DemoCall())
        self.assertEqual(back['provider'], 'gemini')
        self.assertFalse(controller.failover.tripped)
        self.assertEqual([slot for slot, _ in self.alerts.armed], ['ai_back'])
        self.assertIn('Gemini is working again', self.alerts.armed[0][1])
        self.assertIn('ai_switched', self.alerts.cancelled)

    async def test_a_failed_retry_goes_back_to_the_fallback_without_a_second_alert(self):
        controller = self.controller(primary=self.factory('gemini', ProviderRejected('quota')))
        controller.failover.trip(1)
        controller.failover.retry_at = 0
        result = await controller.handle(DemoCall())
        self.assertEqual((result['provider'], self.made), ('openai', ['gemini', 'openai']))
        self.assertTrue(controller.failover.tripped)
        self.assertEqual(self.alerts.armed, [])        # it was already tripped: not news
        self.assertGreater(controller.failover.retry_at, 0)

    async def test_nothing_connects_so_the_call_is_not_answered_and_is_released(self):
        controller = self.controller(primary=self.factory('gemini', ConnectionError('a')),
                                     fallback=self.factory('openai', ProviderRejected('quota')))
        health = FakeHealth()
        controller.health = health
        call = DemoCall()
        with self.assertLogs('screener.controller', 'WARNING') as logs:
            result = await controller.handle(call)
        self.assertEqual(result['end_reason'], 'ai_connect_failed')
        self.assertEqual(result['errors'], ['AIConnectError'])
        self.assertFalse(call.answered)
        self.assertTrue(call.ended.is_set())
        self.assertEqual(health.calls, [('ai_connect_failed', True)])
        self.assertTrue(any('fallback provider OpenAI refused' in line for line in logs.output))
        self.assertFalse(controller.failover.tripped)   # a dead spare is not the main provider's fault

    async def test_no_fallback_configured_still_reports_a_failed_connect(self):
        self.config.fallback_provider = ''
        call = DemoCall()
        controller = Controller(self.config, self.factory('gemini', ConnectionError('secret-detail')))
        result = await controller.handle(call)
        self.assertEqual((result['end_reason'], result['errors']), ('ai_connect_failed', ['ConnectionError']))
        self.assertNotIn('secret-detail', json.dumps(result))
        self.assertFalse(call.answered)

    async def test_main_provider_that_accepts_then_refuses_before_a_word_trips_the_breaker(self):
        class RefusesAfterConnect(DemoAI):
            async def events(self):
                raise ProviderRejected('quota')
                yield
        controller = self.controller(primary=RefusesAfterConnect)
        first = await controller.handle(DemoCall())
        self.assertEqual((first['end_reason'], first['provider']), ('error', 'gemini'))
        self.assertTrue(controller.failover.tripped)
        self.assertEqual([slot for slot, _ in self.alerts.armed], ['ai_switched'])
        second = await controller.handle(DemoCall())
        self.assertEqual(second['provider'], 'openai')

    async def test_a_failure_after_the_ai_has_spoken_does_not_trip_the_breaker(self):
        class DropsMidCall(DemoAI):
            async def events(self):
                yield {'type': 'audio', 'data': b'\1\0' * 2400}
                raise ProviderRejected('quota')
        controller = self.controller(primary=DropsMidCall)
        await controller.handle(DemoCall())
        self.assertFalse(controller.failover.tripped)
        self.assertEqual(self.alerts.armed, [])

    async def test_a_plain_drop_before_any_audio_does_not_trip_the_breaker(self):
        class Drops(DemoAI):
            async def events(self):
                raise ConnectionError('closed')
                yield
        controller = self.controller(primary=Drops)
        await controller.handle(DemoCall())
        self.assertFalse(controller.failover.tripped)

    async def test_a_retry_that_connects_but_is_refused_does_not_flap_or_repeat_alerts(self):
        class RefusesAfterConnect(DemoAI):
            async def events(self):
                raise ProviderRejected('quota')
                yield
        controller = self.controller(primary=RefusesAfterConnect)
        controller.failover.trip(1)
        controller.failover.retry_at = 0          # cool-down over: the next call retries Gemini
        result = await controller.handle(DemoCall())
        self.assertEqual((result['provider'], result['end_reason']), ('gemini', 'error'))
        self.assertTrue(controller.failover.tripped)
        self.assertGreater(controller.failover.retry_at, 0)   # a full new cool-down
        self.assertEqual(self.alerts.armed, [])               # no "working again", no second "refused"

    async def test_any_failure_before_audio_on_a_retry_restarts_the_pause(self):
        class Drops(DemoAI):
            async def events(self):
                raise ConnectionError('closed')   # no refusal wording at all
                yield

        class Deaf(DemoAI):
            async def send_audio(self, pcm):
                raise ConnectionError('socket closed')
            async def events(self):
                await asyncio.sleep(60)
                yield
        for name, primary in (('events dropped', Drops), ('send failed', Deaf)):
            with self.subTest(name):
                controller = self.controller(primary=primary)
                controller.failover.trip(1)
                controller.failover.retry_at = 0     # cool-down over: this call retries Gemini
                result = await controller.handle(DemoCall())
                self.assertEqual((result['provider'], result['end_reason'] == 'completed'), ('gemini', False))
                self.assertTrue(controller.failover.tripped)
                self.assertGreater(controller.failover.retry_at, 0)   # a new full pause, not an expired one
                self.assertEqual(self.alerts.armed, [])
                nxt = await controller.handle(DemoCall())
                self.assertEqual(nxt['provider'], 'openai')           # the next caller is not hung up on

    async def test_a_retry_is_only_good_news_once_the_ai_has_spoken(self):
        class SilentAI(DemoAI):
            async def events(self):
                await asyncio.sleep(60)
                yield
        controller = self.controller(primary=SilentAI)
        controller.failover.trip(1)
        controller.failover.retry_at = 0
        call = DemoCall()
        task = asyncio.create_task(controller.handle(call))
        await asyncio.sleep(.05)
        await call.hangup()                       # the caller gave up before the AI said anything
        await asyncio.wait_for(task, 1)
        self.assertTrue(controller.failover.tripped)
        self.assertEqual(self.alerts.armed, [])

    async def test_the_fallback_refusing_late_does_not_extend_the_main_providers_pause(self):
        class RefusesAfterConnect(DemoAI):
            async def events(self):
                raise ProviderRejected('quota')
                yield
        controller = self.controller(fallback=RefusesAfterConnect)
        controller.failover.trip(100 * 60)
        before = controller.failover.retry_at
        result = await controller.handle(DemoCall())
        self.assertEqual((result['provider'], result['end_reason']), ('openai', 'error'))
        self.assertEqual(controller.failover.retry_at, before)
        self.assertEqual(self.alerts.armed, [])

    async def test_each_provider_plays_its_own_greeting(self):
        controller = self.controller(primary=self.factory('gemini', ProviderRejected('quota')))
        controller.greetings = {'gemini': b'G\0' * 320, 'openai': b'O\0' * 320}
        controller.greeting = controller.greetings['gemini']
        call = DemoCall()
        await controller.handle(call)
        self.assertTrue(bytes(call.played).startswith(b'O\0' * 320))
        call = DemoCall()
        await self.controller().handle(call)   # a fresh controller starts on the main provider
        self.assertFalse(bytes(call.played).startswith(b'O\0'))

    async def test_config_loads_one_greeting_per_provider(self):
        import wave
        paths = {}
        for name, value in (('gemini', 1), ('openai', 2), ('plain', 3)):
            paths[name] = Path(self.temp.name) / (name + '.wav')
            with wave.open(str(paths[name]), 'wb') as wav:
                wav.setnchannels(1)
                wav.setsampwidth(2)
                wav.setframerate(16000)
                wav.writeframes(bytes([value, 0]) * 160)
        self.config.greeting, self.config.greeting_openai = paths['plain'], paths['openai']
        controller = Controller(self.config, DemoAI, fallback_factory=DemoAI)
        self.assertEqual(controller.greetings['gemini'][:2], bytes([3, 0]))   # no own recording: the shared one
        self.assertEqual(controller.greetings['openai'][:2], bytes([2, 0]))
        self.assertEqual(controller.greeting, controller.greetings['gemini'])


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

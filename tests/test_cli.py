import asyncio
import contextlib
import importlib.machinery
import io
import os
from pathlib import Path
import signal
import sys
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import AsyncMock, patch
import wave

from screener import cli, health
import screener.controller  # noqa: F401  (load numpy once, before sys.modules is patched)
from screener.config import Config


def write_wav(path):
    with wave.open(str(path), 'wb') as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(16000)
        wav.writeframes(b'\0\0' * 160)


class FakeBot:
    instances = []

    def __init__(self, token, chat_id):
        self.alerts, self.closed = [], False
        FakeBot.instances.append(self)

    async def send_alert(self, text):
        self.alerts.append(text)

    async def run(self, on_hangup):
        await asyncio.Event().wait()

    async def close(self):
        self.closed = True


class LiveTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        root = Path(self.temp.name)
        write_wav(root / 'g.wav')
        self.config = Config(
            gemini_api_key='g', openai_api_key='o', fallback_provider='openai', greeting=root / 'g.wav',
            sip_identity='i', sip_registrar='r', sip_username='u', sip_password='p', sip_user_agent='a',
            sip_instance_id='x', telegram_token='t', telegram_chat_id='1', output_dir=root / 'results',
            status_file=str(root / 'status'))
        FakeBot.instances = []
        self.seen, self.crash = {}, False
        outer = self

        class FakePhone:
            def __init__(self, config):
                self.registered = False
                self.poll_task = None

            async def start(self, on_call):
                self.registered = True
                if outer.crash:
                    async def engine():
                        await asyncio.sleep(.1)
                        raise RuntimeError('SIP engine died')
                    self.poll_task = asyncio.create_task(engine())
                else:
                    self.poll_task = asyncio.create_task(asyncio.sleep(3600))
                    # Ctrl-C / `launchctl stop`: the way a person really stops the screener.
                    asyncio.get_running_loop().call_later(.15, os.kill, os.getpid(), signal.SIGTERM)

            async def close(self):
                outer.seen['file_while_running'] = health.read(outer.config.status_file)
                self.poll_task.cancel()

        self.phone_module = type(sys)('screener.sip')
        self.phone_module.SipPhone = FakePhone

    async def test_run_wires_alerts_status_file_and_a_clean_stop(self):
        with patch.dict(sys.modules, {'screener.sip': self.phone_module}), \
                patch('screener.telegram.TelegramBot', FakeBot), contextlib.redirect_stdout(io.StringIO()):
            await cli.live(self.config, 'run')
        bot = FakeBot.instances[0]
        self.assertEqual(bot.alerts, ['▶️ Screener started.'])
        running = self.seen['file_while_running']
        self.assertEqual((running.state, running.sip), ('running', 'registered'))   # follows phone.registered
        self.assertEqual(health.read(self.config.status_file).state, 'stopped')     # said goodbye
        self.assertTrue(bot.closed)

    async def test_an_error_exit_is_not_recorded_as_a_clean_stop(self):
        self.crash = True
        with patch.dict(sys.modules, {'screener.sip': self.phone_module}), \
                patch('screener.telegram.TelegramBot', FakeBot), contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(RuntimeError):
                await cli.live(self.config, 'run')
        # Still "running" with a dead pid: the heartbeat reports a crash and the next start says so.
        self.assertEqual(health.read(self.config.status_file).state, 'running')

    async def test_echo_mode_leaves_no_status_file_and_sends_no_alerts(self):
        with patch.dict(sys.modules, {'screener.sip': self.phone_module}), \
                patch('screener.telegram.TelegramBot', FakeBot), contextlib.redirect_stdout(io.StringIO()):
            await cli.live(self.config, 'echo')
        self.assertFalse(os.path.exists(self.config.status_file))
        self.assertEqual(FakeBot.instances[0].alerts, [])


class MainTests(unittest.TestCase):
    def run_main(self, *argv, **env):
        # No real .env: a developer's own file would change what these tests see.
        no_dotenv = SimpleNamespace(load_dotenv=lambda: None, __spec__=importlib.machinery.ModuleSpec('dotenv', None))
        with patch.object(sys, 'argv', ['screener', *argv]), patch.dict(os.environ, env, clear=True), \
                patch.dict(sys.modules, {'dotenv': no_dotenv}):
            return cli.main()

    def test_heartbeat_command_exit_status_follows_delivery(self):
        for sent in (0, 1, 2):
            with self.subTest(sent=sent), patch('screener.health.send_heartbeat', AsyncMock(return_value=sent)):
                with self.assertRaises(SystemExit) as stop:
                    self.run_main('heartbeat')
                self.assertEqual(stop.exception.code, sent)

    def test_doctor_describes_the_setup_without_printing_secrets(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.run_main('doctor', PROVIDER='gemini', FALLBACK_PROVIDER='openai', GEMINI_API_KEY='hidden-key',
                          HEARTBEAT_URL='https://example.test/hidden-path', HEARTBEAT_KEY='hidden-heartbeat')
        text = out.getvalue()
        self.assertIn('Fallback: openai', text)
        self.assertIn('Heartbeat: configured', text)
        self.assertIn('SIP-lost alert: after 300 s', text)
        for secret in ('hidden-key', 'hidden-path', 'hidden-heartbeat'):
            self.assertNotIn(secret, text)

    def test_doctor_reports_an_invalid_config_instead_of_crashing(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.run_main('doctor', PROVIDER='gemini', FALLBACK_PROVIDER='gemini')
        self.assertIn('Config: INVALID', out.getvalue())

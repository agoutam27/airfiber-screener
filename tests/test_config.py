import os
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import tempfile
from screener.config import Config


class ConfigTests(unittest.TestCase):
    def load(self, env):
        with patch.dict(sys.modules, {'dotenv': SimpleNamespace(load_dotenv=lambda: None)}), patch.dict(os.environ, env, clear=True):
            return Config.from_env()

    def test_environment_types_and_secret_repr(self):
        config = self.load({'SIP_PORT': '5061', 'SIP_VERIFY_SERVER': 'true',
                            'MAX_CALL_SECONDS': '45', 'GEMINI_API_KEY': 'hidden-key',
                            'SIP_PASSWORD': 'hidden-password', 'GREETING': 'greeting.wav'})
        self.assertEqual(config.sip_port, 5061)
        self.assertTrue(config.sip_verify_server)
        self.assertEqual(config.max_call_seconds, 45)
        self.assertEqual(config.greeting, Path('greeting.wav'))
        self.assertNotIn('hidden-', repr(config))
        self.assertIn('recruiter', config.prompt)

    def test_deadline_and_provider_validation(self):
        for env in ({'MAX_CALL_SECONDS': '601'}, {'MAX_CALL_SECONDS': '0'},
                    {'PROVIDER': 'typo'}, {'SIP_VERIFY_SERVER': 'yes'}):
            with self.subTest(env=env), self.assertRaises(ValueError):
                self.load(env)

    def test_live_sip_gate_requires_credentials_and_greeting(self):
        config = Config(greeting=Path('greeting.wav'))
        with self.assertRaisesRegex(ValueError, 'Missing configuration'):
            config.validate_live()

    def test_owner_name_substitution_and_hindi_fallback(self):
        config = self.load({'OWNER_NAME': 'Rohan', 'OWNER_NAME_HI': 'रोहन'})
        self.assertIn('Rohan', config.prompt)
        self.assertIn('रोहन', config.prompt)
        self.assertNotIn('{OWNER_NAME}', config.prompt)
        self.assertNotIn('{OWNER_NAME_HI}', config.prompt)

        fallback = self.load({'OWNER_NAME': 'Rohan'})
        self.assertIn('Rohan', fallback.prompt)
        self.assertNotIn('{OWNER_NAME_HI}', fallback.prompt)

    def test_fallback_alert_and_heartbeat_settings(self):
        config = self.load({'PROVIDER': 'gemini', 'FALLBACK_PROVIDER': 'openai', 'FALLBACK_RETRY_MINUTES': '60',
                            'ALERT_SIP_AFTER': '0', 'HEARTBEAT_URL': 'https://example.test/exec',
                            'HEARTBEAT_KEY': 'hidden-heartbeat-key', 'HEARTBEAT_NAME': 'mac',
                            'GREETING': 'a.wav', 'GREETING_OPENAI': 'o.wav', 'STATUS_FILE': '/tmp/x.status'})
        self.assertEqual((config.fallback_provider, config.fallback_retry_minutes), ('openai', 60))
        self.assertEqual((config.alert_sip_after, config.heartbeat_name, config.status_file), (0, 'mac', '/tmp/x.status'))
        self.assertEqual(config.providers(), ['gemini', 'openai'])
        self.assertEqual(config.greeting_for('gemini'), Path('a.wav'))   # no own recording: the shared one
        self.assertEqual(config.greeting_for('openai'), Path('o.wav'))
        self.assertNotIn('hidden-heartbeat-key', repr(config))
        self.assertNotIn('example.test', repr(config))

    def test_defaults_keep_the_old_behaviour(self):
        config = self.load({})
        self.assertEqual((config.fallback_provider, config.alert_sip_after, config.heartbeat_url), ('', 300, ''))
        self.assertEqual(config.status_file, '/tmp/airfiber-screener.status')
        self.assertEqual(config.providers(), ['gemini'])
        self.assertEqual(self.load({'STATUS_FILE': ''}).status_file, '/tmp/airfiber-screener.status')

    def test_fallback_validation(self):
        for env in ({'FALLBACK_PROVIDER': 'typo'}, {'FALLBACK_PROVIDER': 'gemini'},
                    {'PROVIDER': 'openai', 'FALLBACK_PROVIDER': 'openai'},
                    {'FALLBACK_PROVIDER': 'openai', 'FALLBACK_RETRY_MINUTES': '0'},
                    {'FALLBACK_PROVIDER': 'openai', 'FALLBACK_RETRY_MINUTES': '10081'},
                    {'FALLBACK_RETRY_MINUTES': 'soon'}, {'ALERT_SIP_AFTER': '-1'}):
            with self.subTest(env=env), self.assertRaises(ValueError):
                self.load(env)

    def test_live_gate_needs_the_fallback_key_and_a_greeting_for_each_provider(self):
        sip = dict(sip_identity='i', sip_registrar='r', sip_username='u', sip_password='p', sip_user_agent='a',
                   sip_instance_id='x', telegram_token='t', telegram_chat_id='1', gemini_api_key='g')
        config = Config(fallback_provider='openai', greeting=Path('g.wav'), **sip)
        with self.assertRaisesRegex(ValueError, 'OPENAI_API_KEY'):
            config.validate_live()
        config.openai_api_key = 'o'
        config.validate_live()
        config.greeting = None
        with self.assertRaisesRegex(ValueError, 'GREETING'):
            config.validate_live()
        config.greeting_gemini = config.greeting_openai = Path('own.wav')
        config.validate_live()
        # The mic test talks to the main provider only.
        Config(fallback_provider='openai', gemini_api_key='g').validate_live(sip=False)

    def test_env_file_findings_are_reported_not_fatal(self):
        import logging
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / '.env'
            path.write_text('GEMINI_API_KEY=x\nSIP_CONTACT_PARAMS=\nTYPO_KEY=1\nOTHER=2\n')
            path.chmod(0o644)
            fake = SimpleNamespace(load_dotenv=lambda: None, find_dotenv=lambda: str(path),
                                   dotenv_values=lambda p: {'GEMINI_API_KEY': 'x', 'SIP_CONTACT_PARAMS': '',
                                                            'TYPO_KEY': '1', 'OTHER': '2'})
            with patch.dict(sys.modules, {'dotenv': fake}), patch.dict(os.environ, {}, clear=True):
                config = Config.from_env()
            self.assertEqual([level for level, _ in config.warnings], [logging.WARNING, logging.INFO])
            self.assertIn('chmod 600', config.warnings[0][1])
            self.assertIn('ignored 2 unknown keys (first: TYPO_KEY)', config.warnings[1][1])
            path.chmod(0o600)
            fake.dotenv_values = lambda p: {'GEMINI_API_KEY': 'x'}
            with patch.dict(sys.modules, {'dotenv': fake}), patch.dict(os.environ, {}, clear=True):
                self.assertEqual(Config.from_env().warnings, [])

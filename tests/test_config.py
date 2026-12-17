import os
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch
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

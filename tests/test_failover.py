import unittest
from types import SimpleNamespace

from screener.ai import openai_failure
from screener.failover import Failover, ProviderRejected, classify_failure, is_rejection_text


class FailoverTests(unittest.TestCase):
    def test_trip_cooldown_and_clear(self):
        now = [100.0]
        failover = Failover(clock=lambda: now[0])
        self.assertTrue(failover.primary_ok())
        self.assertTrue(failover.trip(60))          # a new trip is news
        self.assertFalse(failover.trip(60))         # one already in force is not
        self.assertFalse(failover.primary_ok())
        now[0] = 159.9
        self.assertFalse(failover.primary_ok())
        now[0] = 160.0
        self.assertTrue(failover.primary_ok())      # cool-down over: try the main provider again
        self.assertTrue(failover.clear())           # it worked: "it's back" is news
        self.assertFalse(failover.clear())

    def test_failed_retry_starts_a_full_cooldown(self):
        now = [0.0]
        failover = Failover(clock=lambda: now[0])
        failover.trip(60)
        now[0] = 70
        self.assertTrue(failover.primary_ok())
        failover.trip(60)
        self.assertFalse(failover.primary_ok())
        now[0] = 129
        self.assertFalse(failover.primary_ok())
        now[0] = 130
        self.assertTrue(failover.primary_ok())


class RejectionTests(unittest.TestCase):
    def test_rejection_text(self):
        for text in ('You exceeded your current quota', 'Billing not active', 'API key not valid',
                     'RESOURCE_EXHAUSTED', 'permission denied', 'closed (code=1008 reason=policy)'):
            with self.subTest(text=text):
                self.assertTrue(is_rejection_text(text))
        for text in ('', None, 'connection reset by peer', 'internal error', 'Deadline exceeded',
                     'timeout exceeded while waiting'):
            with self.subTest(text=text):
                self.assertFalse(is_rejection_text(text))

    def test_classify_failure(self):
        refused = [
            ProviderRejected('x'),
            SimpleNamespace(status_code=403),
            SimpleNamespace(code=429),
            SimpleNamespace(response=SimpleNamespace(status_code=401)),
            SimpleNamespace(rcvd=SimpleNamespace(code=1008, reason='')),
            SimpleNamespace(rcvd=SimpleNamespace(code=1011, reason='Quota exceeded for this project')),
            RuntimeError('invalid API key'),
        ]
        for item in refused:
            exc = item if isinstance(item, BaseException) else _Failure(item)
            with self.subTest(exc=repr(item)):
                self.assertTrue(classify_failure(exc))
        passing = [ConnectionError('reset'), TimeoutError(), _Failure(SimpleNamespace(status_code=503)),
                   _Failure(SimpleNamespace(rcvd=SimpleNamespace(code=1006, reason=''))), RuntimeError('boom'),
                   # "try again" statuses are not a refusal and must not move every call for hours
                   *[_Failure(SimpleNamespace(status_code=code)) for code in (408, 409, 499)]]
        for exc in passing:
            with self.subTest(exc=repr(exc)):
                self.assertFalse(classify_failure(exc))

    def test_openai_error_events_keep_only_the_verdict(self):
        refused = openai_failure({'type': 'error', 'error': {
            'code': 'insufficient_quota', 'message': 'sk-secret-123 has no credit'}}, 'default')
        self.assertIsInstance(refused, ProviderRejected)
        self.assertNotIn('sk-secret', str(refused))
        failed = openai_failure({'type': 'response.done', 'response': {
            'status': 'failed', 'status_details': {'error': {'code': 'invalid_api_key'}}}}, 'default')
        self.assertIsInstance(failed, ProviderRejected)
        plain = openai_failure({'type': 'error', 'error': {'code': 'server_error', 'message': 'try later'}},
                               'OpenAI realtime error')
        self.assertNotIsInstance(plain, ProviderRejected)
        self.assertEqual(str(plain), 'OpenAI realtime error')
        self.assertEqual(str(openai_failure({'type': 'error'}, 'd')), 'd')


class _Failure(Exception):
    """An exception that carries the attributes a real provider error would."""
    def __init__(self, attrs):
        super().__init__('provider failure')
        for key, value in vars(attrs).items():
            setattr(self, key, value)

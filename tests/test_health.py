import json
import logging
import os
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import httpx

from screener import health
from screener.config import Config
from screener.health import HealthFile, HealthMonitor, SipWatch


class FakeAlerts:
    def __init__(self):
        self.armed, self.cancelled, self.callbacks = [], [], {}

    def arm(self, slot, text, on_delivered=None):
        self.armed.append((slot, text))
        self.callbacks[slot] = on_delivered

    def cancel(self, slot):
        self.cancelled.append(slot)


class StatusFileTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = os.path.join(self.temp.name, 'status')

    def test_round_trip_and_atomic_leftovers(self):
        f = HealthFile(pid=123, ts=50, start_ts=10, state='running', sip='registered', sip_since=20,
                       sip_alerted=1, last_call_end='completed', last_call_flagged=1)
        self.assertTrue(health.write(self.path, f))
        self.assertEqual(health.read(self.path), f)
        self.assertEqual(os.listdir(self.temp.name), ['status'])  # no temp file left behind
        self.assertEqual(os.stat(self.path).st_mode & 0o777, 0o644)

    def test_file_has_the_same_lines_as_the_c_build(self):
        health.write(self.path, HealthFile(pid=1, ts=2, start_ts=3, state='running', sip='registered',
                                           sip_since=4, sip_alerted=0, last_call_end='hard_cap'))
        self.assertEqual(Path(self.path).read_text().splitlines(), [
            'pid=1', 'ts=2', 'start_ts=3', 'state=running', 'sip=registered', 'sip_since=4',
            'sip_alerted=0', 'last_call_end=hard_cap', 'last_call_flagged=0'])
        # And ours reads what the C build writes.
        Path(self.path).write_text('pid=77\nts=500\nstart_ts=100\nstate=running\nsip=unregistered\n'
                                   'sip_since=450\nsip_alerted=1\nlast_call_end=\nlast_call_flagged=0\n')
        f = health.read(self.path)
        self.assertEqual((f.pid, f.ts, f.sip, f.sip_alerted), (77, 500, 'unregistered', 1))

    def test_missing_unreadable_or_pidless_files_read_as_none(self):
        self.assertIsNone(health.read(self.path))
        Path(self.path).write_text('ts=5\nstate=running\n')
        self.assertIsNone(health.read(self.path))
        Path(self.path).write_text('pid=abc\n\x00junk\nts=1\n')
        self.assertIsNone(health.read(self.path))

    def test_write_failure_is_reported_not_raised(self):
        self.assertFalse(health.write(os.path.join(self.temp.name, 'nope', 'status'), HealthFile()))


class JudgeTests(unittest.TestCase):
    def file(self, **kwargs):
        base = dict(pid=1, ts=1000, start_ts=0, state='running', sip='registered', sip_since=0)
        return HealthFile(**{**base, **kwargs})

    def test_verdicts(self):
        cases = [
            (None, True, 1000, health.SERVICE_DOWN, 'no status file'),
            (self.file(state='stopped'), True, 1000, health.SERVICE_DOWN, 'stopped'),
            (self.file(), False, 1000, health.SERVICE_DOWN, 'gone'),
            (self.file(), True, 1000 + health.STALE_SECS + 1, health.SERVICE_HUNG, 'not responding'),
            (self.file(), True, 1000 + health.STALE_SECS, health.OK, 'SIP registered'),
            (self.file(sip='unregistered', sip_since=900), True, 1010, health.OK, 'SIP registered'),
            (self.file(sip='unregistered', sip_since=900), True, 1020, health.SIP_DOWN, '2 min'),
            # The clock restarts at boot: a file dated after "now" is from before a restart, even if its pid
            # has since been given to another process.
            (self.file(ts=5000), True, 1000, health.SERVICE_DOWN, 'before the last restart'),
            (self.file(sip_since=5000), True, 1000, health.SERVICE_DOWN, 'before the last restart'),
        ]
        for f, alive, now, verdict, text in cases:
            with self.subTest(verdict=verdict, text=text):
                result, detail = health.judge(f, alive, now)
                self.assertEqual(result, verdict)
                self.assertIn(text, detail)

    def test_payload_matches_what_the_watchdog_reads(self):
        f = self.file(start_ts=400, sip_alerted=1, last_call_end='completed', last_call_flagged=1)
        payload = health.build_payload('mac', 'k', health.OK, 'fine', f, 1000)
        self.assertEqual(payload, {'key': 'k', 'name': 'mac', 'status': 'ok', 'detail': 'fine',
                                   'uptime_s': 600, 'sip_alerted': 1, 'last_call': 'completed',
                                   'last_call_flagged': 1})
        down = health.build_payload('', '', health.SERVICE_DOWN, 'x', None, 5)
        self.assertEqual((down['name'], down['uptime_s'], down['last_call']), ('airfiber-screener', 0, ''))

    def test_reply_accepted_reads_the_body_not_the_status(self):
        self.assertEqual(health.reply_accepted('{"ok":true}'), (True, ''))
        self.assertEqual(health.reply_accepted('{"ok":false,"error":"bad key"}'), (False, 'bad key'))
        for body in ('', '<html>', '[]', '{"ok":"yes"}'):
            with self.subTest(body=body):
                self.assertFalse(health.reply_accepted(body)[0])


class SipWatchTests(unittest.TestCase):
    def test_outage_alerts_once_and_recovery_only_after_an_alert(self):
        watch = SipWatch(0)
        self.assertEqual(watch.update(False, 299, 300), (None, 0))
        self.assertEqual(watch.update(False, 300, 300), ('lost', 300))
        self.assertEqual(watch.update(False, 900, 300), (None, 0))   # once per outage
        self.assertEqual(watch.update(True, 1200, 300), ('recovered', 1200))
        self.assertIsNone(watch.update(True, 1300, 300)[0])
        # A blip shorter than the grace period never says anything.
        self.assertEqual(watch.update(False, 1400, 300), (None, 0))
        self.assertEqual(watch.update(True, 1500, 300)[0], None)

    def test_after_zero_turns_alerts_off(self):
        watch = SipWatch(0)
        self.assertEqual(watch.update(False, 10 ** 6, 0), (None, 0))


class MonitorTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.config = Config(status_file=os.path.join(self.temp.name, 'status'), alert_sip_after=300)
        self.alerts, self.now, self.registered = FakeAlerts(), [1000.0], [False]

    def monitor(self, **kwargs):
        return HealthMonitor(self.config, self.alerts, registered=lambda: self.registered[0],
                             clock=lambda: self.now[0], **kwargs)

    def test_start_says_started_or_restarted_after_a_crash(self):
        monitor = self.monitor()
        monitor.start()
        self.assertEqual(self.alerts.armed, [('started', '▶️ Screener started.')])
        monitor.stop()   # clean shutdown, so the next start is a normal one
        self.assertEqual(health.read(self.config.status_file).state, 'stopped')
        self.alerts.armed.clear()
        self.monitor().start()
        self.assertEqual(self.alerts.armed[0][1], '▶️ Screener started.')
        # The last process never said goodbye, and it was not this one.
        health.write(self.config.status_file, HealthFile(pid=os.getpid() + 1, state='running'))
        self.alerts.armed.clear()
        self.monitor().start()
        self.assertIn('restarted after an unexpected exit', self.alerts.armed[0][1])

    def test_sip_outage_alert_delivery_and_recovery(self):
        monitor = self.monitor()
        monitor.start()
        self.alerts.armed.clear()
        self.now[0] += 299
        monitor.tick()
        self.assertEqual(self.alerts.armed, [])
        self.now[0] += 2
        monitor.tick()
        self.assertEqual([slot for slot, _ in self.alerts.armed], ['sip_lost'])
        self.assertIn('lost 5 min ago', self.alerts.armed[0][1])
        # The watchdog is told "already alerted" only once Telegram really took the message.
        self.assertEqual(health.read(self.config.status_file).sip_alerted, 0)
        self.alerts.callbacks['sip_lost']()
        monitor.tick()
        self.assertEqual(health.read(self.config.status_file).sip_alerted, 1)
        self.now[0] += 600
        self.registered[0] = True
        monitor.tick()
        self.assertEqual([slot for slot, _ in self.alerts.armed], ['sip_lost', 'sip_back'])
        self.assertIn('registered again after 15 min', self.alerts.armed[1][1])
        self.assertIn('sip_lost', self.alerts.cancelled)
        stored = health.read(self.config.status_file)
        self.assertEqual((stored.sip, stored.sip_alerted), ('registered', 0))

    def test_alert_off_still_writes_status_and_refreshes_it(self):
        self.config.alert_sip_after = 0
        monitor = self.monitor()
        monitor.start()
        self.alerts.armed.clear()
        self.now[0] += 10 ** 5
        monitor.tick()
        self.assertEqual(self.alerts.armed, [])
        monitor.note_call('hard_cap', True)
        with patch('screener.health.now_s', return_value=987654):
            monitor.tick()
        f = health.read(self.config.status_file)
        self.assertEqual((f.last_call_end, f.last_call_flagged), ('hard_cap', 1))
        self.assertEqual(f.ts, 987654)   # a dirty status is written straight away, with a fresh timestamp
        self.now[0] += health.WRITE_SECS + 1
        with patch('screener.health.now_s', return_value=987700):
            monitor.tick()
        self.assertEqual(health.read(self.config.status_file).ts, 987700)   # and it is refreshed on schedule

    def test_no_telegram_means_no_alerts_but_the_file_is_kept(self):
        monitor = HealthMonitor(self.config, None, registered=lambda: True, clock=lambda: self.now[0])
        monitor.start()
        monitor.tick()
        self.assertEqual(health.read(self.config.status_file).sip, 'registered')


class HeartbeatTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.config = Config(status_file=os.path.join(self.temp.name, 'status'), heartbeat_name='mac',
                             heartbeat_url='https://script.google.com/macros/s/ID/exec', heartbeat_key='k')
        self.requests = []

    async def send(self, handler):
        def route(request):
            self.requests.append(request)
            return handler(request)
        async with httpx.AsyncClient(transport=httpx.MockTransport(route)) as client:
            return await health.send_heartbeat(self.config, client=client)

    async def test_needs_a_url(self):
        self.config.heartbeat_url = ''
        self.assertEqual(await self.send(lambda r: httpx.Response(200)), 2)
        self.assertEqual(self.requests, [])

    async def test_reports_the_verdict_and_accepts_an_ok_reply(self):
        health.write(self.config.status_file, HealthFile(pid=os.getpid(), ts=health.now_s(), start_ts=health.now_s(),
                                                         state='running', sip='registered'))
        self.assertEqual(await self.send(lambda r: httpx.Response(200, json={'ok': True})), 0)
        body = json.loads(self.requests[0].content)
        self.assertEqual((body['status'], body['name'], body['key']), ('ok', 'mac', 'k'))

    async def test_no_status_file_reports_service_down(self):
        self.assertEqual(await self.send(lambda r: httpx.Response(200, json={'ok': True})), 0)
        self.assertEqual(json.loads(self.requests[0].content)['status'], 'service_down')

    async def test_refusal_is_a_failure_even_with_http_200(self):
        with self.assertLogs('screener.health', 'WARNING') as logs:
            code = await self.send(lambda r: httpx.Response(200, json={'ok': False, 'error': 'bad key'}))
        self.assertEqual(code, 1)
        self.assertIn('rejected by the watchdog (bad key)', logs.output[0])
        self.assertNotIn('script.google.com', logs.output[0])  # the URL is a secret

    async def test_http_error_and_network_error_fail_without_leaking_the_url(self):
        with self.assertLogs('screener.health', 'WARNING') as logs:
            self.assertEqual(await self.send(lambda r: httpx.Response(500)), 1)
            def boom(request):
                raise httpx.ConnectError('nope', request=request)
            self.assertEqual(await self.send(boom), 1)
        self.assertTrue(all('script.google.com' not in line for line in logs.output))

    async def test_follows_a_google_redirect_with_get_but_never_leaves_google(self):
        def handler(request):
            if request.method == 'POST':
                return httpx.Response(302, headers={'location': 'https://script.googleusercontent.com/macros/echo?x=1'})
            return httpx.Response(200, json={'ok': True})
        self.assertEqual(await self.send(handler), 0)
        self.assertEqual([r.method for r in self.requests], ['POST', 'GET'])
        self.assertEqual(self.requests[1].content, b'')   # the key travels only in the first request

        self.requests.clear()
        elsewhere = lambda r: httpx.Response(302, headers={'location': 'https://evil.example/collect'})
        with self.assertLogs('screener.health', 'WARNING'):
            self.assertEqual(await self.send(elsewhere), 1)
        self.assertEqual(len(self.requests), 1)

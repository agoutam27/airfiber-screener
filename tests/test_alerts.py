import asyncio
import unittest

from screener.alerts import Alerts
from screener.telegram import TelegramError


class FlakyBot:
    def __init__(self, failures=0):
        self.failures, self.sent = failures, []

    async def send_alert(self, text):
        if self.failures > 0:
            self.failures -= 1
            raise TelegramError('down')
        self.sent.append(text)


async def settle(alerts, slot, timeout=1):
    task = alerts._tasks[slot]
    await asyncio.wait_for(asyncio.gather(task, return_exceptions=True), timeout)


class AlertsTests(unittest.IsolatedAsyncioTestCase):
    async def test_retries_until_delivered_then_reports_it(self):
        bot, delivered = FlakyBot(failures=2), []
        alerts = Alerts(bot, retry_seconds=0.01)
        with self.assertLogs('screener.alerts', 'WARNING') as logs:
            alerts.arm('lost', 'hello', lambda: delivered.append(True))
            await settle(alerts, 'lost')
        self.assertEqual(bot.sent, ['hello'])
        self.assertEqual(delivered, [True])
        self.assertEqual(len(logs.records), 1)  # told once, not on every retry
        self.assertFalse(alerts.pending('lost'))

    async def test_gives_up_after_max_attempts_without_claiming_delivery(self):
        bot, delivered = FlakyBot(failures=99), []
        alerts = Alerts(bot, retry_seconds=0, max_attempts=3)
        with self.assertLogs('screener.alerts', 'WARNING') as logs:
            alerts.arm('lost', 'hello', lambda: delivered.append(True))
            await settle(alerts, 'lost')
        self.assertEqual((bot.failures, delivered), (96, []))
        self.assertIn('given up after 3 attempts', logs.output[-1])

    async def test_arming_replaces_and_cancel_drops_a_stale_alert(self):
        bot = FlakyBot(failures=99)
        alerts = Alerts(bot, retry_seconds=60)
        alerts.arm('lost', 'old')
        await asyncio.sleep(0)
        first = alerts._tasks['lost']
        alerts.arm('lost', 'new')
        await asyncio.gather(first, return_exceptions=True)
        self.assertTrue(first.cancelled())
        alerts.cancel('lost')
        alerts.cancel('never-armed')  # harmless
        await asyncio.sleep(0)
        self.assertFalse(alerts.pending('lost'))
        bot.failures = 0
        alerts.arm('back', 'now')
        await settle(alerts, 'back')
        self.assertEqual(bot.sent, ['now'])
        await alerts.aclose()

    async def test_aclose_cancels_pending_retries(self):
        alerts = Alerts(FlakyBot(failures=99), retry_seconds=60)
        alerts.arm('a', 'x')
        alerts.arm('b', 'y')
        await asyncio.sleep(0)
        await asyncio.wait_for(alerts.aclose(), 1)
        self.assertFalse(alerts.pending('a') or alerts.pending('b'))

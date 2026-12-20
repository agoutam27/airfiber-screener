"""Health reporting, same design and same wire format as c/src/health.c.

The running screener keeps a tiny status file up to date. A separate `heartbeat` command, run from cron
or launchd, reads it, works out what is wrong (if anything) and tells an outside watcher
(c/scripts/watchdog.gs). Because that command is not part of the screener, it still reports when the
screener has crashed or been stopped; and when the whole machine is down the missing heartbeat is itself
the signal.
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import tempfile
import time
from dataclasses import dataclass
from urllib.parse import urljoin, urlparse

import httpx

log = logging.getLogger(__name__)

DEFAULT_STATUS_FILE = '/tmp/airfiber-screener.status'
STALE_SECS = 120      # status file not refreshed for this long = hung
SIP_GRACE_SECS = 120  # SIP unregistered this long before the heartbeat says so
WRITE_SECS = 30       # how often the screener refreshes the file

OK, SIP_DOWN, SERVICE_DOWN, SERVICE_HUNG = 'ok', 'sip_down', 'service_down', 'service_hung'


def now_s() -> int:
    """Seconds on the monotonic clock. The screener and `heartbeat` run on the same boot, and the wall
    clock can step (NTP, sleep), so no timestamp in the status file uses it."""
    return int(time.monotonic())


@dataclass
class HealthFile:
    pid: int = 0
    ts: int = 0
    start_ts: int = 0
    state: str = ''          # "running" or "stopped" (clean shutdown)
    sip: str = ''            # "registered" or "unregistered"
    sip_since: int = 0
    sip_alerted: int = 0     # 1 = the screener already sent a Telegram alert for this outage
    last_call_end: str = ''
    last_call_flagged: int = 0


_INT_KEYS = ('pid', 'ts', 'start_ts', 'sip_since', 'sip_alerted', 'last_call_flagged')
_STR_KEYS = ('state', 'sip', 'last_call_end')
# Same lines, same order as c/src/health.c, so either build's `heartbeat` can read the other's file.
_FILE_KEYS = ('pid', 'ts', 'start_ts', 'state', 'sip', 'sip_since', 'sip_alerted',
              'last_call_end', 'last_call_flagged')


def write(path: str, f: HealthFile) -> bool:
    """Atomic: temp file + rename. Never raises."""
    tmp = None
    try:
        fd, tmp = tempfile.mkstemp(prefix=os.path.basename(path) + '.', dir=os.path.dirname(path) or '.')
        os.fchmod(fd, 0o644)  # mkstemp makes it 0600; the heartbeat may run as another user
        with os.fdopen(fd, 'w') as out:
            for key in _FILE_KEYS:
                out.write(f'{key}={getattr(f, key)}\n')
        os.replace(tmp, path)
        return True
    except OSError:
        if tmp:
            try:
                os.unlink(tmp)
            except OSError:
                pass
        return False


def read(path: str) -> HealthFile | None:
    try:
        text = open(path, encoding='utf-8').read()
    except OSError:
        return None
    f, got_pid = HealthFile(), False
    for line in text.splitlines():
        key, eq, value = line.partition('=')
        value = value.strip()
        if not eq:
            continue
        try:
            if key in _INT_KEYS:
                setattr(f, key, int(value))
                got_pid = got_pid or key == 'pid'
            elif key in _STR_KEYS:
                setattr(f, key, value)
        except ValueError:
            continue
    return f if got_pid else None


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def judge(f: HealthFile | None, alive: bool, now: int) -> tuple[str, str]:
    """What is wrong, and one sentence for the human (no secrets)."""
    if f is None:
        return SERVICE_DOWN, 'no status file: the service is not running (or never started)'
    if f.state == 'stopped':
        return SERVICE_DOWN, 'the service was stopped'
    if not alive:
        return SERVICE_DOWN, 'the process is gone (crashed or killed)'
    if f.ts > now or f.sip_since > now:
        # The clock restarts at boot, so a file dated in the future is from before one (and its pid is reused).
        return SERVICE_DOWN, 'the status file is from before the last restart; the service is not running'
    if now - f.ts > STALE_SECS:
        return SERVICE_HUNG, f'no activity for {now - f.ts} s; the process is alive but not responding'
    if f.sip != 'registered' and now - f.sip_since >= SIP_GRACE_SECS:
        return SIP_DOWN, (f'SIP has not been registered for {(now - f.sip_since) // 60} min; '
                          'calls are not being answered')
    return OK, 'running, SIP registered'


def build_payload(name: str, key: str, verdict: str, detail: str, f: HealthFile | None, now: int) -> dict:
    return {
        'key': key or '', 'name': name or 'airfiber-screener', 'status': verdict, 'detail': detail,
        'uptime_s': now - f.start_ts if f and f.start_ts > 0 and now >= f.start_ts else 0,
        'sip_alerted': f.sip_alerted if f else 0,
        'last_call': f.last_call_end if f else '',
        'last_call_flagged': f.last_call_flagged if f else 0,
    }


def reply_accepted(text: str) -> tuple[bool, str]:
    """The watchdog answers HTTP 200 even when it refuses a heartbeat (wrong key), so the body has to say
    {"ok":true}. The second value is its "error" text, if any."""
    try:
        doc = json.loads(text)
    except ValueError:
        return False, ''
    if not isinstance(doc, dict):
        return False, ''
    why = doc.get('error')
    return doc.get('ok') is True, why[:48] if isinstance(why, str) else ''


def _google_host(url: str) -> bool:
    host = (urlparse(url).hostname or '').lower()
    return host.endswith('.google.com') or host.endswith('.googleusercontent.com')


async def send_heartbeat(config, *, client: httpx.AsyncClient | None = None) -> int:
    """Run by `screener heartbeat`. Returns the exit status: 0 sent, 1 not delivered or refused, 2 not set up."""
    if not config.heartbeat_url:
        print('HEARTBEAT_URL is not set; nothing to report to (see docs/alerts.md)')
        return 2
    f = read(config.status_file)
    now = now_s()
    verdict, detail = judge(f, f is not None and pid_alive(f.pid), now)
    payload = build_payload(config.heartbeat_name, config.heartbeat_key, verdict, detail, f, now)
    owns = client is None
    client = client or httpx.AsyncClient(timeout=20)
    try:
        # Apps Script answers the POST with a redirect to a page that holds the result.
        response = await client.post(config.heartbeat_url, json=payload)
        url = config.heartbeat_url
        for _ in range(3):
            if response.status_code not in (301, 302, 303, 307, 308):
                break
            url = urljoin(url, response.headers.get('location', ''))
            if not _google_host(url):
                log.warning('Heartbeat was redirected away from Google; not following it')
                return 1
            response = await client.get(url)
        status, body = response.status_code, response.text
    except httpx.HTTPError as exc:
        # The URL is not logged: it is a secret-bearing endpoint.
        log.warning('Heartbeat could not be delivered (%s); status was %s', type(exc).__name__, verdict)
        return 1
    finally:
        if owns:
            await client.aclose()
    accepted, why = reply_accepted(body) if 200 <= status < 300 else (False, '')
    if accepted:
        log.debug('Heartbeat sent: %s (%s)', verdict, detail)
        return 0
    if 200 <= status < 300:
        log.warning('Heartbeat was rejected by the watchdog (%s). Check that HEARTBEAT_KEY matches the '
                    "script's HEARTBEAT_KEY and that HEARTBEAT_URL is the Web app URL", why or 'unexpected reply')
    else:
        log.warning('Heartbeat could not be delivered (http=%d); status was %s', status, verdict)
    return 1


class SipWatch:
    """Decides when a SIP outage is long enough to alert. Starts in "outage", so a SIP that never
    registers is reported too."""

    def __init__(self, now: float):
        self.since = now
        self.in_outage = True
        self.alerted = False

    def update(self, registered: bool, now: float, after_s: float):
        """Returns (event, outage_seconds); event is 'lost', 'recovered' or None. after_s 0 = alerts off."""
        if registered:
            event = None
            if self.alerted:
                event = 'recovered'
            outage = now - self.since
            self.in_outage = self.alerted = False
            return event, outage
        if not self.in_outage:
            self.in_outage, self.since = True, now
        if not self.alerted and after_s > 0 and now - self.since >= after_s:
            self.alerted = True
            return 'lost', now - self.since
        return None, 0


class HealthMonitor:
    """Keeps the status file fresh and sends the "started", "SIP lost" and "SIP back" alerts."""

    def __init__(self, config, alerts=None, registered=lambda: False, clock=time.monotonic):
        self.config, self.alerts, self.registered, self._clock = config, alerts, registered, clock
        self.path = config.status_file
        self.f = HealthFile()
        self.watch = SipWatch(clock())
        self.dirty = False
        self.next_write = 0.0
        self.enabled = False

    def start(self):
        previous = read(self.path)
        # "running" with a different pid means the last process never got to say goodbye.
        crashed = previous is not None and previous.state == 'running' and previous.pid != os.getpid()
        now = now_s()
        self.f = HealthFile(pid=os.getpid(), start_ts=now, state='running', sip='unregistered', sip_since=now)
        self.watch = SipWatch(self._clock())
        self.enabled = True
        self.flush()
        if self.alerts:
            self.alerts.arm('started', '⚠️ Screener restarted after an unexpected exit (crash or kill).'
                            if crashed else '▶️ Screener started.')

    def stop(self):
        if not self.enabled:
            return
        self.f.state = 'stopped'
        self.flush()
        self.enabled = False

    def flush(self):
        self.f.ts = now_s()
        if not write(self.path, self.f):
            log.warning('Cannot write status file %s', self.path)
        self.dirty = False
        self.next_write = self._clock() + WRITE_SECS

    def note_call(self, end_reason: str, flagged: bool):
        if self.enabled:
            self.f.last_call_end, self.f.last_call_flagged, self.dirty = end_reason[:31], int(flagged), True

    def _sip_alert_delivered(self):
        # Only now may the heartbeat tell the watchdog that we already told you.
        self.f.sip_alerted, self.dirty = 1, True

    def tick(self):
        if not self.enabled:
            return
        now = self._clock()
        registered = bool(self.registered())
        event, outage = self.watch.update(registered, now, self.config.alert_sip_after)
        minutes = int(outage // 60)
        if event == 'lost':
            log.warning('SIP has not been registered for %d min', minutes)
            if self.alerts:
                self.alerts.arm('sip_lost', f'⚠️ SIP registration lost {minutes} min ago. '
                                'Calls are not being screened. Still retrying.', self._sip_alert_delivered)
        elif event == 'recovered':
            log.info('SIP registered again after %d min', minutes)
            if self.alerts:
                self.alerts.cancel('sip_lost')  # an unsent "lost" alert is stale now
                self.alerts.arm('sip_back', f'✅ SIP registered again after {minutes} min. '
                                'Calls are being screened.')
            self.f.sip_alerted, self.dirty = 0, True
        if registered != (self.f.sip == 'registered'):
            self.f.sip = 'registered' if registered else 'unregistered'
            self.f.sip_since, self.dirty = now_s(), True
        if self.dirty or now >= self.next_write:
            self.flush()

    async def run(self):
        while True:
            self.tick()
            await asyncio.sleep(1)

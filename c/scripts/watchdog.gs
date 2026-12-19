/**
 * Watchdog for the AirFiber call screener: tells you on Telegram when it stops working.
 *
 * The screener (via a cron job on the router) posts a small "heartbeat" here every few
 * minutes. This script alerts you when:
 *   - the heartbeats stop      -> the router, its power, or its internet is down
 *   - status "service_down"    -> the router is fine but the screener is not running
 *   - status "service_hung"    -> the screener is running but frozen
 *   - status "sip_down"        -> the screener is running but not registered with Jio
 *                                 (skipped when the screener already alerted you itself)
 * and again when things are back to normal.
 *
 * Setup (details in docs/ALERTS.md):
 *   1. https://script.google.com -> New project -> paste this file.
 *   2. Project Settings -> Script properties. Add:
 *        TELEGRAM_TOKEN    your bot token (the same bot the screener uses)
 *        TELEGRAM_CHAT_ID  your chat id
 *        HEARTBEAT_KEY     a long random string; put the same value in screener.conf
 *        STALE_MINUTES     optional, default 12 (no heartbeat for this long = alert)
 *        REMIND_HOURS      optional, default 6 (how often to repeat "still down")
 *   3. Deploy -> New deployment -> Web app -> Execute as: Me, Who has access: Anyone.
 *      Put the Web app URL in screener.conf as HEARTBEAT_URL.
 *   4. Triggers (clock icon) -> Add trigger -> checkStale -> Time-driven -> every 5 minutes.
 *      (This is what notices that heartbeats have stopped.)
 */

const DEFAULT_STALE_MINUTES = 12;
const DEFAULT_REMIND_HOURS = 6;

function props_() { return PropertiesService.getScriptProperties(); }

function json_(obj) {
  return ContentService.createTextOutput(JSON.stringify(obj)).setMimeType(ContentService.MimeType.JSON);
}

// Returns true only when Telegram accepted the message, so callers can retry on the next run.
function telegram_(text) {
  const p = props_();
  const token = p.getProperty('TELEGRAM_TOKEN');
  const chat = p.getProperty('TELEGRAM_CHAT_ID');
  if (!token || !chat) { console.error('TELEGRAM_TOKEN / TELEGRAM_CHAT_ID not set'); return false; }
  try {
    const r = UrlFetchApp.fetch('https://api.telegram.org/bot' + token + '/sendMessage', {
      method: 'post',
      contentType: 'application/json',
      payload: JSON.stringify({ chat_id: chat, text: text }),
      muteHttpExceptions: true,
    });
    if (r.getResponseCode() === 200) return true;
    console.error('Telegram sendMessage failed: HTTP ' + r.getResponseCode());
  } catch (err) {
    console.error('Telegram sendMessage failed: ' + err);
  }
  return false;
}

function minutes_(ms) { return Math.max(1, Math.round(ms / 60000)); }

function problemText_(d) {
  const name = d.name || 'screener';
  const detail = d.detail ? ' (' + d.detail + ')' : '';
  switch (d.status) {
    case 'service_down':
      return '🔴 ' + name + ': the screener is NOT running. The router is up, but calls are not being screened' + detail + '.';
    case 'service_hung':
      return '🟠 ' + name + ': the screener looks frozen' + detail + '.';
    case 'sip_down':
      return '🟠 ' + name + ': SIP registration is not working' + detail + '.';
    default:
      return '⚠️ ' + name + ': ' + d.status + detail;
  }
}

// The router calls this every few minutes.
function doPost(e) {
  let d;
  try { d = JSON.parse(e.postData.contents); } catch (err) { return json_({ ok: false, error: 'bad json' }); }
  const p = props_();
  const want = p.getProperty('HEARTBEAT_KEY');
  if (!want || !d || d.key !== want) return json_({ ok: false, error: 'forbidden' });

  const lock = LockService.getScriptLock();
  lock.waitLock(10000);
  try {
    const now = Date.now();
    const prev = p.getProperty('status') || 'ok';
    const prevQuiet = p.getProperty('quiet') === '1';
    const silentSince = Number(p.getProperty('silent_since') || 0);
    const since = Number(p.getProperty('status_since') || now);

    // The screener tells you about SIP loss itself; do not say it twice.
    const quiet = d.status === 'sip_down' && Number(d.sip_alerted) === 1;

    // A message that Telegram did not accept leaves the stored state unchanged,
    // so the next heartbeat tries again instead of losing the alert.
    if (silentSince) {
      if (telegram_('✅ ' + (d.name || 'screener') + ': heartbeat is back after ' + minutes_(now - silentSince) + ' min. Status: ' + d.status + '.')) {
        p.deleteProperty('silent_since');
        p.deleteProperty('last_remind');
      }
    }

    let notified = true;
    if (d.status !== prev) {
      if (d.status === 'ok') {
        if (prev !== 'ok' && !prevQuiet && !silentSince) {
          notified = telegram_('✅ ' + (d.name || 'screener') + ': back to normal after ' + minutes_(now - since) + ' min (was ' + prev + ').');
        }
      } else if (!quiet) {
        notified = telegram_(problemText_(d));
      }
    }
    if (notified) {
      if (d.status !== prev) p.setProperty('status_since', String(now));
      p.setProperty('status', d.status);
      p.setProperty('quiet', quiet ? '1' : '0');
    }
    p.setProperty('name', d.name || 'screener');
    p.setProperty('last_ts', String(now));
  } finally {
    lock.releaseLock();
  }
  return json_({ ok: true });
}

// Run by a time-driven trigger every 5 minutes: notices that heartbeats stopped.
function checkStale() {
  const p = props_();
  const staleMs = Number(p.getProperty('STALE_MINUTES') || DEFAULT_STALE_MINUTES) * 60000;
  const remindMs = Number(p.getProperty('REMIND_HOURS') || DEFAULT_REMIND_HOURS) * 3600000;

  // Everything is read inside the lock, so a heartbeat arriving at the same moment
  // cannot make us act on an old last_ts.
  const lock = LockService.getScriptLock();
  lock.waitLock(10000);
  try {
    const last = Number(p.getProperty('last_ts') || 0);
    if (!last) return; // never heard from the screener yet
    const now = Date.now();
    if (now - last <= staleMs) return;

    const name = p.getProperty('name') || 'screener';
    const silentSince = Number(p.getProperty('silent_since') || 0);
    if (!silentSince) {
      if (telegram_('🔴 ' + name + ': no heartbeat for ' + minutes_(now - last) +
                    ' min. The router, its power, or its internet connection is probably down.')) {
        p.setProperty('silent_since', String(last));
        p.setProperty('last_remind', String(now));
      }
    } else if (now - Number(p.getProperty('last_remind') || 0) >= remindMs) {
      if (telegram_('🔴 ' + name + ': still no heartbeat, silent for ' + minutes_(now - silentSince) + ' min.')) {
        p.setProperty('last_remind', String(now));
      }
    }
  } finally {
    lock.releaseLock();
  }
}

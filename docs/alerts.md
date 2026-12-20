# Get a Telegram message when something breaks

A call screener that quietly stops working is worse than none, because you assume it's covering for you. This page sets up Telegram alerts for the ways the Python screener can fail. It behaves the same as the native C build (`c/docs/ALERTS.md`): same messages, same watchdog.

## What you'll be told

| What went wrong | Message | Who sends it |
|---|---|---|
| The screener starts | `▶️ Screener started.` | The screener |
| It restarted after crashing or being killed | `⚠️ Screener restarted after an unexpected exit (crash or kill).` | The screener |
| SIP stops registering for 5+ minutes | `⚠️ SIP registration lost 5 min ago. Calls are not being screened. Still retrying.` | The screener |
| SIP is back | `✅ SIP registered again after 12 min. Calls are being screened.` | The screener |
| The main AI provider refuses us (quota, key, limit) | `⚠️ Gemini refused the connection (quota, key or limit). Calls now use OpenAI; Gemini is tried again in 180 min.` | The screener |
| The main AI provider works again | `✅ Gemini is working again. Calls use it as before.` | The screener |
| The screener is stopped or crashed (Mac fine) | `🔴 ...: the screener is NOT running` | The watchdog |
| The screener is running but frozen | `🟠 ...: the screener looks frozen` | The watchdog |
| The Mac, its power or its internet is down or asleep | `🔴 ...: no heartbeat for 15 min` | The watchdog |
| Any of the above recovers | `✅ ...: back to normal after N min` | The watchdog |

Two things do the work, because a dead machine can't tell you it's dead:

1. **The screener itself** sends the first six messages straight to Telegram. No setup beyond the Telegram bot you already use. If Telegram can't be reached (usually the same outage that dropped SIP), it retries every minute, up to 30 times.
2. **A watchdog** in your own Google account catches what the screener can't say for itself. A `heartbeat` command, run from cron every 5 minutes, tells it whether the screener is fine. If it says something is wrong, or stops arriving, the watchdog messages you.

## Part 1: the screener's own alerts

On by default for `screener run`. To change when the SIP warning fires, set this in `.env`:

```
ALERT_SIP_AFTER=300     # seconds. 0 turns the SIP alert off.
```

## Part 2: the watchdog

Set up the Google Apps Script exactly as in [`c/docs/ALERTS.md`](../c/docs/ALERTS.md) (Part 2, steps 1 to 4, using [`c/scripts/watchdog.gs`](../c/scripts/watchdog.gs)). It is the same script for both builds.

Then add to `.env`:

```
HEARTBEAT_URL=<the Web app URL>
HEARTBEAT_KEY=<the same random string as the script's HEARTBEAT_KEY>
HEARTBEAT_NAME=mac        # optional: says which device a message is about
```

Restart the screener, then schedule the heartbeat. It is a separate command on purpose, so it keeps reporting when the screener has crashed or been stopped:

```sh
crontab -e
```

```
*/5 * * * * cd /path/to/airfiber-screener && /path/to/uv run screener heartbeat >> /tmp/screener-heartbeat.log 2>&1
```

Use the full path to `uv` (`which uv`). Cron on macOS may need Full Disk Access for `cron` the first time. The command prints nothing when it works. If it can't reach the watchdog, or the watchdog refuses it (usually a `HEARTBEAT_KEY` that doesn't match, or a `HEARTBEAT_URL` that isn't the Web app URL), the reason is in `/tmp/screener-heartbeat.log`.

### Try it

```sh
uv run screener -v heartbeat
```

Nothing is printed unless something is wrong, or you pass `-v`: then you see `Heartbeat sent: ok (running, SIP registered)`. To check "screener not running", stop the screener and run `uv run screener heartbeat`: a 🔴 message should arrive within seconds. To check "no heartbeat", disable the cron line and wait about 15 minutes.

## How it behaves

- **A sleeping Mac is not screening.** It sends no heartbeats, so the watchdog reports it as down. That is accurate. Run the screener under `caffeinate -i` (see the README) to avoid it.
- **SIP blips:** a short registration drop doesn't alert. The screener waits `ALERT_SIP_AFTER` seconds, the heartbeat waits 2 minutes.
- **Frozen vs. busy:** the screener refreshes its status every 30 seconds, including during calls, so a long call isn't mistaken for a freeze.
- **If Telegram or Google is the thing that's down:** the screener retries each alert every minute (up to 30 times); the heartbeat is sent again on the next cron run.

## What the heartbeat contains

Only this: the device name, a status word (`ok`, `sip_down`, `service_down`, `service_hung`), a one-line explanation, how long the screener has been up, whether it already alerted about SIP, and how the last call ended (`completed`, `hard_cap`, ...). No phone numbers, no transcripts, no keys other than the shared `HEARTBEAT_KEY`.

## The status file

The screener keeps a tiny file, `/tmp/airfiber-screener.status` by default, which the heartbeat reads. Set `STATUS_FILE=` in `.env` to move it; the screener and the heartbeat read the same setting. The format is identical to the C build's.

## Switching AI provider when one runs out

Give the screener both API keys and set:

```
PROVIDER=gemini
FALLBACK_PROVIDER=openai
FALLBACK_RETRY_MINUTES=180
```

- If the main provider refuses us, that call goes to the fallback and so do the next ones, for `FALLBACK_RETRY_MINUTES`. After that the next call tries the main provider again; once it has actually spoken on a call you are switched back (connecting alone is not enough, because a provider with no credit still accepts the connection). "Refuses" means: an HTTP 4xx when connecting, or an error or close that mentions quota, billing, a bad key or permission. A provider that accepts the connection and then errors with such a message before saying a word also counts, and the next call switches.
- A plain network failure, a 5xx, or a drop with no such message moves only that one call to the fallback.
- Each connect attempt waits at most 12 seconds, so a call that has to fall back can be answered up to about 24 seconds late.
- A call never switches halfway. If the AI drops mid-call, that call ends.
- `call.json` and the `CALL ...` log line say which provider took the call (`provider`, `ai=`).
- Gemini and OpenAI have different voices. Record a greeting in each and set `GREETING_GEMINI` and `GREETING_OPENAI`: the call plays the one that matches the provider answering. Empty means use `GREETING`.

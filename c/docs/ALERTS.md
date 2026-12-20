# Get a Telegram message when something breaks

A call screener that quietly stops working is worse than none, because you assume it's covering for you. This page sets up Telegram alerts for the ways it can fail, and says which part catches which problem.

## What you'll be told

| What went wrong | Message | Who sends it |
|---|---|---|
| The screener starts (boot, restart) | `▶️ Screener started. Router up for 3 min.` | The screener |
| It restarted after crashing or being killed | `⚠️ Screener restarted after an unexpected exit (crash or kill).` | The screener |
| SIP stops registering with Jio for 5+ minutes | `⚠️ SIP registration lost 5 min ago. Calls are not being screened. Still retrying.` | The screener |
| SIP is back | `✅ SIP registered again after 12 min. Calls are being screened.` | The screener |
| The screener is stopped or crashed (router fine) | `🔴 ...: the screener is NOT running. The router is up, but calls are not being screened` | The watchdog |
| The screener is running but frozen | `🟠 ...: the screener looks frozen` | The watchdog |
| The router, its power or its internet is down | `🔴 ...: no heartbeat for 15 min. The router, its power, or its internet connection is probably down.` | The watchdog |
| Any of the above recovers | `✅ ...: back to normal after N min` | The watchdog |

Two things do the work, because a dead router can't tell you it's dead:

1. **The screener itself** sends the first four messages straight to Telegram. You get these with no setup beyond the Telegram bot you already have.
2. **A watchdog** you run in your own Google account catches everything the screener can't say for itself. The router sends it a small "I'm fine" message every 5 minutes. If the message says something is wrong, or stops arriving, the watchdog tells you on Telegram.

If the screener has already warned you about lost SIP registration, the watchdog stays quiet about it rather than saying it twice.

## Part 1: the screener's own alerts

Nothing to do. These are on by default. To change when the SIP warning fires, set this in `screener.conf`:

```
ALERT_SIP_AFTER=300     # seconds. 0 turns the SIP alert off.
```

## Part 2: the watchdog

It takes about ten minutes. You need a Google account and the Telegram bot you already use for the screener.

### 1. Create the script

1. Go to <https://script.google.com> and choose **New project**.
2. Delete the sample code and paste in the contents of [`scripts/watchdog.gs`](../scripts/watchdog.gs).
3. Name the project something like "Screener watchdog".

### 2. Give it your settings

Open **Project Settings** (the gear), scroll to **Script properties**, and add:

| Property | Value |
|---|---|
| `TELEGRAM_TOKEN` | Your bot token, the same one the screener uses |
| `TELEGRAM_CHAT_ID` | Your chat id, the same one the screener uses |
| `HEARTBEAT_KEY` | A long random string. Make one up and keep it handy |
| `STALE_MINUTES` | Optional. Minutes of silence before alerting. Default 12 |
| `REMIND_HOURS` | Optional. How often to repeat "still down". Default 6 |

### 3. Publish it

1. **Deploy → New deployment → Web app**.
2. Set **Execute as: Me** and **Who has access: Anyone**.
3. Authorize it when Google asks, then copy the **Web app URL**.

"Anyone" sounds scarier than it is: the script ignores any request that doesn't carry your `HEARTBEAT_KEY`.

### 4. Make it notice silence

In the script editor, open **Triggers** (the clock icon) → **Add trigger**:

- Function: `checkStale`
- Event source: **Time-driven**, **Minutes timer**, **Every 5 minutes**

Without this trigger the watchdog hears every heartbeat but can't notice when they stop.

### 5. Point the router at it

Add two lines to `/etc/airfiber-screener/screener.conf`:

```
HEARTBEAT_URL=<the Web app URL from step 3>
HEARTBEAT_KEY=<the same random string>
```

Optionally give this device a name, so messages say which one it is:

```
HEARTBEAT_NAME=mi3c
```

Restart the screener so it picks up the config:

```sh
/etc/init.d/airfiber-screener restart
```

### 6. Schedule the heartbeat

The heartbeat is a separate command that runs from cron, not part of the screener. That's deliberate: it keeps reporting when the screener has crashed or been stopped. On the router:

```sh
echo '*/5 * * * * /usr/bin/airfiber-screener -c /etc/airfiber-screener/screener.conf heartbeat 2>&1 | logger -t screener-heartbeat' >> /etc/crontabs/root
/etc/init.d/cron enable
/etc/init.d/cron restart
```

It's silent when it works. If it can't reach the watchdog, or the watchdog refuses it (usually a `HEARTBEAT_KEY` that doesn't match, or a `HEARTBEAT_URL` that isn't the Web app URL), you'll find a warning in `logread -e screener-heartbeat`.

### 7. Try it

Check each alert once so you know it works.

**The heartbeat reaches the watchdog:**

```sh
/usr/bin/airfiber-screener -c /etc/airfiber-screener/screener.conf -v heartbeat
```

You should see `Heartbeat sent: ok (running, SIP registered)`. No Telegram message is expected, since everything is fine.

**"Screener not running":**

```sh
/etc/init.d/airfiber-screener stop
/usr/bin/airfiber-screener -c /etc/airfiber-screener/screener.conf heartbeat
```

A 🔴 message should arrive within seconds. Then start it again and send another heartbeat:

```sh
/etc/init.d/airfiber-screener start
sleep 5
/usr/bin/airfiber-screener -c /etc/airfiber-screener/screener.conf heartbeat
```

You should get ✅ back to normal. The screener also sends its own "▶️ Screener started" when it comes up.

**"No heartbeat":** pull the router's power (or disable the cron job) and wait about 15 minutes. Check this one at least once. It's the case you can't see from the router.

## How it behaves

- **Delay:** a dead router is noticed after `STALE_MINUTES` of silence (12 minutes by default, since heartbeats come every 5). Raise or lower it to taste, but keep it above 2× the heartbeat interval or one slow upload becomes a false alarm.
- **SIP blips:** a short registration drop doesn't alert. The screener waits `ALERT_SIP_AFTER` seconds, and the heartbeat waits 2 minutes.
- **Frozen vs. busy:** a call can legitimately keep the screener busy for minutes. It keeps refreshing its status during calls, so a long call isn't mistaken for a freeze.
- **If Telegram or Google is the thing that's down:** nothing can reach you. A message the screener or the watchdog couldn't send isn't lost: the screener retries every minute (up to 30 times), and the watchdog tries again on the next heartbeat. The watchdog also tells you about the silence once heartbeats stop arriving.

## What the heartbeat contains

Only this: the device name, a status word (`ok`, `sip_down`, `service_down`, `service_hung`), a one-line explanation, how long the screener has been up, whether it already alerted about SIP, and how the last call ended (`completed`, `hard_cap`, ...). No phone numbers, no transcripts, no keys other than the shared `HEARTBEAT_KEY`.

It's stored in your own Google account's script properties. Your Telegram token lives there too, so don't share the script.

## When the screener can't write its status file

The screener keeps a tiny file in RAM, `/tmp/airfiber-screener.status` by default, which the heartbeat reads. It never touches flash. If you want it somewhere else, set `STATUS_FILE=` in `screener.conf`; the screener and the heartbeat command read the same setting. Times in the file restart at every boot, so a file left over from before a reboot (only possible if you put it on flash) is usually recognised and reported as the screener not running; if the screener has already been up longer than the old one had, it shows as frozen instead.

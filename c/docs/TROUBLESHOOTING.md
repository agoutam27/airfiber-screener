# Logs and troubleshooting

Out of the box the screener is quiet. It prints a couple of lines at startup, one line when a call comes in, and **one summary line when the call ends**. That summary is usually enough to tell you whether a call went well. If it didn't, you can turn up the detail for a while and turn it back down.

Nothing here ever writes to flash. Logs live in RAM only.

Looking for alerts when the screener or router goes down? See [ALERTS.md](ALERTS.md).

## Quick answers

| I want to… | Do this |
|---|---|
| See what happened on the last call | `logread -e airfiber-screener \| grep CALL` |
| See more detail while I debug | Add `LOG_LEVEL=debug` to the config file and restart (see below) |
| Go back to quiet | Delete that line and restart |
| Watch it live on my Mac | `./airfiber-screener -c ../.env -v run` |
| Save a log to share | `logread -e airfiber-screener > /tmp/screener.log` |

## Where the logs go

- **On OpenWrt** the service runs under `procd`, which sends everything to the system log. Read it with `logread -e airfiber-screener` (add `-f` to follow live). That log lives in RAM and is small, so old lines fall off the end. Save what you need before rebooting.
- **On a Mac or Linux box** logs go to your terminal. Run it under `systemd`, `launchd` or `tmux` if you want them to stick around.

Each line looks like this:

```
[42.318] I call: CALL end=completed dur=42.3s ...
```

The number in brackets is seconds since the program started. The letter is the level (`E` error, `W` warning, `I` info, `D` debug), followed by the topic. When you run it in a terminal you get a wall-clock time instead of the bracketed number.

## Turning detail up and down

### On the router

Edit `/etc/airfiber-screener/screener.conf`, add a line, and restart:

```sh
vi /etc/airfiber-screener/screener.conf    # add:  LOG_LEVEL=debug
/etc/init.d/airfiber-screener restart
logread -f -e airfiber-screener
```

When you're done, delete the line and restart again. Debug mode is fine to leave on for an afternoon, but the system log only holds a few minutes of it, so don't rely on it for later.

### From the command line

These flags override the config file:

| Flag | Effect |
|---|---|
| `-q` | Warnings and errors only |
| *(none)* | Normal: startup, calls, warnings, errors |
| `-v` | Debug lines for every topic |
| `-vv` | Debug, plus the raw SIP headers (see "Sharing logs" first) |

### The two settings

**`LOG_LEVEL`** is one of `error`, `warn`, `info` (the default) or `debug`.

**`LOG_TOPICS`** only matters at `debug`. It picks which areas get debug lines. The default is `all`. For example, if you only care about timing and the AI connection:

```
LOG_LEVEL=debug
LOG_TOPICS=ai,perf
```

| Topic | What it covers |
|---|---|
| `call` | Start-up, call summary, config notes |
| `sip` | Registration, incoming calls, hang-ups |
| `rtp` | Media (counters only, never per packet) |
| `ai` | OpenAI / Gemini connection and replies |
| `tg` | Telegram requests and how long they took |
| `net` | TLS handshakes, WebSocket, Google Drive upload |
| `perf` | Slow spots: stalled loops, slow messages |
| `wire` | Raw SIP headers. **Not** included in `all`; ask for it by name |
| `pii` | Unmasked phone numbers. **Not** included in `all`; ask for it by name |

A typo in either setting won't stop the program. You get one warning and it falls back to the default.

## The call summary line

Every call ends with one line that starts with `CALL`. Here's an example, split up so it's readable:

```
CALL end=completed dur=42.3s cat=spam from=*******210 codec=PCMU ai=openai
     conn=1840ms@ring answerlag=40ms first=2300ms replies=5 lat=1200/2300ms
     stall=3/410ms cpu=37% rtp=2110/2115/4 aimsg=812/35ms aisend=12ms tg=4/0/900ms
```

(It's all on one line in the real log.)

| Field | What it tells you |
|---|---|
| `end` | Why the call ended: `completed` (AI finished), `caller_or_control_hangup`, `telegram_hangup`, `hard_cap` (hit `MAX_CALL_SECONDS`), `error`, `ai_connect_failed`, `ai_send_failed` (the AI link died mid-call), `shutdown` |
| `dur` | Call length |
| `cat` | What the AI decided the call was |
| `from` | Caller number, masked to the last 3 digits |
| `codec` / `ai` | Audio codec and AI provider used |
| `conn` | How long connecting to the AI took, and when: `@ring` (while the phone rang) or `@answer` (after pickup, so the caller waited) |
| `answerlag` | How much later than `SIP_ANSWER_DELAY` the call was picked up. Anything over a few hundred ms means the program was busy and couldn't answer on time |
| `first` | Delay before the AI's first reply, measured from when the caller stopped talking |
| `replies`, `lat` | Number of replies, and the average / worst delay before each |
| `stall` | How many times the main loop froze for over 100 ms, and the worst freeze. While it's frozen, audio can glitch |
| `cpu` | Share of one CPU core this program used during the call |
| `rtp` | Audio packets received / sent / lost |
| `aimsg` | AI messages handled, and the slowest one |
| `aisend` | Longest time spent sending audio to the AI |
| `tg` | Telegram requests during the call: count / failures / slowest |

A `-` means "not measured" (for example `conn=-` in echo mode, which has no AI).

The reply delay is an estimate. It starts when the caller's voice drops below a fixed loudness, so a noisy line can make it look shorter or longer, and it includes the pause the AI provider waits to be sure you've finished talking (around half a second). Compare calls on the same line rather than reading the number as exact.

### When a call looks off

If a call ended badly or something crossed a threshold, the summary is logged as a **warning** instead of info, and the last few KB of detailed log for that call are printed right after it, between these two markers:

```
--- recorder: what led up to this ---
...
--- end recorder ---
```

That's the program's short-term memory. It keeps the last ~32 KB of debug detail in RAM all the time, even when the console is quiet, so you don't need to have been in debug mode when it happened. A call counts as "off" when:

- it ended in an error or the AI never connected
- a reply took longer than 4 seconds
- the main loop froze for more than half a second
- connecting to the AI took more than 4 seconds

## "The AI replies slowly"

Make a test call, then read the `CALL` line. Work through these in order:

1. **`conn` is large (several seconds), especially `@answer`.** Connecting to the AI is slow. Look for `TLS connected ... (dns D, tcp T, handshake H)` in debug mode. A big `handshake` means the router's CPU is struggling with TLS. A big `dns` or `tcp` points at the network.
2. **`answerlag` is large.** The program was stuck connecting to the AI while the phone was still ringing, so it couldn't answer on time. Same cause as above.
3. **`cpu` is high (say 70% or more) and `stall` is non-zero.** The program itself is the bottleneck. Check `aimsg`: a big worst-case there means parsing AI messages is expensive on your hardware.
4. **`cpu` is low but `stall` is non-zero.** Something else is hogging the machine, or the Wi-Fi link is struggling. Run `top` on the router while a call is going.
5. **`tg` max is large and lines up with stalls.** Each Telegram update opens a fresh secure connection. If the stalls appear right after `Telegram ... took N ms` lines, that's your cause.
6. **Everything above looks fine but `lat` is high.** The delay is outside this program: the AI provider or your internet uplink. Check `rtp` for a non-zero loss count too.

A useful trick: run the same test call from your Mac and compare the two `CALL` lines. Whatever differs is where to look.

For the details behind a particular call, turn on `LOG_LEVEL=debug`, make the call again, and look for these lines:

| Line | Meaning |
|---|---|
| `Reply #N started M ms after the caller stopped talking` | Per-reply delay |
| `AI connect (during ring\|on answer) ok in N ms` | How long the AI connection took |
| `Event loop stalled N ms` | A freeze, right when it happened |
| `Slow AI message: N bytes took M ms` | An AI message that was slow to process |
| `Telegram <method> took N ms (http=200)` | A Telegram request |
| `TLS connected host:port in N ms (dns D, tcp T, handshake H)` | Where connection time went |

## What you'll see normally

Roughly, and it depends on your setup:

| Mode | Idle | Per call |
|---|---|---|
| `info` (default) | Nothing | About 2 lines (incoming, summary) |
| `info`, bad call | Nothing | Those 2 lines plus a few KB of recorder output |
| `info`, internet down | At most a couple of lines a minute | n/a |
| `debug` | Nothing | Dozens of lines a minute during a call |
| `debug` + `wire` | A burst on each SIP re-registration | Hundreds of lines |

Repeated problems (for example, the internet dropping and the program retrying every few seconds) are collapsed to one line a minute with a count, like `... (+11 suppressed)`.

Unknown settings in the config file produce one line, `Config: ignored N unknown keys (first: NAME)`. It only lists names, never values. If you share a `.env` with the Python version of the screener, that's expected.

## Sharing logs safely

Default logs are meant to be safe to paste into an issue:

- **API keys, the Telegram token, your SIP password and the Drive webhook URL** are replaced with `***` anywhere they'd appear.
- **Phone numbers** are masked to the last three digits.
- **What the caller said** is never in the log. Transcripts go to Telegram, not here.

Two things do break that, and both are off unless you ask for them:

- **`LOG_TOPICS=...,wire` or `-vv`** prints raw SIP headers. They contain your number and the caller's.
- **`LOG_TOPICS=...,pii`** prints phone numbers unmasked. While it is on, `DRIVE_UPLOAD_LOGS` does not attach logs to the Drive upload, so the numbers stay on the router.

If you turn those on to debug something, read the log over before you post it.

If you turn on Drive log upload (`DRIVE_UPLOAD_LOGS=true`), the uploaded log is the same masked recorder content.

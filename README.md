# AirFiber AI Call Screener

Answer incoming JioFiber / Jio AirFiber landline calls on your Mac with an AI voice assistant that speaks English, Hindi, and Hinglish, and sends live transcripts, structured summaries, voice recordings, and a **Hang Up** button straight to your Telegram.

```
Incoming Jio SIP Call ─▶ Mac (pjsua2) ─▶ Gemini Live / OpenAI Realtime ─▶ Telegram Bot
```

## What you need

- **Mac** (Apple Silicon or Intel) on the same JioFiber / AirFiber network as your router (`jiofiber.local.html`)
- **Homebrew**, **Xcode Command Line Tools**, **`uv`**, and **`ffmpeg`**
- **Python 3.12** (installed automatically by `uv`)
- **JFC-RusTone** (used once to register your landline via OTP and grab your SIP credentials)
- **AI API key:** Gemini Live (`GEMINI_API_KEY`) or OpenAI Realtime (`OPENAI_API_KEY`)
- **Telegram bot:** token from `@BotFather`

## Setup (6 steps)

### 1. Install the Python app

```sh
uv sync --python 3.12 --extra dev --extra mic
cp .env.example .env
uv run screener doctor
uv run pytest -q
uv run screener demo
```

The demo runs offline with scripted tones and saves sample outputs to `results/demo/`.

### 2. Test the AI with your Mac microphone

Open `.env` and fill in:
- `OWNER_NAME` (and optionally `OWNER_NAME_HI` in Devanagari for Hindi calls)
- `PROVIDER=gemini` with `GEMINI_API_KEY=...` (or `PROVIDER=openai` with `OPENAI_API_KEY=...`)

Leave `GREETING` empty for mic mode, then run:

```sh
uv run screener mic            # with headphones (supports interrupting the AI)
uv run screener mic --speaker  # without headphones (mutes mic while AI speaks)
```

Try English, Hindi, and Hinglish, then press `Ctrl-C` to end.

### 3. Build the SIP engine (`pjsua2`)

This compiles `JFC-pjproject` (with the JioFiber AMR `mode-set` patch and OpenSSL 3 TLS) into `.local/python/`:

```sh
PYTHON="$PWD/.venv/bin/python" bash scripts/build-sip.sh
PYTHONPATH="$PWD/.local/python" uv run screener doctor
```

Confirm `pjsua2: available` in the output. (Uses `arm64` on Apple Silicon or `x86_64` on Intel.)

### 4. Copy your Jio SIP credentials from RusTone

1. Install **JFC-RusTone** and complete **permanent OTP** registration for your JioFiber/AirFiber landline. Make a quick test call to verify two-way audio.
2. In RusTone, go to **Settings → Developer → Debug window → Open**, then re-save the account so a `REGISTER` exchange appears.
3. Fill the `SIP_*` fields in `.env` from that log and your RusTone account:
   - `SIP_IDENTITY` (`sip:+91...@CIRCLE.wln.ims.jio.com`)
   - `SIP_REGISTRAR` (`sip:CIRCLE.wln.ims.jio.com;transport=tls`)
   - `SIP_PROXY` (`sip:jiofiber.local.html:5068;transport=tls;lr`)
   - `SIP_USERNAME` (`91...@CIRCLE.wln.ims.jio.com`)
   - `SIP_PASSWORD` (the provisioned SIP password)
   - `SIP_REALM` (`CIRCLE.wln.ims.jio.com`), `SIP_USER_AGENT` (`RusTone/1.0.0`)
   - `SIP_INSTANCE_ID` — the `<00000000-...>` value inside `+sip.instance="..."` on your `REGISTER` `Contact` header (keeps Jio treating this Mac as the same approved device)
4. **Quit RusTone completely** (including from the menu bar) before running the screener — both share the same device registration.

### 5. Add an opening greeting & run the SIP echo test

Record a short `"Hello?"` (or opening line) as a 16 kHz mono PCM16 WAV and set `GREETING=greeting.wav` in `.env`:

```sh
ffmpeg -i opening.m4a -ar 16000 -ac 1 -c:a pcm_s16le greeting.wav
PYTHONPATH="$PWD/.local/python" uv run screener echo
```

Wait for `SIP REGISTERED (200 OK)`, then call your landline. You should hear your greeting followed by your voice echoed back. Hang up and press `Ctrl-C`.

### 6. Connect Telegram & run the full screener

1. Message **@BotFather** on Telegram → `/newbot`, and paste the token into `TELEGRAM_TOKEN` in `.env`.
2. Open a private chat with your bot and tap **Start** (or send `hi`).
3. Put your positive numeric Telegram user ID in `TELEGRAM_CHAT_ID` (only this chat ID can tap **Hang Up**). You can grab it from `https://api.telegram.org/bot<TOKEN>/getUpdates`.
4. Start the screener (keep RusTone closed):

```sh
PYTHONPATH="$PWD/.local/python" caffeinate -i uv run screener run
```

Wait for `SIP REGISTERED (200 OK)`. Call your landline and watch the live transcript, **Hang Up** button, final summary card, and Opus voice note appear in Telegram.

---

## Commands & configuration

| Command | Purpose |
|---|---|
| `screener doctor` | Check Python, dependencies, `pjsua2`, and `ffmpeg` |
| `screener demo` | Offline end-to-end plumbing test (`results/demo/`) |
| `screener mic` | Talk to the AI locally via Mac mic/speakers |
| `screener echo` | Live SIP test: plays `GREETING` and echoes caller audio (no AI needed) |
| `screener run` | Full AI call screener with SIP + Telegram |
| `screener heartbeat` | Report health to the outside watchdog; run from cron (see [docs/alerts.md](docs/alerts.md)) |

Key `.env` options:

- **Switch AI provider:** set `PROVIDER=gemini` (`GEMINI_MODEL=gemini-live-1`, `GEMINI_VOICE=en-in-csagent-1`) or `PROVIDER=openai` (`OPENAI_MODEL=gpt-realtime-2`, `OPENAI_VOICE=cedar`). Tip: generate `GREETING` with the same AI voice so the pickup `"Hello?"` matches the rest of the call.
- **AI fallback:** `FALLBACK_PROVIDER=openai` (the other one) switches calls to it when the main provider refuses us (quota, key, limit) and retries the main one after `FALLBACK_RETRY_MINUTES=180`. `GREETING_GEMINI` / `GREETING_OPENAI` give each provider its own greeting recording. Details in [docs/alerts.md](docs/alerts.md).
- **Alerts & watchdog:** the screener messages you on Telegram when it starts, restarts after a crash, loses SIP for `ALERT_SIP_AFTER=300` seconds, or switches provider; `HEARTBEAT_URL` / `HEARTBEAT_KEY` add an outside watchdog that also reports a dead or frozen screener. Setup in [docs/alerts.md](docs/alerts.md).
- **Timing & call cap:** `SIP_ANSWER_DELAY=2.0` (sends `180 Ringing` before answering — required by JioFiber), `GREETING_DELAY=0.8` (brief pause before speaking), `MAX_CALL_SECONDS=180` (up to `600`).
- **Call forwarding (optional):** point your mobile's busy/unanswered call forwarding to your Jio landline number while testing, and cancel forwarding when done.
- **Local recordings:** every call writes `call.json`, stereo `call.wav` (caller + assistant), and mono `call.ogg` under `results/<call-id>/` (gitignored).

## More docs

- [Telegram alerts, watchdog & AI fallback](docs/alerts.md)
- [SIP build & stock `pjsua` details](docs/sip.md)
- [Hardware verification checklist & test scripts](docs/gates.md)

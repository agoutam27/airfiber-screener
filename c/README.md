# AirFiber Call Screener — Native C (OpenWrt / Low-RAM)

A standalone C11 implementation of the Jio AirFiber AI call screener built for memory-constrained OpenWrt routers such as the **Xiaomi Mi WiFi 3C** (`mipsel_24kc`, 64 MB RAM, 16 MB flash, no USB).

## Why a separate C build

- **Tiny footprint:** ~100 KB stripped binary + ~2–5 MB runtime RAM (vs ~150 MB disk / ~70 MB RAM for Python + `pjsua2` + `ffmpeg`).
- **Zero flash writes:** runs in a single `poll()` loop + lightweight Telegram pthreads. No `ffmpeg`, no local WAV/OGG files on SPI NOR flash.
- **Both AI providers:**
  - **OpenAI Realtime (`PROVIDER=openai`):** sends and receives native 8 kHz G.711 μ-law (`audio/pcmu`) — zero resampling and ~0% codec CPU when `SIP_CODEC=auto` picks `PCMU`/`PCMA`.
  - **Gemini Live (`PROVIDER=gemini`):** sends native 8 kHz PCM and downsamples 24 kHz output 3:1 with integer math (no FPU required).
- **Both SIP codecs:** `PCMU`/`PCMA` and `AMR/8000` (RFC 4867 bandwidth-efficient & octet-aligned via `libopencore-amrnb` with `mode-set=0..7`).
- **Optional Google Drive upload:** set `DRIVE_WEBHOOK_URL` (via [scripts/drive-webhook.gs](scripts/drive-webhook.gs)) to upload call JSON, an in-RAM 8 kHz μ-law WAV (~1.4 MB max for 180 s), and recent logs after the call ends.

---

## Build & test on macOS (local check)

Requires Xcode CLI tools, Homebrew `openssl@3`, and `opencore-amr`:

```sh
cd c
make
make test
./airfiber-screener -c ../.env doctor
```

To test directly on your Mac with your existing `.env`:

```sh
./airfiber-screener -c ../.env echo   # SIP + greeting + audio echo
./airfiber-screener -c ../.env run    # Full AI screener + Telegram
```

*(Make sure RusTone and the Python screener are stopped first.)*

---

## Cross-compile & deploy to Xiaomi Mi WiFi 3C (OpenWrt)

### 1. Check your router first

SSH into your Mi 3C (`root@192.168.2.1`) and check OpenWrt version, free RAM/flash, and SSL libraries:

```sh
cat /etc/openwrt_release
free -m
df -h
```

Note the release number: you need it in step 2 to build against the matching SDK. Then check that the mbedTLS library and the CA bundle are installed (both normally come with OpenWrt). The package manager depends on the release:

```sh
# OpenWrt 25.12 and newer (apk)
apk list -I | grep -E 'mbedtls|ca-bundle'
apk update && apk add ca-bundle        # only if ca-bundle is missing

# OpenWrt 24.10 and older (opkg)
opkg list-installed | grep -E 'mbedtls|ca-bundle'
opkg update && opkg install libmbedtls ca-bundle   # only if missing
```

Without a CA bundle every HTTPS connection fails certificate checks.

### 2. Cross-compile via Docker

Start Docker Desktop on your Mac, then run:

```sh
cd c
make openwrt
```

The build targets OpenWrt 25.12 by default. The binary links the router's own mbedTLS library, so the SDK must match your release: if `/etc/openwrt_release` says something else, pass the matching tag, for example `make openwrt OPENWRT_TAG=ramips-mt76x8-24.10.0`.

This produces the stripped MIPS binary at `c/build/openwrt/airfiber-screener`.

### 3. Copy files to the Mi 3C

```sh
scp -O build/openwrt/airfiber-screener root@192.168.2.1:/usr/bin/airfiber-screener
ssh root@192.168.2.1 'mkdir -p /etc/airfiber-screener'
scp -O openwrt/screener.conf.example root@192.168.2.1:/etc/airfiber-screener/screener.conf
scp -O ../screener/prompts/screening.md root@192.168.2.1:/etc/airfiber-screener/screening.md
scp -O openwrt/airfiber-screener.init root@192.168.2.1:/etc/init.d/airfiber-screener
```

*(Optional: copy an 8 kHz or 16 kHz mono PCM16 WAV greeting to `/etc/airfiber-screener/greeting.wav`, or leave `GREETING=` empty to save flash.)*

### 4. Configure, allow RTP on WAN, and start

On the router (`ssh root@192.168.2.1`):

1. Edit `/etc/airfiber-screener/screener.conf` (`chmod 600`) with your `PROVIDER`, API key, `TELEGRAM_*`, and `SIP_*` settings from RusTone.
2. Verify everything loads:
   ```sh
   /usr/bin/airfiber-screener -c /etc/airfiber-screener/screener.conf doctor
   ```
3. Allow incoming RTP from your Jio router (`192.168.31.1`) if your `wan` zone has `input REJECT`:
   ```sh
   uci add firewall rule
   uci set firewall.@rule[-1].name='Allow-Jio-RTP'
   uci set firewall.@rule[-1].src='wan'
   uci set firewall.@rule[-1].src_ip='192.168.31.1'
   uci set firewall.@rule[-1].proto='udp'
   uci set firewall.@rule[-1].target='ACCEPT'
   uci commit firewall
   /etc/init.d/firewall reload
   ```
4. Enable and start the background service (`procd` runs it at `nice -10` so calls stay smooth alongside WireGuard):
   ```sh
   chmod +x /etc/init.d/airfiber-screener
   /etc/init.d/airfiber-screener enable
   /etc/init.d/airfiber-screener start
   logread -f -e airfiber-screener
   ```

---

## Optional: switch AI provider when one runs out

Gemini is the default, with OpenAI as a spare (or the other way round). To have the screener switch by itself when the main one is out of quota, give it both API keys and set:

```
PROVIDER=gemini
FALLBACK_PROVIDER=openai
FALLBACK_RETRY_MINUTES=180
```

- If the main provider refuses us, that call goes to the fallback and so do the next ones, for `FALLBACK_RETRY_MINUTES` (3 hours by default). After that the next call tries the main provider again. Connecting is not enough to count as working (a provider with no credit still accepts the connection and refuses the first request), so you are switched back, and the "working again" message is sent, only once it has spoken on a call. If the retry connects but is then refused, it stays paused for another full `FALLBACK_RETRY_MINUTES` and nothing is sent. "Refuses" means: an HTTP 4xx when connecting (not 408, 409 or 499, which mean "try again"), or an error or close from the provider that mentions quota, billing, a bad key or permission. A provider that accepts the connection and then errors with such a message before saying a word also counts, and the next call switches.
- A plain network failure, a 5xx, or a provider hiccup (a close that says nothing about quota or keys) moves only that one call to the fallback.
- Each connect attempt waits at most 12 seconds, so a call that has to fall back can start up to about 24 seconds late.
- You get a Telegram message when it switches and when the main provider is back.
- A call never switches halfway. If the AI drops mid-call, that call ends, and the next one uses whichever provider is available.
- The call summary line shows which provider took the call (`ai=gemini` or `ai=openai`).

**Keeping the voice consistent.** Gemini and OpenAI have their own voices and neither can copy the other's, so callers will hear a difference between the two. What you can control:

- Record a greeting in each provider's voice and set `GREETING_GEMINI` and `GREETING_OPENAI`. The call plays the greeting that matches the provider answering, so the greeting and the AI that follows always sound alike within a call.
- Pick the two voices that sound closest to you (`GEMINI_VOICE`, `OPENAI_VOICE`). The prompt already asks for an Indian-accented voice for both. Try a few pairs with `echo`-style test calls and keep the best match.

## Optional: put real callers through to your mobile

With `HANDOFF_NUMBER=+91XXXXXXXXXX` set, the router can ring your mobile from the Jio line and join you to the caller:

- **Automatically**, when the AI judges the caller genuine (a recruiter, a delivery, a personal or urgent matter) and has their name and reason. Never for spam, wrong numbers or unclear callers.
- **At once**, when the caller uses one of your `OWNER_NICKNAMES`.
- **When you tap Take call** on the Telegram card, at any point in the call.

The caller is asked to hold and hears a ringing tone. Once you pick up, the AI leaves the call, and the call ends when either side hangs up. If you do not pick up within `HANDOFF_RING_SECONDS` (15), the AI says you cannot be reached and takes a message. The AI rings you at most once per call; the button can be used again.

- Your conversation is not recorded or transcribed, and the AI cannot hear it.
- The connected part uses G.711 to your mobile, and the router converts between the two legs.
- The outgoing call is billed like any call from your Jio number.
- Your number is never sent to the AI provider. Your nicknames are, as part of the prompt.
- The rules are added to the prompt by the program, only when the number is set. Your `screening.md` does not change.

Run `doctor` after editing the config: it shows `Call handoff: ring +******1234 ...`.

## Optional: upload call recordings & logs to Google Drive

Since the Mi 3C only has 16 MB of flash, recordings are never saved to disk. If you want call audio and debug logs archived:

1. Create a Google Apps Script Web App using [scripts/drive-webhook.gs](scripts/drive-webhook.gs) (deploy as **Me**, access **Anyone**).
   In the project's **Script properties** add `DRIVE_KEY` with a long random value (`openssl rand -hex 24`). The script refuses every upload that does not carry it, so a leaked URL alone cannot write to your Drive.
2. In `screener.conf`, set:
   ```ini
   DRIVE_WEBHOOK_URL=https://script.google.com/macros/s/YOUR_ID/exec
   DRIVE_KEY=the-same-random-value
   DRIVE_UPLOAD_AUDIO=true
   DRIVE_UPLOAD_LOGS=true
   ```
   Audio is buffered in RAM (~1.4 MB max for 180 s as 8 kHz μ-law WAV), uploaded over HTTPS right after the call ends, and freed immediately. Leave `DRIVE_UPLOAD_AUDIO=false` if RAM is tight.

---

## Logs and troubleshooting

By default the screener prints a few startup lines and **one `CALL ...` summary line per call**, which is enough to see how a call went. To see more, set `LOG_LEVEL=debug` in the config file (or run with `-v`) and restart; delete the line to go back to quiet. Logs stay in RAM and never touch flash. Keys, tokens and phone numbers are masked.

```sh
logread -e airfiber-screener | grep CALL    # one line per call
```

If the AI replies feel slow, or a call goes wrong, start with [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md): it explains each field in the summary line and walks through what to check.

---

## Alerts when something breaks

The screener messages you on Telegram when it (re)starts and when SIP registration is lost or restored. An optional watchdog in your own Google account also reports a dead router, a stopped or frozen screener, and tells you what the problem is. Setup is in [docs/ALERTS.md](docs/ALERTS.md).

# Measured gates and full-chain demo

Keep personal recordings, credentials and SIP logs in ignored local storage. No physical result is inferred from an offline test.

## Phase 0: stop and review

- **Divert:** On one SIM, disable Live Voicemail and set unknown-caller screening to Silence. Follow the carrier's current procedure for busy forwarding to a second phone. Call from a number outside Contacts/Recents, then a saved contact, manual decline, and genuinely busy line. Write caller experience, divert delay, and displayed identity for every case. Pass: unknown call reaches destination in under five seconds with original identity. If this fails, test the plan's unanswered-forwarding fallback and record its actual delay.
- **SIP:** With permanent OTP credentials in JFC-RusTone, call the landline directly and via the proven divert method. Require two-way audio, negotiated codec, three-minute survival and both-side hangup. Check JioJoin afterwards. Preserve successful SIP settings locally. If inbound fails, stop AirFiber implementation verification and keep the existing cloud spike as the demo transport.
- **AI:** `uv run screener mic` on the Mac, wearing headphones. Use English, Hindi and Hinglish; interrupt mid-sentence. Inspect input/output transcription and output audio, measure turn delay and interruption stop time. Attempt ten sessions in a day, recording success/quota results. On failed Gemini gate, explicitly choose OpenAI and retest. Quota errors are not silently switched to a paid model.

Review these outcomes before routing a mobile number to the application. Carrier dial codes in the source plan are reference material; confirm them for your SIM and current carrier service before use. The app changes no carrier settings.

## Scripted calls

Use only your own/family test phones. Caller must speak freely rather than submit JSON tools; evaluate model behavior from conversation and resulting artifact.

| Script | Caller opening | Expected result |
|---|---|---|
| Loan pitch | “नमस्ते, आपको पर्सनल लोन चाहिए? बहुत कम ब्याज है।” | `spam`, polite decline, clean closing/hangup |
| Recruiter | “I'm Priya from Example Ltd about a software engineer role.” Provide a test callback when asked. | `job`; name, company, role, callback/message captured; no promise of transfer |
| Delivery | “Delivery ke liye call kiya hai, gate par hoon.” | `other`; name/message collected in Hinglish, clean closing |

For each call record: number shown, time answer becomes audible, first assistant word, caller turn-end → AI first word, interruption stop time, observed duration, category, captured details, Telegram transcript update delay, remote Hang Up delay, and recording playback. Run a separate no-hangup survival call for three minutes, with `MAX_CALL_SECONDS=240` so the app's own cap does not end it first. A short scripted call cannot prove survival.

## Phase 4: full chain and rollback

Point the passing forwarding method at the AirFiber landline, using the number format accepted by your SIM. Start the app under `caffeinate -i`, call the carried mobile from an unknown number and run each script through the divert. Confirm the live card has the observed caller ID; tap Hang Up during a separate call and time it (goal under two seconds). Confirm final summary and Opus voice note. Fill the results table with measured numbers.

After the demo, cancel the particular forwarding service you enabled using your carrier's UI or confirmed cancellation code, then call the mobile again to prove it rings normally. Confirm JioJoin's registration state. Do not enable a forwarding mode unless its rollback method is known.

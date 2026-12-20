"""Streaming provider adapters; business decisions belong to the call controller."""
from __future__ import annotations

import asyncio
import base64
import json
import struct
from urllib.parse import quote

from .failover import ProviderRejected, is_rejection_text

# Structured fields saved to call.json and shown on the Telegram card, in order.
# Values are free text written in English so the owner can scan them quickly.
DETAIL_FIELDS = {
    "caller_name": "Caller's name as they said it.",
    "company": "Company or organisation the caller represents, if any.",
    "role": "Job title or position being offered (job calls).",
    "purpose": "Why they called, in a few words, e.g. 'personal loan offer', 'parcel delivery'.",
    "message": "Message for the owner, close to the caller's own words, translated to English if needed.",
    "callback": "Callback number or time exactly as given.",
    "urgency": "Any deadline or urgency the caller mentioned.",
    "language": "Language the caller used.",
}

TOOLS = [
    {"name": "classify_call",
     "description": "Classify the call and record the details collected so far. Call again "
                    "with the full set whenever you learn more; the last call wins.",
     "parameters": {"type": "object", "properties": {
         "category": {"type": "string", "enum": ["spam", "job", "other"]},
         **{name: {"type": "string", "description": text} for name, text in DETAIL_FIELDS.items()
            if name != "language"},
         "language": {"type": "string", "enum": ["english", "hindi", "hinglish"],
                      "description": DETAIL_FIELDS["language"]},
         "summary": {"type": "string",
                     "description": "One-sentence English summary for the owner."}},
         "required": ["category", "purpose", "language", "summary"]}},
    {"name": "end_call", "description": "End the call after speaking a polite closing.",
     "parameters": {"type": "object", "properties": {
         "category": {"type": "string", "enum": ["spam", "job", "other", "other_language"]}},
         "required": ["category"]}},
]


class GeminiAI:
    def __init__(self, config):
        self.config = config

    async def __aenter__(self):
        from google import genai
        self.client = genai.Client(api_key=self.config.gemini_api_key,
                                   http_options={"api_version": "v1beta"})
        live_config = {
            "response_modalities": ["AUDIO"], "system_instruction": self.config.prompt,
            "input_audio_transcription": {}, "output_audio_transcription": {},
            "tools": [{"function_declarations": TOOLS}],
        }
        voice = getattr(self.config, "gemini_voice", "")
        if voice:
            live_config["speech_config"] = {
                "voice_config": {"prebuilt_voice_config": {"voice_name": voice}},
            }
        self.context = self.client.aio.live.connect(model=self.config.gemini_model, config=live_config)
        try:
            self.session = await self.context.__aenter__()
        except BaseException:
            await self.client.aio.aclose()
            raise
        return self

    async def __aexit__(self, *exc):
        try:
            await self.context.__aexit__(*exc)
        finally:
            await self.client.aio.aclose()

    async def start(self):
        await self.session.send_realtime_input(text="Please greet the caller now.")

    async def send_audio(self, data):
        await self.session.send_realtime_input(audio={"data": data, "mime_type": "audio/pcm;rate=16000"})

    async def tool_result(self, id, name, result):
        await self.session.send_tool_response(function_responses=[{
            "id": id, "name": name, "response": result}])

    async def events(self):
        # receive() ends at a turn boundary, not at the end of the connection.
        while True:
            received = False
            async for msg in self.session.receive():
                received = True
                sc = msg.server_content
                if sc:
                    if sc.interrupted:
                        yield {"type": "interrupted"}
                    for part in (sc.model_turn.parts if sc.model_turn else []):
                        if part.inline_data and part.inline_data.data:
                            yield {"type": "audio", "data": part.inline_data.data}
                    for attr, speaker in [("input_transcription", "caller"), ("output_transcription", "assistant")]:
                        transcript = getattr(sc, attr, None)
                        if transcript and transcript.text:
                            yield {"type": "transcript", "speaker": speaker, "text": transcript.text}
                    if sc.turn_complete:
                        yield {"type": "turn_complete"}
                if msg.tool_call:
                    for call in msg.tool_call.function_calls:
                        yield {"type": "tool", "id": call.id, "name": call.name, "args": call.args or {}}
                if getattr(msg, "go_away", None):
                    raise RuntimeError("Gemini session requested reconnection")
            if not received:
                raise ConnectionError("Gemini stream closed")


class Upsample16To24:
    """Linear streaming resampler, with phase preserved across packet boundaries."""
    def __init__(self):
        self.samples = []
        self.position = 0

    def convert(self, data):
        if len(data) % 2:
            raise ValueError("PCM must contain whole int16 samples")
        self.samples.extend(struct.unpack('<' + 'h' * (len(data)//2), data))
        out = []
        # Position is in thirds of an input sample; each output advances 2/3.
        while self.position // 3 + 1 < len(self.samples):
            i, frac = divmod(self.position, 3)
            out.append(round((self.samples[i]*(3-frac) + self.samples[i+1]*frac)/3))
            self.position += 2
        drop = self.position // 3
        self.samples = self.samples[drop:]
        self.position -= drop * 3
        return struct.pack('<' + 'h'*len(out), *out)


def openai_failure(event, default):
    """Turn an OpenAI error event into an exception. Only the verdict (refused or not) is kept: the
    provider's own text can hold credentials and never reaches logs or call.json."""
    response = event.get('response')
    detail = event.get('error') or (response.get('status_details') if isinstance(response, dict) else None)
    if is_rejection_text(json.dumps(detail, default=str)):
        return ProviderRejected('OpenAI refused the session (quota, key or limit)')
    return RuntimeError(default)


class OpenAIRealtimeAI:
    def __init__(self, config):
        self.config = config
        self.resampler = Upsample16To24()

    async def __aenter__(self):
        from websockets.asyncio.client import connect
        self.ws = await connect(
            "wss://api.openai.com/v1/realtime?model=" + quote(self.config.openai_model, safe=""),
            additional_headers={"Authorization": "Bearer " + self.config.openai_api_key},
            max_size=8 * 1024 * 1024)
        try:
            await self._send({"type": "session.update", "session": {
                "type": "realtime", "model": self.config.openai_model,
                "instructions": self.config.prompt, "output_modalities": ["audio"],
                "audio": {"input": {"format": {"type": "audio/pcm", "rate": 24000},
                    "transcription": {
                        "model": "gpt-4o-transcribe",
                        "prompt": "Indian phone call in English, Hindi, or Hinglish. "
                                  "Transcribe Hindi in Devanagari script and English in Latin script. "
                                  "Never use Urdu or Arabic script.",
                    },
                    "turn_detection": {"type": "server_vad"}},
                    "output": {"format": {"type": "audio/pcm", "rate": 24000},
                               "voice": getattr(self.config, "openai_voice", "cedar") or "cedar"}},
                "tools": [dict(type="function", **tool) for tool in TOOLS], "tool_choice": "auto"}})
            async with asyncio.timeout(20):
                while True:
                    event = json.loads(await self.ws.recv())
                    if event["type"] == "error":
                        raise openai_failure(event, "OpenAI rejected session configuration")
                    if event["type"] == "session.updated":
                        break
        except BaseException:
            await self.ws.close()
            raise
        return self

    async def __aexit__(self, *exc):
        await self.ws.close()

    async def _send(self, event):
        await self.ws.send(json.dumps(event))

    async def start(self):
        await self._send({"type": "response.create"})

    async def send_audio(self, data):
        pcm = self.resampler.convert(data)
        if pcm:
            await self._send({"type": "input_audio_buffer.append", "audio": base64.b64encode(pcm).decode("ascii")})

    async def tool_result(self, id, name, result):
        await self._send({"type": "conversation.item.create", "item": {
            "type": "function_call_output", "call_id": id, "output": json.dumps(result)}})
        if name != "end_call":
            await self._send({"type": "response.create"})

    async def events(self):
        async for raw in self.ws:
            ev = json.loads(raw)
            kind = ev["type"]
            if kind in ("response.output_audio.delta", "response.audio.delta"):
                yield {"type": "audio", "data": base64.b64decode(ev["delta"])}
            elif kind == "input_audio_buffer.speech_started":
                yield {"type": "interrupted"}
            elif kind == "conversation.item.input_audio_transcription.completed":
                yield {"type": "transcript", "speaker": "caller", "text": ev["transcript"]}
            elif kind in ("response.output_audio_transcript.done", "response.audio_transcript.done"):
                yield {"type": "transcript", "speaker": "assistant", "text": ev["transcript"]}
            elif kind == "response.function_call_arguments.done":
                yield {"type": "tool", "name": ev["name"], "id": ev["call_id"], "args": json.loads(ev["arguments"])}
            elif kind == "response.done":
                if ev.get("response", {}).get("status") == "failed":
                    raise openai_failure(ev, "OpenAI response failed")
                yield {"type": "turn_complete"}
            elif kind == "error":
                raise openai_failure(ev, "OpenAI realtime error")
        raise ConnectionError("OpenAI stream closed")

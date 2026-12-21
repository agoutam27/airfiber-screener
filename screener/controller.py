"""Single-call orchestration. Provider failures always release the telephone leg."""
import asyncio
from contextlib import AsyncExitStack
import json
import logging
import time
import uuid

from .ai import DETAIL_FIELDS
from .audio import Recorder, Resampler, encode_opus, read_greeting
from .failover import AIConnectError, Failover, classify_failure

log = logging.getLogger(__name__)

PROVIDER_LABELS = {'gemini': 'Gemini', 'openai': 'OpenAI'}
CONNECT_BUDGET_SECONDS = 12   # per provider, when a fallback is waiting
RETRY_BUDGET_SECONDS = 4      # shorter if the whole connect failed a moment ago
ABNORMAL_END_REASONS = ('error', 'ai_connect_failed', 'ai_send_failed')


def mask_number(text):
    """Keep the last three digits of a phone number for logs; short strings are left alone."""
    digits = sum(ch.isdigit() for ch in text)
    if digits < 5:
        return text
    seen, out = 0, []
    for ch in text:
        if ch.isdigit():
            seen += 1
            out.append(ch if digits - seen < 3 else '*')
        else:
            out.append(ch)
    return ''.join(out)


class Controller:
    def __init__(self, config, ai_factory, bot=None, *, fallback_factory=None, alerts=None, health=None):
        self.config, self.ai_factory, self.bot = config, ai_factory, bot
        self.fallback_factory = fallback_factory if config.fallback_provider else None
        self.alerts, self.health = alerts, health
        self.active = {}
        self.failover = Failover()
        self._reasons = {}
        self._last_connect_failure = 0.0
        # One greeting recording per provider voice; `greeting` is the one for the main provider.
        self.greetings = {p: read_greeting(config.greeting_for(p)) for p in config.providers()
                          if config.greeting_for(p)}
        self.greeting = self.greetings.get(config.provider, b'')

    async def hangup(self, call_id):
        """The Telegram Hang Up button."""
        call = self.active.get(call_id)
        if call is None or call.ended.is_set():
            return False
        self._reasons[call_id] = 'telegram_hangup'
        await call.hangup()
        return True

    # ---- AI provider with automatic fallback ----

    def _label(self, provider):
        return PROVIDER_LABELS.get(provider, provider)

    def _trip_primary(self):
        """The main provider refused us: remember it, and tell the owner once per trip."""
        config = self.config
        primary, fallback = config.provider, config.fallback_provider
        if not self.failover.trip(config.fallback_retry_minutes * 60):
            return
        log.warning('%s turned us away; using %s for the next %d min', self._label(primary),
                    self._label(fallback), config.fallback_retry_minutes)
        if self.alerts:
            self.alerts.cancel('ai_back')  # an unsent "back" message is stale now
            self.alerts.arm('ai_switched', f'⚠️ {self._label(primary)} refused the connection (quota, key or '
                            f'limit). Calls now use {self._label(fallback)}; {self._label(primary)} is tried '
                            f'again in {config.fallback_retry_minutes} min.')

    def _primary_confirmed(self):
        """The main provider has spoken on a call, so it really is back. Connecting is not enough: a provider
        with no credit still accepts the connection and refuses the first request."""
        if not self.failover.clear():
            return
        primary = self.config.provider
        log.info('%s is working again', self._label(primary))
        if self.alerts:
            self.alerts.cancel('ai_switched')  # an unsent "refused" message is stale now
            self.alerts.arm('ai_back', f'✅ {self._label(primary)} is working again. Calls use it as before.')

    async def _connect_ai(self, stack):
        """Returns (ai, provider). With a fallback: if the main provider turns us away we remember that for
        FALLBACK_RETRY_MINUTES and use the fallback straight away on later calls, then try the main one again.
        A plain network failure only moves this one call. Never switches in the middle of a call."""
        config = self.config
        if not self.fallback_factory:
            try:
                return await stack.enter_async_context(self.ai_factory(config)), config.provider
            except Exception as exc:
                raise AIConnectError('AI provider did not connect') from exc
        primary, fallback = config.provider, config.fallback_provider
        factories = {primary: self.ai_factory, fallback: self.fallback_factory}
        began = time.monotonic()
        retry_soon = self._last_connect_failure and began - self._last_connect_failure < 15
        budget = RETRY_BUDGET_SECONDS if retry_soon else CONNECT_BUDGET_SECONDS
        order = [primary, fallback] if self.failover.primary_ok() else [fallback, primary]
        for provider in order:
            is_primary = provider == primary
            try:
                ai = await asyncio.wait_for(stack.enter_async_context(factories[provider](config)), budget)
            except Exception as exc:
                rejected = classify_failure(exc)
                log.warning('AI connect to %s failed (%s%s)', self._label(provider), type(exc).__name__,
                            ', refused' if rejected else '')
                if rejected and is_primary:
                    self._trip_primary()
                elif rejected:
                    # A dead spare is invisible until the day it is needed; say so now.
                    log.warning('The fallback provider %s refused the connection (check its API key and quota)',
                                self._label(provider))
                continue
            self._last_connect_failure = 0.0
            if not is_primary:
                log.info('Using %s for this call (%s)', self._label(provider),
                         f'{self._label(primary)} did not connect' if order[0] == primary
                         else f'{self._label(primary)} is paused after refusing us')
            return ai, provider
        self._last_connect_failure = time.monotonic()
        raise AIConnectError('No AI provider connected')

    async def handle(self, call):
        call_id = uuid.uuid4().hex
        self.active[call_id] = call
        started = time.monotonic()
        record = Recorder(self.config.max_call_seconds)
        state = {'call_id': call_id, 'sip_call_id': call.id, 'caller': call.caller,
                 'caller_uri': getattr(call, 'caller_uri', None),
                 'category': 'unclassified', 'summary': '', 'transcript': [],
                 'metrics': {}, 'errors': []}
        tasks, message = [], None
        converter = Resampler()
        playback_queue = asyncio.Queue(maxsize=1500)  # at most 30 seconds of model audio
        playback_task = None
        pending_end = False
        last_input = None
        turn_waiting = False
        answered = False
        answered_at = None
        on_probation = False  # the main provider is being retried after a refusal and has not spoken yet
        error_reason = None   # why a failure ended the call, when it is more specific than "error"
        provider_errors = []  # what the AI's event stream raised, to spot a refusal after connecting

        def on_played(pcm):
            record.append(pcm, 1)
            if answered_at is not None and any(pcm):
                state['metrics'].setdefault('first_non_silent_playback_after_answer_seconds',
                                            time.monotonic() - answered_at)
        call.on_played = on_played

        async def playback():
            while True:
                pcm = await playback_queue.get()
                try:
                    await call.write_audio(pcm)
                finally:
                    playback_queue.task_done()

        async def receive_audio(ai):
            nonlocal error_reason
            while True:
                pcm = await call.read_audio()
                record.append(pcm, 0)
                try:
                    await ai.send_audio(pcm)
                except Exception:
                    error_reason = 'ai_send_failed'
                    raise

        async def provider_events(ai):
            try:
                async for event in ai.events():
                    yield event
            except Exception as exc:
                provider_errors.append(exc)
                raise

        async def receive_events(ai):
            nonlocal pending_end, last_input, turn_waiting, on_probation
            async for event in provider_events(ai):
                kind = event['type']
                if kind == 'audio':
                    if on_probation:
                        on_probation = False
                        self._primary_confirmed()
                    now = time.monotonic()
                    state['metrics'].setdefault('first_ai_audio_after_answer_seconds', now - answered_at)
                    if turn_waiting and last_input is not None:
                        state['metrics'].setdefault('transcription_to_audio_seconds', []).append(now - last_input)
                        turn_waiting = False
                    pcm = converter.process(event['data'])
                    for offset in range(0, len(pcm), 640):
                        playback_queue.put_nowait(pcm[offset:offset + 640])
                elif kind == 'interrupted':
                    while not playback_queue.empty():
                        playback_queue.get_nowait()
                        playback_queue.task_done()
                    await call.flush()
                    converter.reset()
                    state['metrics'].setdefault('interruptions', 0)
                    state['metrics']['interruptions'] += 1
                elif kind == 'transcript':
                    lines = state['transcript']
                    if lines and lines[-1]['speaker'] == event['speaker']:
                        # Gemini streams a turn in word chunks that carry their own spacing.
                        prev, text = lines[-1]['text'], event['text']
                        gap = '' if not prev or not text or prev[-1].isspace() or text[0].isspace() else ' '
                        lines[-1]['text'] = prev + gap + text
                    else:
                        lines.append({'speaker': event['speaker'], 'text': event['text'],
                                      'seconds': time.monotonic() - started})
                    if event['speaker'] == 'caller':
                        last_input = time.monotonic()
                        turn_waiting = True
                elif kind == 'tool':
                    args = event.get('args', {})
                    name = event.get('name')
                    category = args.get('category') if isinstance(args, dict) else None
                    valid = name in ('classify_call', 'end_call') and category in (
                        ('spam', 'job', 'other') if name == 'classify_call'
                        else ('spam', 'job', 'other', 'other_language'))
                    if name == 'classify_call':
                        valid = valid and isinstance(args.get('summary'), str) and bool(args['summary'].strip())
                    if valid:
                        state['category'] = category
                        if name == 'classify_call':
                            state['summary'] = args['summary'][:2000]
                            state['details'] = {key: str(args[key]).strip()[:500] for key in DETAIL_FIELDS
                                                if str(args.get(key) or '').strip()}
                        else:
                            pending_end = True
                    await ai.tool_result(event.get('id'), name, {'ok': bool(valid)})
                elif kind == 'turn_complete' and pending_end:
                    await playback_queue.join()
                    await call.drain()
                    state['end_reason'] = 'completed'
                    await call.hangup()
                    return
            if not call.ended.is_set():
                raise ConnectionError('AI event stream ended')

        async def update_card():
            nonlocal message
            try:
                message = await self.bot.start_call(call_id, call.caller)
            except Exception as exc:
                state['errors'].append('telegram_start:' + type(exc).__name__)
                return
            while True:
                await asyncio.sleep(2)
                try:
                    text = '\n'.join(f"{line['speaker']}: {line['text']}" for line in state['transcript'])
                    await self.bot.update_call(message, call.caller, text, call_id)
                except Exception as exc:
                    state['errors'].append('telegram_update:' + type(exc).__name__)

        async def conversation():
            nonlocal answered, answered_at, playback_task, on_probation
            async with AsyncExitStack() as stack:
                ai, provider = await self._connect_ai(stack)
                state['provider'] = provider
                on_probation = provider == self.config.provider and self.failover.tripped
                await call.answer()
                answered = True
                answered_at = time.monotonic()
                state['metrics']['answer_seconds'] = time.monotonic() - started
                if self.bot:
                    tasks.append(asyncio.create_task(update_card()))
                # The greeting is recorded in one provider's voice: play the one that speaks next.
                greeting = self.greetings.get(provider, self.greeting)
                if greeting:
                    delay = getattr(self.config, 'greeting_delay', 0)
                    if delay > 0:
                        await asyncio.sleep(delay)
                    await call.write_audio(greeting)
                    await call.drain()
                playback_task = asyncio.create_task(playback())
                tasks.append(playback_task)
                tasks.extend([asyncio.create_task(receive_audio(ai)), asyncio.create_task(receive_events(ai)),
                              asyncio.create_task(call.ended.wait())])
                done, _ = await asyncio.wait([playback_task, *tasks[-3:]], return_when=asyncio.FIRST_COMPLETED)
                for task in done:
                    task.result()

        def record_failure(exc):
            if isinstance(exc, AIConnectError):
                state['end_reason'] = 'ai_connect_failed'
                exc = exc.__cause__ or exc
            else:
                state['end_reason'] = error_reason or 'error'
            state['errors'].append(type(exc).__name__)
            # A provider can accept the connection and then refuse the first request (no credit, quota). That
            # never shows at connect time, so learn it here: the main provider failed before it said a word.
            # On a retry (probation) any such failure counts: it restarts the pause instead of leaving a
            # provider that connects and then drops to be tried first by every later call.
            ai_failed = bool(provider_errors) or error_reason == 'ai_send_failed'
            refused = bool(provider_errors) and classify_failure(provider_errors[0])
            if (self.fallback_factory and state.get('provider') == self.config.provider and ai_failed
                    and 'first_ai_audio_after_answer_seconds' not in state['metrics']
                    and (on_probation or refused)):
                self._trip_primary()

        cap = None
        try:
            # Race disconnect against the entire setup and conversation, including provider connect.
            async with asyncio.timeout(self.config.max_call_seconds) as cap:
                session_task = asyncio.create_task(conversation())
                disconnected = asyncio.create_task(call.ended.wait())
                tasks.extend([session_task, disconnected])
                done, _ = await asyncio.wait([session_task, disconnected], return_when=asyncio.FIRST_COMPLETED)
                if session_task in done:
                    session_task.result()
                else:
                    state.setdefault('end_reason', self._reasons.get(call_id, 'caller_or_control_hangup'))
                    session_task.cancel()
                    await asyncio.gather(session_task, return_exceptions=True)
        except TimeoutError as exc:
            # Only our own deadline is the hard cap; a timeout raised inside the call (SIP media wait) is a failure.
            if cap is not None and cap.expired():
                state['end_reason'] = 'hard_cap'
            else:
                record_failure(exc)
        except asyncio.CancelledError:
            state['end_reason'] = 'shutdown'
            raise
        except Exception as exc:
            record_failure(exc)
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            try:
                async with asyncio.timeout(3):
                    await call.hangup()
            except Exception as exc:
                state['errors'].append('hangup:' + type(exc).__name__)
            call.on_played = None
            self.active.pop(call_id, None)
            state['metrics']['duration_seconds'] = time.monotonic() - started
            state['answered'] = answered
            folder = self.config.output_dir / call_id
            folder.mkdir(parents=True, exist_ok=True)
            wav = folder / 'call.wav'
            record.save(wav)
            opus = None
            try:
                opus = await encode_opus(wav)
            except Exception as exc:
                state['errors'].append('recording:' + type(exc).__name__)
            # Reaching here with no reason means the session simply stopped because the call ended.
            state.setdefault('end_reason', self._reasons.get(call_id, 'caller_or_control_hangup'))
            self._reasons.pop(call_id, None)
            if self.bot and message is not None:
                try:
                    await self.bot.finish_call(message, call.caller, state['category'],
                                               state['summary'] or 'No summary captured.', opus,
                                               details=state.get('details'))
                except Exception as exc:
                    state['errors'].append('telegram_finish:' + type(exc).__name__)
            (folder / 'call.json').write_text(json.dumps(state, ensure_ascii=False, indent=2))
            self._report(state)
        return state

    def _report(self, state):
        """One line that says how the call went, and a note for the heartbeat."""
        flagged = state['end_reason'] in ABNORMAL_END_REASONS or bool(state['errors'])
        metrics = state['metrics']
        first = metrics.get('first_ai_audio_after_answer_seconds')
        line = (f"CALL end={state['end_reason']} cat={state['category']} ai={state.get('provider', '-')} "
                f"dur={metrics.get('duration_seconds', 0):.0f}s from={mask_number(str(state['caller']))} "
                f"answered={'yes' if state['answered'] else 'no'} "
                f"first_audio={'-' if first is None else f'{first:.1f}s'} "
                f"interruptions={metrics.get('interruptions', 0)} errors={len(state['errors'])}")
        log.log(logging.WARNING if flagged else logging.INFO, '%s', line)
        if self.health:
            self.health.note_call(state['end_reason'], flagged)

"""Single-call orchestration. Provider failures always release the telephone leg."""
import asyncio
import json
import time
import uuid

from .ai import DETAIL_FIELDS
from .audio import Recorder, Resampler, encode_opus, read_greeting


class Controller:
    def __init__(self, config, ai_factory, bot=None):
        self.config, self.ai_factory, self.bot = config, ai_factory, bot
        self.active = {}
        self.greeting = read_greeting(config.greeting) if config.greeting else b''

    async def hangup(self, call_id):
        call = self.active.get(call_id)
        if call is None or call.ended.is_set():
            return False
        await call.hangup()
        return True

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
            while True:
                pcm = await call.read_audio()
                record.append(pcm, 0)
                await ai.send_audio(pcm)

        async def receive_events(ai):
            nonlocal pending_end, last_input, turn_waiting
            async for event in ai.events():
                kind = event['type']
                if kind == 'audio':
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
            nonlocal answered, answered_at, playback_task
            async with self.ai_factory(self.config) as ai:
                await call.answer()
                answered = True
                answered_at = time.monotonic()
                state['metrics']['answer_seconds'] = time.monotonic() - started
                if self.bot:
                    tasks.append(asyncio.create_task(update_card()))
                if self.greeting:
                    delay = getattr(self.config, 'greeting_delay', 0)
                    if delay > 0:
                        await asyncio.sleep(delay)
                    await call.write_audio(self.greeting)
                    await call.drain()
                playback_task = asyncio.create_task(playback())
                tasks.append(playback_task)
                tasks.extend([asyncio.create_task(receive_audio(ai)), asyncio.create_task(receive_events(ai)),
                              asyncio.create_task(call.ended.wait())])
                done, _ = await asyncio.wait([playback_task, *tasks[-3:]], return_when=asyncio.FIRST_COMPLETED)
                for task in done:
                    task.result()

        try:
            # Race disconnect against the entire setup and conversation, including provider connect.
            async with asyncio.timeout(self.config.max_call_seconds):
                session_task = asyncio.create_task(conversation())
                disconnected = asyncio.create_task(call.ended.wait())
                tasks.extend([session_task, disconnected])
                done, _ = await asyncio.wait([session_task, disconnected], return_when=asyncio.FIRST_COMPLETED)
                if session_task in done:
                    session_task.result()
                else:
                    state.setdefault('end_reason', 'caller_or_control_hangup')
                    session_task.cancel()
                    await asyncio.gather(session_task, return_exceptions=True)
        except TimeoutError:
            state['end_reason'] = 'hard_cap'
        except asyncio.CancelledError:
            state['end_reason'] = 'shutdown'
            raise
        except Exception as exc:
            state['end_reason'] = 'error'
            state['errors'].append(type(exc).__name__)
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
            state.setdefault('end_reason', 'completed')
            if self.bot and message is not None:
                try:
                    await self.bot.finish_call(message, call.caller, state['category'],
                                               state['summary'] or 'No summary captured.', opus,
                                               details=state.get('details'))
                except Exception as exc:
                    state['errors'].append('telegram_finish:' + type(exc).__name__)
            (folder / 'call.json').write_text(json.dumps(state, ensure_ascii=False, indent=2))
        return state

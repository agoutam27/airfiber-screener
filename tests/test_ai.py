import asyncio
import base64
import json
import struct
import unittest
from unittest.mock import AsyncMock, patch
import sys
from types import SimpleNamespace as NS

from screener.ai import GeminiAI, OpenAIRealtimeAI, Upsample16To24


class Session:
    def __init__(self):
        self.calls = 0
        self.sent = []

    async def receive(self):
        self.calls += 1
        if self.calls == 1:
            yield NS(server_content=NS(interrupted=True, model_turn=NS(parts=[NS(inline_data=NS(data=b'pcm'))]), input_transcription=NS(text='hello'), output_transcription=NS(text='hi'), turn_complete=True), tool_call=None)
        elif self.calls == 2:
            yield NS(server_content=None, tool_call=NS(function_calls=[NS(id='tool1', name='end_call', args={'category': 'spam'})]))

    async def send_realtime_input(self, **kwargs):
        self.sent.append(kwargs)

    async def send_tool_response(self, **kwargs):
        self.sent.append(kwargs)


class FakeWS:
    def __init__(self, events):
        self.events = events
        self.sent = []

    async def send(self, data):
        self.sent.append(json.loads(data))

    def __aiter__(self):
        return self.iter_events()

    async def iter_events(self):
        for ev in self.events:
            yield json.dumps(ev)


class ProviderTests(unittest.IsolatedAsyncioTestCase):
    async def test_gemini_configuration_and_failed_connect_cleanup(self):
        context = NS(__aenter__=AsyncMock(side_effect=ConnectionError("offline")))
        connect = unittest.mock.Mock(return_value=context)
        client = NS(aio=NS(live=NS(connect=connect), aclose=AsyncMock()))
        genai = NS(Client=unittest.mock.Mock(return_value=client))
        with patch.dict(sys.modules, {"google": NS(genai=genai)}):
            ai = GeminiAI(NS(gemini_api_key="test", gemini_model="gemini-live-1",
                             gemini_voice="en-in-csagent-1", prompt="screen"))
            with self.assertRaises(ConnectionError):
                await ai.__aenter__()
        client.aio.aclose.assert_awaited_once()
        cfg = connect.call_args.kwargs['config']
        self.assertEqual(cfg['response_modalities'], ['AUDIO'])
        self.assertIn('output_audio_transcription', cfg)
        self.assertEqual(cfg['speech_config']['voice_config']['prebuilt_voice_config']['voice_name'],
                         'en-in-csagent-1')

    async def test_gemini_continues_across_turns_and_processes_all_parts(self):
        ai = GeminiAI(NS())
        ai.session = Session()
        events = ai.events()
        found = [await anext(events) for _ in range(6)]
        self.assertEqual([e['type'] for e in found], ['interrupted', 'audio', 'transcript', 'transcript', 'turn_complete', 'tool'])
        self.assertEqual(found[-1]['id'], 'tool1')
        with self.assertRaises(ConnectionError):
            await anext(events)
        await ai.send_audio(b'\x00\x00')
        await ai.tool_result('tool1', 'end_call', {'ok': True})
        self.assertEqual(ai.session.sent[0]['audio']['mime_type'], 'audio/pcm;rate=16000')
        self.assertEqual(ai.session.sent[1]['function_responses'][0]['id'], 'tool1')

    async def test_openai_events_and_tool_response(self):
        ai = OpenAIRealtimeAI(NS())
        ai.ws = FakeWS([
            {'type': 'response.output_audio.delta', 'delta': base64.b64encode(b'audio').decode()},
            {'type': 'input_audio_buffer.speech_started'},
            {'type': 'response.function_call_arguments.done', 'call_id': 't', 'name': 'classify_call', 'arguments': '{"category":"job"}'},
            {'type': 'response.done'},
        ])
        stream = ai.events()
        found = [await anext(stream) for _ in range(4)]
        self.assertEqual(found[0]['data'], b'audio')
        self.assertEqual(found[2]['args'], {'category': 'job'})
        with self.assertRaises(ConnectionError):
            await anext(stream)
        await ai.tool_result('t', 'classify_call', {'ok': True})
        self.assertEqual(ai.ws.sent[-1]['type'], 'response.create')
        await ai.tool_result('t', 'end_call', {'ok': True})
        self.assertEqual(ai.ws.sent[-1]['type'], 'conversation.item.create')

    async def test_openai_error_is_not_silent(self):
        ai = OpenAIRealtimeAI(NS())
        ai.ws = FakeWS([{'type': 'error', 'error': {'message': 'sensitive'}}])
        with self.assertRaisesRegex(RuntimeError, '^OpenAI realtime error$'):
            await anext(ai.events())


class ResamplingTests(unittest.TestCase):
    def test_streaming_packet_boundaries_do_not_change_audio(self):
        data = struct.pack('<100h', *range(100))
        expected = Upsample16To24().convert(data)
        converter = Upsample16To24()
        actual = b''.join(converter.convert(data[i:i+14]) for i in range(0, len(data), 14))
        self.assertEqual(actual, expected)
        self.assertEqual(len(actual)//2, 149)

    def test_partial_samples_rejected(self):
        with self.assertRaises(ValueError):
            Upsample16To24().convert(b'x')

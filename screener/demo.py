"""Deterministic transport/provider fixtures; never evidence of AI accuracy."""
import asyncio
from pathlib import Path
import numpy as np
from .config import Config
from .controller import Controller

SCENARIOS = {
    'spam': ('नमस्ते, पर्सनल लोन चाहिए?', 'No thank you. Goodbye.', 'Loan promotion declined.'),
    'job': ('I am Priya from Example Ltd about an engineer role; call 555-0100.',
            'Thank you. I will pass your message to the owner.',
            'Priya, Example Ltd, engineer role, callback 555-0100.'),
    'other': ('Delivery ke liye call kiya hai. Gate par hoon.',
              'Thank you, I will pass your message on.', 'Delivery caller at gate.'),
}


class DemoCall:
    def __init__(self):
        self.id, self.caller = 'fixture', 'scripted test caller'
        self.ended = asyncio.Event()
        self.on_played = None
        self.played = bytearray()
        self.answered = False

    async def answer(self):
        self.answered = True

    async def read_audio(self):
        await asyncio.sleep(.02)
        return b'\0' * 640

    async def write_audio(self, pcm):
        self.played.extend(pcm)
        if self.on_played:
            self.on_played(pcm)

    async def flush(self):
        self.played.clear()

    async def drain(self):
        await asyncio.sleep(.02)

    async def hangup(self):
        self.ended.set()


class DemoAI:
    def __init__(self, config, category='spam'):
        self.category = category
        self.results = []

    async def __aenter__(self):
        return self

    async def __aexit__(self, *exc):
        return False

    async def send_audio(self, pcm):
        pass

    async def tool_result(self, id, name, result):
        self.results.append(result)

    async def events(self):
        caller, response, summary = SCENARIOS[self.category]
        yield {'type': 'transcript', 'speaker': 'caller', 'text': caller}
        await asyncio.sleep(.03)
        yield {'type': 'transcript', 'speaker': 'assistant', 'text': response}
        # Tone proves media plumbing only, not speech synthesis.
        tone = (np.sin(np.arange(4800) * 2 * np.pi * 440 / 24000) * 2000).astype('<i2').tobytes()
        yield {'type': 'audio', 'data': tone}
        yield {'type': 'tool', 'id': 'classify', 'name': 'classify_call',
               'args': {'category': self.category, 'summary': summary}}
        yield {'type': 'tool', 'id': 'end', 'name': 'end_call', 'args': {'category': self.category}}
        yield {'type': 'turn_complete'}


async def run_demo(output_dir):
    results = []
    for category in SCENARIOS:
        call = DemoCall()
        config = Config(output_dir=Path(output_dir), max_call_seconds=5)
        controller = Controller(config, lambda conf: DemoAI(conf, category))
        result = await controller.handle(call)
        if result['category'] != category or not call.ended.is_set() or result['end_reason'] != 'completed':
            raise RuntimeError('Offline plumbing demonstration failed')
        results.append(result)
    return results

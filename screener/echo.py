"""No-network audio loopback adapter for SIP gate 1.3."""
import asyncio
from .audio import Resampler


class EchoAI:
    def __init__(self, config):
        self.queue = asyncio.Queue(maxsize=150)
        self.resampler = Resampler(16000, 24000)

    async def __aenter__(self):
        return self

    async def __aexit__(self, *exc):
        return False

    async def send_audio(self, data):
        await self.queue.put(data)

    async def events(self):
        while True:
            pcm = await self.queue.get()
            yield {'type': 'audio', 'data': self.resampler.process(pcm)}

    async def tool_result(self, id, name, result):
        return None

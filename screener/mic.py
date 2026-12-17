"""Mac microphone/speaker transport for the no-telephony AI gate."""
import asyncio
import time
import uuid
from .sip import AudioBuffer, FRAME_BYTES

# Room echo keeps arriving briefly after the speaker goes quiet.
ECHO_TAIL_SECONDS = 0.4


class MicCall:
    def __init__(self, half_duplex=False):
        self.id, self.caller = uuid.uuid4().hex, 'local microphone'
        self.ended = asyncio.Event()
        self.audio = AudioBuffer()
        self.on_played = None
        self.stream = None
        # Without headphones the mic hears the AI, which then interrupts itself.
        # Half duplex sends silence while the AI speaks; barge-in is not possible.
        self.half_duplex = half_duplex
        self.muted_until = 0.0

    async def answer(self):
        import sounddevice as sd
        loop = asyncio.get_running_loop()
        def callback(indata, outdata, frames, timing, status):
            data = self.audio.playback(len(outdata))
            now = time.monotonic()
            if any(data):
                self.muted_until = now + ECHO_TAIL_SECONDS
            if self.half_duplex and now < self.muted_until:
                self.audio.capture(bytes(len(indata)))
            else:
                self.audio.capture(bytes(indata))
            outdata[:] = data
            if self.on_played:
                loop.call_soon_threadsafe(self.on_played, data)
        self.stream = sd.RawStream(samplerate=16000, blocksize=320, channels=1,
                                   dtype='int16', callback=callback)
        self.stream.start()

    async def read_audio(self):
        while not self.ended.is_set():
            with self.audio.lock:
                if self.audio.incoming:
                    return self.audio.incoming.popleft()
            await asyncio.sleep(.005)
        raise EOFError('Microphone closed')

    async def write_audio(self, pcm):
        for offset in range(0, len(pcm), FRAME_BYTES):
            while len(self.audio.outgoing) == self.audio.outgoing.maxlen and not self.ended.is_set():
                await asyncio.sleep(.01)
            if self.ended.is_set():
                return
            self.audio.write(pcm[offset:offset + FRAME_BYTES])

    async def flush(self):
        self.audio.flush()

    async def drain(self):
        with self.audio.lock:
            if self.audio.pending:
                self.audio.outgoing.append(bytes(self.audio.pending).ljust(FRAME_BYTES, b'\0'))
                self.audio.pending.clear()
        while self.audio.outgoing and not self.ended.is_set():
            await asyncio.sleep(.01)
        await asyncio.sleep(.04)

    async def hangup(self):
        self.ended.set()
        if self.stream:
            self.stream.stop()
            self.stream.close()
            self.stream = None

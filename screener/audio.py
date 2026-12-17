"""PCM16 mono conversion and a clock-aligned two-channel call recording."""
from pathlib import Path
import time
import wave
import numpy as np


class Resampler:
    """Stateful linear PCM resampling; retains phase across arbitrary chunks."""
    def __init__(self, source=24000, target=16000):
        self.step = source / target
        self.position = 0.0
        self.samples = np.empty(0, dtype=np.float64)

    def process(self, pcm):
        if len(pcm) % 2:
            raise ValueError('PCM16 input must have an even byte count')
        self.samples = np.concatenate((self.samples, np.frombuffer(pcm, dtype='<i2')))
        positions = np.arange(self.position, max(0, len(self.samples) - 1), self.step)
        if not len(positions):
            return b''
        output = np.interp(positions, np.arange(len(self.samples)), self.samples)
        next_position = positions[-1] + self.step
        consumed = min(int(next_position), len(self.samples) - 1)
        self.samples = self.samples[consumed:]
        self.position = next_position - consumed
        return np.rint(output).clip(-32768, 32767).astype('<i2').tobytes()

    def reset(self):
        self.samples = np.empty(0, dtype=np.float64)
        self.position = 0.0


def read_greeting(path):
    with wave.open(str(path), 'rb') as wav:
        if (wav.getframerate(), wav.getnchannels(), wav.getsampwidth(), wav.getcomptype()) != (16000, 1, 2, 'NONE'):
            raise ValueError('Greeting must be uncompressed 16 kHz mono PCM16 WAV')
        return wav.readframes(wav.getnframes())


class Recorder:
    """Record actual inbound and rendered outbound PCM on the same timeline."""
    def __init__(self, seconds=180, clock=time.monotonic):
        self.clock = clock
        self.started = clock()
        self.data = np.zeros((int((seconds + 1) * 16000), 2), dtype='<i2')
        self.end = 0
        self.cursors = [0, 0]

    def append(self, pcm, channel):
        samples = np.frombuffer(pcm, dtype='<i2')
        offset = max(self.cursors[channel], int((self.clock() - self.started) * 16000))
        end = min(offset + len(samples), len(self.data))
        if end > offset:
            self.data[offset:end, channel] = samples[:end-offset]
            self.cursors[channel] = end
            self.end = max(self.end, end)

    def save(self, path: Path):
        with wave.open(str(path), 'wb') as wav:
            wav.setnchannels(2)
            wav.setsampwidth(2)
            wav.setframerate(16000)
            wav.writeframes(self.data[:self.end].tobytes())


async def encode_opus(source: Path):
    import asyncio
    target = source.with_suffix('.ogg')
    process = await asyncio.create_subprocess_exec(
        'ffmpeg', '-nostdin', '-y', '-v', 'error', '-i', str(source),
        '-ac', '1', '-c:a', 'libopus', '-b:a', '32k', str(target),
        stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL)
    try:
        await asyncio.wait_for(process.wait(), timeout=30)
    except BaseException:
        if process.returncode is None:
            process.kill()
        await process.wait()
        raise
    if process.returncode:
        raise RuntimeError('ffmpeg Opus conversion failed; WAV retained')
    return target

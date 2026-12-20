"""PJSUA2 transport. Native callbacks only copy bounded PCM frames."""
import asyncio
import collections
import importlib
import logging
import re
import threading
import uuid

DISCONNECT_TIMEOUT = 2.0
FRAME_BYTES = 640  # 20 ms, signed little endian mono PCM16 at 16 kHz


def caller_number(uri):
    """User part of a SIP/tel URI, e.g. '"X" <sip:+9198..@ims;user=phone>' -> '+9198..'."""
    match = re.search(r'(?:sips?|tel):([^@;>]+)', uri or '')
    return match.group(1) if match else (uri or 'unknown')


class AudioBuffer:
    def __init__(self, frames=150):
        self.incoming = collections.deque(maxlen=frames)
        self.outgoing = collections.deque(maxlen=frames)
        self.lock = threading.Lock()
        self.pending = bytearray()

    def capture(self, data):
        with self.lock:
            self.incoming.append(bytes(data))

    def playback(self, size=FRAME_BYTES):
        with self.lock:
            data = self.outgoing.popleft() if self.outgoing else b''
            return data[:size].ljust(size, b'\0')

    def write(self, data):
        with self.lock:
            self.pending.extend(data)
            while len(self.pending) >= FRAME_BYTES:
                if len(self.outgoing) == self.outgoing.maxlen:
                    raise BufferError('SIP playback queue full')
                self.outgoing.append(bytes(self.pending[:FRAME_BYTES]))
                del self.pending[:FRAME_BYTES]

    def flush(self):
        with self.lock:
            self.outgoing.clear()
            self.pending.clear()


class SipCall:
    def __init__(self, phone, native):
        self.phone, self.native = phone, native
        self.id = uuid.uuid4().hex
        self.caller_uri = native.getInfo().remoteUri
        self.caller = caller_number(self.caller_uri)
        self.ended = asyncio.Event()
        self.audio = AudioBuffer()
        self.port = None
        self.on_played = None
        self.media_ready = asyncio.Event()

    async def answer(self):
        # Ring first. The JioFiber router bridges the IMS leg only after a
        # provisional 180; an immediate 200 is ACKed locally but the caller's
        # network never connects and later clears the call ("not answering").
        delay = self.phone.config.sip_answer_delay
        if delay > 0:
            ringing = self.phone.pj.CallOpParam()
            ringing.statusCode = 180
            self.native.answer(ringing)
            try:
                await asyncio.wait_for(self.ended.wait(), delay)
            except TimeoutError:
                pass
            if self.ended.is_set():
                raise ConnectionError('Caller hung up while ringing')
        param = self.phone.pj.CallOpParam()
        param.statusCode = 200
        self.native.answer(param)
        ready = asyncio.create_task(self.media_ready.wait())
        ended = asyncio.create_task(self.ended.wait())
        try:
            await asyncio.wait_for(asyncio.wait([ready, ended], return_when=asyncio.FIRST_COMPLETED), 10)
            if self.ended.is_set():
                raise ConnectionError('Call ended before audio negotiation')
        finally:
            for task in (ready, ended):
                task.cancel()
            await asyncio.gather(ready, ended, return_exceptions=True)

    async def read_audio(self):
        while not self.ended.is_set():
            with self.audio.lock:
                if self.audio.incoming:
                    return self.audio.incoming.popleft()
            await asyncio.sleep(.005)
        raise EOFError('SIP call disconnected')

    async def write_audio(self, pcm16k):
        if len(pcm16k) % 2:
            raise ValueError('PCM16 must contain whole samples')
        # Backpressure avoids silently dropping speech when the model runs ahead.
        for offset in range(0, len(pcm16k), FRAME_BYTES):
            while not self.ended.is_set():
                with self.audio.lock:
                    available = len(self.audio.outgoing) < self.audio.outgoing.maxlen
                if available:
                    self.audio.write(pcm16k[offset:offset + FRAME_BYTES])
                    break
                await asyncio.sleep(.01)
            if self.ended.is_set():
                return

    async def flush(self):
        self.audio.flush()

    async def drain(self):
        with self.audio.lock:
            if self.audio.pending:
                self.audio.outgoing.append(bytes(self.audio.pending).ljust(FRAME_BYTES, b'\0'))
                self.audio.pending.clear()
        while not self.ended.is_set():
            with self.audio.lock:
                empty = not self.audio.outgoing
            if empty:
                await asyncio.sleep(.04)
                return
            await asyncio.sleep(.01)

    async def hangup(self):
        if not self.ended.is_set():
            param = self.phone.pj.CallOpParam()
            param.statusCode = 200
            self.native.hangup(param)


class SipPhone:
    def __init__(self, config):
        self.config = config
        self.endpoint = self.account = self.active = None
        self.tasks = set()
        self.poll_task = None
        self.retired = []
        # True while the registrar holds our registration; the health monitor watches this.
        self.registered = False

    async def start(self, on_call):
        self.pj = pj = importlib.import_module('pjsua2')
        loop = asyncio.get_running_loop()
        phone = self

        class Port(pj.AudioMediaPort):
            def __init__(self, call):
                super().__init__()
                self.call = call
                fmt = pj.MediaFormatAudio()
                fmt.type = pj.PJMEDIA_TYPE_AUDIO
                fmt.id = pj.PJMEDIA_FORMAT_PCM
                fmt.clockRate, fmt.channelCount = 16000, 1
                fmt.bitsPerSample, fmt.frameTimeUsec = 16, 20000
                self.createPort('screener-' + call.id, fmt)

            def onFrameReceived(self, frame):
                self.call.audio.capture(bytes(frame.buf)[:frame.size])

            def onFrameRequested(self, frame):
                data = self.call.audio.playback(FRAME_BYTES)
                if self.call.on_played:
                    loop.call_soon_threadsafe(self.call.on_played, data)
                frame.type = pj.PJMEDIA_FRAME_TYPE_AUDIO
                frame.buf = pj.ByteVector(data)
                frame.size = len(data)

        class NativeCall(pj.Call):
            wrapper = None

            def onCallState(self, prm):
                try:
                    info = self.getInfo()
                    logging.getLogger(__name__).info('SIP call state: %s (%s %s)', info.stateText,
                                                     info.lastStatusCode, info.lastReason)
                    if info.state == pj.PJSIP_INV_STATE_DISCONNECTED and self.wrapper:
                        self.wrapper.ended.set()
                        if phone.active is self.wrapper:
                            phone.active = None
                except Exception:
                    # Exceptions raised inside native callbacks are otherwise swallowed.
                    logging.getLogger(__name__).exception('onCallState failed')

            def onCallMediaState(self, prm):
                try:
                    self._media_state()
                except Exception:
                    logging.getLogger(__name__).exception('onCallMediaState failed')

            def _media_state(self):
                log = logging.getLogger(__name__)
                if not self.wrapper:
                    log.warning('SIP media state change without an active call wrapper')
                    return
                # Keep CallInfo alive while iterating: the SWIG vector proxy points into
                # it, and `self.getInfo().media` yields an empty list once it is freed.
                info = self.getInfo()
                for media in info.media:
                    log.info('SIP media index=%s type=%s status=%s', media.index, media.type, media.status)
                    if media.type == pj.PJMEDIA_TYPE_AUDIO and media.status == pj.PJSUA_CALL_MEDIA_ACTIVE:
                        audio = self.getAudioMedia(media.index)
                        if self.wrapper.port is None:
                            self.wrapper.port = Port(self.wrapper)
                        audio.startTransmit(self.wrapper.port)
                        self.wrapper.port.startTransmit(audio)
                        self.wrapper.media_ready.set()

        class Account(pj.Account):
            def onRegState(self, prm):
                info = self.getInfo()
                log = logging.getLogger(__name__)
                phone.registered = bool(info.regIsActive and info.regStatus == 200)
                if phone.registered:
                    log.info('SIP REGISTERED (200 OK). Ready for incoming calls.')
                else:
                    # Also fires on normal unregister at shutdown.
                    log.warning('SIP not registered: status=%s %s', info.regStatus, info.regStatusText)

            def onIncomingCall(self, prm):
                native = NativeCall(self, prm.callId)
                if phone.active:
                    op = pj.CallOpParam()
                    op.statusCode = 486
                    native.hangup(op)
                    return
                call = SipCall(phone, native)
                native.wrapper = call
                phone.active = call
                async def handle():
                    try:
                        await on_call(call)
                    finally:
                        try:
                            await call.hangup()
                            await asyncio.wait_for(call.ended.wait(), DISCONNECT_TIMEOUT)
                        except TimeoutError:
                            pass
                        finally:
                            if call.ended.is_set():
                                native.wrapper = None
                                call.port = None
                            else:
                                # Also retain on cancellation during cleanup.
                                phone.retired.append(call)
                task = loop.create_task(handle())
                phone.tasks.add(task)
                def finished(task):
                    phone.tasks.discard(task)
                    if not task.cancelled() and task.exception():
                        logging.getLogger(__name__).error('SIP call handler failed: %s', type(task.exception()).__name__)
                task.add_done_callback(finished)

        self.endpoint = pj.Endpoint()
        self.endpoint.libCreate()
        cfg = pj.EpConfig()
        # Default level 2. Level 5 includes complete SIP messages and digest headers:
        # use it only for local diagnostics, ideally with SIP_LOG_FILE.
        cfg.logConfig.level = self.config.sip_log_level
        cfg.logConfig.consoleLevel = min(self.config.sip_log_level, 3) if self.config.sip_log_file else self.config.sip_log_level
        if self.config.sip_log_file:
            cfg.logConfig.filename = self.config.sip_log_file
        cfg.uaConfig.threadCnt = 0
        cfg.uaConfig.mainThreadOnly = True
        cfg.uaConfig.userAgent = self.config.sip_user_agent
        cfg.medConfig.clockRate = 16000
        cfg.medConfig.sndClockRate = 16000
        cfg.medConfig.audioFramePtime = 20
        cfg.medConfig.noVad = True
        self.endpoint.libInit(cfg)
        transport = pj.TransportConfig()
        transport.port = self.config.sip_port
        transport.tlsConfig.verifyServer = self.config.sip_verify_server
        self.endpoint.transportCreate(pj.PJSIP_TRANSPORT_TLS, transport)
        self.endpoint.libStart()
        self.endpoint.audDevManager().setNullDev()
        ac = pj.AccountConfig()
        ac.idUri = self.config.sip_identity
        ac.regConfig.registrarUri = self.config.sip_registrar
        if self.config.sip_proxy:
            ac.sipConfig.proxies.append(self.config.sip_proxy)
        ac.sipConfig.authCreds.append(pj.AuthCredInfo('digest', self.config.sip_realm, self.config.sip_username, 0, self.config.sip_password))
        ac.sipConfig.contactParams = self.config.sip_contact_params
        ac.mediaConfig.srtpUse = pj.PJMEDIA_SRTP_DISABLED
        # SIP outbound (RFC 5626) adds +sip.instance and reg-id=1 to every Contact.
        # Pin the instance to the registered device's value; the default is derived
        # from the hostname, which can change between networks.
        if self.config.sip_instance_id:
            ac.natConfig.sipOutboundInstanceId = self.config.sip_instance_id
        self.account = Account()
        self.account.create(ac)
        async def poll():
            while True:
                self.endpoint.libHandleEvents(0)
                await asyncio.sleep(.01)
        self.poll_task = asyncio.create_task(poll())

    async def close(self):
        if self.active:
            await self.active.hangup()
        if self.tasks:
            done, pending = await asyncio.wait(self.tasks, timeout=DISCONNECT_TIMEOUT)
            for task in pending:
                task.cancel()
            await asyncio.gather(*pending, return_exceptions=True)
        if self.account:
            self.account.shutdown()
        if self.poll_task:
            self.poll_task.cancel()
            await asyncio.gather(self.poll_task, return_exceptions=True)
        self.account = None
        self.active = None
        if self.endpoint:
            self.endpoint.libDestroy()
            self.endpoint = None
        for call in self.retired:
            call.native.wrapper = None
            call.port = None
        self.retired.clear()

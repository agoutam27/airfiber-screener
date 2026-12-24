"""Manual feasibility test for handing a screened call back to the owner's mobile.

Registers with the SIP settings in .env, answers one inbound call, dials a second
leg on request and bridges the two. Run by hand; it places real calls.

    PYTHONPATH="$PWD/.local/python" .venv/bin/python scripts/handoff_gate.py

Commands while running:
    d <number>   dial the second leg (your mobile)
    b            bridge the inbound caller and the second leg
    s            show audio packet counts and addresses per leg
    x <number>   ask the network to transfer the caller instead (SIP REFER)
    h            hang up all calls
    q            quit
"""
import os
import pathlib
import re
import select
import sys
import time

import pjsua2 as pj

ROOT = pathlib.Path(__file__).resolve().parents[1]
ANSWER_DELAY_FLOOR = 1.5
# G.711 first: the router can pass it between legs without transcoding. AMR is the fallback.
CODECS = (('PCMA/8000', 255), ('PCMU/8000', 254), ('AMR/8000', 200))
# Both are under .build/, which git ignores. The SIP log holds auth headers and numbers.
RESULTS = ROOT / '.build' / 'handoff_gate.out'
SIP_LOG = ROOT / '.build' / 'handoff_gate_sip.log'
# Lines appended here run like typed commands, so another process can drive the test.
COMMANDS = ROOT / '.build' / 'handoff_gate.cmd'


def load_env():
    env = {}
    for line in (ROOT / '.env').read_text().splitlines():
        line = line.strip()
        if line and not line.startswith('#') and '=' in line:
            key, value = line.split('=', 1)
            env[key.strip()] = value.strip().strip('"').strip("'")
    return env


def say(text):
    # Numbers are masked so the output is safe to paste.
    text = re.sub(r'\d{7,}', lambda m: '*' * (len(m[0]) - 3) + m[0][-3:], text)
    line = f'{time.strftime("%H:%M:%S")} {text}'
    print(line, flush=True)
    RESULTS.parent.mkdir(exist_ok=True)
    with RESULTS.open('a') as out:
        out.write(line + '\n')


class Leg(pj.Call):
    def __init__(self, app, account, name, call_id=pj.PJSUA_INVALID_ID):
        super().__init__(account, call_id)
        self.app = app
        self.name = name
        self.audio = None
        self.media_index = None
        self.ended = False

    def onCallState(self, prm):
        info = self.getInfo()
        say(f'[{self.name}] {info.stateText} ({info.lastStatusCode} {info.lastReason})')
        if info.state == pj.PJSIP_INV_STATE_DISCONNECTED:
            self.ended = True
            self.audio = None
        elif info.state == pj.PJSIP_INV_STATE_CONFIRMED and self.name == 'mobile' and self.audio:
            if not self.app.bridged:
                self.app.play_greeting(self.name, self.audio)

    def onCallMediaState(self, prm):
        info = self.getInfo()
        for media in info.media:
            if media.type == pj.PJMEDIA_TYPE_AUDIO and media.status == pj.PJSUA_CALL_MEDIA_ACTIVE:
                first = self.audio is None
                self.audio = self.getAudioMedia(media.index)
                self.media_index = media.index
                stream = self.getStreamInfo(media.index)
                say(f'[{self.name}] audio up: codec {stream.codecName}/{stream.codecClockRate}')
                if self.name == 'caller' and first and not self.app.bridged:
                    self.app.play_greeting(self.name, self.audio)
                if self.app.bridged:
                    self.app.connect()

    def onCallTransferStatus(self, prm):
        say(f'[{self.name}] transfer status: {prm.statusCode} {prm.reason}')


class Account(pj.Account):
    def __init__(self, app):
        super().__init__()
        self.app = app

    def onRegState(self, prm):
        info = self.getInfo()
        say(f'[register] {info.regStatus} {info.regStatusText} active={info.regIsActive}')

    def onIncomingCall(self, prm):
        app = self.app
        leg = Leg(app, self, 'caller', prm.callId)
        if app.live('caller') or app.live('mobile'):
            say('[bounce] second incoming call while a test call is up; rejecting with 486')
            op = pj.CallOpParam()
            op.statusCode = 486
            leg.hangup(op)
            app.rejected.append(leg)
            return
        leg.name = 'caller'
        app.legs['caller'] = leg
        app.bridged = False
        op = pj.CallOpParam()
        op.statusCode = 180
        leg.answer(op)
        app.answer_at = time.monotonic() + app.answer_delay
        say('[caller] ringing')


class App:
    def __init__(self, env):
        self.env = env
        self.legs = {}
        self.rejected = []
        self.bridged = False
        self.answer_at = None
        self.answer_delay = max(float(env.get('SIP_ANSWER_DELAY') or 0), ANSWER_DELAY_FLOOR)
        self.players = {}

    def live(self, name):
        leg = self.legs.get(name)
        return leg if leg and not leg.ended else None

    def start_endpoint(self):
        self.endpoint = pj.Endpoint()
        self.endpoint.libCreate()
        cfg = pj.EpConfig()
        # Level 4 and above prints digest headers, so the screen stays at 2 and the
        # full trace goes only to the private log file.
        cfg.logConfig.level = 5
        cfg.logConfig.consoleLevel = 2
        cfg.logConfig.filename = str(SIP_LOG)
        cfg.uaConfig.threadCnt = 0
        cfg.uaConfig.mainThreadOnly = True
        cfg.uaConfig.userAgent = self.env.get('SIP_USER_AGENT', '')
        cfg.medConfig.clockRate = 16000
        cfg.medConfig.sndClockRate = 16000
        cfg.medConfig.audioFramePtime = 20
        cfg.medConfig.noVad = True
        self.endpoint.libInit(cfg)
        transport = pj.TransportConfig()
        transport.port = int(self.env.get('SIP_PORT') or 0)
        transport.tlsConfig.verifyServer = self.env.get('SIP_VERIFY_SERVER', 'false').lower() == 'true'
        self.endpoint.transportCreate(pj.PJSIP_TRANSPORT_TLS, transport)
        self.endpoint.libStart()
        self.endpoint.audDevManager().setNullDev()
        wanted = dict(CODECS)
        for codec in self.endpoint.codecEnum2():
            name = next((n for n in wanted if codec.codecId.startswith(n + '/')), None)
            if not codec.codecId.startswith('telephone-event'):
                self.endpoint.codecSetPriority(codec.codecId, wanted.get(name, 0))

    def register(self):
        env = self.env
        config = pj.AccountConfig()
        config.idUri = env['SIP_IDENTITY']
        config.regConfig.registrarUri = env['SIP_REGISTRAR']
        if env.get('SIP_PROXY'):
            config.sipConfig.proxies.append(env['SIP_PROXY'])
        config.sipConfig.authCreds.append(pj.AuthCredInfo(
            'digest', env.get('SIP_REALM') or '*', env['SIP_USERNAME'], 0, env['SIP_PASSWORD']))
        config.sipConfig.contactParams = env.get('SIP_CONTACT_PARAMS', '')
        config.mediaConfig.srtpUse = pj.PJMEDIA_SRTP_DISABLED
        # Without this an UPDATE narrows the codec mid-setup; Jio dropped the calls right after one.
        config.mediaConfig.lockCodecEnabled = False
        if env.get('SIP_INSTANCE_ID'):
            config.natConfig.sipOutboundInstanceId = env['SIP_INSTANCE_ID']
        self.account = Account(self)
        self.account.create(config)

    def play_greeting(self, name, audio):
        """Loop a recording into one leg so each direction can be checked by ear."""
        path = ROOT / 'greeting-gemini.wav'
        if not path.exists():
            return
        player = pj.AudioMediaPlayer()
        player.createPlayer(str(path))
        player.startTransmit(audio)
        self.players[name] = player
        say(f'[{name}] playing the greeting on a loop until you bridge')

    def uri(self, number):
        if ':' in number:
            return number
        domain = self.env['SIP_IDENTITY'].split('@', 1)[1].split(';')[0].rstrip('>')
        return f'sip:{number}@{domain}'

    def dial(self, number):
        if self.live('mobile'):
            say('second leg already up')
            return
        leg = Leg(self, self.account, 'mobile')
        self.legs['mobile'] = leg
        self.bridged = False
        op = pj.CallOpParam(True)
        # Audio only: the default offer also carries a real-time text stream.
        op.opt.textCount = 0
        op.opt.videoCount = 0
        leg.makeCall(self.uri(number), op)
        say('[mobile] dialling')

    def connect(self):
        caller, mobile = self.live('caller'), self.live('mobile')
        if not (caller and mobile and caller.audio and mobile.audio):
            say('bridge needs both legs with audio up')
            return
        self.players.clear()
        caller.audio.startTransmit(mobile.audio)
        mobile.audio.startTransmit(caller.audio)
        self.bridged = True
        say('[bridge] caller and mobile connected')

    def stats(self):
        live = [leg for leg in map(self.live, ('caller', 'mobile')) if leg and leg.audio]
        if not live:
            say('no leg with audio up')
        for leg in live:
            # Hold the parent object: SWIG members point into it and read as zero once it is freed.
            stat = leg.getStreamStat(leg.media_index)
            rtp = stat.rtcp
            transport = leg.getMedTransportInfo(leg.media_index)
            remote = leg.getStreamInfo(leg.media_index).remoteRtpAddress
            say(f'[{leg.name}] sent={rtp.txStat.pkt} received={rtp.rxStat.pkt} '
                f'level_in={leg.audio.getRxLevel()} level_out={leg.audio.getTxLevel()}')
            say(f'[{leg.name}] local={transport.localRtpName} remote={remote} '
                f'heard_from={transport.srcRtpName or "nothing"}')

    def transfer(self, number):
        caller = self.live('caller')
        if not caller:
            say('no caller leg to transfer')
            return
        caller.xfer(self.uri(number), pj.CallOpParam(True))
        say('[caller] REFER sent')

    def hangup(self):
        self.answer_at = None
        if any(self.live(name) for name in ('caller', 'mobile')):
            self.stats()
        for leg in self.legs.values():
            if not leg.ended:
                leg.hangup(pj.CallOpParam(True))

    def command(self, line):
        parts = line.split()
        if not parts:
            return True
        name, arg = parts[0], parts[1] if len(parts) > 1 else ''
        if name == 'd' and arg:
            self.dial(arg)
        elif name == 'b':
            self.connect()
        elif name == 's':
            self.stats()
        elif name == 'x' and arg:
            self.transfer(arg)
        elif name == 'h':
            self.hangup()
        elif name == 'q':
            return False
        else:
            say('commands: d <number> | b | s | x <number> | h | q')
        return True

    def pump(self, seconds):
        until = time.monotonic() + seconds
        while time.monotonic() < until:
            self.endpoint.libHandleEvents(10)

    def run(self):
        COMMANDS.write_text('')
        queued = COMMANDS.open()
        pending = ''
        running = True
        stats_at = 0.0
        while running:
            self.endpoint.libHandleEvents(10)
            # Record counters as the calls go: a leg that hangs up takes its counters with it.
            if time.monotonic() >= stats_at:
                stats_at = time.monotonic() + 5
                if any(leg.audio for leg in map(self.live, ('caller', 'mobile')) if leg):
                    self.stats()
            caller = self.live('caller')
            if self.answer_at and caller and time.monotonic() >= self.answer_at:
                self.answer_at = None
                op = pj.CallOpParam(True)
                op.statusCode = 200
                caller.answer(op)
            if select.select([sys.stdin], [], [], 0)[0]:
                line = sys.stdin.readline()
                try:
                    running = bool(line) and self.command(line)
                except pj.Error as error:
                    say(f'failed: {error.title} {error.reason}')
            pending += queued.readline()
            if running and pending.endswith('\n'):
                line, pending = pending, ''
                say(f'> {line.strip()}')
                try:
                    running = self.command(line)
                except pj.Error as error:
                    say(f'failed: {error.title} {error.reason}')

    def close(self):
        self.hangup()
        self.pump(2)
        self.legs.clear()
        self.rejected.clear()
        self.players.clear()
        if getattr(self, 'account', None):
            self.account.shutdown()
            self.account = None
        self.endpoint.libDestroy()


def main():
    env = load_env()
    needed = ('SIP_IDENTITY', 'SIP_REGISTRAR', 'SIP_USERNAME', 'SIP_PASSWORD')
    missing = [key for key in needed if not env.get(key)]
    if missing:
        sys.exit('missing in .env: ' + ', '.join(missing))
    os.umask(0o077)
    (ROOT / '.build').mkdir(exist_ok=True)
    RESULTS.unlink(missing_ok=True)
    app = App(env)
    app.start_endpoint()
    try:
        if '--check' in sys.argv:
            say('check ok: settings load and the SIP stack starts; nothing was sent')
            return
        app.register()
        say('ready. commands: d <number> | b | s | x <number> | h | q')
        app.run()
    except KeyboardInterrupt:
        pass
    finally:
        app.close()


if __name__ == '__main__':
    main()

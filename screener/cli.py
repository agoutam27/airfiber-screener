import argparse
import asyncio
import importlib.util
import json
import logging
from pathlib import Path
import shutil
import signal
import sys
from .config import Config


async def live(config, mode, speaker=False):
    from .ai import GeminiAI, OpenAIRealtimeAI
    from .controller import Controller
    from .telegram import TelegramBot
    if mode == 'echo':
        for name in ('sip_identity', 'sip_registrar', 'sip_username', 'sip_password', 'greeting'):
            if not getattr(config, name):
                raise ValueError('Missing configuration: ' + name.upper())
        from .echo import EchoAI
        factory = EchoAI
    else:
        config.validate_live(sip=mode == 'run')
        factory = GeminiAI if config.provider == 'gemini' else OpenAIRealtimeAI
    bot = TelegramBot(config.telegram_token, config.telegram_chat_id) if config.telegram_token and config.telegram_chat_id else None
    controller = Controller(config, factory, bot)
    poll = asyncio.create_task(bot.run(controller.hangup)) if bot else None
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for signum in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(signum, stop.set)
    phone = None
    call_task = None
    try:
        if mode == 'mic':
            from .mic import MicCall
            if speaker:
                print('Speaker mode: mic is muted while the AI talks, so interrupting will not work.')
            call_task = asyncio.create_task(controller.handle(MicCall(half_duplex=speaker)))
            waiter = asyncio.create_task(stop.wait())
            done, _ = await asyncio.wait([call_task, waiter], return_when=asyncio.FIRST_COMPLETED)
            waiter.cancel()
            await asyncio.gather(waiter, return_exceptions=True)
            if call_task in done:
                result = call_task.result()
                print(json.dumps({'category': result['category'], 'metrics': result['metrics'], 'errors': result['errors']}))
        else:
            from .sip import SipPhone
            phone = SipPhone(config)
            await phone.start(controller.handle)
            print('SIP started. Wait for "SIP REGISTERED" before test calling. Ctrl-C stops.')
            waiter = asyncio.create_task(stop.wait())
            done, _ = await asyncio.wait([waiter, phone.poll_task], return_when=asyncio.FIRST_COMPLETED)
            waiter.cancel()
            await asyncio.gather(waiter, return_exceptions=True)
            if phone.poll_task in done:
                phone.poll_task.result()
    finally:
        if call_task and not call_task.done():
            call_task.cancel()
            await asyncio.gather(call_task, return_exceptions=True)
        if phone:
            await phone.close()
        if poll:
            poll.cancel()
            await asyncio.gather(poll, return_exceptions=True)
        if bot:
            await bot.close()
        for signum in (signal.SIGINT, signal.SIGTERM):
            loop.remove_signal_handler(signum)


def main():
    parser = argparse.ArgumentParser(description='AirFiber call screening PoC')
    parser.add_argument('command', choices=('doctor', 'demo', 'mic', 'echo', 'run'))
    parser.add_argument('--output', type=Path, default=Path('results/demo'))
    parser.add_argument('--speaker', action='store_true',
                        help='mic mode without headphones: mute the mic while the AI speaks')
    args = parser.parse_args()
    # httpx logs full request URLs (including the Telegram bot token) at INFO, so
    # keep third-party loggers at WARNING and only raise this package's level.
    logging.basicConfig(level=logging.WARNING, format='%(asctime)s %(levelname)s %(name)s: %(message)s')
    logging.getLogger('screener').setLevel(logging.INFO)
    try:
        if args.command == 'doctor':
            print('Python:', sys.version.split()[0], '(target: 3.12)')
            for module in ('numpy', 'httpx', 'dotenv', 'google.genai', 'websockets', 'sounddevice', 'pjsua2'):
                try:
                    available = importlib.util.find_spec(module) is not None
                except ModuleNotFoundError:
                    available = False
                print(module + ':', 'available' if available else 'missing')
            print('ffmpeg:', shutil.which('ffmpeg') or 'missing')
        elif args.command == 'demo':
            from .demo import run_demo
            results = asyncio.run(run_demo(args.output))
            print(f'{len(results)} scripted plumbing fixtures passed. Artifacts: {args.output.resolve()}')
            print('This does not test AI classification, SIP, carrier forwarding, or Telegram delivery.')
        else:
            asyncio.run(live(Config.from_env(), args.command, speaker=args.speaker))
    except KeyboardInterrupt:
        pass
    except ValueError as exc:
        parser.exit(2, str(exc) + '\n')
    except Exception as exc:
        # Provider/HTTP exception strings can contain credentials or full request URLs.
        parser.exit(1, 'Failed: ' + type(exc).__name__ + '. Check configuration and local gate results.\n')


if __name__ == '__main__':
    main()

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
    from .alerts import Alerts
    from .controller import Controller
    from .health import HealthMonitor
    from .telegram import TelegramBot
    providers = {'gemini': GeminiAI, 'openai': OpenAIRealtimeAI}
    if mode == 'echo':
        for name in ('sip_identity', 'sip_registrar', 'sip_username', 'sip_password', 'greeting'):
            if not getattr(config, name):
                raise ValueError('Missing configuration: ' + name.upper())
        from .echo import EchoAI
        factory = EchoAI
    else:
        config.validate_live(sip=mode == 'run')
        factory = providers[config.provider]
    fallback = providers.get(config.fallback_provider) if mode == 'run' else None
    bot = TelegramBot(config.telegram_token, config.telegram_chat_id) if config.telegram_token and config.telegram_chat_id else None
    phone = None
    # Alerts and the status file are for the real service only, not for mic or echo tests.
    alerts = Alerts(bot) if bot and mode == 'run' else None
    health = HealthMonitor(config, alerts, registered=lambda: bool(phone and phone.registered)) if mode == 'run' else None
    controller = Controller(config, factory, bot, fallback_factory=fallback, alerts=alerts, health=health)
    poll = asyncio.create_task(bot.run(controller.hangup)) if bot else None
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for signum in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(signum, stop.set)
    monitor = None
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
            if health:
                health.start()
                monitor = asyncio.create_task(health.run())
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
        if monitor:
            monitor.cancel()
            await asyncio.gather(monitor, return_exceptions=True)
        if phone:
            await phone.close()
        if health and stop.is_set():
            health.stop()   # an exit through an error stays "running", so the next start reports a crash
        if alerts:
            await alerts.aclose()
        if poll:
            poll.cancel()
            await asyncio.gather(poll, return_exceptions=True)
        if bot:
            await bot.close()
        for signum in (signal.SIGINT, signal.SIGTERM):
            loop.remove_signal_handler(signum)


def announce(config):
    """Say once what the config loader noticed (a .env anyone can read, keys nobody reads)."""
    log = logging.getLogger('screener.config')
    for level, text in config.warnings:
        log.log(level, text)
    return config


def describe_config():
    try:
        config = Config.from_env()
    except (ValueError, ImportError) as exc:
        print('Config: INVALID -', exc)
        return
    models = {'gemini': config.gemini_model, 'openai': config.openai_model}
    print(f'Provider: {config.provider} ({models[config.provider]})')
    if config.fallback_provider:
        print(f'Fallback: {config.fallback_provider} ({models[config.fallback_provider]}) after '
              f'{config.provider} turns us away; main provider retried after {config.fallback_retry_minutes} min')
    else:
        print('Fallback: none (set FALLBACK_PROVIDER to switch when the main provider is out of quota)')
    for provider in config.providers():
        path = config.greeting_for(provider)
        print(f'Greeting ({provider}):', path if path else 'not set')
    print('SIP-lost alert:', f'after {config.alert_sip_after} s' if config.alert_sip_after else 'off')
    print('Heartbeat:', 'configured' if config.heartbeat_url else 'off (set HEARTBEAT_URL, see docs/alerts.md)')
    print('Status file:', config.status_file)
    for _, text in config.warnings:
        print('Note:', text)


def main():
    parser = argparse.ArgumentParser(description='AirFiber call screening PoC')
    parser.add_argument('command', choices=('doctor', 'demo', 'mic', 'echo', 'run', 'heartbeat'))
    parser.add_argument('--output', type=Path, default=Path('results/demo'))
    parser.add_argument('-v', '--verbose', action='store_true', help='log DEBUG lines too')
    parser.add_argument('--speaker', action='store_true',
                        help='mic mode without headphones: mute the mic while the AI speaks')
    args = parser.parse_args()
    # httpx logs full request URLs (including the Telegram bot token) at INFO, so
    # keep third-party loggers at WARNING and only raise this package's level.
    logging.basicConfig(level=logging.WARNING, format='%(asctime)s %(levelname)s %(name)s: %(message)s')
    logging.getLogger('screener').setLevel(logging.DEBUG if args.verbose else logging.INFO)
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
            describe_config()
        elif args.command == 'demo':
            from .demo import run_demo
            results = asyncio.run(run_demo(args.output))
            print(f'{len(results)} scripted plumbing fixtures passed. Artifacts: {args.output.resolve()}')
            print('This does not test AI classification, SIP, carrier forwarding, or Telegram delivery.')
        elif args.command == 'heartbeat':
            from .health import send_heartbeat
            sys.exit(asyncio.run(send_heartbeat(announce(Config.from_env()))))
        else:
            asyncio.run(live(announce(Config.from_env()), args.command, speaker=args.speaker))
    except KeyboardInterrupt:
        pass
    except ValueError as exc:
        parser.exit(2, str(exc) + '\n')
    except Exception as exc:
        # Provider/HTTP exception strings can contain credentials or full request URLs.
        parser.exit(1, 'Failed: ' + type(exc).__name__ + '. Check configuration and local gate results.\n')


if __name__ == '__main__':
    main()

from dataclasses import dataclass, field, fields
import logging
import os
from pathlib import Path

PROVIDERS = ('gemini', 'openai')


@dataclass
class Config:
    provider: str = 'gemini'
    # The other provider, used when `provider` turns us away (quota, key, limit). Empty = none.
    fallback_provider: str = ''
    fallback_retry_minutes: int = 180
    owner_name: str = 'the owner'
    owner_name_hi: str = ''
    gemini_api_key: str = field(default='', repr=False)
    gemini_model: str = 'gemini-live-1'
    gemini_voice: str = 'en-in-csagent-1'
    openai_api_key: str = field(default='', repr=False)
    openai_model: str = 'gpt-realtime-2'
    openai_voice: str = 'cedar'
    telegram_token: str = field(default='', repr=False)
    telegram_chat_id: str = ''
    sip_identity: str = ''
    sip_registrar: str = ''
    sip_proxy: str = ''
    sip_username: str = ''
    sip_password: str = field(default='', repr=False)
    sip_realm: str = '*'
    sip_contact_params: str = ''
    sip_instance_id: str = ''
    sip_user_agent: str = ''
    sip_verify_server: bool = False
    sip_port: int = 0
    sip_answer_delay: float = 2.0
    sip_log_level: int = 2
    sip_log_file: str = ''
    greeting: Path | None = None
    # A greeting recorded in each provider's voice; empty = use `greeting`.
    greeting_gemini: Path | None = None
    greeting_openai: Path | None = None
    greeting_delay: float = 0.8
    output_dir: Path = Path('results')
    max_call_seconds: float = 180
    # Telegram alert when SIP stays unregistered this long, in seconds. 0 = off.
    alert_sip_after: int = 300
    # Outside watcher (see docs/alerts.md). Empty URL = no heartbeat.
    heartbeat_url: str = field(default='', repr=False)
    heartbeat_key: str = field(default='', repr=False)
    heartbeat_name: str = ''
    status_file: str = '/tmp/airfiber-screener.status'
    prompt: str = ''
    # (logging level, text) pairs found while loading; the CLI logs them once logging is set up.
    warnings: list = field(default_factory=list, init=False, repr=False)

    @classmethod
    def from_env(cls):
        from dotenv import load_dotenv
        load_dotenv()
        kwargs = {}
        for item in fields(cls):
            if not item.init:
                continue
            value = os.getenv(item.name.upper())
            if value is not None:
                kwargs[item.name] = value
        for name in ('greeting', 'greeting_gemini', 'greeting_openai', 'output_dir'):
            if name in kwargs:
                kwargs[name] = Path(kwargs[name]) if kwargs[name] else None
        if 'sip_port' in kwargs:
            kwargs['sip_port'] = int(kwargs['sip_port'])
        if 'sip_log_level' in kwargs:
            kwargs['sip_log_level'] = int(kwargs['sip_log_level'] or 2)
        for name in ('fallback_retry_minutes', 'alert_sip_after'):
            if name in kwargs:
                try:
                    kwargs[name] = int(kwargs[name] or getattr(cls, name))
                except ValueError:
                    raise ValueError(name.upper() + ' must be a whole number') from None
        if 'sip_answer_delay' in kwargs:
            kwargs['sip_answer_delay'] = float(kwargs['sip_answer_delay'] or 0)
        if 'greeting_delay' in kwargs:
            kwargs['greeting_delay'] = float(kwargs['greeting_delay'] or 0)
        if 'max_call_seconds' in kwargs:
            kwargs['max_call_seconds'] = float(kwargs['max_call_seconds'])
        if 'sip_verify_server' in kwargs:
            if kwargs['sip_verify_server'].lower() not in ('true', 'false'):
                raise ValueError('SIP_VERIFY_SERVER must be true or false')
            kwargs['sip_verify_server'] = kwargs['sip_verify_server'].lower() == 'true'
        if 'status_file' in kwargs and not kwargs['status_file']:
            del kwargs['status_file']
        config = cls(**kwargs)
        template = Path(__file__).with_name('prompts').joinpath('screening.md').read_text()
        config.prompt = (
            template
            .replace('{OWNER_NAME}', config.owner_name)
            .replace('{OWNER_NAME_HI}', config.owner_name_hi or config.owner_name)
        )
        if config.provider not in PROVIDERS:
            raise ValueError('PROVIDER must be gemini or openai')
        if config.fallback_provider:
            if config.fallback_provider not in PROVIDERS:
                raise ValueError('FALLBACK_PROVIDER must be gemini, openai or empty')
            if config.fallback_provider == config.provider:
                raise ValueError('FALLBACK_PROVIDER must be the other provider, not the same as PROVIDER')
            if not 1 <= config.fallback_retry_minutes <= 10080:
                raise ValueError('FALLBACK_RETRY_MINUTES must be between 1 and 10080')
        if config.alert_sip_after < 0:
            raise ValueError('ALERT_SIP_AFTER must be 0 (off) or a number of seconds')
        # Default 180 s; up to 600 s allowed so a call can outlast the 3-minute survival test.
        if not 0 < config.max_call_seconds <= 600:
            raise ValueError('MAX_CALL_SECONDS must be between 0 and 600')
        if config.output_dir is None:
            raise ValueError('OUTPUT_DIR must not be empty')
        config.warnings = env_file_warnings()
        return config

    def greeting_for(self, provider):
        own = self.greeting_gemini if provider == 'gemini' else self.greeting_openai
        return own or self.greeting

    def providers(self):
        """The provider calls try first, then the fallback if one is set."""
        return [self.provider] + ([self.fallback_provider] if self.fallback_provider else [])

    def validate_live(self, *, sip=True):
        keys = {'gemini': 'gemini_api_key', 'openai': 'openai_api_key'}
        # The fallback only exists on live calls; `mic` talks to the main provider alone.
        names = [keys[p] for p in (self.providers() if sip else [self.provider])]
        if sip:
            names += ['sip_identity', 'sip_registrar', 'sip_username', 'sip_password',
                      'sip_user_agent', 'sip_instance_id', 'telegram_token', 'telegram_chat_id']
            if not all(self.greeting_for(p) for p in self.providers()):
                raise ValueError('GREETING must point to a 16 kHz mono PCM16 WAV')
        missing = [name.upper() for name in names if not getattr(self, name)]
        if missing:
            raise ValueError('Missing configuration: ' + ', '.join(missing))


def env_file_warnings():
    """Things worth saying once about the .env file: it holds every key and password, and keys we
    do not read are usually typos."""
    try:
        import dotenv
        path = dotenv.find_dotenv()
        if not path:
            return []
        values = dotenv.dotenv_values(path)
        mode = os.stat(path).st_mode
    except (AttributeError, OSError):
        return []
    known = {item.name.upper() for item in fields(Config) if item.init}
    found = []
    if mode & 0o077:
        found.append((logging.WARNING, 'The .env file is readable by other users but holds every key and '
                      f'password; run: chmod 600 {path}'))
    unknown = [key for key in values if key.upper() not in known]
    if unknown:
        found.append((logging.INFO, f'Config: ignored {len(unknown)} unknown '
                      f"key{'' if len(unknown) == 1 else 's'} (first: {unknown[0]})"))
    return found

from dataclasses import dataclass, field
import os
from pathlib import Path


@dataclass
class Config:
    provider: str = 'gemini'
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
    greeting_delay: float = 0.8
    output_dir: Path = Path('results')
    max_call_seconds: float = 180
    prompt: str = ''

    @classmethod
    def from_env(cls):
        from dotenv import load_dotenv
        load_dotenv()
        kwargs = {}
        for name in cls.__dataclass_fields__:
            value = os.getenv(name.upper())
            if value is not None:
                kwargs[name] = value
        for name in ('greeting', 'output_dir'):
            if name in kwargs:
                kwargs[name] = Path(kwargs[name]) if kwargs[name] else None
        if 'sip_port' in kwargs:
            kwargs['sip_port'] = int(kwargs['sip_port'])
        if 'sip_log_level' in kwargs:
            kwargs['sip_log_level'] = int(kwargs['sip_log_level'] or 2)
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
        config = cls(**kwargs)
        template = Path(__file__).with_name('prompts').joinpath('screening.md').read_text()
        config.prompt = (
            template
            .replace('{OWNER_NAME}', config.owner_name)
            .replace('{OWNER_NAME_HI}', config.owner_name_hi or config.owner_name)
        )
        if config.provider not in ('gemini', 'openai'):
            raise ValueError('PROVIDER must be gemini or openai')
        # Default 180 s; up to 600 s allowed so a call can outlast the 3-minute survival test.
        if not 0 < config.max_call_seconds <= 600:
            raise ValueError('MAX_CALL_SECONDS must be between 0 and 600')
        if config.output_dir is None:
            raise ValueError('OUTPUT_DIR must not be empty')
        return config

    def validate_live(self, *, sip=True):
        names = ['gemini_api_key' if self.provider == 'gemini' else 'openai_api_key']
        if sip:
            names += ['sip_identity', 'sip_registrar', 'sip_username', 'sip_password',
                      'sip_user_agent', 'sip_instance_id', 'telegram_token', 'telegram_chat_id']
            if not self.greeting:
                raise ValueError('GREETING must point to a 16 kHz mono PCM16 WAV')
        missing = [name.upper() for name in names if not getattr(self, name)]
        if missing:
            raise ValueError('Missing configuration: ' + ', '.join(missing))

# SIP build and hardware verification

This path needs macOS (Apple Silicon or Intel; the build uses the native
architecture, and the interpreter must match it), Python 3.12, Xcode tools and
Homebrew. JFC-RusTone ships separate Apple Silicon and Intel (`_x64.dmg`) builds. Run
`bash scripts/build-sip.sh` explicitly. It installs Homebrew prerequisites,
clones JFC's `jfc-rustone-2.17` branch, applies only the codec mode-set hunk,
builds both AMR codecs and TLS, and installs bindings under `.local/python`.
No SIP registration or phone call is performed by the build. Source revision
is saved in `.build/pjproject-revision.txt`; archive it with gate results.

Use `PYTHONPATH="$PWD/.local/python"` when launching the app. Keep the same
Python interpreter for build and execution. Python 3.15 is not assumed supported.

First complete the direct and forwarded inbound gates in JFC-RusTone using
permanent OTP provisioning. Keep the hostname stable. Obtain credentials with
JFC-SIP-Configuration-Tool and copy registrar, identity, realm, proxy, User-Agent
and contact feature parameters from that successful registration. Put secrets in
ignored `.env`, never in a tracked pjsua config or shell command. Confirm whether
registering this client disconnects JioJoin. The Python transport supports TLS,
optional server certificate validation, arbitrary contact parameters, one active
call, 16 kHz mono audio, and busy rejection. The original remote SIP URI is retained
as caller identity; forwarding may change it, so record the observed value.

## Stock CLI smoke test

Before Python, create ignored `local-pjsua.cfg` using settings observed in the
successful RusTone SIP log (the values below are placeholders):

```text
--id=sip:IDENTITY@DOMAIN
--registrar=sip:REGISTRAR;transport=tls
--proxy=sip:PROXY:PORT;transport=tls;lr
--realm=REALM
--username=USERNAME
--password=PASSWORD
--use-tls
--no-udp
--no-tcp
--null-audio
--auto-answer=200
--play-file=greeting.wav
--auto-play
--rec-file=caller.wav
--auto-rec
```

Set the User-Agent and Contact parameters using the options reported by your
built `pjsua --help` (fork CLI options vary). Do not enable certificate verification
for Jio's self-signed certificate unless its CA has been explicitly trusted. Run
`.build/JFC-pjproject/pjsip-apps/bin/pjsua-<platform> --config-file local-pjsua.cfg`.
The interactive codec list (`Cp`, or the command shown by `?`) must contain
`AMR-WB/16000` and `AMR/8000`. Require REGISTER 200, caller hears the WAV,
caller speech appears in `caller.wav`, direct and forwarded calls survive three
minutes, and hangup from each end works. Never mark these checks passed from unit
tests alone. Logs may contain authorization material; retain them locally.

The runtime uses PJSUA2's null sound device as the conference clock. A custom
AudioMediaPort supplies/receives 20 ms frames, without opening the Mac microphone.
Native callback threads only copy bounded buffers. SIP callbacks are polled on
the asyncio thread with `threadCnt=0` and `mainThreadOnly=True`. Media frame
callbacks still run on the native media worker, so locking remains necessary.

Sources: [PJSUA2 audio routing](https://docs.pjsip.org/en/latest/pjsua2/using/media_audio.html),
[JFC fork](https://github.com/JFC-Group/JFC-pjproject/tree/jfc-rustone-2.17),
[mode-set patch](https://github.com/sivatheja10/jiofiber-bridge/blob/main/patches/pjproject-jiofiber.patch),
[JFC-RusTone](https://github.com/JFC-Group/JFC-RusTone).

The encoder is selected by `--with-opencore-amrwbenc` (the library is
`vo-amrwbenc`); `PJMEDIA_HAS_OPENCORE_AMRWB_CODEC` enables the combined encoder
and decoder. There is no separate encoder macro. Build validation requires SWIG's
AudioMediaPort director declaration and both bound frame methods. Native SIP
message logging is reduced to warning/error level to avoid digest header dumps.
Shutdown uses a bounded disconnect wait and retains native objects until endpoint
teardown when the network does not acknowledge BYE.

See [codec integration](https://docs.pjsip.org/en/2.15.1/specific-guides/audio/opencore-amr.html)
and [SWIG directors](https://github.com/pjsip/pjproject/blob/master/pjsip-apps/src/swig/pjsua2.i).

The binding build creates `.build/python-bindings-venv` with setuptools/wheel,
passes `PYTHON_EXE` to the upstream SWIG Makefile, and builds a wheel in the
source directory before installing it locally. This preserves relative paths
used by upstream `setup.py` and keeps build tooling out of the application Python.
Configure option evidence is in [PJSIP 2.17 aconfigure.ac](https://github.com/pjsip/pjproject/blob/2.17/aconfigure.ac#L2187);
Python build variables are in [the upstream Makefile](https://github.com/pjsip/pjproject/blob/2.17/pjsip-apps/src/swig/python/Makefile).

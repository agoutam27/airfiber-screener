#!/usr/bin/env bash
# Run explicitly on the target Mac; downloads/builds remain under this repository.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
[[ "$(uname -s)" == Darwin ]] || { echo 'Requires macOS'; exit 1; }
# Build for the native architecture: arm64 (Apple Silicon) or x86_64 (Intel).
ARCH="$(uname -m)"
[[ "$ARCH" == arm64 || "$ARCH" == x86_64 ]] || { echo "Unsupported architecture: $ARCH"; exit 1; }
command -v brew >/dev/null
PYTHON="${PYTHON:-python3.12}"
command -v "$PYTHON" >/dev/null || { echo 'Install Python 3.12 first'; exit 1; }
# Native bindings must match the interpreter's ABI and architecture.
PY_ARCH="$("$PYTHON" -c 'import platform; print(platform.machine())')"
[[ "$PY_ARCH" == "$ARCH" ]] || { echo "Python is $PY_ARCH but this shell is $ARCH; use a native interpreter"; exit 1; }
"$PYTHON" -c 'import sys; sys.exit(sys.version_info[:2] != (3, 12))' || { echo 'PYTHON must be Python 3.12'; exit 1; }
# Homebrew installation is an explicit side effect of running this script.
brew install pkg-config swig opencore-amr vo-amrwbenc openssl@3
BUILD="$ROOT/.build"
PREFIX="$ROOT/.local/pjproject"
mkdir -p "$BUILD" "$PREFIX"
# Concurrent runs share the clone and corrupt each other; allow only one.
LOCK="$BUILD/build.lock"
mkdir "$LOCK" 2>/dev/null || { echo "Another build is running (remove $LOCK if not)"; exit 1; }
trap 'rmdir "$LOCK"' EXIT
SRC="$BUILD/JFC-pjproject"
# An interrupted clone leaves .git with no valid HEAD; start over in that case.
if [[ -d "$SRC/.git" ]] && ! git -C "$SRC" rev-parse --verify --quiet HEAD >/dev/null; then
  echo 'Removing incomplete pjproject clone'
  rm -rf "$SRC"
fi
if [[ ! -d "$SRC/.git" ]]; then
  git clone --branch jfc-rustone-2.17 --single-branch https://github.com/JFC-Group/JFC-pjproject.git "$SRC"
fi
cd "$SRC"
# Only apply the codec hunk. The RFC5626 changes are already in JFC's branch.
PATCH="$BUILD/jiofiber.patch"
curl --fail --location https://raw.githubusercontent.com/sivatheja10/jiofiber-bridge/main/patches/pjproject-jiofiber.patch --output "$PATCH"
# A changed upstream URL must never silently turn this into a no-op.
grep -q '^diff --git a/pjmedia/src/pjmedia-codec/opencore_amr.c b/pjmedia/src/pjmedia-codec/opencore_amr.c$' "$PATCH"
grep -q '^+.*mode-set' "$PATCH"
if git apply --reverse --check --include=pjmedia/src/pjmedia-codec/opencore_amr.c "$PATCH" 2>/dev/null; then
  echo 'AMR mode-set patch already applied'
else
  git apply --check --include=pjmedia/src/pjmedia-codec/opencore_amr.c "$PATCH"
  git apply --include=pjmedia/src/pjmedia-codec/opencore_amr.c "$PATCH"
fi
OPENSSL="$(brew --prefix openssl@3)"
AMR="$(brew --prefix opencore-amr)"
ENC="$(brew --prefix vo-amrwbenc)"
export PKG_CONFIG_PATH="$OPENSSL/lib/pkgconfig:$AMR/lib/pkgconfig:$ENC/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export CFLAGS="-arch $ARCH -fPIC -I$OPENSSL/include -I$AMR/include -I$ENC/include"
export CXXFLAGS="$CFLAGS"
export LDFLAGS="-arch $ARCH -L$OPENSSL/lib -L$AMR/lib -L$ENC/lib"
cat > pjlib/include/pj/config_site.h <<'EOF'
#define PJMEDIA_HAS_OPENCORE_AMRNB_CODEC 1
#define PJMEDIA_HAS_OPENCORE_AMRWB_CODEC 1
EOF
./configure --prefix="$PREFIX" --disable-video --with-ssl="$OPENSSL" --with-opencore-amr="$AMR" --with-opencore-amrwbenc="$ENC"
make dep
make -j"$(sysctl -n hw.logicalcpu)"
make install
cd pjsip-apps/src/swig/python
# Refuse a fork without Python audio callback directors.
grep -q '%feature("director") AudioMediaPort;' ../pjsua2.i
# Use an isolated build environment with the same Python ABI as the app.
"$PYTHON" -m venv "$BUILD/python-bindings-venv"
BINDING_PYTHON="$BUILD/python-bindings-venv/bin/python"
"$BINDING_PYTHON" -m pip install 'setuptools>=75' 'wheel>=0.45'
# The upstream Makefile consumes PYTHON_EXE, not PYTHON. Build a wheel in
# the source directory so setup.py's relative helper.mak paths stay valid.
rm -f dist/pjsua2-*.whl
make wheel PYTHON_EXE="$BINDING_PYTHON"
"$BINDING_PYTHON" -m pip install --no-deps --upgrade --target "$ROOT/.local/python" dist/pjsua2-*.whl
PYTHONPATH="$ROOT/.local/python" "$PYTHON" -c 'import pjsua2 as pj; assert hasattr(pj, "AudioMediaPort"); assert hasattr(pj.AudioMediaPort, "onFrameRequested"); assert hasattr(pj.AudioMediaPort, "onFrameReceived"); print("pjsua2 custom audio port imported")'
git -C "$SRC" rev-parse HEAD > "$BUILD/pjproject-revision.txt"
printf 'Bindings: %s/.local/python\nCLI: %s/pjsip-apps/bin/pjsua-*\n' "$ROOT" "$SRC"

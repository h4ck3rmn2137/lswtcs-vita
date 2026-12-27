#!/usr/bin/env bash
# Turnkey Linux / WSL Ubuntu setup & build script for lswtcs-vita
# Installs vitasdk-softfp, patched vitaGL (LGPL-3.0, HAVE_CUSTOM_HEAP=1),
# and builds ./out/lswtcs.vpk. (No external libOpenSLES.a required.)

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export VITASDK="${VITASDK:-$HOME/vitasdk-softfp}"
export PATH="$VITASDK/bin:$PATH"

VITAGL_COMMIT="0346b5fb3c2dbaef4cc8ab55073a4bf8dbdd2c9c"

echo "=== [1/4] Checking dependencies ==="
if command -v apt-get >/dev/null 2>&1; then
  sudo apt-get update
  sudo apt-get install -y --no-install-recommends \
    build-essential cmake curl git make pkg-config python3 tar unzip wget xz-utils
fi

echo "=== [2/4] Installing vitasdk-softfp (if needed) ==="
if [ ! -x "$VITASDK/bin/arm-vita-eabi-gcc" ]; then
  rm -rf /tmp/vdpm
  git clone --depth 1 https://github.com/vitasdk-softfp/vdpm /tmp/vdpm
  (cd /tmp/vdpm && ./bootstrap-vitasdk.sh && ./install-all.sh)
  rm -rf /tmp/vdpm
fi

echo "=== [3/4] Building & installing vitaShaRK + patched vitaGL ==="
rm -rf /tmp/vitaShaRK
git clone --depth 1 https://github.com/Rinnegatamante/vitaShaRK.git /tmp/vitaShaRK
(cd /tmp/vitaShaRK && make -j"$(nproc)" install)
rm -rf /tmp/vitaShaRK

rm -rf /tmp/vitaGL
git clone https://github.com/Rinnegatamante/vitaGL.git /tmp/vitaGL
(
  cd /tmp/vitaGL
  git checkout "$VITAGL_COMMIT"
  if [ -f "$REPO_DIR/patches/vitaGL.patch" ]; then
    git apply "$REPO_DIR/patches/vitaGL.patch"
  fi
  make -j"$(nproc)" \
    SOFTFP_ABI=1 \
    NO_DEBUG=1 \
    NO_SPLASHSCREEN=1 \
    SAFE_DRAW=1 \
    SAFE_ETC1=1 \
    HAVE_CUSTOM_HEAP=1 \
    install
)
rm -rf /tmp/vitaGL

echo "=== [4/4] Ensuring FalsoJNI & compiling lswtcs.vpk ==="
if [ ! -f "$REPO_DIR/lib/falso_jni/FalsoJNI.c" ]; then
  rm -rf "$REPO_DIR/lib/falso_jni"
  git clone https://github.com/v-atamanenko/FalsoJNI.git "$REPO_DIR/lib/falso_jni"
  git -C "$REPO_DIR/lib/falso_jni" checkout 9c0522dc7f27063da6a1f52948cbc5757eb1007a
fi

BUILD_DIR="$REPO_DIR/build"
cmake -S "$REPO_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" -j"$(nproc)"

mkdir -p "$REPO_DIR/out"
cp "$BUILD_DIR/lswtcs.vpk" "$REPO_DIR/out/lswtcs.vpk"
cp "$BUILD_DIR/eboot.bin" "$REPO_DIR/out/eboot.bin"

echo "=== BUILD COMPLETE: $REPO_DIR/out/lswtcs.vpk ==="

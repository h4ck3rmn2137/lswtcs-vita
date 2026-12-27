# Reproducible build environment for lswtcs-vita (vitasdk-softfp + patched vitaGL)
# No external libOpenSLES.a is required (uses built-in source/reimpl/opensl_vita.c).
# Usage:
#   docker build -t lswtcs-vita-builder .
#   docker run --rm -v "${PWD}:/src" lswtcs-vita-builder

FROM ubuntu:22.04

ENV DEBIAN_FRONTEND=noninteractive
ENV VITASDK=/usr/local/vitasdk
ENV PATH="${VITASDK}/bin:${PATH}"

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    cmake \
    curl \
    git \
    libtool \
    make \
    ninja-build \
    pkg-config \
    python3 \
    tar \
    unzip \
    wget \
    xz-utils \
    && rm -rf /var/lib/apt/lists/*

# 1. Install vitasdk-softfp and standard softfp packages
RUN git clone --depth 1 https://github.com/vitasdk-softfp/vdpm /tmp/vdpm && \
    cd /tmp/vdpm && \
    ./bootstrap-vitasdk.sh && \
    ./install-all.sh && \
    rm -rf /tmp/vdpm

# 2. Build & install vitaShaRK + patched vitaGL (SoftFP ABI, HAVE_CUSTOM_HEAP=1)
COPY patches/vitaGL.patch /tmp/vitaGL.patch
RUN git clone --depth 1 https://github.com/Rinnegatamante/vitaShaRK.git /tmp/vitaShaRK && \
    cd /tmp/vitaShaRK && \
    make -j"$(nproc)" install && \
    rm -rf /tmp/vitaShaRK && \
    git clone https://github.com/Rinnegatamante/vitaGL.git /tmp/vitaGL && \
    cd /tmp/vitaGL && \
    git checkout 0346b5fb3c2dbaef4cc8ab55073a4bf8dbdd2c9c && \
    git apply /tmp/vitaGL.patch && \
    make -j"$(nproc)" \
      SOFTFP_ABI=1 \
      NO_DEBUG=1 \
      NO_SPLASHSCREEN=1 \
      SAFE_DRAW=1 \
      SAFE_ETC1=1 \
      HAVE_CUSTOM_HEAP=1 \
      install && \
    rm -rf /tmp/vitaGL /tmp/vitaGL.patch

WORKDIR /src

# Default command builds lswtcs.vpk into /src/out/lswtcs.vpk
CMD ["/bin/bash", "-ec", "\
  if [ ! -f /src/lib/falso_jni/FalsoJNI.c ]; then \
    echo 'Fetching pinned FalsoJNI submodule...'; \
    rm -rf /src/lib/falso_jni && \
    git clone https://github.com/v-atamanenko/FalsoJNI.git /src/lib/falso_jni && \
    git -C /src/lib/falso_jni checkout 9c0522dc7f27063da6a1f52948cbc5757eb1007a; \
  fi && \
  cmake -S /src -B /tmp/build -DCMAKE_BUILD_TYPE=Release && \
  cmake --build /tmp/build -j$(nproc) && \
  mkdir -p /src/out && \
  cp /tmp/build/lswtcs.vpk /src/out/lswtcs.vpk && \
  cp /tmp/build/eboot.bin /src/out/eboot.bin && \
  echo '=== BUILD SUCCESS: out/lswtcs.vpk ===' \
"]

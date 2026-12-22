# Build environment for the Linux release packages: the oldest supported distro (Ubuntu 22.04, glibc
# 2.35) with a newer clang. Its libstdc++ 12 is too old for the engine, so link LLVM's libc++
# statically and keep its symbols private: WebKit loads the system's libstdc++ into the same process.
# From the repo root, after `npm ci && npm run build && npm run docs:build`:
#   docker build -t sumeru-linux -f linux/Dockerfile cmake
#   docker run --rm -v "$PWD:/src" sumeru-linux        # writes dist-linux/ (see scripts/build-linux.sh)
FROM docker.io/library/ubuntu:22.04
ENV DEBIAN_FRONTEND=noninteractive PIP_NO_CACHE_DIR=1 CC=clang-20 CXX=clang++-20 CXXFLAGS=-stdlib=libc++ \
  LDFLAGS="-static-libstdc++ -Wl,--exclude-libs,ALL" SKIP_WEB=1 \
  CMAKE_ARGS="-DSUMERU_LINT=OFF -DSUMERU_BUNDLED_OPENSSL=ON"
ARG LLVM_KEY=6084F3CF814B57C1CF12EFD515CF4D18AF4F7421
RUN echo 'Acquire::Retries "5"; Acquire::http::Timeout "30"; Acquire::https::Timeout "30";' > /etc/apt/apt.conf.d/80retries \
  && apt-get update && apt-get install -y --no-install-recommends ca-certificates curl gpg \
  && curl -fsSL --retry 3 https://apt.llvm.org/llvm-snapshot.gpg.key -o /etc/apt/trusted.gpg.d/llvm.asc \
  && gpg --show-keys --with-colons /etc/apt/trusted.gpg.d/llvm.asc | grep -q "^fpr:.*:$LLVM_KEY:" \
  && echo 'deb https://apt.llvm.org/jammy/ llvm-toolchain-jammy-20 main' > /etc/apt/sources.list.d/llvm.list \
  && apt-get update && apt-get install -y --no-install-recommends clang-20 libc++-20-dev libc++abi-20-dev make perl git python3-pip \
    pkg-config libsecret-1-dev libwebkit2gtk-4.1-dev libayatana-appindicator3-dev librsvg2-dev \
    dpkg-dev rpm file patchelf desktop-file-utils squashfs-tools \
  && rm -rf /var/lib/apt/lists/*
COPY requirements.txt /tmp/
RUN pip install -r /tmp/requirements.txt
WORKDIR /src
CMD ["scripts/build-linux.sh"]

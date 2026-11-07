# Linux build environment for PS5 titles that link RADV (mihawk-99/PS5_Vulkan + PS5_Mesa).
# Their build scripts expect a Debian host; this image runs under Colima on the Mac.
FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates git curl wget unzip tar zstd rsync xz-utils file xxd \
      build-essential clang lld llvm make cmake ninja-build meson pkgconf \
      bison flex glslang-tools spirv-tools spirv-cross ccache \
      llvm-dev libclang-dev libclang-cpp-dev libclc-19-dev libclc-19 libllvmspirvlib-19-dev libpolly-19-dev \
      libzstd-dev zlib1g-dev libexpat1-dev libelf-dev libedit-dev libxml2-dev \
      python3 python3-mako python3-yaml python3-packaging python3-ply python3-setuptools \
    && rm -rf /var/lib/apt/lists/*
# Titles link compiler-rt builtins for x86_64 (the console); an arm64 host lacks them.
RUN dpkg --add-architecture amd64 && apt-get update && \
    apt-get install -y --no-install-recommends libclang-rt-19-dev:amd64 && rm -rf /var/lib/apt/lists/*
RUN git config --system --add safe.directory '*'
WORKDIR /work

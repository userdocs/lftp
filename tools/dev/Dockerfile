FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get -o Acquire::http::Pipeline-Depth=0 -o Acquire::Retries=3 update && \
    apt-get -o Acquire::http::Pipeline-Depth=0 -o Acquire::Retries=3 install -y --no-install-recommends \
    gnulib build-essential autoconf automake autopoint libtool pkg-config \
    bison gettext gperf libncurses-dev libreadline-dev libssl-dev libgnutls28-dev \
    libexpat1-dev zlib1g-dev libidn2-dev clang libclang-rt-18-dev clang-tidy bear git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work

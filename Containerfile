FROM docker.io/library/python:3.12-slim-bookworm AS build

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        git \
        libopus-dev \
        libssl-dev \
        libsodium-dev \
        zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY src/ ./src/
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --parallel 2

FROM docker.io/library/python:3.12-slim-bookworm

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates \
        ffmpeg \
        libopus0 \
        libssl3 \
        libsodium23 \
        zlib1g \
    && pip install --no-cache-dir yt-dlp \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /src/build/discord-music-bot /usr/local/bin/discord-music-bot

USER 10001:10001
ENTRYPOINT ["/usr/local/bin/discord-music-bot"]

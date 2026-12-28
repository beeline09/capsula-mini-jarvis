# SPDX-License-Identifier: MIT
# Ядро Jarvis (jarvisd, статический aarch64 musl) — из исходников YaJarvis без всяких патчей.
# Контекст готовит tools/build.sh (стадия jarvisd) из ревизии kit/versions.conf JARVIS_REV:
# jarvis/ (workspace Rust), station/ (rnnt_models.rs), models/ (модели слова активации),
# plugins/ (каталог плагинов) — ядро встраивает эти файлы; jarvisd/ui/ (панель),
# package.json, package-lock.json.
FROM node:24-alpine AS ui
WORKDIR /w
COPY package.json package-lock.json ./
RUN npm ci --no-audit --no-fund
COPY jarvisd/ui ./jarvisd/ui
RUN npm run build:panel

FROM rust:1-alpine AS build
RUN apk add --no-cache gcc musl-dev cmake samurai python3 perl make pkgconf
WORKDIR /w
COPY --from=ui /w/build/ui/panel ./build/ui/panel
COPY jarvis ./jarvis
COPY station ./station
COPY models ./models
COPY plugins ./plugins
WORKDIR /w/jarvis
# Репозиторий ставит линковщиком rust-lld напрямую (кросс-сборка автора); для нативной musl-сборки
# нужен системный cc, иначе rust-lld не находит -lgcc_s и -lc.
ARG JARVIS_VERSION=0.11.8
ARG JARVIS_REPO=newfpv/YaJarvis
ENV JARVIS_VERSION=$JARVIS_VERSION JARVIS_REPO=$JARVIS_REPO \
    CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=cc
RUN --mount=type=cache,target=/w/jarvis/target \
    cargo build --locked --release -p jarvis \
    && cp target/release/jarvis /jarvisd \
    && ls -la /jarvisd && sha256sum /jarvisd

FROM alpine:3.24
COPY --from=build /jarvisd /out/jarvisd

# SPDX-License-Identifier: MIT
# Образ для сборки помощников комплекта: Alpine того же выпуска, что на колонке (3.24, aarch64 musl),
# со статическими бинарниками в итоге. Полная библиотека fdk-aac собирается из исходников
# (vendor/fdk-aac-2.0.2.tar.gz, github.com/mstorsjo/fdk-aac) в /opt/fdk и линкуется в
# capsula-aac-relay статически: системный fdk-aac в Alpine — «fdk-aac-stripped» без SBR (HE-AAC).
FROM alpine:3.24
# python3 — тесту station/tests/vqe-fifo.sh (YaJarvis 0.11.10+, шаг MUTE) нужен интерпретатор
RUN apk add --no-cache gcc g++ make musl-dev autoconf automake libtool lame-dev curl python3
COPY src/capsula-aac-relay/vendor/fdk-aac-2.0.2.tar.gz /tmp/
RUN cd /tmp && tar xzf fdk-aac-2.0.2.tar.gz && cd fdk-aac-2.0.2 \
	&& autoreconf -fiv >/tmp/fdk-build.log 2>&1 \
	&& ./configure --host=aarch64-alpine-linux-musl --prefix=/opt/fdk --enable-static --disable-shared \
		CFLAGS="-O2 -fPIC" CXXFLAGS="-O2 -fPIC" >>/tmp/fdk-build.log 2>&1 \
	&& make -j"$(nproc)" >>/tmp/fdk-build.log 2>&1 && make install >>/tmp/fdk-build.log 2>&1 \
	|| { tail -n 30 /tmp/fdk-build.log; exit 1; }
RUN ls -la /opt/fdk/lib /opt/fdk/include

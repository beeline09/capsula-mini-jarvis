# Образ для сборки и проверки capsula-aac-relay: Alpine того же выпуска, что на колонке.
# ВАЖНО: системный fdk-aac в Alpine — «fdk-aac-stripped» без декодера SBR (HE-AAC). Поэтому полная
# библиотека собирается из исходников (vendor/fdk-aac-2.0.2.tar.gz, github.com/mstorsjo/fdk-aac) в /opt/fdk
# и линкуется в перекодировщик статически. На колонке из системных библиотек нужен только lame-libs.
FROM alpine:3.24
RUN for i in 1 2 3 4 5; do apk add --no-cache --timeout 20 gcc g++ make musl-dev autoconf automake libtool \
		lame-dev curl ffmpeg >/dev/null 2>&1 && break || { echo "apk: попытка $i не удалась, повторяю"; sleep 3; }; done
COPY vendor/fdk-aac-2.0.2.tar.gz /tmp/
RUN cd /tmp && tar xzf fdk-aac-2.0.2.tar.gz && cd fdk-aac-2.0.2 \
	&& autoreconf -fiv >/tmp/fdk-build.log 2>&1 \
	&& ./configure --host=aarch64-alpine-linux-musl --prefix=/opt/fdk --enable-static --disable-shared \
		CFLAGS="-O2 -fPIC" CXXFLAGS="-O2 -fPIC" >>/tmp/fdk-build.log 2>&1 \
	&& make -j4 >>/tmp/fdk-build.log 2>&1 && make install >>/tmp/fdk-build.log 2>&1 \
	|| { tail -n 30 /tmp/fdk-build.log; exit 1; }
RUN ls -la /opt/fdk/lib /opt/fdk/include

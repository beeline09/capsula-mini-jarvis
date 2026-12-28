#!/bin/sh
# SPDX-License-Identifier: MIT
# Сборка комплекта. Всё выполняется в Docker (нативный arm64: Apple Silicon или раннер
# ubuntu-24.04-arm) — на компьютере ничего не компилируется и не ставится вне контейнеров.
#   tools/build.sh [стадия ...]
# Стадии (по умолчанию все, по порядку): fetch ecapa jarvisd helpers image
# Результат в build/out/: helpers/, jarvisd, ecapa.bin (+ эталон), rootfs.ubi, fstree.txt,
# BUILD-INFO.txt, SHA256SUMS.txt.
# Переменные окружения:
#   JARVIS_SRC  — готовый клон YaJarvis с нужной ревизией (иначе она скачивается с GitHub)
#   SOURCE_DATE_EPOCH — время сборки для reproducible-сборки (иначе текущее)
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$HERE/build"
DL="$BUILD/dl"
OUT="$BUILD/out"
. "$HERE/kit/versions.conf"
WANT="${*:-fetch ecapa jarvisd helpers image}"

want() { case " $WANT " in *" $1 "*) return 0 ;; esac; return 1; }
log() { echo "[build $(date +%H:%M:%S)] $*"; }
die() { echo "[build] ОШИБКА: $*" >&2; exit 1; }
if command -v sha256sum >/dev/null 2>&1; then
	sha256_of() { sha256sum "$1" | cut -d' ' -f1; }
else
	sha256_of() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi
[ "$(docker info --format '{{.Architecture}}' 2>/dev/null)" = "aarch64" ] \
	|| die "нужен Docker на arm64 (aarch64), а тут $(docker info --format '{{.Architecture}}' 2>/dev/null || echo 'демон не запущен')"

mkdir -p "$BUILD" "$DL" "$OUT" "$BUILD/in/helpers" "$BUILD/in/station" "$BUILD/in/plugins"
INSTALLED_AT=$(date -u +"%Y-%m-%dT%H:%M:%S.000000Z")
if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
	INSTALLED_AT=$(date -u -r "$SOURCE_DATE_EPOCH" +"%Y-%m-%dT%H:%M:%S.000000Z" 2>/dev/null || date -u -d "@$SOURCE_DATE_EPOCH" +"%Y-%m-%dT%H:%M:%S.000000Z")
fi

if want fetch; then
	log "стадия fetch: скачиваю входные файлы (проверка sha256)"
	sh "$HERE/tools/fetch.sh" "$DL"
fi

if want ecapa; then
	log "стадия ecapa: экспорт модели биометрии (onnxruntime в контейнере python:3.12-slim)"
	if [ -f "$OUT/ecapa.bin" ] && [ -f "$OUT/golden_tensors.bin" ] && [ -f "$OUT/ecapa.done" ] && [ "$(cat "$OUT/ecapa.done")" = "$ECAPA_ONNX_URL" ]; then
		log "ecapa.bin уже собран"
	else
		docker run --rm -v "$HERE/src/capsula-bio:/src:ro" -v "$DL/ecapa:/dl:ro" -v "$OUT:/out" python:3.12-slim sh -c '
			set -e
			pip install -q --disable-pip-version-check numpy onnx onnxruntime
			python -I /src/export_ecapa.py /dl/model.onnx /out
			ls -la /out/ecapa.bin /out/golden_tensors.bin'
		printf '%s\n' "$ECAPA_ONNX_URL" > "$OUT/ecapa.done"
	fi
fi

if want jarvisd; then
	log "стадия jarvisd: ядро Jarvis из $JARVIS_REPO@$JARVIS_REV"
	if [ -n "${JARVIS_SRC:-}" ]; then
		SRC="$JARVIS_SRC"
	else
		SRC="$BUILD/src/YaJarvis"
		if [ ! -d "$SRC/.git" ]; then
			mkdir -p "$SRC"
			git -C "$SRC" init -q
			git -C "$SRC" remote add origin "$JARVIS_REPO"
		fi
		git -C "$SRC" fetch -q --depth 1 origin "$JARVIS_REV"
		git -C "$SRC" checkout -q FETCH_HEAD
	fi
	git -C "$SRC" cat-file -e "$JARVIS_REV^{commit}" || die "в $SRC нет ревизии $JARVIS_REV"
	CTX="$BUILD/ctx-jarvisd"
	rm -rf "$CTX"; mkdir -p "$CTX"
	git -C "$SRC" archive "$JARVIS_REV" jarvis station models plugins jarvisd/ui package.json package-lock.json \
		| tar -x -C "$CTX"
	[ -f "$CTX/package-lock.json" ] || die "в ревизии нет package-lock.json"
	( docker build --progress=plain ${DOCKER_BUILD_ARGS:-} \
		--build-arg JARVIS_VERSION="$JARVIS_VERSION" --build-arg JARVIS_REPO="${JARVIS_REPO#https://github.com}" \
		-t capsula-kit-jarvisd -f "$HERE/tools/jarvisd.Dockerfile" "$CTX" ) > "$BUILD/jarvisd-build.log" 2>&1 \
		|| { grep -n -B2 -A14 -E "^#[0-9]+ +[0-9.]+ error" "$BUILD/jarvisd-build.log" | head -n 80; tail -n 25 "$BUILD/jarvisd-build.log"; exit 1; }
	tail -n 6 "$BUILD/jarvisd-build.log"
	docker rm -f capsula-kit-jarvisd-out >/dev/null 2>&1 || true
	docker create --name capsula-kit-jarvisd-out capsula-kit-jarvisd >/dev/null
	docker cp capsula-kit-jarvisd-out:/out/jarvisd "$OUT/jarvisd"
	docker rm capsula-kit-jarvisd-out >/dev/null
	log "jarvisd: $(ls -la "$OUT/jarvisd" | awk '{print $5}') байт, sha256 $(sha256_of "$OUT/jarvisd" | cut -c1-16)…"
fi

if want helpers; then
	log "стадия helpers: capsula-keys, capsula-face, capsula-aac-relay, capsula-bio, jarvis-vqe"
	[ -f "$OUT/ecapa.bin" ] || die "сначала стадия ecapa (нет $OUT/ecapa.bin)"
	[ -d "$BUILD/ctx-jarvisd/station" ] || die "сначала стадия jarvisd (нет исходников station/)"
	( docker build ${DOCKER_BUILD_ARGS:-} -t capsula-kit-helpers -f "$HERE/tools/helpers.Dockerfile" "$HERE" ) > "$BUILD/helpers-image.log" 2>&1 \
		|| { tail -n 30 "$BUILD/helpers-image.log"; exit 1; }
	( docker run --rm -v "$HERE:/repo:ro" -v "$BUILD/ctx-jarvisd:/yj:ro" -v "$OUT:/in:ro" -v "$OUT:/out" \
		capsula-kit-helpers sh /repo/tools/make-helpers.sh ) > "$BUILD/helpers-build.log" 2>&1 \
		|| { cat "$BUILD/helpers-build.log"; exit 1; }
	grep -E '^(===|  FAIL|FAIL|=== |.*расхожден|.*совпаден|.*ok .*провер)' "$BUILD/helpers-build.log" | tail -n 20 || true
	tail -n 12 "$BUILD/helpers-build.log"
fi

if want image; then
	log "стадия image: rootfs.ubi"
	for f in jarvisd ecapa.bin helpers/jarvis-vqe helpers/capsula-bio helpers/capsula-face helpers/capsula-keys helpers/capsula-aac-relay; do
		[ -f "$OUT/$f" ] || die "нет $OUT/$f — сначала стадии ecapa helpers jarvisd"
	done
	[ -f "$DL/author/$AUTHOR_ROOTFS" ] || die "нет образа автора — сначала стадия fetch"
	mkdir -p "$BUILD/in/helpers" "$BUILD/in/station" "$BUILD/in/plugins"
	cp "$DL/author/$AUTHOR_ROOTFS" "$BUILD/in/author_rootfs.ubi"
	cp "$HERE/vendor/stock/opt-stock-44.90.tar.xz" "$BUILD/in/stock.tar.xz"
	for f in jarvis-vqe capsula-bio capsula-face capsula-keys capsula-aac-relay; do
		cp "$OUT/helpers/$f" "$BUILD/in/helpers/$f"
	done
	cp "$OUT/jarvisd" "$BUILD/in/jarvisd"
	cp "$OUT/ecapa.bin" "$BUILD/in/ecapa.bin"
	unzip -q -o "$DL/station.zip" 'wake.bin' 'oww.bin' 'wake_oww.bin' 'spotcmd' -d "$BUILD/in/station"
	rm -f "$BUILD/in/plugins/"*.zip
	cp "$DL/plugins/"*.zip "$BUILD/in/plugins/"
	( docker build ${DOCKER_BUILD_ARGS:-} -t capsula-kit-image -f "$HERE/tools/image.Dockerfile" "$HERE/tools" ) > "$BUILD/image-container.log" 2>&1 \
		|| { tail -n 30 "$BUILD/image-container.log"; exit 1; }
	( docker run --rm -v "$HERE:/repo:ro" -v "$BUILD/in:/in:ro" -v "$OUT:/out" -e INSTALLED_AT="$INSTALLED_AT" \
		capsula-kit-image sh /repo/tools/make-image.sh ) > "$BUILD/image.log" 2>&1 \
		|| { tail -n 60 "$BUILD/image.log"; exit 1; }
	grep -E '^(===|ОШИБКА|дерево|геометрия|готово|образ:|  [a-z_]+:)' "$BUILD/image.log" || true
	log "проверка содержимого образа в chroot (та же архитектура, что у колонки)"
	( docker run --rm -v "$HERE:/repo:ro" -v "$OUT:/out" capsula-kit-image sh /repo/tools/chroot-test.sh /out/rootfs.ubi ) > "$BUILD/chroot-test.log" 2>&1 \
		|| { tail -n 40 "$BUILD/chroot-test.log"; exit 1; }
	grep -E '^(   |---|OK:|ОШИБКА)' "$BUILD/chroot-test.log" | tail -n 24
	for f in fstree.txt BUILD-INFO.txt SHA256SUMS.txt; do
		[ -f "$OUT/$f" ] && log "$f готов" || true
	done
fi

log "готово: $OUT"

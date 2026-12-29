#!/bin/sh
# SPDX-License-Identifier: MIT
# Скачивает всё, что сборка берёт снаружи, и сверяет sha256. Повторный запуск качает только
# недостающее. Результат — в каталоге кэша (по умолчанию build/dl).
#   tools/fetch.sh [каталог]
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/kit/versions.conf"
DL="${1:-$HERE/build/dl}"
mkdir -p "$DL" "$DL/plugins"

if command -v sha256sum >/dev/null 2>&1; then
	sha256_of() { sha256sum "$1" | cut -d' ' -f1; }
else
	sha256_of() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

# get "URL1 URL2 …" файл sha256 — источники по очереди, пока один не ответит; сумма обязательна
get() {
	urls="$1" file="$2" sum="$3"
	if [ -f "$DL/$file" ] && [ "$(sha256_of "$DL/$file")" = "$sum" ]; then
		echo "есть   $file"
		return
	fi
	for url in $urls; do
		echo "качаю  $file <- $url"
		rm -f "$DL/$file.part"
		if ! curl -fsSL --retry 2 --retry-delay 3 --connect-timeout 20 --max-time 900 -o "$DL/$file.part" "$url"; then
			echo "       источник не ответил: $url"
			rm -f "$DL/$file.part"
			continue
		fi
		got=$(sha256_of "$DL/$file.part")
		if [ "$got" != "$sum" ]; then
			echo "       sha256 не сошлся: $url (ожидался $sum, получен $got)"
			rm -f "$DL/$file.part"
			continue
		fi
		mv "$DL/$file.part" "$DL/$file"
		return
	done
	echo "ОШИБКА: $file не получен ни с одного источника" >&2
	exit 1
}

# Alpine-порт автора: ядро, dtb, корневая файловая система
mkdir -p "$DL/author"
get "$AUTHOR_BASE$AUTHOR_KERNEL $AUTHOR_MIRROR/$AUTHOR_KERNEL" author/"$AUTHOR_KERNEL" "$AUTHOR_KERNEL_SHA256"
get "$AUTHOR_BASE$AUTHOR_DTB $AUTHOR_MIRROR/$AUTHOR_DTB" author/"$AUTHOR_DTB" "$AUTHOR_DTB_SHA256"
get "$AUTHOR_BASE$AUTHOR_ROOTFS $AUTHOR_MIRROR/$AUTHOR_ROOTFS" author/"$AUTHOR_ROOTFS" "$AUTHOR_ROOTFS_SHA256"

# Официальный релиз YaJarvis: модели слова активации и spotcmd
get "$STATION_URL" station.zip "$STATION_SHA256"

# Модель биометрии голоса (ONNX, из неё сборка делает ecapa.bin)
mkdir -p "$DL/ecapa"
get "$ECAPA_ONNX_URL" ecapa/model.onnx "$ECAPA_SHA256"

# Плагины (kit/plugins.list: репозиторий тег архив sha256)
grep -v '^#' "$HERE/kit/plugins.list" | grep -v '^[[:space:]]*$' | while read -r repo tag asset sum; do
	[ -n "$sum" ] || { echo "ОШИБКА: в kit/plugins.list нет sha256 для $repo" >&2; exit 1; }
	get "https://github.com/$repo/releases/download/$tag/$asset" "plugins/$(echo "$repo" | tr '/' '_')-$asset" "$sum"
done

echo "готово: $DL"

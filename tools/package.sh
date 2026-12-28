#!/bin/sh
# SPDX-License-Identifier: MIT
# Упаковывает готовый комплект (zip для macOS + sha256): то, что скачает человек.
#   tools/package.sh КАТАЛОГ_УСТАНОВЩИКА_НА_ВЫХОД ВЕРСИЯ ОБРАЗ.ubi ЯДРО dtb capsula-flash capsula-jb
# Внутри архива: install.command, macos/install.sh, README.md, bin/, fw/, kit/VERSION, SHA256SUMS.txt.
set -eu
OUT="$1"; VER="$2"; UBI="$3"; KERNEL="$4"; DTB="$5"; FLASH="$6"; JB="$7"
HERE=$(cd "$(dirname "$0")/.." && pwd)
if command -v sha256sum >/dev/null 2>&1; then
	sha256sum_of() { sha256sum "$1"; }
else
	sha256sum_of() { shasum -a 256 "$1"; }
fi
NAME="capsula-mini-jarvis-$VER"
STAGE="$(mktemp -d)"
mkdir -p "$STAGE/$NAME/macos" "$STAGE/$NAME/bin" "$STAGE/$NAME/fw" "$STAGE/$NAME/kit"
cp "$HERE/macos/install.sh" "$STAGE/$NAME/macos/install.sh"
cp "$HERE/macos/install.command" "$STAGE/$NAME/install.command"
chmod 755 "$STAGE/$NAME/install.command" "$STAGE/$NAME/macos/install.sh"
for f in README.md LICENSE THIRD_PARTY_NOTICES.md; do [ -f "$HERE/$f" ] && cp "$HERE/$f" "$STAGE/$NAME/"; done
printf '%s\n' "$VER" > "$STAGE/$NAME/kit/VERSION"
cp "$FLASH" "$STAGE/$NAME/bin/capsula-flash"
cp "$JB" "$STAGE/$NAME/bin/capsula-jb"
chmod 755 "$STAGE/$NAME/bin/"*
cp "$KERNEL" "$STAGE/$NAME/fw/Image"
cp "$DTB" "$STAGE/$NAME/fw/vk-mini-a113x.dtb"
cp "$UBI" "$STAGE/$NAME/fw/rootfs.ubi"
# выходной каталог — абсолютный путь: zip запускается из другого каталога
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
( cd "$STAGE/$NAME" && find . -type f ! -name SHA256SUMS.txt | LC_ALL=C sort | while read -r f; do sha256sum_of "$f"; done > SHA256SUMS.txt )
( cd "$STAGE" && rm -f "$OUT/capsula-mini-jarvis_$VER-macos.zip" && zip -q -r -X "$OUT/capsula-mini-jarvis_$VER-macos.zip" "$NAME" )
( cd "$OUT" && sha256sum_of "capsula-mini-jarvis_$VER-macos.zip" > "capsula-mini-jarvis_$VER-macos.zip.sha256" )
rm -rf "$STAGE"
echo "готово: $OUT/capsula-mini-jarvis_$VER-macos.zip ($(du -h "$OUT/capsula-mini-jarvis_$VER-macos.zip" | cut -f1))"

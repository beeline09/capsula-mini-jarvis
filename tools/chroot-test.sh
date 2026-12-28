#!/bin/sh
# SPDX-License-Identifier: MIT
# Внутри контейнера capsula-kit-image (Alpine 3.24 arm64, root): распаковывает собранный
# rootfs.ubi и прогоняет проверки содержимого в chroot (tools/rootfs-test.sh) — та же
# архитектура, что у колонки, бинарники исполняются по-настоящему. Ядра здесь нет —
# монтирование проверяет tools/mount-test.sh в конвейере.
#   chroot-test.sh /out/rootfs.ubi
set -eu
IMG="$1"
W=/work/chroot-test
rm -rf "$W"; mkdir -p "$W"
ubireader_extract_files -k -x -o "$W" "$IMG" >/dev/null
R=$(ls -d "$W"/*/rootfs | head -n 1)
echo "распаковано: $(basename "$(dirname "$R")")"
SUDO= sh /repo/tools/rootfs-test.sh "$R"
echo "OK: содержимое образа проходит проверки (chroot)"

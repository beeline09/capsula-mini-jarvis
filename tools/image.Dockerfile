# SPDX-License-Identifier: MIT
# Образ для сборки rootfs.ubi комплекта: Alpine 3.24 aarch64 с mtd-utils (mkfs.ubifs с zstd,
# ubinize, ubinfo) и ubi_reader (распаковка образа автора и обратная проверка нашего).
# Запуск — tools/make-image.sh, смонтированный из репозитория.
FROM alpine:3.24
RUN apk add --no-cache mtd-utils python3 py3-pip unzip tar xz libcap && \
	pip install --no-cache-dir --break-system-packages ubi_reader && \
	mkfs.ubifs --help 2>&1 | grep -q zstd

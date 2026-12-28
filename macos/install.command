#!/bin/bash
# SPDX-License-Identifier: MIT
# Двойной щелчок по этому файлу открывает Terminal и запускает установщик.
# Если macOS не даёт открыть: правый щелчок → «Открыть», либо в Terminal:
#   bash "<папка комплекта>/macos/install.sh"
cd "$(dirname "$0")" || exit 1
exec bash macos/install.sh

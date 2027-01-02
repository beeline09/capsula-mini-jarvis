# Сторонние компоненты комплекта

Комплект «Jarvis для VK Capsula Mini» собирает вместе чужие работы. Здесь — что именно и на
каких условиях. Собственные исходники комплекта (`src/`, `flasher/`, `tools/`, `kit/`,
`macos/`) — MIT License (см. LICENSE), в файлах стоит SPDX-идентификатор MIT.

## Alpine-порт для VK Capsula Mini (A113X)

Автор порта — comp18man (debianlive.ru). Из его образов (`fw_alpine`: `Image`,
`vk-mini-a113x.dtb`, `alpine3.24.1_rootfs.ubi`) комплект берёт ядро, dtb и корневую файловую
систему целиком, накладывая сверху свои файлы. Условия распространения — на стороне автора
порта; статья и файлы: https://debianlive.ru/2026/08/vk-mini-legacy-amlogic-a113x-часть-1-ставим-alpine-со-свежим-майнлайн/
Файлообменник автора бывает недоступен, поэтому неизменённые копии трёх файлов (те же sha256)
лежат в релизе-зеркале `vendor-alpine-port` этого репозитория.
Исходники ядра: https://github.com/comp18man/vk-capsula-mini-a113x-linux

## Alpine Linux 3.24

Пакеты базовой системы и `lame-libs` (LGPL-2.1-or-later, кодировщик MP3 Lame) —
https://alpinelinux.org, each package under its own license (MIT для базовых утилит busybox и
т. п., LGPL для библиотек).

## YaJarvis

Ядро `jarvisd` и `jarvis-vqe` собираются из исходников официального релиза YaJarvis
(MIT License, © 2026 newfpv) — ревизия `JARVIS_REV` в `kit/versions.conf` (тег v0.11.10),
без патчей. Поддержка Capsula Mini (вход микрофона через FIFO, шкала движка биометрии,
возобновление потока — PR #397, #398, #400) входит в сам YaJarvis начиная с 0.11.10.
Модели слова активации (`wake.bin`, `oww.bin`, `wake_oww.bin`) и `spotcmd` взяты из того же
официального релиза без изменений.
https://github.com/newfpv/YaJarvis

## Плагины Jarvis (подробности — `kit/plugins.list`, версии закреплены хешами)

| Плагин | Репозиторий | Лицензия |
|---|---|---|
| Маруся | beeline09/yajarvis-marusa | MIT |
| Радио | Shexovtsoff/yajarvis-plugin-radio | MIT |
| Погода, Обучение слова, Яндекс Музыка, Home Assistant, Быстрые фразы (Vosk) | newfpv (репозитории автора YaJarvis) | MIT |
| Edge TTS | ahegaocore/yajarvis-edge-tts | MIT |
| Включить компьютер · WoL | mellypit999/yajarvis-wake-pc | MIT |
| Поиск в интернете | Moby812/yajarvis-internet-search | лицензия в репозитории не указана |

## Стоковая прошивка VK Capsula Mini 44.90 (`vendor/stock/opt-stock-44.90.tar.xz`)

Для штатной обработки микрофона (формирователь диаграммы и эхоподавление `libathena`,
glibc-версия libasound с плагинами, стоковый `arecord`, конфигурация ALSA) нужны бинарники
фирменной прошивки ВК; в свободном виде их нет. Набор извлечён из системного раздела
фирменной прошивки 44.90 (`tools`: команда `extract-stock` прошивальщика; перечень и хеши —
`vendor/stock/opt-stock-44.90.MANIFEST.txt`). Это binaries прошивки VK; входящие в них
открытые библиотеки: glibc (LGPL-2.1-or-later), alsa-lib (LGPL-2.1-or-later), alsa-utils
(GPL-2.0-or-later), speexdsp (BSD-3-Clause), fftw3 (GPL-2.0-or-later), libsamplerate
(BSD-2-Clause в свежих версиях; GPL-2.0-or-later в старых), `libathena.so` —
проприетарный компонент VK.

## capsula-aac-relay: fdk-aac и Lame

Перекодировщик AAC/AAC+ → MP3 (`src/capsula-aac-relay`) statically links fdk-aac 2.0.2
(источники в `vendor/` того каталога; лицензия Software Intellectual Property Technical Data
Notice — не совместима с GPL) и динамически использует `lame-libs` (LGPL-2.1) из Alpine.
Сам перекодировщик — MIT, как и весь комплект.

## Модель биометрии голоса

ECAPA-TDNN, SpeechBrain (Apache License 2.0), обучена на VoxCeleb; экспорт в ONNX —
`vedk00/ecapa-voxceleb-speaker-embedding-onnx` (Apache License 2.0). Из ONNX сборка делает
собственный формат `ecapa.bin` (`src/capsula-bio/export_ecapa.py`).
https://huggingface.co/vedk00/ecapa-voxceleb-speaker-embedding-onnx

## Прошивальщик

`capsula-flash` построен на крейте `amlogic` проекта LibreCapsula capsula-jb (MIT License,
© 2026 LibreCapsula contributors); `capsula-jb` для бэкапа собирается из того же проекта.
https://github.com/LibreCapsula/capsula-jb

## Инструменты сборки

mtd-utils (`mkfs.ubifs`, `ubinize`), ubi_reader (GPL-2.0 / Python), Docker-образы node,
rust, python, alpine — только на этапе сборки, в готовый комплект не входят.

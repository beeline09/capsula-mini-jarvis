#!/bin/sh
# SPDX-License-Identifier: MIT
# Внутри контейнера tools/helpers.Dockerfile: собирает помощники комплекта — статические aarch64 musl.
#   /repo  — этот репозиторий (только чтение)
#   /yj    — исходники YaJarvis официального релиза (тег JARVIS_REV) — для jarvis-vqe
#   /in    — ecapa.bin и эталон (выход export_ecapa.py), могут отсутствовать
#   /out/helpers — результат: capsula-keys, capsula-face, capsula-aac-relay, capsula-bio, jarvis-vqe
set -eu
W=/work
mkdir -p "$W" /out/helpers
cd "$W"

echo "== capsula-keys (фильтр кнопок)"
gcc -O2 -Wall -static -o /out/helpers/capsula-keys /repo/src/capsula-keys/capsula-keys.c
strip /out/helpers/capsula-keys

echo "== capsula-face (кольцо и дисплей) + стенд без железа"
gcc -O2 -Wall -Wextra -static -o /out/helpers/capsula-face \
	/repo/src/capsula-face/capsula-face.c /repo/src/capsula-face/stock_anim.c -lpthread -lm
strip /out/helpers/capsula-face
sh /repo/src/capsula-face/test/run.sh /out/helpers/capsula-face | tail -n 4

echo "== capsula-aac-relay (перекодировщик AAC/AAC+ → MP3)"
gcc -O2 -Wall -isystem /opt/fdk/include -o /out/helpers/capsula-aac-relay \
	/repo/src/capsula-aac-relay/capsula-aac-relay.c /opt/fdk/lib/libfdk-aac.a -lmp3lame -lpthread -lstdc++ -lm
strip /out/helpers/capsula-aac-relay

echo "== capsula-bio (распознавание голоса, ECAPA-TDNN)"
gcc -O3 -march=armv8-a -ftree-vectorize -Wall -Wextra -static -o /out/helpers/capsula-bio \
	/repo/src/capsula-bio/capsula-bio.c /repo/src/capsula-bio/bio_model.c -lm -lpthread
strip /out/helpers/capsula-bio
if [ -f /in/ecapa.bin ]; then
	if [ -f /in/golden_tensors.bin ]; then
		for t in 1 3 4; do
			/out/helpers/capsula-bio --test /in/golden_tensors.bin --model /in/ecapa.bin --threads "$t"
		done
	else
		/out/helpers/capsula-bio --selftest --model /in/ecapa.bin --threads 3
	fi
	/out/helpers/capsula-bio --thresholds
fi

echo "== jarvis-vqe (вход микрофона через FIFO; исходники официального релиза)"
grep -q '"--input-fifo"' /yj/station/jarvis_vqe.c || { echo "в jarvis_vqe.c нет --input-fifo — не та ревизия" >&2; exit 1; }
gcc -O2 -Wall -static -o /out/helpers/jarvis-vqe /yj/station/jarvis_vqe.c -ldl -lm
strip /out/helpers/jarvis-vqe
# тест FIFO из репозитория YaJarvis (компилирует свою копию и гоняет её на синтетическом сигнале);
# он считает отсчёты за фиксированные секунды, а jarvis-vqe при уходе писателя спит 10 мс —
# в контейнере на общей машине случается недобор (амплитуды при этом верные), даём три попытки
ok=1
for attempt in 1 2 3; do
	if CC=cc sh /yj/station/tests/vqe-fifo.sh > "$W/vqe-fifo.log" 2>&1; then ok=0; break; fi
	echo "попытка $attempt теста vqe-fifo не удалась:"; tail -n 3 "$W/vqe-fifo.log"
done
tail -n 3 "$W/vqe-fifo.log"
[ $ok = 0 ] || { echo "тест vqe-fifo не прошёл трижды" >&2; exit 1; }

echo
ls -la /out/helpers
for f in /out/helpers/*; do printf '%s  %s\n' "$(sha256sum "$f" | cut -d' ' -f1)" "$(basename "$f")"; done

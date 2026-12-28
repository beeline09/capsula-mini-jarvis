#!/bin/sh
# Стенд без железа для capsula-face: фейковый sysfs, «кольцо» — файл, кнопки — FIFO.
# Запускается внутри capsula-musl-builder: sh test/run.sh ./out/capsula-face
set -u
BIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
HERE="$(cd "$(dirname "$0")" && pwd)"
T="$(mktemp -d)"
gcc -O2 -o "$T/frames" "$HERE/frames.c"

checks=0
fails=0
ok() { echo "  ok   $*"; }
fail() { echo "  FAIL $*"; fails=$((fails + 1)); }
expect() {		# название, фактическое, ожидаемое
	checks=$((checks + 1))
	if [ "$2" = "$3" ]; then ok "$1: $2"; else fail "$1: получено «$2», ожидалось «$3»"; fi
}
expect_one_of() {	# название, фактическое, варианты через |
	checks=$((checks + 1))
	case "|$3|" in
	*"|$2|"*) ok "$1: $2" ;;
	*) fail "$1: получено «$2», ожидалось одно из «$3»" ;;
	esac
}
expect_match() {	# название, фактическое, шаблон case
	checks=$((checks + 1))
	case "$2" in
	$3) ok "$1: $2" ;;
	*) fail "$1: получено «$2», ожидался шаблон $3" ;;
	esac
}

D="$T/sys/bus/platform/devices/display-0"
C="$T/sys/class/leds"
L="$T/sys/bus/iio/devices/iio:device0"
mkdir -p "$D/linedisp.0" "$C/clock:colon:top" "$C/clock:colon:bottom" "$L" "$T/dev/input"
: > "$D/linedisp.0/message"
# таблица сегментов: 128 одинаковых масок «8»
i=0
while [ $i -lt 128 ]; do printf '\077'; i=$((i + 1)); done > "$D/linedisp.0/map_seg7"
echo 255 > "$D/brightness"
for l in top bottom; do
	echo 0 > "$C/clock:colon:$l/brightness"
	echo none > "$C/clock:colon:$l/trigger"
done
echo bh1730 > "$L/name"
echo "0.000000" > "$L/in_illuminance_input"
cat > "$T/amixer" <<'EOF'
#!/bin/sh
echo "Simple mixer control 'Master',0"
echo "  Mono: 35 [14%] [-92.00dB] Playback [on]"
EOF
chmod +x "$T/amixer"
mkfifo "$T/dev/input/keys" "$T/in"

mkdir -p "$T/data"
echo 0 > "$T/data/mic-muted"		# микрофон включён; состояние выключенного проверяется в конце
export CAPSULA_FACE_SYS="$T" CAPSULA_FACE_SPI="$T/ring.bin" CAPSULA_FACE_INPUT="$T/dev/input/keys" CAPSULA_FACE_AMIXER="$T/amixer"
export CAPSULA_FACE_DATA="$T/data"

replies() { "$T/frames" < "$T/replies.bin" 2>/dev/null; }
asked() {		# сколько раз плагин спросил ядро о плеере
	replies | grep -c '"method":"music.spectrum"'
}
wait_ask() {		# дождаться вопроса номер $1 (с нуля); молча — не дождался
	i=0
	while [ "$(asked)" -le "$1" ] && [ $i -lt 80 ]; do sleep 0.05; i=$((i + 1)); done
	[ "$(asked)" -gt "$1" ]
}
answer() {		# № вопроса, playing, title, source — ответ ядра (music.spectrum)
	frame "{\"id\":$((RPC + $1)),\"result\":{\"available\":false,\"playing\":$2,\"track\":{\"playing\":$2,\"title\":\"$3\",\"source\":\"$4\"}}}" >&3
}
RPC=1073741824		# с этого номера плагин нумерует свои запросы
grew() {		# название, было, стало: кольцо писало кадры
	checks=$((checks + 1))
	if [ "$3" -gt "$2" ]; then ok "$1 ($2 → $3 байт)"; else fail "$1: кольцо не писалось ($2 → $3)"; fi
}
frame() {		# кадр протокола: u32le длина + JSON
	n=$(printf '%s' "$1" | wc -c)
	printf "\\$(printf '%03o' $((n & 255)))\\$(printf '%03o' $(((n >> 8) & 255)))\\$(printf '%03o' $(((n >> 16) & 255)))\\$(printf '%03o' $(((n >> 24) & 255)))"
	printf '%s' "$1"
}
msg() { tr '\001\002\003\004' 'ABCD' < "$D/linedisp.0/message" | tr ' ' '_'; }
map4() { dd if="$D/linedisp.0/map_seg7" bs=1 skip=1 count=4 2>/dev/null | od -An -tx1 | tr -d ' \n'; }
colon() { echo "$(cat "$C/clock:colon:top/brightness")/$(cat "$C/clock:colon:bottom/brightness")"; }
ringsize() { wc -c < "$T/ring.bin" 2>/dev/null || echo 0; }
KEYEV() {		# код клавиши, десятичный → нажатие (struct input_event, 24 байта; code — u16le)
	printf '\\%03o\\%03o' $(($1 & 255)) $((($1 >> 8) & 255))
}
KEYPRESS() {	# касание: нажатие, 150 мс, отпускание
	printf "$KEYHDR$(KEYEV "$1")\001\000\000\000" >&4
	sleep 0.15
	printf "$KEYHDR$(KEYEV "$1")\0\0\0\0" >&4
}
KEYHDR='\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\001\000'
trace() {		# N раз по 0.25 с: ждать и (с DEBUG=1) следить за дисплеем
	i=0
	while [ $i -lt "$1" ]; do
		i=$((i + 1))
		sleep 0.25
		[ "${DEBUG:-}" ] && echo "    t=$((i * 25)) мс: msg=[$(msg)] map=$(map4) colon=$(colon) ring=$(ringsize)"
	done
	return 0
}

echo "== протокол и состояния"
"$BIN" < "$T/in" > "$T/replies.bin" 2> "$T/log" &
PLUGIN=$!
exec 3> "$T/in"			# откроется, когда плагин начнёт читать stdin
exec 4> "$T/dev/input/keys"		# и когда его поток кнопок откроет площадку

frame '{"id":1,"method":"init","params":{"api":2,"info":{},"settings":{}}}' >&3
sleep 2.7			# приветствие кольца (2.3 с) закончилось
expect_match "приветствие закончилось, часы" "$(msg)" '[0-9 _][0-9][0-9][0-9]'

frame '{"id":2,"method":"event","params":{"type":"dialog.listening","source":"слово","ts":"t","profile":"p","engine":"classic"}}' >&3
sleep 0.6
expect_one_of "слушает: круглые глаза" "$(map4)" "005c5c00"
expect "слушает: нос" "$(colon)" "0/40"
r1=$(ringsize)
sleep 1.1
r2=$(ringsize)
checks=$((checks + 1))
if [ "$r2" -gt "$r1" ]; then ok "слушает: кольцо анимируется ($r1 → $r2 байт)"; else fail "слушает: кольцо стоит ($r1 → $r2)"; fi

frame '{"id":3,"method":"event","params":{"type":"dialog.thinking"}}' >&3
sleep 0.4
expect_one_of "думает: глаза косят" "$(map4)" "005c4000|00405c00"

frame '{"id":4,"method":"event","params":{"type":"dialog.speaking_start"}}' >&3
sleep 0.3
expect_one_of "отвечает: глаза" "$(map4)" "003f3f00|005c5c00"

frame '{"id":5,"method":"event","params":{"type":"dialog.speaking_end","interrupted":false}}' >&3
sleep 0.3
expect_one_of "после ответа: думает" "$(map4)" "005c4000|00405c00"

frame '{"id":6,"method":"event","params":{"type":"dialog.ended","reason":"stop"}}' >&3
sleep 0.5
expect_match "разговор закончен, часы" "$(msg)" '[0-9 _][0-9][0-9][0-9]'
expect "часы: двоеточие" "$(colon)" "40/40"
expect "темно: ночная яркость" "$(cat "$D/brightness")" "40"

echo "== кнопки"
KEYPRESS 115	# KEY_VOLUMEUP
trace 2
expect "громкость: число" "$(msg)" "__14"
expect "громкость: двоеточие погашено" "$(colon)" "0/0"
trace 8
expect_match "уровень ушёл, снова часы" "$(msg)" '[0-9 _][0-9][0-9][0-9]'

KEYPRESS 582	# KEY_VOICECOMMAND — «Алиса»
sleep 0.2
expect "касание «Алисы»: подмигивание" "$(map4)" "00234000"
expect "касание «Алисы»: кольцо не зажигается" "$(tail -c 400 "$T/ring.bin" | od -An -tx1 -v | tr -d ' \n' | sed 's/88//g; s/00//g' | wc -c | tr -d ' ')" "0"
sleep 0.7
expect_match "после касания снова часы" "$(msg)" '[0-9 _][0-9][0-9][0-9]'

KEYPRESS 148	# KEY_PROG1 — свободный канал контроллера
sleep 0.3
expect_match "чужой канал без реакции: часы" "$(msg)" '[0-9 _][0-9][0-9][0-9]'

echo "== настройки и панель"
frame '{"id":7,"method":"configure","params":{"clock":false,"ring":70}}' >&3
sleep 0.5
expect "clock=false: лицо в покое" "$(map4)" "00232300"
expect "лицо: нос" "$(colon)" "0/40"

frame '{"id":8,"method":"panel.action","params":{"action":"speak","step":"","value":""}}' >&3
sleep 0.3
expect_one_of "действие панели: показать «отвечает»" "$(map4)" "003f3f00|005c5c00"

frame '{"id":9,"method":"panel.action","params":{"action":"volume"}}' >&3
sleep 0.3
expect "действие панели: громкость 60" "$(msg)" "__60"
sleep 4
expect "действие кончилось" "$(map4)" "00232300"

echo "== плеер (music.spectrum)"
wait_ask 0 || fail "плагин не спросил ядро о плеере"
r=$(ringsize)
answer 0 false "" youtube		# первый снимок только запоминается
sleep 0.3
expect "первый снимок: без реакции" "$(ringsize)" "$r"
wait_ask 1 && answer 1 true "" youtube	# музыка заиграла — реакция «запуск»
sleep 0.5
grew "запуск: кольцо сыграло" "$r" "$(ringsize)"
expect "реакция плеера не трогает дисплей" "$(map4)" "00232300"
sleep 2				# «запуск» (1.44 с) закончился, кольцо темно
r=$(ringsize)
wait_ask 2 && answer 2 true "A — 1" youtube	# название пришло в первый раз — не смена трека
sleep 0.6
expect "первое название: без реакции" "$(ringsize)" "$r"
wait_ask 3 && answer 3 true "A — 2" youtube	# следующий трек
sleep 0.5
grew "смена трека: кольцо сыграло" "$r" "$(ringsize)"
sleep 1.6				# «следующий» (1.44 с) закончился

frame '{"id":20,"method":"event","params":{"type":"dialog.listening"}}' >&3
sleep 0.2
wait_ask 4 && answer 4 false "A — 2" youtube	# Джарвис поставил музыку на паузу ради ответа
sleep 0.4
frame '{"id":21,"method":"event","params":{"type":"dialog.ended","reason":"stop"}}' >&3
sleep 0.4				# кольцо погасло
r=$(ringsize)
wait_ask 5 && answer 5 true "A — 2" youtube	# …и вернул её: кольцо молчит
sleep 0.6
expect "пауза ради ответа и возврат: без реакции" "$(ringsize)" "$r"

wait_ask 6 && answer 6 false "A — 2" youtube	# настоящая пауза в покое
sleep 0.5
grew "пауза: кольцо сыграло" "$r" "$(ringsize)"
sleep 2.2				# «пауза» (1.44 с) закончилась; две реакции подряд не показывают (2.5 с)
r=$(ringsize)
wait_ask 7 && answer 7 true "A — 2" youtube	# снова запустили
sleep 0.5
grew "снова запуск: кольцо сыграло" "$r" "$(ringsize)"
sleep 1.6
r=$(ringsize)

wait_ask 8 && answer 8 true "Радио Ваня — Песня 1" radio	# стали играть радио: смена источника — без реакции
sleep 0.5
expect "смена источника: без реакции" "$(ringsize)" "$r"
wait_ask 9 && answer 9 true "Радио Ваня — Песня 2" radio	# в радио сменилась песня — кольцо молчит
sleep 0.5
expect "новая песня на радио: без реакции" "$(ringsize)" "$r"
wait_ask 10 && answer 10 true "DFM — Песня 1" radio		# сменилась станция
sleep 0.5
grew "смена станции: кольцо сыграло" "$r" "$(ringsize)"
sleep 1.6

echo "120.000000" > "$L/in_illuminance_input"
sleep 5
expect "светло: дневная яркость" "$(cat "$D/brightness")" "255"
expect "двоеточие за дисплеем" "$(colon)" "0/255"
echo "0.000000" > "$L/in_illuminance_input"
sleep 5
expect "темно: ночная яркость" "$(cat "$D/brightness")" "40"
expect "двоеточие за дисплеем" "$(colon)" "0/40"

echo "== завершение"
frame '{"id":10,"method":"panel.action","params":{"action":"nope"}}' >&3
frame '{"id":11,"method":"shutdown","params":null}' >&3
wait $PLUGIN
expect "код выхода" "$?" "0"
exec 3>&- 4>&-
expect "при уходе пустой экран (clock=false)" "$(msg)" "____"

"$T/frames" < "$T/replies.bin" > "$T/replies.txt"
expect "ответ на init" "$(sed -n 1p "$T/replies.txt")" '{"id":1,"result":{"api":2,"tools":[]}}'
expect "ответов столько же, сколько запросов" "$(grep -c '"result"' "$T/replies.txt")" "12"
expect "ответ на неизвестное действие" "$(grep -c '"error":"Неизвестное действие"' "$T/replies.txt")" "1"
expect "ответ на действие панели" "$(grep -c '"message":"Четыре секунды показываю: speak"' "$T/replies.txt")" "1"
checks=$((checks + 1))
if [ "$(grep -c '"method":"music.spectrum"' "$T/replies.txt")" -ge 10 ]; then ok "ядро спрошено о плеере: $(grep -c '"method":"music.spectrum"' "$T/replies.txt") раз"; else fail "ядро спрошено о плеере только $(grep -c '"method":"music.spectrum"' "$T/replies.txt") раз"; fi
expect "журнал: находки и первый ответ о плеере, без ошибок" "$(wc -l < "$T/log" | tr -d ' ')" "3"
expect "в журнале первый ответ ядра о плеере" "$(sed -n 3p "$T/log" | cut -c1-57)" 'capsula-face: music.spectrum: {"playing":false,"title":""'

echo "== демо и сигнал"
rm -f "$T/ring.bin"
"$BIN" --demo volume45 1 > /dev/null 2>&1 &
sleep 0.4
expect "демо: громкость 45" "$(msg)" "__45"
wait
r3=$(ringsize)
checks=$((checks + 1))
if [ "$r3" -gt 100 ]; then ok "демо: кольцо писалось ($r3 байт)"; else fail "демо: кольцо не писалось ($r3)"; fi

"$BIN" --demo speak 30 > /dev/null 2>&1 &
P=$!
sleep 0.4
kill -TERM $P
wait $P
expect "SIGTERM: тихий выход" "$?" "0"
expect_match "после сигнала: часы" "$(msg)" '[0-9 _][0-9][0-9][0-9]'

echo "== микрофон выключен (кольцо как в Марусе)"
rm -f "$T/ring.bin"
mkfifo "$T/in2"
"$BIN" < "$T/in2" > /dev/null 2> "$T/log2" &
P=$!
exec 5> "$T/in2"
frame '{"id":1,"method":"init","params":{"api":2,"info":{},"settings":{}}}' >&5
sleep 2.7			# приветствие закончилось, микрофон включён — кольцо темно
r0=$(ringsize)
sleep 0.5
expect "включён: кольцо темно" "$(ringsize)" "$r0"
echo 1 > "$T/data/mic-muted"
trace 2				# 0,5 с: файл прочитан, mic_off начала играть
r1=$(ringsize)
checks=$((checks + 1))
if [ "$r1" -gt "$((r0 + 200))" ]; then ok "выключен: играется mic_off ($r0 → $r1 байт)"; else fail "выключен: кольцо не писалось ($r0 → $r1)"; fi
sleep 1.5			# анимация (1,4 с) кончилась — остался статичный сегмент
r2=$(ringsize)
sleep 1
r3=$(ringsize)
checks=$((checks + 1))
if [ "$r3" -le "$((r2 + 40))" ]; then ok "сегмент статичен: кольцо не перезаписывается ($r2 → $r3)"; else fail "сегмент перезаписывается каждый кадр ($r2 → $r3)"; fi
expect "журнал: выключен" "$(grep -c "микрофон выключен: кольцо показывает красный сегмент" "$T/log2")" "1"
echo 0 > "$T/data/mic-muted"
sleep 0.6
r4=$(ringsize)
checks=$((checks + 1))
if [ "$r4" -gt "$((r3 + 200))" ]; then ok "включён: играется mic_on ($r3 → $r4 байт)"; else fail "включён: кольцо не писалось ($r3 → $r4)"; fi
sleep 1.6
r5=$(ringsize)
sleep 0.5
expect "включён: mic_on доиграла, кольцо больше не пишется" "$(ringsize)" "$r5"
expect "журнал: включён" "$(grep -c "микрофон включён: кольцо гасит сегмент" "$T/log2")" "1"
frame '{"id":2,"method":"shutdown","params":null}' >&5
wait $P
expect "код выхода" "$?" "0"
exec 5>&-

echo "== микрофон выключен до старта плагина"
rm -f "$T/ring.bin"
echo 1 > "$T/data/mic-muted"
mkfifo "$T/in3"
"$BIN" < "$T/in3" > /dev/null 2> "$T/log3" &
P=$!
exec 5> "$T/in3"
frame '{"id":1,"method":"init","params":{"api":2,"info":{},"settings":{}}}' >&5
sleep 3
r1=$(ringsize)
sleep 0.6
r2=$(ringsize)
checks=$((checks + 1))
if [ "$r1" -gt 100 ] && [ "$r2" -le "$((r1 + 40))" ]; then ok "сегмент горит сразу и статичен ($r1 байт)"; else fail "нет статичного сегмента ($r1 → $r2)"; fi
expect "журнал: только находки, смена не играла" "$(wc -l < "$T/log3" | tr -d ' ')" "2"
frame '{"id":2,"method":"shutdown","params":null}' >&5
wait $P
exec 5>&-

echo
echo "итог: $((checks - fails)) из $checks"
rm -rf "$T"
[ $fails -eq 0 ]

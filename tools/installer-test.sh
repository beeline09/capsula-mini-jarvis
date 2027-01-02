#!/bin/bash
# SPDX-License-Identifier: MIT
# Настоящий прогон установщика — без железа, но в РЕАЛЬНОМ режиме (не --dry-run):
# вместо capsula-jb и capsula-flash стоят заглушки, повторяющие их контракт:
#   capsula-jb backup  — пишет backup/<серийник>/ в ТЕКУЩИЙ каталог (относительный путь!)
#   capsula-flash      — принимает --image/--dtb/--ubi/--backup,.check-backup
# Такой прогон ловит то, чего не видит ни dry-run (шаг бэкапа пропущен), ни заглушка
# «echo jb»: неверный рабочий каталог, неверные имена файлов, забытый аргумент.
#   tools/installer-test.sh
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
fail() { echo "ОШИБКА: $*" >&2; sed 's/\x1b\[[0-9;]*m//g' "$D"/dl/*/install-log.txt 2>/dev/null | tail -n 30 >&2; exit 1; }

KIT="$D/kit"; mkdir -p "$KIT/macos" "$KIT/bin" "$KIT/fw" "$KIT/kit" "$D/dl"
cp "$HERE/macos/install.sh" "$KIT/macos/"; echo "# readme" > "$KIT/README.md"
SN=FEDCBA9876543210
export KIT_TEST_SN="$SN"
# heredoc БЕЗ подстановки: $* и переменные должны остаться в заглушке, а не развернуться здесь
cat > "$KIT/bin/capsula-jb" <<'EOF'
#!/bin/sh
# контракт настоящего capsula-jb (rev ebf811e): backup кладётся в ./backup/<id> ТЕКУЩЕГО каталога
case " $* " in *" backup "*) ;; *) exit 0 ;; esac
id="$KIT_TEST_SN"
if [ -d "backup/$id" ]; then echo "бэкап уже есть — дамп пропускаю"; exit 0; fi
mkdir -p "backup/$id"
for f in boot_a boot_b system_a system_b data; do head -c 4096 /dev/zero > "backup/$id/$f.bin"; done
head -c 8192 /dev/zero > "backup/$id/nand-full.raw.bin"
printf '{"status": "complete"}\n' > "backup/$id/manifest.json"
echo "JB-CWD $(pwd)" >> "$KIT_TEST_TRACE"
EOF
cat > "$KIT/bin/capsula-flash" <<'EOF'
#!/bin/sh
echo "capsula-flash 0.1.0 (test)"
echo "FLASH $*" >> "$KIT_TEST_TRACE"
# info (шаг 4): настоящий печатает строку «колонка <серийник>, bootcmd=…» — установщик
# берёт серийник из неё; на стоке — стоковую команду загрузки
case " $* " in
	*" info "*) echo "колонка $KIT_TEST_SN, bootcmd=\"run storeboot\""; echo "окружение стоковое (bootcmd=run storeboot)"; exit 0 ;;
esac
# аргументы со значением: образы — файлы, --backup — каталог бэкапа
i=1
while [ $i -le $# ]; do
	eval "a=\${$i}"
	case "$a" in
		--ubi|--image|--dtb) i=$((i+1)); eval "v=\${$i}"; [ -f "$v" ] || { echo "нет файла: $v" >&2; exit 1; } ;;
		--backup) i=$((i+1)); eval "v=\${$i}"; [ -f "$v/manifest.json" ] || { echo "нет бэкапа: $v" >&2; exit 1; } ;;
		flash) echo "FLASH-DONE" >> "$KIT_TEST_TRACE" ;;
	esac
	i=$((i+1))
done
exit 0
EOF
chmod +x "$KIT/bin/"*
for f in Image vk-mini-a113x.dtb rootfs.ubi; do echo x > "$KIT/fw/$f"; done
(cd "$KIT" && shasum -a 256 bin/* fw/* > SHA256SUMS.txt 2>/dev/null || sha256sum bin/* fw/* > SHA256SUMS.txt)
export KIT_TEST_TRACE="$D/trace.txt"; : > "$KIT_TEST_TRACE"

# шаг 7 в реальном режиме ждёт колонку по кабелю (цикл ping+sleep ~4 минуты). Сети в
# тесте нет: ping отвечает «нет», sleep не спит — шаг проходится мгновенно, до самого конца
mkdir -p "$D/shim"
cat > "$D/shim/ping" <<'EOF'
#!/bin/sh
exit 2
EOF
cat > "$D/shim/sleep" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$D/shim/ping" "$D/shim/sleep"
# установщик работает только на macOS и проверяет это (uname -s = Darwin); конвейер идёт
# на Linux — заглушка отвечает за macOS, а проверка в установщике остаётся как есть
if [ "$(uname -s)" != Darwin ]; then
	cat > "$D/shim/uname" <<'EOF'
#!/bin/sh
echo Darwin
EOF
	chmod +x "$D/shim/uname"
fi
# установщик в конце открывает папку бэкапа в Finder — в тесте (и в конвейере) это не нужно
cat > "$D/shim/open" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod +x "$D/shim/open"

( cd "$KIT/macos" && KIT_DOWNLOADS="$D/dl" PATH="$D/shim:$PATH" bash ./install.sh --yes --ssid "Сеть" --psk "demo-pass-1" --tz Europe/Moscow < /dev/null > "$D/run.log" 2>&1 )
echo "--- последние строки прогона:"; sed 's/\x1b\[[0-9;]*m//g' "$D/run.log" | grep -v '^$' | tail -n 14 | cut -c1-200
echo "--- трасса вызовов:"; cut -c1-400 "$KIT_TEST_TRACE"
grep -q "установлен" "$D/run.log" || fail "установщик не дошёл до конца"

# 1. бэкап — в папке бэкапа, а не в папке комплекта (issue #1, ошибка 1)
BK=$(ls -d "$D"/dl/VK-Capsula-Mini-stock-* 2>/dev/null | head -n 1)
[ -n "$BK" ] && [ -f "$BK/backup/$SN/manifest.json" ] || fail "бэкап не в папке бэкапа"
[ ! -e "$KIT/macos/backup" ] && [ ! -e "$KIT/backup" ] || fail "бэкап попал в папку комплекта"
grep -Eq "^JB-CWD $D/dl/\.capsula-mini-kit-[0-9_-]+\$" "$KIT_TEST_TRACE" || fail "capsula-jb запущен не из рабочей папки: $(grep JB-CWD "$KIT_TEST_TRACE")"
# 2. прошивальщику передан образ комплекта (issue #1, ошибка 2)
grep -q -- "--ubi $KIT/fw/rootfs.ubi" "$KIT_TEST_TRACE" || fail "прошивальщику не передан --ubi fw/rootfs.ubi"
grep -q -- "--backup $BK/backup/$SN" "$KIT_TEST_TRACE" || fail "прошивальщику передан не тот бэкап"
grep -q "FLASH-DONE" "$KIT_TEST_TRACE" || fail "прошивка не запускалась"
# 3. после успеха скрытой рабочей папки не остаётся
ls -d "$D"/dl/.capsula-mini-kit-* >/dev/null 2>&1 && fail "осталась рабочая папка"
# 4. повторный запуск после недоделанного снимка (issue #1, ошибка 3). Рабочая папка
#    названа по времени с точностью до минуты — угадывать имя нельзя, поэтому время
#    подменяем: заглушка date всегда возвращает один и тот же штамп
cat > "$D/shim/date" <<'EOF'
#!/bin/sh
# установщик зовёт date дважды: со форматом — штамп папки (даём фиксированный), без — заголовок лога
if [ "$1" = "+%Y-%m-%d_%H%M" ]; then echo "2027-01-02_2359"; else exec /bin/date "$@"; fi
EOF
chmod +x "$D/shim/date"
rm -rf "$D/dl"; mkdir -p "$D/dl"
W="$D/dl/.capsula-mini-kit-2027-01-02_2359"
mkdir -p "$W/backup/$SN"; echo '{"status": "running"}' > "$W/backup/$SN/manifest.json"
mkdir -p "$W/backup/AAAAAAAAAAAAAAAA"; echo '{"status": "complete"}' > "$W/backup/AAAAAAAAAAAAAAAA/manifest.json"
echo keep > "$W/backup/AAAAAAAAAAAAAAAA/keep-me.bin"
: > "$KIT_TEST_TRACE"
( cd "$KIT/macos" && KIT_DOWNLOADS="$D/dl" PATH="$D/shim:$PATH" bash ./install.sh --yes --ssid "Сеть" --psk "demo-pass-1" --tz Europe/Moscow < /dev/null > "$D/run2.log" 2>&1 )
grep -q "убираю недоделанный снимок" "$D/run2.log" || fail "неполный снимок не убран перед повторным снятием"
BK2="$D/dl/VK-Capsula-Mini-stock-$SN-2027-01-02_2359"
[ -f "$BK2/backup/$SN/manifest.json" ] && grep -q '"complete"' "$BK2/backup/$SN/manifest.json" || fail "повторный снимок не состоялся: $(ls "$D"/dl 2>/dev/null | tr '\n' ' ')"
[ -f "$BK2/backup/AAAAAAAAAAAAAAAA/keep-me.bin" ] || fail "чужой полный снимок (положенный руками) удалён"
grep -q "установлен" "$D/run2.log" || fail "повторный запуск не дошёл до конца"
# 5. dry-run — режим установки и режим --wifi (сюда переехали из workflow)
rm -rf "$D/dl"; mkdir -p "$D/dl"
( cd "$KIT/macos" && KIT_DOWNLOADS="$D/dl" PATH="$D/shim:$PATH" bash ./install.sh --dry-run --yes --ssid "Сеть" --psk "demo-pass-1" --tz Europe/Moscow < /dev/null > "$D/run-dry.log" 2>&1 )
grep -q "установлен" "$D/run-dry.log" || fail "dry-run установки не дошёл до конца"
( cd "$KIT/macos" && KIT_DOWNLOADS="$D/dl" PATH="$D/shim:$PATH" bash ./install.sh --wifi --dry-run --yes --ssid "Сеть" --psk "demo-pass-1" < /dev/null > "$D/run-dry-wifi.log" 2>&1 )
grep -q "alpine-env" "$D/run-dry-wifi.log" || fail "dry-run --wifi не дошёл до alpine-env"
# 6. install.command (двойной щелчок) передаёт аргументы: --update с папкой бэкапа
#    колонки, на которой уже Alpine (issue #1: пользователь прошился вручную)
cp "$HERE/macos/install.command" "$KIT/"
SN_A=$KIT_TEST_SN
cat > "$KIT/bin/capsula-flash" <<'EOF'
#!/bin/sh
echo "capsula-flash 0.1.0 (test)"
case " $* " in
	*" info "*) echo "колонка $KIT_TEST_SN, bootcmd=\"run kb kf kg ka kr;run kc kd\""; echo "окружение Alpine-порта"; exit 0 ;;
	*" check-backup "*) exit 0 ;;
esac
echo "FLASH $*" >> "$KIT_TEST_TRACE"
exit 0
EOF
UB="$D/stock-backup/0393A7E07271CAAF"; mkdir -p "$UB"
for f in boot_a boot_b system_a system_b data; do echo b > "$UB/$f.bin"; done
echo '{"status": "complete"}' > "$UB/manifest.json"
cat > "$D/shim/ping" <<'EOF'
#!/bin/sh
exit 2
EOF
chmod +x "$D/shim/ping" "$KIT/bin/capsula-flash"
# заглушка заменена — контрольные суммы комплекта пересчитываются (установщик их сверяет)
(cd "$KIT" && shasum -a 256 bin/* fw/* > SHA256SUMS.txt 2>/dev/null || sha256sum bin/* fw/* > SHA256SUMS.txt)
: > "$KIT_TEST_TRACE"
( cd "$KIT" && KIT_DOWNLOADS="$D/dl" PATH="$D/shim:$PATH" bash ./install.command --update "$UB" --yes --ssid "Сеть" --psk "demo-pass-1" < /dev/null > "$D/run-upd.log" 2>&1 )
grep -q "колонка уже с Alpine — обновляем образ" "$D/run-upd.log" || fail "--update не распознал Alpine: $(sed 's/\x1b\[[0-9;]*m//g' "$D/run-upd.log" | grep -E 'ОСТАНОВЛЕНО' | head -n 1)"
grep -q -- "--backup $UB " "$KIT_TEST_TRACE" || fail "--update: прошивальщику передана не та папка бэкапа"
grep -q "установлен" "$D/run-upd.log" || fail "--update не дошёл до конца"
echo "установщик: ok — реальный режим (бэкап, --ubi, повтор после неполного снимка), --update через install.command, dry-run (установка, --wifi)"

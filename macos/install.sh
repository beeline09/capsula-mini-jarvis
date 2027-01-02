#!/bin/bash
# SPDX-License-Identifier: MIT
# Установщик «Jarvis для VK Capsula Mini» (macOS; написан под bash 3.2 — без ассоциативных
# массивов и прочих новшеств).
#
# Один сценарий: спрашивает Wi-Fi → ловит окно загрузчика → снимает полный бэкап стока в
# ~/Downloads → прошивает готовый образ (его собрал конвейер GitHub; на этом компьютере ничего
# не скачивается и не компилируется) → дожидается колонки → открывает папку с бэкапом и
# просит сохранить его в надёжном месте. Лог подробный: в терминале и в файле.
#
#   macos/install.sh                        установка на сток (обычный путь)
#   macos/install.sh --wifi                 сменить Wi-Fi на уже прошитой колонке (без прошивки)
#   macos/install.sh --update КАТ_БЭКАПА    записать новый образ на уже прошитую колонку
#   macos/install.sh --restore-stock [--backup КАТ]   вернуть сток из бэкапа
#
# Для проверок самого установщика: --dry-run (без железа), --yes, --ssid, --psk, --hidden, --tz.
#
# Пароль Wi-Fi читается без эха, в лог не пишется и прошивальщику передаётся только через
# окружение процесса.

set -u
trap 'on_error $LINENO' ERR

KIT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FLASH="$KIT_DIR/bin/capsula-flash"
JB="$KIT_DIR/bin/capsula-jb"
FW="$KIT_DIR/fw"
# образ комплекта лежит как fw/rootfs.ubi — прошивальщику указываем его явно
IMAGES=(--image "$FW/Image" --dtb "$FW/vk-mini-a113x.dtb" --ubi "$FW/rootfs.ubi")
USB_HOST=192.168.14.14       # сеть по кабелю USB-C после загрузки Alpine
ROOT_PW=1                    # пароль root в образе (как у автора порта); как сменить — в README
PANEL_URL=""
BACKUP_DIR=""
TAR_PID=""

MODE=install
ARG_BACKUP=""
DRY_RUN=0
ASSUME_YES=0
SSID="" PSK="" HIDDEN=0 TZ_NAME=""

while [ $# -gt 0 ]; do
	case "$1" in
		--wifi) MODE=wifi; shift ;;
		--update) MODE=update; shift; [ $# -gt 0 ] && { ARG_BACKUP="$1"; shift; } ;;
		--restore-stock) MODE=restore; shift ;;
		--backup) ARG_BACKUP="$2"; shift 2 ;;
		--dry-run) DRY_RUN=1; shift ;;
		--yes|-y) ASSUME_YES=1; shift ;;
		--ssid) SSID="$2"; shift 2 ;;
		--psk) PSK="$2"; shift 2 ;;
		--psk-file) PSK="$(tr -d '\n' < "$2")"; shift 2 ;;
		--hidden) HIDDEN=1; shift ;;
		--tz) TZ_NAME="$2"; shift 2 ;;
		-h|--help) sed -n '2,17p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		*) echo "неизвестный аргумент: $1" >&2; exit 2 ;;
	esac
done
ARG_PSK_GIVEN=0; [ -n "$PSK" ] && ARG_PSK_GIVEN=1

# ---------------------------------------------------------------- вывод: лог, шаги, вопросы
STAMP="$(date +%Y-%m-%d_%H%M)"
DOWNLOADS="${KIT_DOWNLOADS:-$HOME/Downloads}"   # KIT_DOWNLOADS — только для пробных прогонов
WORK="$DOWNLOADS/.capsula-mini-kit-$STAMP"
mkdir -p "$WORK" || { echo "не могу создать $WORK" >&2; exit 1; }
WORKDIR="$WORK"                     # рабочий каталог (в установке переименуется в папку бэкапа)
LOG="$WORK/install-log.txt"
printf 'Установщик Jarvis для VK Capsula Mini — %s\n' "$(date)" > "$LOG"
exec > >(tee -a "$LOG") 2>&1
T_START=$SECONDS
STEP_N=0

log()  { printf '%s\n' "$*"; }
step() { STEP_N=$((STEP_N+1)); printf '\n\033[1m══ Шаг %d. %s ══\033[0m\n' "$STEP_N" "$*"; }
info() { printf '    %s\n' "$*"; }
ok()   { printf '    \033[32m✔ %s\033[0m\n' "$*"; }
warn() { printf '    \033[33m! %s\033[0m\n' "$*"; }
elapsed() { printf '%d мин %02d с' $(( (SECONDS-T_START)/60 )) $(( (SECONDS-T_START)%60 )); }
die() {
	printf '\n\033[31mОСТАНОВЛЕНО: %s\033[0m\n\n' "$*" >&2
	printf 'Ничего страшного не случилось: ' >&2
	if [ -n "$BACKUP_DIR" ] && [ -d "$BACKUP_DIR" ]; then
		printf 'бэкап лежит в %s. ' "$BACKUP_DIR" >&2
	elif [ -d "$WORK/backup" ]; then
		# в рабочей папке остался недоделанный снимок; он будет снят заново при
		# следующем запуске (см. шаг бэкапа). Здесь ничего не удаляем: в этой папке
		# может лежать и копия, положенная руками
		printf 'недоделанный снимок — в %s (при повторном запуске будет снят заново). ' "$WORK/backup" >&2
	else
		printf 'колонка не тронута. ' >&2
	fi
	printf 'Лог: %s\n' "$LOG" >&2
	exit 1
}
on_error() {
	local rc=$?
	[ $rc -eq 0 ] && return 0
	die "неожиданный сбой (код $rc) на строке $1 сценария"
}
if command -v sha256sum >/dev/null 2>&1; then
	sha256_of() { sha256sum "$1" | cut -d' ' -f1; }   # Linux (пробный прогон в конвейере)
else
	sha256_of() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

# вопрос с ответом по умолчанию: ask_yes ВОПРОС [y|n]; Enter = ответ по умолчанию
ask_yes() {
	local v="" def="${2:-n}" __auto=0
	[ "$ASSUME_YES" = 1 ] && __auto=1
	if [ $__auto = 1 ]; then printf '%s — да (--yes)\n' "$1"; return 0; fi
	printf '%s [%s] ' "$1" "$([ "$def" = y ] && printf 'Y/n' || printf 'y/N')" > /dev/tty
	IFS= read -r v < /dev/tty
	v="$(printf '%s' "$v" | tr '[:upper:]' '[:lower:]')"
	case "$v" in
		y|yes|д|да) return 0 ;;
		"") [ "$def" = y ] && return 0 || return 1 ;;
		*) return 1 ;;
	esac
}
ask() {  # ask ПОДСКАЗКА ИМЯ_ПЕРЕМЕННОЙ
	local v=""
	[ "$ASSUME_YES" = 1 ] && { printf '%s\n' "$1"; return 1; }
	printf '%s' "$1" > /dev/tty
	IFS= read -r v < /dev/tty
	printf -v "$2" '%s' "$v"
	[ -n "$v" ]
}
ask_secret() {  # ask_secret ПОДСКАЗКА ИМЯ_ПЕРЕМЕННОЙ — без эха
	local v=""
	[ "$ASSUME_YES" = 1 ] && return 1
	printf '%s' "$1" > /dev/tty
	stty -echo < /dev/tty > /dev/tty 2>&1
	IFS= read -r v < /dev/tty
	stty echo < /dev/tty > /dev/tty 2>&1
	printf '\n' > /dev/tty
	printf -v "$2" '%s' "$v"
}
bytes() { printf '%s' "$1" | wc -c | tr -d ' '; }

# команду запускаем в фоне и подсказываем, пока она ждёт колонку
WAIT_HINT=""
run_waiting() {
	"$@" &
	local pid=$! t=0
	while kill -0 "$pid" 2>/dev/null; do
		sleep 5; t=$((t+5))
		[ $((t % 30)) -eq 0 ] && info "… жду колонку: $((t/60)) мин $((t%60)) с. $WAIT_HINT"
	done
	wait "$pid"
}

usb_ssh() {  # выполнить на колонке через кабель (пароль root образа, known_hosts не используется)
	SSH_ASKPASS="$WORKDIR/askpass.sh" SSH_ASKPASS_REQUIRE=force DISPLAY=:0 \
	ssh -o ConnectTimeout=6 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	    -o PubkeyAuthentication=no -o LogLevel=ERROR \
	    "root@$USB_HOST" "$@" < /dev/null 2>/dev/null
}
make_askpass() { printf '#!/bin/sh\necho "%s"\n' "$ROOT_PW" > "$WORKDIR/askpass.sh"; chmod 700 "$WORKDIR/askpass.sh"; }

catch_window() {  # поймать окно загрузчика и показать состояние колонки; после этого она остаётся в режиме загрузчика
	cat <<'EOF'

  Подключите колонку кабелем USB 2.0 через USB-хаб (с кабелем USB-C напрямую сессия
  обрывается — нужен именно USB 2.0 и хаб). Затем ВЫКЛЮЧИТЕ питание колонки и снова
  включите: в первые секунды загрузчик открывает окно для прошивки — его и ловит
  установщик. Кабель и хаб после этого не трогайте.

EOF
	WAIT_HINT="выключите и включите питание колонки (кабель USB 2.0 через хаб уже подключён)."
	make_askpass
	run_waiting "$FLASH" --wait 0 info
}

# ---------------------------------------------------------------- сценарии без вопросов о Wi-Fi
if [ "$MODE" = restore ]; then
	step "Возврат на сток из бэкапа"
	if [ -z "$ARG_BACKUP" ]; then
		latest="$(ls -dt "$DOWNLOADS"/VK-Capsula-Mini-stock-* 2>/dev/null | head -n 1)"
		[ -n "$latest" ] && ARG_BACKUP="$latest/backup/$(ls "$latest/backup" 2>/dev/null | head -n 1)"
	fi
	[ -n "$ARG_BACKUP" ] && [ -f "$ARG_BACKUP/manifest.json" ] || die "укажите папку бэкапа: --backup КАТ (в ней manifest.json и SHA256SUMS.txt)"
	[ -f "$ARG_BACKUP/manifest.json" ] || die "в $ARG_BACKUP нет manifest.json — это не папка бэкапа"
	BACKUP_DIR="$(cd "$ARG_BACKUP" && pwd)"
	log "бэкап: $BACKUP_DIR"
	[ $DRY_RUN = 1 ] || "$FLASH" --backup "$BACKUP_DIR" check-backup || die "бэкап не прошёл проверку"
	ok "бэкап проверен"
	ask_yes "Записать сток обратно? Всё, что сейчас на колонке, будет заменено стоком из бэкапа." || die "отменено"
	if [ $DRY_RUN = 1 ]; then info "(dry-run) $FLASH --backup … restore-stock"; else
		catch_window
		"$FLASH" --backup "$BACKUP_DIR" --yes --wait 0 restore-stock || die "возврат на сток не удался"
	fi
	ok "сток записан и сверен. Колонка перезагрузится сама."
	exit 0
fi

# ---------------------------------------------------------------- приветствие
cat <<EOF

  Jarvis для VK Capsula Mini — установщик
  ========================================$([ "$MODE" = wifi ] && printf ' (смена Wi-Fi)')
$([ "$MODE" = update ] && printf ' (обновление образа)')

EOF
case "$MODE" in
	install) cat <<'EOF'
  Что произойдёт:
   1. Вы ответите на вопросы о Wi-Fi (сейчас, до прошивки).
   2. Установщик снимет ПОЛНЫЙ бэкап стока колонки в ~/Downloads — это единственный путь назад.
   3. Установщик прошьёт готовый образ: Alpine-порт автора + Jarvis, плагины и службы.
   4. Колонка перезагрузится и подключится к вашей сети; откроется папка с бэкапом.

  Занимает около 10–15 минут. Ничего не скачивается и не собирается, права администратора
  не нужны. Во время работы не отсоединяйте кабель и не выключайте питание колонки.
EOF
		;;
	wifi) cat <<'EOF'
  Смена Wi-Fi без прошивки: установщик запишет новые имя и пароль в окружение загрузчика,
  колонка перезагрузится и подключится к новой сети. Образ и данные не трогаются.
EOF
		;;
	update) cat <<'EOF'
  Обновление образа: новый образ записывается на уже прошитую колонку. Для записи нужен
  бэкап СТОКА этой же колонки (прошивальщик без него не стирает). Настройки Jarvis
  и данные при этом стираются; Wi-Fi спрашиваем заново.
EOF
		;;
esac
printf '\n'
[ -f "$KIT_DIR/kit/VERSION" ] && log "версия комплекта: $(cat "$KIT_DIR/kit/VERSION")"
log "каталог комплекта: $KIT_DIR"
log "macOS $(sw_vers -productVersion 2>/dev/null), $(uname -m)$([ $DRY_RUN = 1 ] && printf ', ПРОБНЫЙ ПРОГОН без железа')"

# ---------------------------------------------------------------- проверки
step "Проверяем комплект и компьютер"
[ "$DRY_RUN" = 1 ] || [ "$(uname -s)" = Darwin ] || die "это установщик для macOS"
for f in "$FLASH" "$JB" "$FW/Image" "$FW/vk-mini-a113x.dtb" "$FW/rootfs.ubi"; do
	[ -f "$f" ] || die "нет файла комплекта: $f (архив скачан не полностью?)"
done
[ -x "$FLASH" ] && [ -x "$JB" ] || die "у программ комплекта нет права запуска: chmod +x \"$KIT_DIR\"/bin/*"
if [ -f "$KIT_DIR/SHA256SUMS.txt" ]; then
	log "сверяю контрольные суммы комплекта (SHA256SUMS.txt)"
	bad=0; n=0
	while read -r sum file; do
		[ -n "$sum" ] || continue
		case "$file" in /*) path="$file" ;; *) path="$KIT_DIR/$file" ;; esac
		n=$((n+1))
		if [ ! -f "$path" ]; then warn "нет файла: $file"; bad=1; continue; fi
		if [ "$(sha256_of "$path")" != "$sum" ]; then warn "не сошёлся sha256: $file"; bad=1; fi
	done < "$KIT_DIR/SHA256SUMS.txt"
	[ $bad = 0 ] || die "комплект повреждён — скачайте его заново"
	ok "контрольные суммы в порядке ($n файлов)"
else
	warn "в комплекте нет SHA256SUMS.txt — контрольные суммы не проверены"
fi
"$FLASH" --version >/dev/null 2>&1 || die "программа capsula-flash не запускается: $(file "$FLASH" | cut -c1-160)"
ok "прошивальщик работает ($("$FLASH" --version 2>/dev/null | head -n 1))"
free_kb="$(df -k "$DOWNLOADS" | awk 'NR==2 {print $4}')"
[ "${free_kb:-0}" -ge 1500000 ] || die "мало места на диске: нужно ~1,5 ГБ, свободно $(( ${free_kb:-0} / 1024 )) МБ"
ok "свободно $((free_kb / 1024)) МБ — достаточно"
if [ -z "$TZ_NAME" ]; then
	TZ_NAME="$(readlink /etc/localtime 2>/dev/null | sed -E 's#^.*/zoneinfo/##')"
fi
if [ -z "$TZ_NAME" ] || [ ! -f "/usr/share/zoneinfo/$TZ_NAME" ]; then TZ_NAME=UTC; fi
ok "часовой пояс (берём у этого Mac): $TZ_NAME"

# ---------------------------------------------------------------- Wi-Fi
step "Wi-Fi для Jarvis — спрашиваем до прошивки"
if [ -z "$SSID" ]; then
	cat <<'EOF'

  После прошивки (или перезагрузки) колонка подключится к этой сети. Колонка видит
  только 2,4 ГГц; имя и пароль вшиваются в первую загрузку, пароль нигде не печатается.

EOF
	until ask "  Имя сети (SSID): " SSID && [ "$(bytes "$SSID")" -le 32 ]; do
		[ -n "$SSID" ] && warn "имя длиннее 32 байт"
		SSID=""
	done
fi
if [ $ARG_PSK_GIVEN = 0 ]; then
	while :; do
		ask_secret "  Пароль Wi-Fi (8..63 знака; пустой — если сеть открытая): " PSK
		if [ -z "$PSK" ]; then
			ask_yes "  Сеть «${SSID}» открытая, без пароля — верно?" && break
			continue
		fi
		if [ "$(bytes "$PSK")" -lt 8 ] || [ "$(bytes "$PSK")" -gt 63 ]; then
			warn "пароль должен быть от 8 до 63 знаков (сейчас $(bytes "$PSK"))"; PSK=""; continue
		fi
		ask_secret "  Ещё раз, для проверки: " PSK2
		[ "$PSK" = "$PSK2" ] && break
		warn "пароли не совпали — ещё раз"; PSK=""
	done
	unset PSK2
fi
if [ "$HIDDEN" = 0 ] && [ $ARG_PSK_GIVEN = 0 ]; then
	ask_yes "  Сеть «${SSID}» скрытая (имя не вещается в эфире)?" && HIDDEN=1
fi
ok "Wi-Fi: «${SSID}» — $([ -z "$PSK" ] && printf 'открытая сеть' || printf 'пароль принят и не покажется в логе'), $([ "$HIDDEN" = 1 ] && printf 'скрытая' || printf 'видимая')"

export_provision() {
	CAPSULA_WIFI_SSID="$SSID" CAPSULA_WIFI_PSK="$PSK" CAPSULA_WIFI_HIDDEN="$HIDDEN" CAPSULA_TZ="$TZ_NAME"
}

# ---------------------------------------------------------------- смена Wi-Fi
if [ "$MODE" = wifi ]; then
	step "Записываем Wi-Fi"
	ask_yes "  Записать новую сеть «${SSID}» в окружение загрузчика и перезагрузить колонку?" y || die "отменено"
	if [ $DRY_RUN = 1 ]; then info "(dry-run) CAPSULA_WIFI_* $FLASH --wait 0 alpine-env"
	else
		catch_window
		export_provision
		"$FLASH" --fw "$FW" "${IMAGES[@]}" --yes --wait 0 alpine-env || die "не удалось записать окружение"
		ok "окружение записано и сверено; колонка перезагружается и подключится к «${SSID}»"
	fi
	unset PSK
	exit 0
fi

# ---------------------------------------------------------------- подтверждение и окно загрузчика
step "Подтверждение"
cat <<EOF

  Колонка будет прошита. Сначала со стока снимается полный бэкап в ~/Downloads, затем
  стирается всё: загрузочные разделы, система и данные. Вернуться к стоку можно только
  из этого бэкапа (прошивку Mini больше не выкладывают).

      Wi-Fi:        «${SSID}» ($([ -z "$PSK" ] && printf 'открытая' || printf 'с паролем'), $([ "$HIDDEN" = 1 ] && printf 'скрытая' || printf 'видимая'))
      Часовой пояс: $TZ_NAME

EOF
ask_yes "  Начинаем? (Enter — да)" y || die "отменено — ничего не записано"

step "Колонка: ловим окно загрузчика и смотрим, что на ней"
if [ $DRY_RUN = 1 ]; then
	info "(dry-run) окно загрузчика, состояние: сток"
else
	catch_window || die "не удалось открыть сессию с загрузчиком"
fi
SN="$(sed -n 's/.*колонка \([0-9A-Za-z][0-9A-Za-z]*\),.*/\1/p' "$LOG" | tail -n 1)"
if grep -q 'окружение Alpine-порта' "$LOG"; then
	if [ "$MODE" = update ]; then
		ok "колонка уже с Alpine — обновляем образ (настройки Jarvis и данные будут стёрты)"
	else
		warn "на этой колонке уже Alpine, не сток: снимать с неё «бэкап стока» нельзя."
		die "для перепрошивки нужна папка бэкапа СТОКА этой колонки: --update КАТ_БЭКАПА. Чтобы только сменить Wi-Fi: --wifi"
	fi
else
	[ "$MODE" = update ] && die "это сток, а не Alpine: обновлять нечего — запускайте обычную установку"
	ok "на колонке сток — снимаем бэкап"
fi

# ---------------------------------------------------------------- бэкап стока
if [ "$MODE" = install ]; then
	step "Бэкап стока (колонка уже в режиме загрузчика)"
	log "читаю все разделы и сырой дамп NAND (~560 МБ)…"
	if [ $DRY_RUN = 1 ]; then
		SN="${SN:-DRYRUN}"; mkdir -p "$WORK/backup/$SN"
	else
		# capsula-jb кладёт бэкап в backup/<серийник> ОТНОСИТЕЛЬНО текущего каталога:
		# запускаем его из рабочей папки, иначе бэкап окажется в папке комплекта.
		# Недоделанный снимок прошлой попытки он сам не продолжит («бэкап уже есть»):
		# снимаем такой каталог перед запуском — это только наш незавершённый снимок
		for old in "$WORK"/backup/*/manifest.json; do
			[ -f "$old" ] || continue
			grep -q '"status" *: *"\(complete\|warnings\)"' "$old" || {
				log "убираю недоделанный снимок прошлой попытки: $(dirname "$old")"
				rm -rf "$(dirname "$old")"
			}
		done
		( cd "$WORK" && "$JB" --wait 0 backup ) || die "бэкап не снят — колонка не тронута, на ней остался сток"
		# серийник известен с шага 4 — берём строго его папку. Иначе (тёплая загрузка:
		# загрузчик не выдал deviceid) — только если папка в backup/ единственная: лишняя
		# папка, положенная руками, не должна превратиться в «бэкап этой колонки»
		if [ -n "$SN" ] && [ -d "$WORK/backup/$SN" ]; then
			:
		else
			n="$(ls "$WORK/backup" 2>/dev/null | wc -l | tr -d ' ')"
			SN="$(ls "$WORK/backup" 2>/dev/null | head -n 1)"
			[ "$n" = 1 ] && [ -n "$SN" ] || die "capsula-jb не оставил папку бэкапа (в $WORK/backup папок: $n)"
		fi
	fi
	BACKUP_DIR="$DOWNLOADS/VK-Capsula-Mini-stock-$SN-$STAMP"
	# снимок должен быть полным: манифест capsula-jb говорит об этом сам
	# (warnings — полный снимок с предупреждениями, capsula-jb считает его готовым).
	# В dry-run снимка нет — там проверять нечего
	if [ $DRY_RUN = 0 ]; then
		grep -q '"status" *: *"\(complete\|warnings\)"' "$WORK/backup/$SN/manifest.json" 2>/dev/null \
			|| die "бэкап неполный (манифест не complete) — снимок лежит в $WORK/backup/$SN, запустите ещё раз"
	fi
	# одно переименование: рабочая папка становится папкой бэкапа
	mv "$WORK" "$BACKUP_DIR"
	WORKDIR="$BACKUP_DIR"
	exec > >(tee -a "$BACKUP_DIR/install-log.txt") 2>&1
	LOG="$BACKUP_DIR/install-log.txt"
	ok "бэкап снят: $BACKUP_DIR/backup/$SN ($(du -sh "$BACKUP_DIR/backup/$SN" | cut -f1))"
	log "сверяю бэкап: SHA256 каждого раздела и манифест"
	[ $DRY_RUN = 1 ] || "$FLASH" --backup "$BACKUP_DIR/backup/$SN" check-backup || die "бэкап не прошёл проверку — колонка не тронута"
	ok "бэкап проверен"
	# архив для надёжного хранения — в фоне, пока идёт прошивка
	if [ $DRY_RUN = 0 ]; then
		( cd "$BACKUP_DIR" && nice -n 19 tar czf "VK-Capsula-Mini-stock-$SN-$STAMP.tar.gz" "backup/$SN" \
			&& ( cd "$BACKUP_DIR" && shasum -a 256 "VK-Capsula-Mini-stock-$SN-$STAMP.tar.gz" > "VK-Capsula-Mini-stock-$SN-$STAMP.tar.gz.sha256" ) ) &
		TAR_PID=$!
	fi
	FLASH_BACKUP="$BACKUP_DIR/backup/$SN"
else
	step "Обновление: берём бэкап стока"
	[ -n "$ARG_BACKUP" ] || die "укажите папку бэкапа стока этой колонки: --update КАТ"
	BACKUP_DIR="$(cd "$ARG_BACKUP" 2>/dev/null && pwd)" || die "нет папки $ARG_BACKUP"
	[ -f "$BACKUP_DIR/manifest.json" ] || die "в $BACKUP_DIR нет manifest.json — это не папка бэкапа"
	SN="$(basename "$BACKUP_DIR")"
	log "бэкап: $BACKUP_DIR"
	[ $DRY_RUN = 1 ] || "$FLASH" --backup "$BACKUP_DIR" check-backup || die "бэкап не прошёл проверку"
	ok "бэкап проверен"
	FLASH_BACKUP="$BACKUP_DIR"
fi

# ---------------------------------------------------------------- прошивка
step "Прошивка"
log "образ: $(ls -la "$FW/rootfs.ubi" | awk '{print $5}') байт; ядро $(ls -la "$FW/Image" | awk '{print $5}') байт"
log "ход прошивки: репетиция записи на неактивном слоте → стирание → запись → сверка чтением → окружение → перезагрузка"
if [ $DRY_RUN = 1 ]; then
	info "(dry-run) CAPSULA_WIFI_SSID=«${SSID}» CAPSULA_WIFI_PSK=<скрыто> CAPSULA_TZ=$TZ_NAME"
	info "(dry-run) $FLASH --fw fw --backup <бэкап> --yes --wait 0 flash"
else
	export_provision
	WAIT_HINT="окно загрузчика закрылось: выключите и включите питание колонки ещё раз."
	run_waiting "$FLASH" --fw "$FW" "${IMAGES[@]}" --backup "$FLASH_BACKUP" --yes --wait 0 flash \
		|| die "прошивка не удалась — подробности выше в логе. Путь назад: --restore-stock из бэкапа"
fi
unset PSK CAPSULA_WIFI_PSK
ok "образ записан и сверен; колонка перезагружается"

# ---------------------------------------------------------------- после прошивки: ждём колонку
step "Колонка загружается (кабель пока не отсоединяйте)"
if [ $DRY_RUN = 1 ]; then
	info "(dry-run) ожидание сети по кабелю $USB_HOST и Wi-Fi"
else
	t=0 up=0
	while [ $t -lt 150 ]; do
		if ping -c 1 -t 2 "$USB_HOST" >/dev/null 2>&1; then up=1; break; fi
		sleep 3; t=$((t+3))
		[ $((t % 15)) -eq 0 ] && info "… $t с"
	done
	if [ $up = 1 ]; then
		ok "колонка загрузилась: сеть по кабелю поднялась через ~$t с"
		info "читаю по кабелю журнал первой загрузки и состояние Wi-Fi…"
		wifi_ip=""; tries=0
		while [ $tries -lt 14 ]; do
			wifi_ip="$(usb_ssh "ip -4 -o addr show wlan0 2>/dev/null | awk '{print \$4}' | cut -d/ -f1" | head -n 1)"
			[ -n "$wifi_ip" ] && break
			sleep 5; tries=$((tries+1))
		done
		usb_ssh "cat /var/log/capsula-firstboot.log 2>/dev/null" | sed 's/^/      /'
		if [ -n "$wifi_ip" ]; then
			ok "Jarvis в вашей сети: http://$wifi_ip:8080  (также http://yajarvis.local:8080)"
			PANEL_URL="http://$wifi_ip:8080"
		else
			warn "по Wi-Fi колонка не подключилась за ~70 с — проверьте имя и пароль сети (сменить: этот же установщик с --wifi)"
			info "панель доступна по кабелю: http://$USB_HOST:8080"
			PANEL_URL="http://$USB_HOST:8080"
		fi
	else
		warn "колонка не ответила по кабелю за 150 с. Возможно, кабель без data-линий."
		info "Если она в сети Wi-Fi — панель: http://yajarvis.local:8080"
	fi
fi

# ---------------------------------------------------------------- итог
step "Готово"
if [ -n "$TAR_PID" ]; then
	log "дожидаюсь архива бэкапа…"
	if wait "$TAR_PID"; then ok "архив бэкапа: $(ls "$BACKUP_DIR"/*.tar.gz | head -n 1 | xargs basename)"
	else warn "архив не собрался — папка бэкапа полная, архив не обязателен"; fi
fi
printf '\n'
printf '  \033[1m Jarvis для VK Capsula Mini установлен\033[0m\n'
printf '  ────────────────────────────────────────────────────────────────\n'
printf '  Бэкап стока:   %s\n' "$BACKUP_DIR"
[ -n "$PANEL_URL" ] && printf '  Панель Jarvis: %s\n' "$PANEL_URL"
printf '  Заняло:        %s\n' "$(elapsed)"
cat <<'EOF'

  ┌────────────────────────────────────────────────────────────────────────┐
  │  СКОПИРУЙТЕ БЭКАП В НАДЁЖНОЕ МЕСТО                                     │
  │  Папка ~/Downloads/VK-Capsula-Mini-stock-… — единственный путь назад   │
  │  к стоку: прошивку Capsula Mini больше не выкладывают. В бэкапе ключи   │
  │  и токены этой колонки (включая привязку к аккаунту ВК) — не держите    │
  │  его в общем доступе. Архив .tar.gz (и .sha256) — на внешний диск или   │
  │  в зашифрованное облако.                                               │
  └────────────────────────────────────────────────────────────────────────┘

  Что дальше:
   1. Откройте панель Jarvis (адрес выше), задайте пароль панели.
   2. Помощник: ключ ИИ-провайдера в настройках — или плагин «Маруся»: войти через ВК.
   3. Громкость, слово активации, голоса — в панели. SSH: ssh root@<адрес>, пароль 1
      (смените командой passwd). Jarvis стартует сам при каждом включении.
   4. Кабель USB можно отсоединить.

EOF
if [ -d "$BACKUP_DIR" ]; then
	[ -f "$KIT_DIR/README.md" ] && cp -f "$KIT_DIR/README.md" "$BACKUP_DIR/README-kit.md"
	log "открываю папку бэкапа: $BACKUP_DIR"
	if [ $DRY_RUN = 1 ]; then info "(dry-run) здесь открылся бы Finder с папкой бэкапа"
	else open "$BACKUP_DIR" 2>/dev/null || warn "не получилось открыть Finder — папка: $BACKUP_DIR"; fi
fi
log "готово за $(elapsed). Лог: $LOG"
exit 0

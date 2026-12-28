#!/bin/bash
# SPDX-License-Identifier: MIT
# Проверки содержимого образа по каталогу с распакованным корнем (MNT): ключевые файлы, ничего
# личного, plugins.json/settings.json, бинарники исполняются (нужен arm64 — как у колонки),
# конфигурации валидны, сценарий первой загрузки на фальшивой командной строке.
# Запускается либо на смонтированном образе (tools/mount-test.sh), либо на распакованном
# в контейнере (tools/chroot-test.sh), всегда от root.
#   [SUDO=sudo] tools/rootfs-test.sh КАТАЛОГ_КОРНЯ
set -eu
MNT="$1"
[ -d "$MNT/etc" ] || { echo "это не корень файловой системы: $MNT" >&2; exit 2; }
S="${SUDO-}"
[ "$(id -u)" = 0 ] || [ -n "$S" ] || { echo "нужен root (или SUDO=sudo)" >&2; exit 2; }
fail() { echo "ОШИБКА: $*" >&2; exit 1; }
# «файл есть в образе» выясняется внутри chroot: ссылки runlevel и applets — абсолютные
present() { $S chroot "$MNT" /bin/sh -c "[ -e '$1' ]"; }
# /var/lib/iwd в образе — 0700 root: маску от простого пользователя оболочка не раскроет
wipe_iwd() { $S sh -c "rm -f '$MNT/var/lib/iwd/'*"; }
echo "--- ключевые файлы:"
for f in sbin/init etc/inittab etc/runlevels/boot/machine-id etc/fstab bin/busybox usr/local/sbin/capsula-firstboot etc/init.d/capsula-firstboot \
	etc/init.d/jarvisd etc/init.d/jarvis-vqe etc/init.d/stock-mic etc/init.d/capsula-keys etc/init.d/capsula-aac-relay \
	etc/conf.d/jarvis-vqe etc/conf.d/capsula-keys \
	etc/dnsmasq.conf etc/network/interfaces etc/asound.conf etc/alsa/conf.d/50-capsula-stock.conf \
	etc/runlevels/boot/capsula-firstboot etc/runlevels/boot/iwd etc/runlevels/boot/dbus etc/runlevels/boot/networking \
	etc/runlevels/default/jarvisd etc/runlevels/default/jarvis-vqe etc/runlevels/default/stock-mic \
	etc/runlevels/default/capsula-keys etc/runlevels/default/capsula-aac-relay \
	opt/stock/bin/arecord opt/stock/lib/libathena.so opt/stock/lib/ld-linux-aarch64.so.1 opt/stock/lib/alsa-lib \
	opt/stock/share/alsa/alsa.conf usr/local/bin/capsula-keys \
	usr/local/bin/capsula-aac-relay usr/local/bin/sound-on usr/local/bin/sound-off var/lib/alsa/asound.state \
	data/opt/jarvisd/jarvisd data/opt/jarvisd/jarvis-vqe data/opt/jarvisd/jarvis-bio data/opt/jarvisd/ecapa.bin \
	data/opt/jarvisd/wake.bin data/opt/jarvisd/oww.bin data/opt/jarvisd/wake_oww.bin data/opt/jarvisd/spotcmd \
	data/opt/jarvisd/no-alice data/opt/jarvisd/settings.json data/opt/jarvisd/plugins.json \
	data/opt/jarvisd/plugins/capsula-face/capsula-face data/opt/jarvisd/plugins/capsula-face/plugin.json \
	data/opt/jarvisd/plugins/marusa/plugin.json data/opt/jarvisd/plugins/radio/plugin \
	data/opt/jarvisd/plugins/weather/main.lua data/opt/jarvisd/plugins/yandex-music/main.lua \
	usr/share/zoneinfo/Europe/Moscow sbin/wpa_passphrase; do
	present "$f" || fail "нет файла $f"
done
echo "   на месте"
# службы зарегистрированы в нужных runlevel'ах (ссылки на /etc/init.d/…)
for rl in boot:capsula-firstboot boot:iwd boot:dbus boot:networking boot:machine-id \
	default:jarvisd default:jarvis-vqe default:stock-mic default:capsula-keys default:capsula-aac-relay; do
	t="$($S readlink "$MNT/etc/runlevels/${rl%%:*}/${rl##*:}" 2>/dev/null || true)"
	[ "$t" = "/etc/init.d/${rl##*:}" ] || fail "служба не в runlevel $rl (ссылка: ${t:-нет})"
done
[ ! -L "$MNT/etc/runlevels/default/networking" ] || fail "networking не должен быть в default"
echo "   службы в runlevel'ах: boot — capsula-firstboot, iwd, dbus, networking, machine-id; default — Jarvis и помощники"
# чего в образе быть не должно: ключи хоста автора, machine-id, история, чужие сети
for f in etc/ssh/ssh_host_ed25519_key etc/ssh/ssh_host_rsa_key var/lib/dbus/machine-id root/.ash_history \
	var/lib/iwd/*.psk etc/resolv.conf; do
	if $S sh -c "[ -e '$MNT/$f' ]"; then fail "в образе лишнее: $f"; fi
done
[ "$($S cat "$MNT/etc/machine-id")" = "" ] || fail "machine-id не пуст"
grep -q 'lame-libs' <($S cat "$MNT/etc/apk/world") || fail "lame-libs не в /etc/apk/world"
grep -q 'dhcp-option=3' <($S cat "$MNT/etc/dnsmasq.conf") || fail "в dnsmasq.conf нет dhcp-option=3 (USB-сеть уводила бы интернет)"
grep -q 'dhcp-option=6' <($S cat "$MNT/etc/dnsmasq.conf") || fail "в dnsmasq.conf нет dhcp-option=6"
grep -q '^auto wlan0' <($S cat "$MNT/etc/network/interfaces") || fail "wlan0 не в /etc/network/interfaces"
echo "   ничего личного; dnsmasq без шлюза и DNS; lame-libs записан"
$S python3 -I - "$MNT/data/opt/jarvisd/plugins.json" "$MNT/data/opt/jarvisd/settings.json" <<'EOF' || exit 1
import json, sys
plugins = json.load(open(sys.argv[1])); settings = json.load(open(sys.argv[2]))
want = {"capsula-face", "marusa", "radio", "weather", "edge-tts", "training", "yandex-music", "homeassistant", "vosk", "internet-search", "wake-pc"}
missing = want - set(plugins)
assert not missing, f"в plugins.json нет: {missing}"
assert all(plugins[p]["enabled"] for p in want), "плагин выключен"
assert len(plugins["radio"]["settings"]["stations"]) == 100, "станций не 100"
assert "url" not in plugins["vosk"].get("settings", {}), "в vosk остался адрес сервера"
assert "city" not in plugins["weather"].get("settings", {}), "в weather остался город"
s = settings
assert s["timezone"] == "UTC" and s["bio_enabled"] and s["bio_thresholds"] == {"p1": 30}, s
assert s["update_auto"] is False and s["standalone_no_alice"] and s["mic_gain_db"] == 3 and s["mic_boost_db"] == 20, s
assert s["wake_sensitivity"] == 4 and s["wake_sensitivity_music"] == 9 and s["voice_barge_in"] is True, s
assert {p["id"] for p in s["profiles"]} == {"p1", "marusa"}, s["profiles"]
print("   plugins.json и settings.json — как задумано")
EOF

echo "--- бинарники исполняются (раннер arm64 — та же архитектура, что у колонки):"
$S chroot "$MNT" /bin/busybox echo "   busybox: ok"
$S chroot "$MNT" /data/opt/jarvisd/jarvis-bio --thresholds | sed 's/^/   jarvis-bio --thresholds: /'
$S chroot "$MNT" /data/opt/jarvisd/jarvisd --version 2>&1 | head -n 1 | sed 's/^/   jarvisd --version: /'
# остальные помощники при запуске сразу бросаются к железу (jarvis-vqe --help начинает захват,
# capsula-keys без аргументов открывает устройство кнопок) — их проверяем правом исполнения
for b in usr/local/bin/capsula-keys usr/local/bin/capsula-aac-relay data/opt/jarvisd/plugins/capsula-face/capsula-face \
	data/opt/jarvisd/jarvis-vqe data/opt/jarvisd/jarvis-bio data/opt/jarvisd/spotcmd opt/stock/bin/arecord; do
	$S test -x "$MNT/$b" || fail "не исполняемый: $b"   # от root: capsula-face стоит 0700
done
echo "   помощники исполняемые; jarvis-vqe и capsula-keys к железу не дёргаем"
echo "--- конфигурации валидны:"
# dnsmasq при старте читает /dev/urandom даже для --test: подкладываем файл со случайными байтами
mkdir -p "$MNT/dev"
$S sh -c "head -c 4096 /dev/urandom > '$MNT/dev/urandom'"
if out="$($S chroot "$MNT" /usr/sbin/dnsmasq --test 2>&1)"; then
	printf '%s\n' "$out" | sed 's/^/   /'
else
	printf '%s\n' "$out" | sed 's/^/   /'; fail "dnsmasq --test не прошёл"
fi
$S rm -f "$MNT/dev/urandom"
$S chroot "$MNT" /bin/sh -n /usr/local/sbin/capsula-firstboot && echo "   capsula-firstboot: синтаксис ok"
$S chroot "$MNT" /bin/sh -c 'for f in /etc/init.d/*; do /bin/sh -n "$f" || { echo "плохой init-скрипт: $f" >&2; exit 1; }; done; echo "   init-скрипты: синтаксис ok"'

echo "--- сценарий первой загрузки (фальшивая командная строка):"
fb() {  # fb "cwifi=… ctz=…" → запустить с такой командной строкой
	printf '%s\n' "$1" | $S tee "$MNT/tmp/cmdline" >/dev/null
	$S chroot "$MNT" /bin/sh -c 'CAPSULA_CMDLINE_FILE=/tmp/cmdline /usr/local/sbin/capsula-firstboot; echo "   журнал: $(tr "\n" "|" < /var/log/capsula-firstboot.log)"'
}
hex() { printf '%s' "$1" | od -An -tx1 | tr -d ' \n'; }
psk_of() { python3 -I -c 'import hashlib,sys; print(hashlib.pbkdf2_hmac("sha1", sys.argv[2].encode(), sys.argv[1].encode(), 4096, 32).hex())' "$1" "$2"; }
# 1. обычная сеть с паролем
fb "ubi.mtd=ubi cwifi=w.$(hex 'My Net').$(hex 'password123') ctz=Europe/Moscow"
want_psk="$(psk_of 'My Net' 'password123')"
got="$($S cat "$MNT/var/lib/iwd/My Net.psk")"
[ "$(printf '%s' "$got" | tr -d '[:space:]')" = "[Security]PreSharedKey=$want_psk" ] || fail "профиль My Net.psk не тот: $got"
[ "$($S readlink "$MNT/etc/localtime")" = "/usr/share/zoneinfo/Europe/Moscow" ] || fail "/etc/localtime не тот"
[ "$($S cat "$MNT/etc/timezone" | tr -d '[:space:]')" = "Europe/Moscow" ] || fail "/etc/timezone не тот"
grep -q '"timezone": "Europe/Moscow"' <($S cat "$MNT/data/opt/jarvisd/settings.json") || fail "часовой пояс не попал в settings.json"
[ "$($S stat -c %a "$MNT/var/lib/iwd/My Net.psk")" = 600 ] || fail "профиль не 0600"
echo "   WPA-сеть: профиль My Net.psk (PSK совпал с PBKDF2), пояс Europe/Moscow — ok"
! $S grep -q 'password123' "$MNT/var/log/capsula-firstboot.log" || fail "пароль попал в журнал"
# 2. скрытая сеть с необычными знаками в имени → «=hex.psk» + Hidden=true
fb "cwifi=h.$(hex 'Кофе и бар').$(hex 'segredo-22')"
want="$(printf '[Security]\nPreSharedKey=%s\n\n[Settings]\nHidden=true\n' "$(psk_of 'Кофе и бар' 'segredo-22')")"
got="$($S cat "$MNT/var/lib/iwd/=$(hex 'Кофе и бар').psk")"
[ "$(printf '%s' "$got" | tr -d '[:space:]')" = "$(printf '%s' "$want" | tr -d '[:space:]')" ] || fail "скрытая сеть: профиль не тот: $got"
echo "   скрытая сеть с пробелами и кириллицей: =<hex>.psk + Hidden=true — ok"
# 3. открытая сеть
fb "cwifi=o.$(hex 'FreeWiFi')."
got="$($S cat "$MNT/var/lib/iwd/FreeWiFi.open" | tr -d '[:space:]')"
[ "$got" = "[Security]" ] || fail "открытая сеть: профиль не тот: $got"
echo "   открытая сеть: FreeWiFi.open — ok"
# 4. без ответов ничего не делает
wipe_iwd
fb "ubi.mtd=ubi root=ubi0:rootfs"
[ -z "$($S ls "$MNT/var/lib/iwd")" ] || fail "без ответов создан профиль"
[ ! -s "$MNT/var/log/capsula-firstboot.log" ] || fail "без ответов журнал не пуст"
echo "   без ответов установщика — ничего не делает — ok"
# 5. неверный пояс — не падает
fb "cwifi=w.$(hex 'N').$(hex 'password123') ctz=Mars/Olympus" && $S test -e "$MNT/var/lib/iwd/N.psk" || fail "с неверным поясом сценарий сломался"
echo "   неверный пояс не мешает Wi-Fi — ok"
wipe_iwd
$S rm -f "$MNT/tmp/cmdline" "$MNT/var/log/capsula-firstboot.log"

echo "OK: содержимое образа проходит проверки"

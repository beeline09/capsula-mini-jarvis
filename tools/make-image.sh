#!/bin/sh
# SPDX-License-Identifier: MIT
# Собирает rootfs.ubi комплекта. Внутри контейнера tools/image.Dockerfile (Alpine 3.24 aarch64, root):
#   /in/author_rootfs.ubi   Alpine-порт автора — корневая файловая система (ubi0:rootfs)
#   /in/stock.tar.xz        стоковые звуковые библиотеки (vendor/stock/opt-stock-44.90.tar.xz)
#   /in/helpers/            capsula-keys, capsula-face, capsula-aac-relay, capsula-bio, jarvis-vqe
#   /in/jarvisd             ядро Jarvis — готовый официальный бинарник из релиза
#   /in/station/            wake.bin, oww.bin, wake_oww.bin, spotcmd — официальный релиз YaJarvis
#   /in/ecapa.bin           модель биометрии голоса
#   /in/plugins/*.zip       плагины (kit/plugins.list)
#   /repo                   этот репозиторий (kit/, tools/)
# Результат в /out: rootfs.ubi, fstree.txt (что в образе), BUILD-INFO.txt, SHA256SUMS.txt
#
# Геометрия — как у образа автора (его суперблок): PEB 128 КиБ, страница 2 КиБ, LEB 126976,
# min I/O 2048, сжатие zstd, max_leb_cnt 1661; том UBI dynamic + autoresize, имя rootfs, id 0.
set -eu
W=/work
ROOT=$W/rootfs
INSTALLED_AT="${INSTALLED_AT:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}"
J=$ROOT/data/opt/jarvisd
REPO=/repo
mkdir -p "$W" /out "$ROOT"

step() { echo; echo "=== $*"; }

step "1/9 распаковываю образ автора"
ubireader_extract_files -k -x -o "$W/author" /in/author_rootfs.ubi
AUTHOR=$(ls -d "$W/author"/*/rootfs | head -n 1)
[ -d "$AUTHOR/etc" ] || { echo "в образе автора нет /etc" >&2; exit 1; }
# права должны пережить распаковку: на macOS-каталоге они терялись (так было на стенде прошлого чата)
for f in bin/busybox sbin/init usr/sbin/sshd usr/sbin/iw usr/sbin/dnsmasq usr/libexec/iwd sbin/wpa_passphrase; do
	[ -x "$AUTHOR/$f" ] || { echo "после распаковки $f без права исполнения — распаковка испортила права" >&2; exit 1; }
done
exen=$(find "$AUTHOR" -type f -perm -u+x | wc -l)
[ "$exen" -gt 300 ] || { echo "после распаковки только $exen исполняемых файлов — права потеряны" >&2; exit 1; }
echo "права переживили распаковку: $exen исполняемых файлов"
# копия сохраняет владельца, права и ссылки (cp -a от root)
cp -a "$AUTHOR/." "$ROOT/"

step "2/9 накладываю файлы комплекта (kit/rootfs)"
cp -a "$REPO/kit/rootfs/." "$ROOT/"
chown -R 0:0 "$ROOT/etc/init.d" "$ROOT/etc/conf.d" "$ROOT/etc/alsa" "$ROOT/opt/stock" "$ROOT/usr/local" "$ROOT/etc/asound.conf" "$ROOT/etc/dnsmasq.conf" "$ROOT/etc/network/interfaces" "$ROOT/etc/local.d/rc.local.start" "$ROOT/var/lib/alsa/asound.state"

step "3/9 стоковые звуковые библиотеки → /opt/stock"
mkdir -p "$ROOT/opt/stock"
tar -xJf /in/stock.tar.xz -C "$ROOT/opt/stock"
chown -R 0:0 "$ROOT/opt/stock"

step "4/9 пакет Alpine: lame-libs (нужен capsula-aac-relay)"
mkdir -p "$W/apk"
apk fetch --repository http://dl-cdn.alpinelinux.org/alpine/v3.24/main --output "$W/apk" lame-libs
apk add --root "$ROOT" --no-cache --repository http://dl-cdn.alpinelinux.org/alpine/v3.24/main lame-libs

step "5/9 службы (runlevels)"
RL="$ROOT/etc/runlevels"
# сеть — только в boot (как на эталонной колонке), Wi-Fi и dbus — в boot
ln -sf /etc/init.d/networking "$RL/boot/networking"
rm -f "$RL/default/networking"
ln -sf /etc/init.d/capsula-firstboot "$RL/boot/capsula-firstboot"
ln -sf /etc/init.d/dbus "$RL/boot/dbus"
ln -sf /etc/init.d/iwd "$RL/boot/iwd"
ln -sf /etc/init.d/machine-id "$RL/boot/machine-id"
for s in capsula-aac-relay capsula-keys jarvis-vqe jarvisd stock-mic; do
	ln -sf "/etc/init.d/$s" "$RL/default/$s"
done
for s in capsula-firstboot dbus iwd machine-id networking; do
	[ -f "$ROOT/etc/init.d/$s" ] || { echo "нет init-скрипта $s" >&2; exit 1; }
done

step "6/9 Jarvis: /data/opt/jarvisd"
# помощники системы: фильтр кнопок и перекодировщик радио — их службы в /etc/init.d
mkdir -p "$ROOT/usr/local/bin"
install -m 755 /in/helpers/capsula-keys "$ROOT/usr/local/bin/capsula-keys"
install -m 755 /in/helpers/capsula-aac-relay "$ROOT/usr/local/bin/capsula-aac-relay"
mkdir -p "$J/plugins"
install -m 755 /in/jarvisd "$J/jarvisd"
install -m 755 /in/helpers/jarvis-vqe "$J/jarvis-vqe"
install -m 755 /in/helpers/capsula-bio "$J/jarvis-bio"
install -m 644 /in/ecapa.bin "$J/ecapa.bin"
for f in wake.bin oww.bin wake_oww.bin spotcmd; do
	[ -f "/in/station/$f" ] || { echo "нет /in/station/$f" >&2; exit 1; }
	install -m 644 "/in/station/$f" "$J/$f"
done
chmod 755 "$J/spotcmd"
: > "$J/no-alice"
# настройки: шаблон комплекта; часовой пояс (UTC) первая загрузка заменит на свой
sed 's/"@TIMEZONE@"/"UTC"/' "$REPO/kit/conf/settings.json.tmpl" > "$J/settings.json"
chmod 600 "$J/settings.json"
python3 -I "$REPO/tools/make-plugins-json.py" /in/plugins "$REPO/kit/conf" "$J/plugins.json" "$INSTALLED_AT"
# наш плагин кольца и дисплея
mkdir -p "$J/plugins/capsula-face/data"
install -m 700 /in/helpers/capsula-face "$J/plugins/capsula-face/capsula-face"
install -m 644 "$REPO/src/capsula-face/plugin.json" "$J/plugins/capsula-face/plugin.json"
# плагины из релизов: содержимое архива = каталог плагина
for z in /in/plugins/*.zip; do
	id=$(python3 -I -c 'import json,sys,zipfile; print(json.loads(zipfile.ZipFile(sys.argv[1]).read("plugin.json"))["id"])' "$z")
	mkdir -p "$J/plugins/$id"
	unzip -q -o "$z" -d "$J/plugins/$id"
	chmod 755 "$J/plugins/$id"/*.lua 2>/dev/null || true
	chmod 700 "$J/plugins/$id"/* 2>/dev/null || true
	chmod 644 "$J/plugins/$id/plugin.json"
done

step "7/9 уборка: ничего личного и ничего общего у всех колонок"
# SSH-ключи хоста и machine-id из образа автора — у каждой колонки свои, генерируются при старте
rm -f "$ROOT"/etc/ssh/ssh_host_*key* "$ROOT"/var/lib/dbus/machine-id
: > "$ROOT/etc/machine-id"
rm -rf "$ROOT/var/cache/apk"/* "$ROOT/tmp/"* "$ROOT/root/.ash_history" "$ROOT/root/.ssh" "$ROOT/root/.config"
rm -f "$ROOT"/var/lib/iwd/* "$ROOT"/etc/wpa_supplicant/wpa_supplicant.conf "$ROOT"/etc/resolv.conf 2>/dev/null || true
find "$ROOT/var/log" -type f -delete 2>/dev/null || true
rm -rf "$ROOT/run"/* "$ROOT"/etc/*- 2>/dev/null || true
mkdir -p "$ROOT/root" "$ROOT/run" "$ROOT/tmp" "$ROOT/var/cache/apk" "$ROOT/var/lib/iwd"

step "8/9 mkfs.ubifs + ubinize (геометрия образа автора)"
# размеры из суперблока образа автора: LEB 126976, min I/O 2048, max_leb_cnt 1661, zstd
mkfs.ubifs -m 2048 -e 126976 -c 1661 -x zstd -r "$ROOT" -o "$W/rootfs.ubifs"
# mode=ubi обязателен: иную секцию ubinize молча пропускает и выдаёт пустой образ
cat > "$W/ubinize.ini" <<EOF
[ubifs]
mode=ubi
vol_id=0
vol_type=dynamic
vol_name=rootfs
vol_alignment=1
vol_flags=autoresize
image=$W/rootfs.ubifs
EOF
ubinize -o /out/rootfs.ubi -p 128KiB -m 2048 -s 2048 "$W/ubinize.ini"
ls -la /out/rootfs.ubi
pebs=$(( $(stat -c %s /out/rootfs.ubi) / 131072 ))
[ "$pebs" -gt 700 ] || { echo "ОШИБКА: образ слишком мал ($pebs блоков) — данные тома не записаны" >&2; exit 1; }
[ "$(stat -c %s /out/rootfs.ubi)" -le $(( 0x10000000 - 0x2c00000 )) ] || { echo "ОШИБКА: образ больше раздела" >&2; exit 1; }
echo "образ: $pebs блоков по 128 КиБ из $(python3 -c 'print((0xd400000)//131072)') (раздел ubi)"

step "9/9 проверка: образ читается обратно и совпадает с деревом сборки"
rm -rf "$W/verify"
ubireader_extract_files -k -x -o "$W/verify" /out/rootfs.ubi
VER=$(ls -d "$W/verify"/*/rootfs | head -n 1)
python3 -I "$REPO/tools/fstree.py" "$ROOT" > /out/fstree.txt
python3 -I "$REPO/tools/fstree.py" "$VER" > "$W/fstree-verify.txt"
if ! diff -u /out/fstree.txt "$W/fstree-verify.txt" > "$W/fstree.diff"; then
	echo "ОШИБКА: дерево в образе отличается от дерева сборки:" >&2
	head -n 40 "$W/fstree.diff" >&2
	exit 1
fi
echo "дерево совпадает: $(wc -l < /out/fstree.txt) объектов"
# геометрия — как у автора
ubireader_utils_info /in/author_rootfs.ubi > "$W/author.info"
ubireader_utils_info /out/rootfs.ubi > "$W/kit.info"
for key in leb_size min_io_size max_leb_cnt fanout key_hash default_compr vol_type vol_flags vol_name; do
	a=$(grep -E "^[[:space:]]*$key([[:space:]]|=)" "$W/author.info" | head -n 1 | awk '{print $NF}')
	k=$(grep -E "^[[:space:]]*$key([[:space:]]|=)" "$W/kit.info" | head -n 1 | awk '{print $NF}')
	[ -n "$a" ] && [ "$a" = "$k" ] || { echo "ОШИБКА: $key расходится с образом автора ($a против $k)" >&2; exit 1; }
	echo "  $key: $k"
done
echo "геометрия совпадает с образом автора"

{
	echo "kit:       $(cat "$REPO/kit/VERSION" 2>/dev/null || echo dev)"
	echo "built:     $INSTALLED_AT"
	echo "jarvisd:   $(sha256sum /in/jarvisd | cut -c1-16)… $(/in/jarvisd --version 2>/dev/null | head -n 1 || true)"
	echo "rootfs:    $(stat -c %s /out/rootfs.ubi) байт, sha256 $(sha256sum /out/rootfs.ubi | cut -d' ' -f1)"
	echo "objects:   $(wc -l < /out/fstree.txt)"
	echo "free est:  см. ubifs.info"
} > /out/BUILD-INFO.txt
cat /out/BUILD-INFO.txt
cd /out && sha256sum rootfs.ubi > SHA256SUMS.txt
echo
echo "готово: /out/rootfs.ubi"

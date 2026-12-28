#!/bin/bash
# SPDX-License-Identifier: MIT
# Проверка образа настоящим ядром Linux (раннер GitHub: ubuntu-24.04-arm, модули хоста):
# эмулятор NAND 256 МиБ с геометрией колонки (страница 2 КиБ, блок стирания 128 КиБ) → запись
# rootfs.ubi → UBI → монтирование UBIFS → проверки содержимого (tools/rootfs-test.sh).
# Ничего не прошивается — это симулятор.
#   tools/mount-test.sh build/out/rootfs.ubi
set -eu
IMG="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
[ -f "$IMG" ] || { echo "нет образа: $1" >&2; exit 2; }
HERE=$(cd "$(dirname "$0")" && pwd)
fail() { echo "ОШИБКА: $*" >&2; exit 1; }

sudo modprobe nandsim first_id_byte=0x98 second_id_byte=0xda third_id_byte=0x90 fourth_id_byte=0x15
sudo modprobe ubi
sudo modprobe ubifs
MTD="$(grep -m1 'NAND simulator' /proc/mtd | cut -d: -f1)"
echo "симулятор: /dev/$MTD — $(cat /sys/class/mtd/$MTD/size) байт, erase $(cat /sys/class/mtd/$MTD/erasesize), writesize $(cat /sys/class/mtd/$MTD/writesize)"
[ "$(cat /sys/class/mtd/$MTD/erasesize)" = 131072 ] || fail "геометрия симулятора не та"
[ "$(cat /sys/class/mtd/$MTD/size)" = 268435456 ] || fail "симулятор не на 256 МиБ: $(cat /sys/class/mtd/$MTD/size)"
sudo apt-get install -y -qq mtd-utils >/dev/null 2>&1 || true
sudo nandwrite -q "/dev/$MTD" "$IMG"
sudo ubiattach -m "${MTD#mtd}" -O 2048
echo "--- тома UBI:"
sudo ubinfo -d 0 -N rootfs | sed 's/^/   /'
MNT=$(mktemp -d)
sudo mount -t ubifs ubi0:rootfs "$MNT"
cleanup() { sudo umount "$MNT" 2>/dev/null || true; sudo ubidetach -m 0 2>/dev/null || true
	sudo rmmod ubifs ubi nandsim 2>/dev/null || true; rmdir "$MNT" 2>/dev/null || true; }
trap cleanup EXIT
echo "--- состояние (смонтировано ядром $(uname -r)):"
df -h "$MNT" | sed 's/^/   /'
SUDO=sudo bash "$HERE/rootfs-test.sh" "$MNT"
echo "OK: образ читается ядром, монтируется и проходит проверки"

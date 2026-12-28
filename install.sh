#!/bin/bash
# SPDX-License-Identifier: MIT
# Запуск в один шаг: скачивает ГОТОВЫЙ комплект с GitHub (его собрал конвейер), проверяет
# контрольную сумму, распаковывает в ~/Downloads и запускает установщик.
#
#   bash -c "$(curl -fsSL https://raw.githubusercontent.com/beeline09/capsula-mini-jarvis/main/install.sh)"
#
# Варианты:
#   ... install.sh v0.1.0        конкретный релиз
#   CHANNEL=nightly              собранный сегодня prerelease (по умолчанию — последний обычный релиз)
# Аргументы после тега передаются установщику (например --wifi, --restore-stock).
set -eu

REPO=beeline09/capsula-mini-jarvis
CHANNEL="${CHANNEL:-}"
TAG=""
case "${1:-}" in
	-v*|v*) TAG="$1"; shift ;;
esac

say() { printf '%s\n' "$*"; }
die() { printf '\nОШИБКА: %s\n' "$*" >&2; exit 1; }
sha256_of() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(uname -s)" = Darwin ] || die "это установщик для macOS"

API="https://api.github.com/repos/$REPO/releases"
say "→ спрашиваю GitHub о релизах…"
releases_json="$(curl -fsSL -H 'Accept: application/vnd.github+json' "$API?per_page=30")" \
	|| die "GitHub не отвечает ($API). Проверьте интернет."
pick() {  # pick JSON_ФИЛЬТР → "tag|asset|prerelease"
	printf '%s' "$releases_json" | python3 -I -c '
import json, sys
rels = json.load(sys.stdin)
mode, tag = sys.argv[1], sys.argv[2]
want_pre = mode == "nightly"
pick = None
for r in rels:
    is_pre = bool(r.get("prerelease"))
    if tag:
        if r.get("tag_name") != tag: continue
    else:
        if is_pre != want_pre: continue
    assets = [a["name"] for a in r.get("assets", []) if a["name"].endswith("-macos.zip")]
    if assets:
        pick = (r["tag_name"], assets[0]); break
if not pick: sys.exit(3)
print("%s|%s" % pick)' "$1" "$2" || die "не нашёл подходящего релиза ($1${2:+ $2})"
}
choice=""
if [ -n "$TAG" ]; then
	choice="$(pick tag "$TAG")"
elif [ "$CHANNEL" = nightly ]; then
	choice="$(pick nightly "")"
else
	choice="$(pick stable "")" || { say "обычного релиза ещё нет — беру nightly"; choice="$(pick nightly "")"; }
fi
RTAG="${choice%%|*}"; ASSET="${choice#*|}"
VER="${ASSET#capsula-mini-jarvis_}"; VER="${VER%-macos.zip}"
BASE="https://github.com/$REPO/releases/download/$RTAG"
DEST="$HOME/Downloads/capsula-mini-jarvis-$VER"
say "→ комплект $RTAG ($ASSET) → $DEST"
mkdir -p "$DEST"
cd "$DEST"
if [ ! -f "$ASSET" ] || [ "$(sha256_of "$ASSET")" != "$(curl -fsSL "$BASE/$ASSET.sha256" | cut -d' ' -f1)" ]; then
	say "→ скачиваю (~${SIZE:-?})…"
	curl -fL --retry 3 --progress-bar -o "$ASSET.part" "$BASE/$ASSET" || die "скачивание не удалось"
	mv -f "$ASSET.part" "$ASSET"
fi
curl -fsSL -o "$ASSET.sha256" "$BASE/$ASSET.sha256"
want="$(cut -d' ' -f1 "$ASSET.sha256")"
got="$(sha256_of "$ASSET")"
[ "$want" = "$got" ] || { rm -f "$ASSET"; die "контрольная сумма не сошлась (ожидалась $want, получена $got) — файл удалён, попробуйте ещё раз"; }
say "→ контрольная сумма в порядке"
rm -rf "capsula-mini-jarvis-$VER"
unzip -q -o "$ASSET" || die "архив не распаковывается"
[ -f "capsula-mini-jarvis-$VER/macos/install.sh" ] || die "в архиве нет установщика"
say "→ запускаю установщик"
exec bash "capsula-mini-jarvis-$VER/macos/install.sh" "$@"

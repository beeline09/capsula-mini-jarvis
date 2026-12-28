#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""plugins.json комплекта — реестр плагинов Jarvis (/data/opt/jarvisd/plugins.json).

Записи в том же виде, что заводит панель Jarvis: {enabled, installed_at, official, source,
settings}. Настройки с личными данными (город, адреса серверов, ключи) не вносятся — их
человек ставит себе сам в панели.
    make-plugins-json.py КАТАЛОГ_С_АРХИВАМИ КАТАЛОГ_conf ВЫХОД [время]
"""
import datetime
import json
import os
import sys
import zipfile

# настройки комплекта: id плагина → settings
KIT_SETTINGS = {
    "capsula-face": {"bright_night": 20, "ring": 100},
}
# плагины, что приходят из официального каталога (newfpv/YaJarvis)
OFFICIAL = {"weather", "training", "yandex-music", "homeassistant", "vosk"}


def main():
    zips_dir, conf_dir, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    now = sys.argv[4] if len(sys.argv) > 4 else datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")
    registry = {}
    for name in sorted(os.listdir(zips_dir)):
        if not name.endswith(".zip"):
            continue
        repo = name[: -len(".zip")].rsplit("-jarvis-plugin", 1)[0].replace("_", "/", 1)
        with zipfile.ZipFile(os.path.join(zips_dir, name)) as z:
            manifest = json.loads(z.read("plugin.json").decode("utf-8"))
        pid = manifest["id"]
        entry = {
            "enabled": True,
            "source": "newfpv/YaJarvis" if pid in OFFICIAL else repo,
            "official": pid in OFFICIAL,
            "installed_at": now,
        }
        settings = {}
        if pid == "radio":
            with open(os.path.join(conf_dir, "radio-stations.json"), encoding="utf-8") as f:
                stations = json.load(f)
            settings = {"default_station": stations["default_station"], "volume": stations["volume"], "stations": stations["stations"]}
        entry["settings"] = settings
        registry[pid] = entry
    # наш плагин кольца и дисплея собирается вместе с образом
    registry["capsula-face"] = {
        "enabled": True,
        "source": "file",
        "official": False,
        "installed_at": now,
        "settings": KIT_SETTINGS["capsula-face"],
    }
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(registry, f, ensure_ascii=False, indent=2)
        f.write("\n")
    print(f"plugins.json: {len(registry)} плагинов → {out_path}")


if __name__ == "__main__":
    main()

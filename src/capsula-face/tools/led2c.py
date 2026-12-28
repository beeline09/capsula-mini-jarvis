#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Перевести штатные анимации кольца Маруси (stock-led/*.json) в C-массивы.

Формат файла: список кадров {"duration": секунды, "colors": ["#RRGGBB" × 12]}; duration 0 —
кадр по умолчанию 1/60 с. «volume» и «volume_night» — не анимации, а 101 неподвижный кадр
по уровням громкости 0…100. Результат: stock_anim.h и stock_anim.c рядом с исходником.

    tools/led2c.py            # из stock-led/ в текущую папку плагина
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PLUGIN = os.path.dirname(HERE)

# имя файла без .json → (перечисление, цикл, кадры-уровни)
ANIMS = [
    ("listening_start", "LISTEN_START", 0, 0),
    ("listening", "LISTEN", 1, 0),
    ("thinking_loop", "THINK", 1, 0),
    ("speaking", "SPEAK", 1, 0),
    ("speaking_night", "SPEAK_NIGHT", 1, 0),
    ("next_track", "NEXT", 0, 0),
    ("prev_track", "PREV", 0, 0),
    ("start_track", "START", 0, 0),
    ("pause_track", "PAUSE", 0, 0),
    ("mic_on", "MIC_ON", 0, 0),
    ("mic_off", "MIC_OFF", 0, 0),
    ("ready", "READY", 0, 0),
    ("volume", "VOLUME", 0, 1),
    ("volume_night", "VOLUME_NIGHT", 0, 1),
    ("announcement", "ANNOUNCE", 0, 0),
    ("loading", "LOADING", 0, 0),
    ("BT_connected", "BT_ON", 0, 0),
    ("BT_disconnected", "BT_OFF", 0, 0),
    ("connection_error", "CONN_ERROR", 0, 0),
    ("listening_error", "LISTEN_ERROR", 0, 0),
    ("disco", "DISCO", 0, 0),
]
LEDS = 12
DEFAULT_US = 16600		# 1/60 с — длительность кадра, когда в файле 0


def load(name, levels):
    frames = json.load(open(os.path.join(PLUGIN, "stock-led", name + ".json"), encoding="utf-8"))
    px, dur = [], []
    for fr in frames:
        colors = fr["colors"]
        if len(colors) != LEDS:
            sys.exit(f"{name}: {len(colors)} светодиодов, ожидалось {LEDS}")
        for c in colors:
            c = c.lstrip("#")
            px += [int(c[0:2], 16), int(c[2:4], 16), int(c[4:6], 16)]
        d = fr.get("duration", 0) or 0
        if levels and d >= 1:		# volume.json: «16.6» в кадре-уровне — не время
            d = 0
        us = int(round(d * 1e6)) if d else DEFAULT_US
        if us > 65535 * 100:
            sys.exit(f"{name}: кадр длиннее 6.5 с")
        dur.append(max(1, (us + 50) // 100))
    return px, dur


def main():
    out_h = ['#ifndef CAPSULA_STOCK_ANIM_H',
             '#define CAPSULA_STOCK_ANIM_H',
             '/* Сгенерировано tools/led2c.py — не править руками. */',
             '#include <stdint.h>',
             '',
             'enum {']
    body = []
    table = []
    for name, sym, loop, levels in ANIMS:
        px, dur = load(name, levels)
        out_h.append(f'    A_{sym},')
        body.append(f'static const uint8_t px_{name}[] = {{')
        for i in range(0, len(px), 36):
            body.append('    ' + ','.join(f'0x{v:02x}' for v in px[i:i + 36]) + ',')
        body.append('};')
        body.append(f'static const uint16_t dur_{name}[] = {{{",".join(str(d) for d in dur)}}};')
        body.append('')
        table.append(f'    [A_{sym}] = {{ px_{name}, dur_{name}, {len(dur)}, {loop}, {levels} }},')
    out_h += ['    A_COUNT',
              '};',
              '',
              'struct stock_anim {',
              '    const uint8_t *px;		/* кадры подряд: 12 × RGB */',
              '    const uint16_t *dur;		/* длительность кадра, сотни микросекунд */',
              '    uint16_t frames;',
              '    uint8_t loop;		/* идти по кругу, пока не отменят */',
              '    uint8_t levels;		/* кадры — уровни громкости 0…100, не время */',
              '};',
              '',
              'extern const struct stock_anim stock_anims[A_COUNT];',
              '#define STOCK_LEDS 12',
              '',
              '#endif',
              '']
    out_c = ['/* Сгенерировано tools/led2c.py из штатных файлов прошивки — не править руками. */',
             '#include "stock_anim.h"',
             ''] + body + ['const struct stock_anim stock_anims[A_COUNT] = {'] + table + ['};', '']
    open(os.path.join(PLUGIN, "stock_anim.h"), "w", encoding="utf-8").write('\n'.join(out_h))
    open(os.path.join(PLUGIN, "stock_anim.c"), "w", encoding="utf-8").write('\n'.join(out_c))
    print(f"stock_anim.[ch]: {len(ANIMS)} анимаций, {sum(1 for _ in table)} записей")


if __name__ == '__main__':
    main()

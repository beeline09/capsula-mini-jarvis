// SPDX-License-Identifier: MIT
#ifndef CAPSULA_STOCK_ANIM_H
#define CAPSULA_STOCK_ANIM_H
/* Сгенерировано tools/led2c.py — не править руками. */
#include <stdint.h>

enum {
    A_LISTEN_START,
    A_LISTEN,
    A_THINK,
    A_SPEAK,
    A_SPEAK_NIGHT,
    A_NEXT,
    A_PREV,
    A_START,
    A_PAUSE,
    A_MIC_ON,
    A_MIC_OFF,
    A_READY,
    A_VOLUME,
    A_VOLUME_NIGHT,
    A_ANNOUNCE,
    A_LOADING,
    A_BT_ON,
    A_BT_OFF,
    A_CONN_ERROR,
    A_LISTEN_ERROR,
    A_DISCO,
    A_COUNT
};

struct stock_anim {
    const uint8_t *px;		/* кадры подряд: 12 × RGB */
    const uint16_t *dur;		/* длительность кадра, сотни микросекунд */
    uint16_t frames;
    uint8_t loop;		/* идти по кругу, пока не отменят */
    uint8_t levels;		/* кадры — уровни громкости 0…100, не время */
};

extern const struct stock_anim stock_anims[A_COUNT];
#define STOCK_LEDS 12

#endif

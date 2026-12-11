/*
 * bt_serial.h — the resident side of hb_bt.h (see bt_serial.c).
 * SPDX-License-Identifier: MIT
 */
#ifndef BT_SERIAL_H
#define BT_SERIAL_H

#include "hb_bt.h"

void bt_serial_init(void);
/* Upkeep from the dispatch hook: device changes, received data, the lease. Returns at once while
 * no link is in progress or open. */
void bt_serial_poll(void);
const hb_bt_api_t *bt_serial_api(void);

#endif

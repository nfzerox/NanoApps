/*
 * bt_link.h — one Bluetooth serial link: from "a device is connected for audio" to an open RFCOMM
 * channel carrying an app's messages.
 *
 *   SDP (L2CAP PSM 1)    find the RFCOMM server channel of the requested service (bt_sdp.c)
 *   RFCOMM (PSM 3)       open the multiplexer and that channel (bt_rfcomm.c)
 *   data                 a queue of outgoing messages (one RFCOMM frame each) and a received-byte FIFO
 *
 * Pure logic over a small L2CAP interface (bt_l2_t), so it runs on a desktop against a simulated
 * device (tools/test_bt_link.c). Single-threaded: everything is driven from bt_link_poll(); received
 * L2CAP payloads are handed in from the same thread (the nano's receive callback only queues them).
 * SPDX-License-Identifier: MIT
 */
#ifndef BT_LINK_H
#define BT_LINK_H

#include <stdint.h>
#include "hb_bt.h"
#include "bt_rfcomm.h"

#define BT_PSM_SDP     0x0001u
#define BT_PSM_RFCOMM  0x0003u

enum {                      /* bt_l2_t.state() */
    BT_CH_NONE = 0,         /* no channel of ours */
    BT_CH_PENDING = 1,      /* open issued, not yet usable */
    BT_CH_OPEN = 2,         /* ours and open */
    BT_CH_FOREIGN = 3,      /* someone else (the firmware) has this PSM open to the device */
};
#define BT_L2_NOT_READY 0x194   /* the firmware's "no channel for this cid yet" write status */

typedef struct {
    int (*open)(void *ctx, uint16_t psm);       /* 0: open issued; else the firmware's error code */
    int (*state)(void *ctx, uint16_t psm);      /* BT_CH_* */
    int (*write)(void *ctx, uint16_t psm, const uint8_t *p, unsigned n);  /* 0, BT_L2_NOT_READY, or error */
    void *ctx;
} bt_l2_t;

#define BT_TX_SLOTS   8u
#define BT_RX_FIFO    2048u      /* power of two */
#define BT_SDP_BUF    1024u

typedef struct {
    bt_l2_t l2;
    uint8_t phase;              /* hb_bt_phase_t */
    uint8_t err;                /* hb_bt_err_t */
    int detail;
    uint32_t t_phase;           /* when the current phase began */
    uint32_t t_retry;           /* earliest next write attempt (not-ready back-off) */

    hb_bt_service_t svc[HB_BT_MAX_SERVICES];
    unsigned n_svc;

    /* SDP */
    uint16_t sdp_tid;
    uint8_t sdp_cont[17];
    unsigned sdp_cont_len;
    uint8_t sdp_acc[BT_SDP_BUF];
    unsigned sdp_acc_len;
    uint8_t sdp_req[48];
    unsigned sdp_req_len;
    uint8_t sdp_sent;
    uint8_t sdp_tries;          /* resends of the current request */
    int channel;                /* RFCOMM server channel, -1 unknown */
    uint8_t mux_up;             /* our RFCOMM L2CAP channel still carries our open multiplexer */
    uint8_t l2_open_issued;     /* RFC_OPEN: we asked the firmware for a new RFCOMM L2CAP channel */
    int match;                  /* index into svc, -1 unknown */

    rfc_t rfc;

    /* outgoing messages; [tx_r] goes next */
    struct { uint16_t len; uint8_t d[HB_BT_MAX_WRITE]; } tx[BT_TX_SLOTS];
    unsigned tx_r, tx_w;
    /* received bytes */
    uint8_t rx[BT_RX_FIFO];
    uint32_t rx_r, rx_w;

    /* diagnostics */
    uint32_t rx_bytes, tx_bytes, rx_dropped, l2_writes, l2_not_ready, sdp_resends;
} bt_link_t;

void bt_link_init(bt_link_t *s, const bt_l2_t *l2);
/* Begin connecting to the first of svc[0..n) the device offers (no-op unless idle or failed).
 * channel > 0: skip SDP and use it (a channel found earlier for the same device and services). */
void bt_link_open(bt_link_t *s, const hb_bt_service_t *svc, unsigned n, int channel, int match, uint32_t now);
/* Close the RFCOMM data channel (the multiplexer stays open for the next session); back to idle. */
void bt_link_close(bt_link_t *s);
/* Fail with err (e.g. HB_BT_ERR_NO_DEVICE when the device went away). */
void bt_link_fail(bt_link_t *s, uint8_t err, int detail, uint32_t now);
void bt_link_poll(bt_link_t *s, uint32_t now);
/* One received L2CAP payload for psm. */
void bt_link_rx(bt_link_t *s, uint16_t psm, const uint8_t *p, unsigned n, uint32_t now);
/* Queue one outgoing message. 0 or HB_BT_E_*. */
int bt_link_write(bt_link_t *s, const uint8_t *p, unsigned n);
/* Take up to cap received bytes. */
unsigned bt_link_read(bt_link_t *s, uint8_t *p, unsigned cap);
unsigned bt_link_queued(const bt_link_t *s);

#endif

/*
 * bt_rfcomm.h — a minimal RFCOMM (TS 07.10 as profiled by Bluetooth) *client* over one L2CAP channel.
 *
 * Just enough to reach one server channel on a headset: open the multiplexer (SABM DLCI 0), negotiate
 * the data channel with credit-based flow control (PN), open it (SABM), exchange modem status (MSC),
 * then carry bytes in UIH frames, granting credits back as frames arrive. Mux commands from the peer
 * (MSC, RPN, RLS, Test, FCon/FCoff, PN) are answered; anything else gets NSC.
 *
 * Pure logic: no I/O. The owner calls rfc_on_l2cap_data() with each received L2CAP payload and
 * rfc_tick() periodically; outgoing L2CAP payloads leave through the send callback.
 * SPDX-License-Identifier: MIT
 */
#ifndef BT_RFCOMM_H
#define BT_RFCOMM_H

#include <stdint.h>

typedef enum {
    RFC_IDLE = 0,
    RFC_MUX_SABM,       /* SABM on DLCI 0 sent, waiting for UA */
    RFC_PN,             /* PN sent, waiting for its response */
    RFC_DLC_SABM,       /* SABM on the data DLCI sent, waiting for UA */
    RFC_OPEN,           /* data channel open */
    RFC_FAILED,
} rfc_state_t;

typedef enum {
    RFC_ERR_NONE = 0,
    RFC_ERR_MUX_TIMEOUT,
    RFC_ERR_MUX_REFUSED,      /* DM on DLCI 0 */
    RFC_ERR_PN_TIMEOUT,
    RFC_ERR_DLC_TIMEOUT,
    RFC_ERR_DLC_REFUSED,      /* DM on the data DLCI: no such server channel */
    RFC_ERR_SEND,             /* the L2CAP write failed */
    RFC_ERR_REMOTE_CLOSED,    /* peer sent DISC */
} rfc_err_t;

/* Returns 0 on success, RFC_SEND_LATER if the transport cannot take the frame yet (the nano's L2CAP
 * says "not ready" until the peer has accepted the channel), any other value is a transport error.
 * During the open sequence a LATER frame is resent after RFC_LATER_MS without spending a retry. */
typedef int (*rfc_send_fn)(void *ctx, const uint8_t *data, unsigned len);
#define RFC_SEND_LATER  (-2)
#define RFC_LATER_MS    250u
#define RFC_LATER_MAX   40u      /* ~10 s of "not ready" before giving up */
typedef void (*rfc_data_fn)(void *ctx, const uint8_t *data, unsigned len);

#define RFC_MAX_FRAME   300u     /* largest frame we build or accept (N1 + header + credit + FCS) */
#define RFC_TX_SLOTS    8u       /* rotating TX buffers: the firmware writer may reference, not copy */

typedef struct {
    rfc_state_t state;
    rfc_err_t err;
    uint8_t server_channel;   /* 1..30 */
    uint8_t dlci;             /* server_channel * 2 (we initiate the session) */
    uint8_t cfc;              /* credit-based flow control agreed */
    uint16_t n1;              /* max information field size agreed */
    int tx_credits;           /* frames we may still send (CFC) */
    int rx_credits;           /* frames the peer may still send before we grant more */
    uint8_t peer_fc;          /* peer asked us to stop (FCoff / MSC FC bit), non-CFC only */
    uint8_t msc_sent, msc_got;
    uint32_t t_sent;          /* when the pending command went out */
    uint8_t retries;
    uint8_t later;            /* the pending command could not be sent yet */
    uint8_t later_count;
    int last_send_rc;
    uint8_t mux_up;           /* the multiplexer is open (as far as we know) */
    uint8_t mux_assumed;      /* started on a multiplexer left open by an earlier session, unconfirmed */

    /* diagnostics */
    unsigned rx_frames, rx_bad_fcs, rx_bytes, tx_frames, tx_bytes;

    rfc_send_fn send;
    rfc_data_fn on_data;
    void *ctx;

    uint8_t tx[RFC_TX_SLOTS][RFC_MAX_FRAME];
    unsigned tx_slot;
} rfc_t;

void rfc_init(rfc_t *r, rfc_send_fn send, rfc_data_fn on_data, void *ctx);
/* Start the session towards server_channel. Call once the L2CAP channel is open. */
/* mux_up: the multiplexer from an earlier session on this L2CAP channel is still open; go straight
 * to PN. If the peer refuses that (DM on DLCI 0) or doesn't answer, open the multiplexer first. */
int rfc_start(rfc_t *r, uint8_t server_channel, int mux_up, uint32_t now_ms);
/* One received L2CAP payload (= one RFCOMM frame). */
void rfc_on_l2cap_data(rfc_t *r, const uint8_t *p, unsigned len, uint32_t now_ms);
/* Timeouts and retransmission of the open sequence. */
void rfc_tick(rfc_t *r, uint32_t now_ms);
/* Close the data channel and the multiplexer (DISC, no wait for UA); back to RFC_IDLE. */
void rfc_close(rfc_t *r);
/* Close only the data channel (DISC, no wait for UA); back to RFC_IDLE, mux_up kept. Some devices
 * (Soundcore P40i) refuse a new multiplexer on an L2CAP channel whose multiplexer was closed, and
 * the nano can't close the L2CAP channel, so the next session reuses this multiplexer instead. */
void rfc_close_dlc(rfc_t *r);
/* Send bytes on the data channel. Returns bytes accepted (0 if not open or out of credits). */
unsigned rfc_write(rfc_t *r, const uint8_t *data, unsigned len);
/* Whether rfc_write() can take a frame right now. */
int rfc_can_write(const rfc_t *r);

/* Exposed for tests. */
uint8_t rfc_fcs(const uint8_t *p, unsigned n);
/* Build one frame; returns its length (0 if it would not fit). credits < 0: none. */
unsigned rfc_frame(uint8_t *out, unsigned cap, uint8_t addr, uint8_t ctrl,
                   const uint8_t *info, unsigned info_len, int credits);

#endif

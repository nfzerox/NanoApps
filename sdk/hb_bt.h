/*
 * hb_bt.h — a Bluetooth serial (RFCOMM) link to the connected headphones.
 *
 * The nano's firmware has no RFCOMM, but many headphones take their settings over a serial port
 * service (Soundcore, Sony, Jabra, ...). The resident opens that service on the device the nano is
 * playing to (its A2DP sink), with its own SDP lookup and RFCOMM client on top of the firmware's
 * L2CAP channels, and hands apps a message pipe:
 *
 *     const hb_bt_api_t *bt = hb_bt();
 *     hb_bt_service_t svc[1];
 *     hb_bt_uuid16(&svc[0], 0x1101);                  // Serial Port Profile
 *     if (bt && bt->open(svc, 1) == 0) { ... }
 *
 *     // every frame:
 *     bt->poll();
 *     hb_bt_status_t st; bt->status(&st);
 *     if (st.phase == HB_BT_OPEN) {
 *         bt->write(msg, len);                        // one message, sent as one RFCOMM frame
 *         n = bt->read(buf, sizeof buf);              // bytes received, as a stream
 *     }
 *
 * Rules:
 *   - Call from the UI task (an LVGL frame callback), never from a touch handler.
 *   - poll() while you use the link: the resident's own dispatch is quiet while an app is in front.
 *     A link with no API call for HB_BT_LEASE_MS is closed (at the latest on the next API call, by any
 *     app): that is how it ends when your app exits.
 *   - One link at a time, system wide, to the device currently connected for audio.
 *   - The resident owns every buffer and callback the firmware keeps: apps are unloaded on exit.
 *
 * Firmware 1.1.2 (39A10023) only, like the rest of the resident. The firmware routines it uses were
 * found by n7airpods (github.com/danfragoso/n7airpods). See system/silver_resident/bt_serial.c.
 * SPDX-License-Identifier: MIT
 */
#ifndef HB_BT_H
#define HB_BT_H

#include <stdint.h>

#define HB_BT_API_MAGIC      0x5354424bu   /* 'KBTS' */
#define HB_BT_API_VERSION    1u
#define HB_BT_MAX_SERVICES   4
#define HB_BT_MAX_WRITE      256u          /* largest message write() takes */
#define HB_BT_LEASE_MS       5000u

/* A service to look for, by its class UUID (big-endian, as in SDP). Bits where mask is 0 are
 * ignored, for vendors that number their services. */
typedef struct {
    uint8_t uuid[16];
    uint8_t mask[16];
} hb_bt_service_t;

typedef enum {
    HB_BT_IDLE = 0,
    HB_BT_SDP_OPEN,         /* opening the SDP channel */
    HB_BT_SDP_QUERY,        /* asking which RFCOMM channel carries the service */
    HB_BT_RFC_OPEN,         /* opening the RFCOMM L2CAP channel */
    HB_BT_RFC_SETUP,        /* RFCOMM multiplexer and channel negotiation */
    HB_BT_OPEN,             /* read() and write() work */
    HB_BT_FAILED,           /* see err; open() again to retry */
} hb_bt_phase_t;

typedef enum {
    HB_BT_ERR_NONE = 0,
    HB_BT_ERR_NO_DEVICE,        /* nothing is connected for audio (or it went away) */
    HB_BT_ERR_L2CAP_OPEN,       /* detail: the firmware's return code */
    HB_BT_ERR_L2CAP_TIMEOUT,    /* detail: the PSM */
    HB_BT_ERR_SDP,              /* SDP error response or malformed answer */
    HB_BT_ERR_SDP_TIMEOUT,
    HB_BT_ERR_NO_SERVICE,       /* the device offers none of the services asked for */
    HB_BT_ERR_RFCOMM,           /* detail: RFCOMM error (timeouts, refused channel, send failure) */
    HB_BT_ERR_RFCOMM_BUSY,      /* the firmware already holds an RFCOMM session to this device */
    HB_BT_ERR_CLOSED,           /* the device closed the channel */
} hb_bt_err_t;

typedef struct {
    uint32_t size;              /* sizeof(hb_bt_status_t), set by the caller */
    uint8_t phase;              /* hb_bt_phase_t */
    uint8_t err;                /* hb_bt_err_t, when phase == HB_BT_FAILED */
    uint8_t device;             /* 1: a device is connected for audio; bd holds its address */
    int8_t  channel;            /* RFCOMM server channel, -1 unknown */
    int8_t  match;              /* index into the services passed to open(), -1 unknown */
    uint8_t bd[6];
    int32_t detail;
    uint32_t rx_bytes, tx_bytes;
    uint32_t rx_dropped;        /* bytes lost because read() was not called often enough */
    uint32_t tx_queued;         /* messages waiting for RFCOMM credits */
} hb_bt_status_t;

#define HB_BT_E_NOT_OPEN   (-1)
#define HB_BT_E_FULL       (-2)
#define HB_BT_E_TOO_BIG    (-3)
#define HB_BT_E_NO_DEVICE  (-4)
#define HB_BT_E_ARG        (-5)

typedef struct {
    uint32_t magic;             /* HB_BT_API_MAGIC */
    uint32_t version;           /* HB_BT_API_VERSION */
    uint32_t size;              /* sizeof(hb_bt_api_t) */
    /* Drive the link: deliver received data, time out, retransmit. Cheap when idle. */
    void (*poll)(void);
    /* Connect to the first of services[0..count) the audio device offers. Asynchronous: watch
     * status(). Opening the same services while open or connecting keeps that link. Returns 0
     * or HB_BT_E_*. */
    int (*open)(const hb_bt_service_t *services, int count);
    /* Close the link (RFCOMM DISC on the data channel; the multiplexer stays up for the next open). */
    void (*close)(void);
    void (*status)(hb_bt_status_t *st);
    /* Queue one message (1..HB_BT_MAX_WRITE bytes). 0, or HB_BT_E_NOT_OPEN / _FULL / _TOO_BIG. */
    int (*write)(const void *data, unsigned len);
    /* Copy up to cap received bytes out. Returns the count (0 when none). */
    int (*read)(void *buf, unsigned cap);
} hb_bt_api_t;

/* The resident's slot in hb_shared (check magic first: older residents end before it). */
#define HB_BT_SLOT_MAGIC   0x5354425bu   /* '[BTS' */
typedef struct {
    uint32_t magic;
    const hb_bt_api_t *(*get)(void);
} hb_bt_slot_t;

/* NULL when the resident is too old or the API is unavailable. */
const hb_bt_api_t *hb_bt(void);

/* Fill s with a 16-bit Bluetooth SIG UUID (0000xxxx-0000-1000-8000-00805f9b34fb), all bits matched. */
void hb_bt_uuid16(hb_bt_service_t *s, uint16_t uuid16);

#endif

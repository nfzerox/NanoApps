/*
 * bnep.h — BNEP 1.0 packet codec for a PANU talking to a NAP (Bluetooth PAN).
 *
 * Pure functions with no firmware or lwIP dependencies, so the host test
 * (tests/test_bnep.c) exercises exactly the code that runs on the iPod.
 */
#ifndef NETD_BNEP_H
#define NETD_BNEP_H

#include <stdint.h>
#include <stddef.h>

#define BNEP_PSM                0x000fu
#define BNEP_MIN_MTU            1691u   /* BNEP spec minimum L2CAP MTU            */
#define BNEP_UUID_PANU          0x1115u
#define BNEP_UUID_NAP           0x1116u

#define BNEP_GENERAL_ETHERNET            0x00
#define BNEP_CONTROL                     0x01
#define BNEP_COMPRESSED_ETHERNET         0x02
#define BNEP_COMPRESSED_SRC_ONLY         0x03
#define BNEP_COMPRESSED_DST_ONLY         0x04
#define BNEP_TYPE_MASK                   0x7f
#define BNEP_EXT_FLAG                    0x80

#define BNEP_CTRL_NOT_UNDERSTOOD         0x00
#define BNEP_CTRL_SETUP_REQ              0x01
#define BNEP_CTRL_SETUP_RSP              0x02
#define BNEP_CTRL_FILTER_NET_SET         0x03
#define BNEP_CTRL_FILTER_NET_RSP         0x04
#define BNEP_CTRL_FILTER_MULTI_SET       0x05
#define BNEP_CTRL_FILTER_MULTI_RSP       0x06

#define BNEP_SETUP_SUCCESS               0x0000
#define BNEP_SETUP_NOT_ALLOWED           0x0004
#define BNEP_FILTER_UNSUPPORTED          0x0001

#define ETH_HDR_LEN  14
#define ETH_ADDR_LEN 6

/* Result of parsing one received BNEP packet. */
typedef enum {
    BNEP_RX_INVALID = 0,     /* malformed: drop                                */
    BNEP_RX_FRAME,           /* an Ethernet frame was produced in `frame`      */
    BNEP_RX_CONTROL,         /* a control message; see `ctrl`                  */
} bnep_rx_kind_t;

typedef struct {
    uint8_t  type;           /* BNEP_CTRL_*                                    */
    uint16_t value;          /* setup/filter response code                      */
    uint16_t dst_uuid;       /* setup request                                   */
    uint16_t src_uuid;
    /* A reply netd must send back (len 0 = none). */
    uint8_t  reply[8];
    uint8_t  reply_len;
} bnep_ctrl_t;

/* Parse `pkt` received from `remote`, addressed to `local`. For a data packet
 * the reconstructed Ethernet frame (dst, src, ethertype, payload) is written to
 * `frame` (capacity `frame_cap`), its length to *frame_len. Extension headers
 * on data packets are skipped; the spec lets a receiver ignore unknown
 * extensions. Control packets carrying extensions are rejected as invalid
 * (PAN peers do not send them). */
bnep_rx_kind_t bnep_parse(const uint8_t *pkt, size_t len,
                          const uint8_t local[6], const uint8_t remote[6],
                          uint8_t *frame, size_t frame_cap, size_t *frame_len,
                          bnep_ctrl_t *ctrl);

/* Encode an Ethernet frame (>= 14 bytes) for transmission to `remote`, using
 * the most compact header the addresses allow. Returns the BNEP length, or 0
 * if `out_cap` is too small or the frame is malformed. */
size_t bnep_encode_frame(const uint8_t *frame, size_t frame_len,
                         const uint8_t local[6], const uint8_t remote[6],
                         uint8_t *out, size_t out_cap);

/* Setup connection request: PANU (us) -> NAP (phone). Returns its length. */
size_t bnep_encode_setup_req(uint8_t *out, size_t out_cap);

#endif

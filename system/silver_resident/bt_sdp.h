/*
 * bt_sdp.h — the one SDP query the serial link needs: which RFCOMM server channel carries a service.
 *
 * One ServiceSearchAttributeRequest for every RFCOMM-based record (attributes 0x0001 ServiceClassIDList
 * and 0x0004 ProtocolDescriptorList), reassembled across continuations, then the record whose class
 * matches the caller's services best (lowest index first) gives the channel.
 * SPDX-License-Identifier: MIT
 */
#ifndef BT_SDP_H
#define BT_SDP_H

#include <stdint.h>
#include "hb_bt.h"

#define SDP_MAX_CONT 17u

unsigned sdp_build_request(uint8_t *out, unsigned cap, uint16_t tid,
                           const uint8_t *cont, unsigned cont_len);

/* Parse a ServiceSearchAttributeResponse. Returns 1 on success and points *lists at this PDU's
 * AttributeLists fragment and *cont at the continuation state (cont_len 0 when complete);
 * 0 if it is not a response to tid; -1 if it is an SDP error response or malformed. */
int sdp_parse_response(const uint8_t *pdu, unsigned len, uint16_t tid,
                       const uint8_t **lists, unsigned *lists_len,
                       const uint8_t **cont, unsigned *cont_len);

/* Search the reassembled AttributeLists. Returns the RFCOMM channel (1..30) of the record matching
 * the earliest entry of svc[0..n), or -1; *match gets that entry's index (-1 when none). */
int sdp_find_channel(const uint8_t *lists, unsigned len, const hb_bt_service_t *svc, unsigned n,
                     int *match);

#endif

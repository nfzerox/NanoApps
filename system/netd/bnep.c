/*
 * bnep.c — BNEP 1.0 codec (see bnep.h).
 */
#include "bnep.h"

static void copy(uint8_t *d, const uint8_t *s, size_t n)
{
    while (n--)
        *d++ = *s++;
}

static int addr_eq(const uint8_t *a, const uint8_t *b)
{
    for (unsigned i = 0; i < ETH_ADDR_LEN; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* Skip a chain of extension headers starting at *pos. Returns 0 if truncated. */
static int skip_extensions(const uint8_t *pkt, size_t len, size_t *pos)
{
    for (;;) {
        if (*pos + 2 > len)
            return 0;
        uint8_t ext = pkt[*pos];
        size_t elen = pkt[*pos + 1];
        if (*pos + 2 + elen > len)
            return 0;
        *pos += 2 + elen;
        if (!(ext & BNEP_EXT_FLAG))
            return 1;
    }
}

/* Read a UUID of `size` bytes (2, 4 or 16) as a 16-bit short UUID when it is
 * one (16-byte UUIDs must use the Bluetooth base). Returns 0xffff otherwise. */
static uint16_t short_uuid(const uint8_t *p, size_t size)
{
    static const uint8_t base[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                      0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb };
    if (size == 2)
        return be16(p);
    if (size == 4)
        return (p[0] || p[1]) ? 0xffff : be16(p + 2);
    if (size == 16) {
        if (p[0] || p[1])
            return 0xffff;
        for (unsigned i = 0; i < 12; i++)
            if (p[4 + i] != base[i])
                return 0xffff;
        return be16(p + 2);
    }
    return 0xffff;
}

static bnep_rx_kind_t parse_control(const uint8_t *pkt, size_t len, size_t pos,
                                    bnep_ctrl_t *ctrl)
{
    if (pos >= len)
        return BNEP_RX_INVALID;
    ctrl->type = pkt[pos++];
    ctrl->reply_len = 0;
    switch (ctrl->type) {
    case BNEP_CTRL_SETUP_RSP:
    case BNEP_CTRL_FILTER_NET_RSP:
    case BNEP_CTRL_FILTER_MULTI_RSP:
        if (pos + 2 > len)
            return BNEP_RX_INVALID;
        ctrl->value = be16(pkt + pos);
        return BNEP_RX_CONTROL;

    case BNEP_CTRL_SETUP_REQ: {
        if (pos + 1 > len)
            return BNEP_RX_INVALID;
        size_t size = pkt[pos++];
        if (pos + 2 * size > len)
            return BNEP_RX_INVALID;
        ctrl->dst_uuid = short_uuid(pkt + pos, size);
        ctrl->src_uuid = short_uuid(pkt + pos + size, size);
        /* A NAP never needs to set up a connection to a PANU; refuse anything
         * but the role pair this link already has. */
        uint16_t code = (ctrl->dst_uuid == BNEP_UUID_PANU && ctrl->src_uuid == BNEP_UUID_NAP)
                        ? BNEP_SETUP_SUCCESS : BNEP_SETUP_NOT_ALLOWED;
        ctrl->reply[0] = BNEP_CONTROL;
        ctrl->reply[1] = BNEP_CTRL_SETUP_RSP;
        put_be16(ctrl->reply + 2, code);
        ctrl->reply_len = 4;
        return BNEP_RX_CONTROL;
    }

    case BNEP_CTRL_FILTER_NET_SET:
    case BNEP_CTRL_FILTER_MULTI_SET:
        if (pos + 2 > len || pos + 2 + be16(pkt + pos) > len)
            return BNEP_RX_INVALID;
        /* Filtering is optional; accept everything and say so. */
        ctrl->reply[0] = BNEP_CONTROL;
        ctrl->reply[1] = (uint8_t)(ctrl->type + 1);
        put_be16(ctrl->reply + 2, BNEP_FILTER_UNSUPPORTED);
        ctrl->reply_len = 4;
        return BNEP_RX_CONTROL;

    case BNEP_CTRL_NOT_UNDERSTOOD:
        return BNEP_RX_CONTROL;

    default:
        ctrl->reply[0] = BNEP_CONTROL;
        ctrl->reply[1] = BNEP_CTRL_NOT_UNDERSTOOD;
        ctrl->reply[2] = ctrl->type;
        ctrl->reply_len = 3;
        return BNEP_RX_CONTROL;
    }
}

bnep_rx_kind_t bnep_parse(const uint8_t *pkt, size_t len,
                          const uint8_t local[6], const uint8_t remote[6],
                          uint8_t *frame, size_t frame_cap, size_t *frame_len,
                          bnep_ctrl_t *ctrl)
{
    if (len < 1)
        return BNEP_RX_INVALID;
    uint8_t type = pkt[0] & BNEP_TYPE_MASK;
    int has_ext = (pkt[0] & BNEP_EXT_FLAG) != 0;
    size_t pos = 1;
    const uint8_t *dst = local;
    const uint8_t *src = remote;

    if (type == BNEP_CONTROL) {
        /* A control packet with extensions carries them after the control body;
         * the body length depends on the type, so only extension-free control
         * packets are parsed (extensions on control packets are not used by
         * PAN implementations). */
        if (has_ext)
            return BNEP_RX_INVALID;
        return parse_control(pkt, len, pos, ctrl);
    }

    switch (type) {
    case BNEP_GENERAL_ETHERNET:
        if (pos + 12 > len)
            return BNEP_RX_INVALID;
        dst = pkt + pos;
        src = pkt + pos + 6;
        pos += 12;
        break;
    case BNEP_COMPRESSED_ETHERNET:
        break;
    case BNEP_COMPRESSED_SRC_ONLY:
        if (pos + 6 > len)
            return BNEP_RX_INVALID;
        src = pkt + pos;
        pos += 6;
        break;
    case BNEP_COMPRESSED_DST_ONLY:
        if (pos + 6 > len)
            return BNEP_RX_INVALID;
        dst = pkt + pos;
        pos += 6;
        break;
    default:
        return BNEP_RX_INVALID;
    }
    if (pos + 2 > len)
        return BNEP_RX_INVALID;
    const uint8_t *proto = pkt + pos;
    pos += 2;
    if (has_ext && !skip_extensions(pkt, len, &pos))
        return BNEP_RX_INVALID;

    size_t payload = len - pos;
    if (ETH_HDR_LEN + payload > frame_cap)
        return BNEP_RX_INVALID;
    copy(frame, dst, 6);
    copy(frame + 6, src, 6);
    frame[12] = proto[0];
    frame[13] = proto[1];
    copy(frame + ETH_HDR_LEN, pkt + pos, payload);
    *frame_len = ETH_HDR_LEN + payload;
    return BNEP_RX_FRAME;
}

size_t bnep_encode_frame(const uint8_t *frame, size_t frame_len,
                         const uint8_t local[6], const uint8_t remote[6],
                         uint8_t *out, size_t out_cap)
{
    if (frame_len < ETH_HDR_LEN)
        return 0;
    const uint8_t *dst = frame;
    const uint8_t *src = frame + 6;
    size_t payload = frame_len - ETH_HDR_LEN;
    int dst_remote = addr_eq(dst, remote);
    int src_local = addr_eq(src, local);
    size_t hdr;
    uint8_t *p = out;

    if (dst_remote && src_local)
        hdr = 1;
    else if (src_local || dst_remote)
        hdr = 7;
    else
        hdr = 13;
    if (hdr + 2 + payload > out_cap)
        return 0;

    if (dst_remote && src_local) {
        *p++ = BNEP_COMPRESSED_ETHERNET;
    } else if (src_local) {
        *p++ = BNEP_COMPRESSED_DST_ONLY;
        copy(p, dst, 6);
        p += 6;
    } else if (dst_remote) {
        *p++ = BNEP_COMPRESSED_SRC_ONLY;
        copy(p, src, 6);
        p += 6;
    } else {
        *p++ = BNEP_GENERAL_ETHERNET;
        copy(p, dst, 6);
        copy(p + 6, src, 6);
        p += 12;
    }
    *p++ = frame[12];
    *p++ = frame[13];
    copy(p, frame + ETH_HDR_LEN, payload);
    return hdr + 2 + payload;
}

size_t bnep_encode_setup_req(uint8_t *out, size_t out_cap)
{
    if (out_cap < 7)
        return 0;
    out[0] = BNEP_CONTROL;
    out[1] = BNEP_CTRL_SETUP_REQ;
    out[2] = 2;                       /* UUID size */
    put_be16(out + 3, BNEP_UUID_NAP);  /* destination service */
    put_be16(out + 5, BNEP_UUID_PANU); /* source service      */
    return 7;
}

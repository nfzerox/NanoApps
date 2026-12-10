/*
 * Host unit test for the BNEP codec (system/netd/bnep.c).
 *   cc -std=c99 -Wall -Wextra -I.. -o /tmp/test_bnep test_bnep.c ../bnep.c && /tmp/test_bnep
 */
#include <stdio.h>
#include <string.h>
#include "bnep.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static const uint8_t LOCAL[6]  = { 0x02, 0x00, 0x00, 0x00, 0x10, 0x01 };
static const uint8_t REMOTE[6] = { 0x02, 0x00, 0x00, 0x00, 0x20, 0x02 };
static const uint8_t BCAST[6]  = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t OTHER[6]  = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };

static size_t make_frame(uint8_t *f, const uint8_t *dst, const uint8_t *src, uint16_t proto,
                         size_t payload)
{
    memcpy(f, dst, 6);
    memcpy(f + 6, src, 6);
    f[12] = (uint8_t)(proto >> 8);
    f[13] = (uint8_t)proto;
    for (size_t i = 0; i < payload; i++)
        f[14 + i] = (uint8_t)(i * 7 + 3);
    return 14 + payload;
}

static void roundtrip(const uint8_t *dst, const uint8_t *src, uint8_t want_type, size_t want_hdr)
{
    uint8_t frame[1600], pkt[1700], back[1600];
    size_t flen = make_frame(frame, dst, src, 0x0800, 1500);
    size_t plen = bnep_encode_frame(frame, flen, LOCAL, REMOTE, pkt, sizeof pkt);
    CHECK(plen == want_hdr + 2 + 1500);
    CHECK(pkt[0] == want_type);
    /* The receiver swaps roles: the packet arrives at REMOTE from LOCAL. */
    size_t blen = 0;
    bnep_ctrl_t ctrl;
    bnep_rx_kind_t k = bnep_parse(pkt, plen, REMOTE, LOCAL, back, sizeof back, &blen, &ctrl);
    CHECK(k == BNEP_RX_FRAME);
    CHECK(blen == flen);
    CHECK(memcmp(back, frame, flen) == 0);
}

int main(void)
{
    /* Encoding picks the most compact header and parsing restores the frame. */
    roundtrip(REMOTE, LOCAL, BNEP_COMPRESSED_ETHERNET, 1);
    roundtrip(BCAST, LOCAL, BNEP_COMPRESSED_DST_ONLY, 7);
    roundtrip(REMOTE, OTHER, BNEP_COMPRESSED_SRC_ONLY, 7);
    roundtrip(BCAST, OTHER, BNEP_GENERAL_ETHERNET, 13);

    /* Output buffer too small. */
    {
        uint8_t frame[100], pkt[50];
        size_t flen = make_frame(frame, REMOTE, LOCAL, 0x0800, 60);
        CHECK(bnep_encode_frame(frame, flen, LOCAL, REMOTE, pkt, sizeof pkt) == 0);
        CHECK(bnep_encode_frame(frame, 10, LOCAL, REMOTE, pkt, sizeof pkt) == 0);
    }

    /* Setup request bytes. */
    {
        uint8_t out[16];
        static const uint8_t want[] = { 0x01, 0x01, 0x02, 0x11, 0x16, 0x11, 0x15 };
        CHECK(bnep_encode_setup_req(out, sizeof out) == sizeof want);
        CHECK(memcmp(out, want, sizeof want) == 0);
        CHECK(bnep_encode_setup_req(out, 3) == 0);
    }

    /* Setup response success / failure. */
    {
        static const uint8_t ok[] = { 0x01, 0x02, 0x00, 0x00 };
        static const uint8_t no[] = { 0x01, 0x02, 0x00, 0x04 };
        uint8_t f[64];
        size_t fl;
        bnep_ctrl_t c;
        CHECK(bnep_parse(ok, sizeof ok, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.type == BNEP_CTRL_SETUP_RSP && c.value == 0 && c.reply_len == 0);
        CHECK(bnep_parse(no, sizeof no, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.value == 4);
        CHECK(bnep_parse(ok, 3, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
    }

    /* Filter set requests are answered "unsupported" (i.e. no filtering). */
    {
        static const uint8_t req[] = { 0x01, 0x03, 0x00, 0x04, 0x08, 0x00, 0x08, 0x06 };
        uint8_t f[64];
        size_t fl;
        bnep_ctrl_t c;
        CHECK(bnep_parse(req, sizeof req, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.reply_len == 4 && c.reply[0] == 0x01 && c.reply[1] == 0x04);
        CHECK(c.reply[2] == 0x00 && c.reply[3] == 0x01);
        static const uint8_t bad[] = { 0x01, 0x05, 0x00, 0x10, 0x00 };
        CHECK(bnep_parse(bad, sizeof bad, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
    }

    /* Setup requests from the NAP: only NAP->PANU is accepted, 16-byte UUIDs too. */
    {
        static const uint8_t req16[] = { 0x01, 0x01, 0x02, 0x11, 0x15, 0x11, 0x16 };
        static const uint8_t wrong[] = { 0x01, 0x01, 0x02, 0x11, 0x16, 0x11, 0x15 };
        uint8_t req128[3 + 32] = { 0x01, 0x01, 16 };
        static const uint8_t base[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                          0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb };
        req128[3 + 2] = 0x11; req128[3 + 3] = 0x15; memcpy(req128 + 3 + 4, base, 12);
        req128[19 + 2] = 0x11; req128[19 + 3] = 0x16; memcpy(req128 + 19 + 4, base, 12);
        uint8_t f[64];
        size_t fl;
        bnep_ctrl_t c;
        CHECK(bnep_parse(req16, sizeof req16, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.reply_len == 4 && c.reply[1] == 0x02 && c.reply[3] == 0x00);
        CHECK(bnep_parse(wrong, sizeof wrong, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.reply[3] == 0x04);
        CHECK(bnep_parse(req128, sizeof req128, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.dst_uuid == 0x1115 && c.src_uuid == 0x1116 && c.reply[3] == 0x00);
    }

    /* Unknown control type -> "not understood" carrying the type. */
    {
        static const uint8_t unk[] = { 0x01, 0x42 };
        uint8_t f[64];
        size_t fl;
        bnep_ctrl_t c;
        CHECK(bnep_parse(unk, sizeof unk, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_CONTROL);
        CHECK(c.reply_len == 3 && c.reply[1] == 0x00 && c.reply[2] == 0x42);
    }

    /* Data packet with extension headers: headers skipped, payload intact. */
    {
        static const uint8_t pkt[] = { 0x82, 0x08, 0x00,          /* compressed + ext, IPv4 */
                                       0x80, 0x01, 0xaa,          /* ext, more follows      */
                                       0x00, 0x02, 0xbb, 0xcc,    /* last ext               */
                                       0x45, 0x00 };              /* payload                */
        uint8_t f[64];
        size_t fl = 0;
        bnep_ctrl_t c;
        CHECK(bnep_parse(pkt, sizeof pkt, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_FRAME);
        CHECK(fl == 16 && memcmp(f, LOCAL, 6) == 0 && memcmp(f + 6, REMOTE, 6) == 0);
        CHECK(f[12] == 0x08 && f[13] == 0x00 && f[14] == 0x45 && f[15] == 0x00);
        CHECK(bnep_parse(pkt, 8, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
    }

    /* Truncated / unknown types and oversized payloads are rejected. */
    {
        static const uint8_t t1[] = { 0x00, 1, 2, 3 };
        static const uint8_t t2[] = { 0x05, 0x08, 0x00 };
        uint8_t big[2000] = { 0x02, 0x08, 0x00 };
        uint8_t f[1600];
        size_t fl;
        bnep_ctrl_t c;
        CHECK(bnep_parse(t1, sizeof t1, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
        CHECK(bnep_parse(t2, sizeof t2, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
        CHECK(bnep_parse(big, sizeof big, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
        CHECK(bnep_parse(big, 0, LOCAL, REMOTE, f, sizeof f, &fl, &c) == BNEP_RX_INVALID);
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("bnep: all tests passed\n");
    return 0;
}

/*
 * bt_sdp.c — see bt_sdp.h.
 * SPDX-License-Identifier: MIT
 */
#include "bt_sdp.h"

#define PDU_ERROR_RSP  0x01u
#define PDU_SSA_REQ    0x06u
#define PDU_SSA_RSP    0x07u

#define DE_UINT  1u
#define DE_UUID  3u
#define DE_SEQ   6u
#define DE_ALT   7u

/* Bluetooth base UUID 0000xxxx-0000-1000-8000-00805f9b34fb */
static const uint8_t k_base_uuid[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
};

unsigned sdp_build_request(uint8_t *out, unsigned cap, uint16_t tid,
                           const uint8_t *cont, unsigned cont_len)
{
    static const uint8_t params[] = {
        0x35, 0x03, 0x19, 0x00, 0x03,                     /* search: UUID16 RFCOMM */
        0x02, 0x00,                                       /* max attribute bytes per response: 512 */
        0x35, 0x06, 0x09, 0x00, 0x01, 0x09, 0x00, 0x04,   /* attributes 0x0001, 0x0004 */
    };
    if (cont_len > SDP_MAX_CONT - 1u) return 0;
    unsigned plen = (unsigned)sizeof params + 1u + cont_len;
    unsigned n = 0;
    if (5u + plen > cap) return 0;
    out[n++] = PDU_SSA_REQ;
    out[n++] = (uint8_t)(tid >> 8);
    out[n++] = (uint8_t)tid;
    out[n++] = (uint8_t)(plen >> 8);
    out[n++] = (uint8_t)plen;
    for (unsigned i = 0; i < sizeof params; i++) out[n++] = params[i];
    out[n++] = (uint8_t)cont_len;
    for (unsigned i = 0; i < cont_len; i++) out[n++] = cont[i];
    return n;
}

int sdp_parse_response(const uint8_t *p, unsigned len, uint16_t tid,
                       const uint8_t **lists, unsigned *lists_len,
                       const uint8_t **cont, unsigned *cont_len)
{
    if (len < 5) return -1;
    unsigned rtid = ((unsigned)p[1] << 8) | p[2];
    unsigned plen = ((unsigned)p[3] << 8) | p[4];
    if (rtid != tid) return 0;
    if (p[0] == PDU_ERROR_RSP) return -1;
    if (p[0] != PDU_SSA_RSP || 5u + plen > len || plen < 3u) return -1;
    unsigned bc = ((unsigned)p[5] << 8) | p[6];
    if (7u + bc + 1u > 5u + plen) return -1;
    unsigned cl = p[7 + bc];
    if (cl > SDP_MAX_CONT - 1u || 7u + bc + 1u + cl > 5u + plen) return -1;
    *lists = p + 7;
    *lists_len = bc;
    *cont = p + 8 + bc;
    *cont_len = cl;
    return 1;
}

/* Read one data element header at p[0..avail). Returns header length, 0 if malformed. */
static unsigned de_header(const uint8_t *p, unsigned avail, unsigned *type, unsigned *size)
{
    if (avail < 1) return 0;
    unsigned t = p[0] >> 3, si = p[0] & 7u;
    *type = t;
    if (t == 0) { *size = 0; return 1; }                 /* nil */
    if (si <= 4) { *size = 1u << si; return 1; }
    if (si == 5) { if (avail < 2) return 0; *size = p[1]; return 2; }
    if (si == 6) { if (avail < 3) return 0; *size = ((unsigned)p[1] << 8) | p[2]; return 3; }
    if (avail < 5) return 0;
    *size = ((unsigned)p[1] << 24) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 8) | p[4];
    return 5;
}

/* Normalise a UUID element to 128 bits. */
static int uuid128(const uint8_t *v, unsigned size, uint8_t out[16])
{
    for (unsigned i = 0; i < 16; i++) out[i] = k_base_uuid[i];
    if (size == 2) { out[2] = v[0]; out[3] = v[1]; return 1; }
    if (size == 4) { out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3]; return 1; }
    if (size == 16) { for (unsigned i = 0; i < 16; i++) out[i] = v[i]; return 1; }
    return 0;
}

static int is_rfcomm(const uint8_t u[16])
{
    for (unsigned i = 0; i < 16; i++) {
        uint8_t want = (i == 3) ? 0x03 : k_base_uuid[i];
        if (u[i] != want) return 0;
    }
    return 1;
}

static int uuid_match(const uint8_t u[16], const hb_bt_service_t *s)
{
    for (unsigned i = 0; i < 16; i++)
        if ((u[i] & s->mask[i]) != (s->uuid[i] & s->mask[i])) return 0;
    return 1;
}

/* ServiceClassIDList: a sequence of UUIDs. Returns the index of the best (lowest) service it
 * matches, or n when none. */
static unsigned classify(const uint8_t *p, unsigned len, const hb_bt_service_t *svc, unsigned n)
{
    unsigned best = n, off = 0;
    while (off < len) {
        unsigned t, sz, h = de_header(p + off, len - off, &t, &sz);
        if (!h || off + h + sz > len) break;
        uint8_t u[16];
        if (t == DE_UUID && uuid128(p + off + h, sz, u))
            for (unsigned i = 0; i < best; i++)
                if (uuid_match(u, &svc[i])) { best = i; break; }
        off += h + sz;
    }
    return best;
}

/* ProtocolDescriptorList: sequence of sequences { UUID, params... }. Returns the RFCOMM channel or -1. */
static int rfcomm_channel(const uint8_t *p, unsigned len)
{
    unsigned off = 0;
    while (off < len) {
        unsigned t, sz, h = de_header(p + off, len - off, &t, &sz);
        if (!h || off + h + sz > len) break;
        if (t == DE_SEQ) {
            const uint8_t *q = p + off + h;
            unsigned t2, sz2, h2 = de_header(q, sz, &t2, &sz2);
            uint8_t u[16];
            if (h2 && h2 + sz2 <= sz && t2 == DE_UUID && uuid128(q + h2, sz2, u) && is_rfcomm(u)) {
                unsigned o2 = h2 + sz2;
                unsigned t3, sz3, h3 = de_header(q + o2, sz - o2, &t3, &sz3);
                if (h3 && o2 + h3 + sz3 <= sz && t3 == DE_UINT && sz3 == 1) return q[o2 + h3];
            }
        }
        off += h + sz;
    }
    return -1;
}

int sdp_find_channel(const uint8_t *lists, unsigned len, const hb_bt_service_t *svc, unsigned n,
                     int *match)
{
    unsigned t, sz, h = de_header(lists, len, &t, &sz);
    int best_ch = -1;
    unsigned best = n;
    *match = -1;
    if (!h || t != DE_SEQ || h + sz > len) return -1;
    const uint8_t *recs = lists + h;
    unsigned off = 0;
    while (off < sz) {                                     /* each record: a sequence of (id, value) */
        unsigned rt, rsz, rh = de_header(recs + off, sz - off, &rt, &rsz);
        if (!rh || off + rh + rsz > sz) break;
        if (rt == DE_SEQ) {
            const uint8_t *a = recs + off + rh;
            unsigned ao = 0;
            unsigned klass = n;
            int ch = -1;
            while (ao < rsz) {
                unsigned it, isz, ih = de_header(a + ao, rsz - ao, &it, &isz);
                if (!ih || ao + ih + isz > rsz || it != DE_UINT || isz != 2) break;
                unsigned id = ((unsigned)a[ao + ih] << 8) | a[ao + ih + 1];
                ao += ih + isz;
                unsigned vt, vsz, vh = de_header(a + ao, rsz - ao, &vt, &vsz);
                if (!vh || ao + vh + vsz > rsz) break;
                const uint8_t *val = a + ao + vh;
                if (id == 0x0001 && vt == DE_SEQ) klass = classify(val, vsz, svc, n);
                else if (id == 0x0004 && vt == DE_SEQ) ch = rfcomm_channel(val, vsz);
                else if (id == 0x0004 && vt == DE_ALT) {
                    /* alternatives: take the first one that carries RFCOMM */
                    unsigned xo = 0;
                    while (xo < vsz && ch < 0) {
                        unsigned xt, xsz, xh = de_header(val + xo, vsz - xo, &xt, &xsz);
                        if (!xh || xo + xh + xsz > vsz) break;
                        if (xt == DE_SEQ) ch = rfcomm_channel(val + xo + xh, xsz);
                        xo += xh + xsz;
                    }
                }
                ao += vh + vsz;
            }
            if (ch >= 1 && ch <= 30 && klass < best) { best = klass; best_ch = ch; }
        }
        off += rh + rsz;
    }
    if (best_ch > 0) *match = (int)best;
    return best_ch;
}

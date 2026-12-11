/*
 * hb_tether.c — see hb_tether.h.
 */
#include "hb_sdk.h"
#include "hb_tether.h"

#define DATA_DIR    "/Data/Tethering"
#define PHONE_FILE  "/Data/Tethering/phone.txt"
#define WANT_FILE   "/Data/Tethering/on.txt"
#define BT_DEVICES  "/iPod_Control/Device/Bluetooth/btdevices.plist"

#define MAX_DEVICES HB_TETHER_MAX_DEVICES
#define NAME_MAX    HB_TETHER_NAME_MAX
typedef hb_tether_dev_t device_t;

static device_t s_dev[MAX_DEVICES];
static int      s_ndev;

/* ---- Small string helpers --------------------------------------------------- */

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

static void scopy(char *d, const char *s, int cap)
{
    int i = 0;
    for (; i < cap - 1 && s[i]; i++)
        d[i] = s[i];
    d[i] = 0;
}

static char *put_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }

static char *put_u32(char *p, uint32_t v)
{
    char tmp[11];
    int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = tmp[--n];
    *p = 0;
    return p;
}

static char *put_hex(char *p, uint32_t v, int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; i--)
        *p++ = hex[(v >> (i * 4)) & 15];
    *p = 0;
    return p;
}

/* IPv4 in network byte order (as stored by lwIP: first octet in the low byte). */
static char *put_ip(char *p, uint32_t ip)
{
    for (int i = 0; i < 4; i++) {
        p = put_u32(p, (ip >> (8 * i)) & 0xff);
        if (i < 3)
            *p++ = '.';
    }
    *p = 0;
    return p;
}

static char *put_addr(char *p, const uint8_t a[6])
{
    for (int i = 0; i < 6; i++) {
        p = put_hex(p, a[i], 2);
        if (i < 5)
            *p++ = ':';
    }
    *p = 0;
    return p;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "AA:BB:CC:DD:EE:FF" -> bytes; returns 1 on success. */
static int parse_addr(const char *s, int len, uint8_t out[6])
{
    if (len != 17)
        return 0;
    for (int i = 0; i < 6; i++) {
        int hi = hexval(s[i * 3]), lo = hexval(s[i * 3 + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && s[i * 3 + 2] != ':'))
            return 0;
        out[i] = (uint8_t)(hi * 16 + lo);
    }
    return 1;
}


char *hb_tether_put_str(char *p, const char *s)        { return put_str(p, s); }
char *hb_tether_put_u32(char *p, uint32_t v)           { return put_u32(p, v); }
char *hb_tether_put_ip(char *p, uint32_t ip)           { return put_ip(p, ip); }
char *hb_tether_put_addr(char *p, const uint8_t a[6])  { return put_addr(p, a); }

/* ---- Paired devices from the iPod's Bluetooth database ------------------------- */

static int b64val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Decode up to 4 bytes of base64 starting at s; returns bytes written. */
static int b64_decode4(const char *s, const char *end, uint8_t out[4])
{
    uint32_t acc = 0;
    int bits = 0, n = 0;
    for (; s < end && n < 4; s++) {
        int v = b64val(*s);
        if (v < 0)
            continue;          /* whitespace and padding */
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return n;
}

static const char *find(const char *p, const char *end, const char *needle)
{
    int n = slen(needle);
    for (; p + n <= end; p++) {
        int i = 0;
        while (i < n && p[i] == needle[i]) i++;
        if (i == n)
            return p;
    }
    return 0;
}

int hb_tether_load_devices(void)
{
    static char buf[16384];
    s_ndev = 0;
    uint32_t n = hb_fs_read(BT_DEVICES, buf, sizeof buf - 1);
    if (n == 0 || n >= sizeof buf - 1 || buf[0] != '<') {
        /* Missing, too large, or a binary plist (not written by this firmware). */
        return -1;
    }
    buf[n] = 0;
    const char *end = buf + n;
    const char *p = buf;
    while (s_ndev < MAX_DEVICES && (p = find(p, end, "<key>"))) {
        const char *k = p + 5;
        const char *ke = find(k, end, "</key>");
        if (!ke)
            break;
        p = ke + 6;
        device_t d;
        if (!parse_addr(k, (int)(ke - k), d.addr))
            continue;
        /* This device's dict ends at the next "</dict>". */
        const char *de = find(p, end, "</dict>");
        if (!de)
            break;
        scopy(d.name, "Unnamed device", NAME_MAX);
        d.is_phone = 0;
        const char *f = find(p, de, "<key>Name</key>");
        if (f && (f = find(f, de, "<string>"))) {
            f += 8;
            const char *fe = find(f, de, "</string>");
            int len = fe ? (int)(fe - f) : 0;
            if (len > NAME_MAX - 1)
                len = NAME_MAX - 1;
            int j = 0;
            for (int i = 0; i < len; i++) {
                char c = f[i];
                if (c == '&') {          /* &amp; &lt; &gt; &apos; &quot; */
                    const char *semi = find(f + i, f + len, ";");
                    c = '?';
                    if (semi) {
                        if (f[i + 1] == 'a' && f[i + 2] == 'm') c = '&';
                        else if (f[i + 1] == 'a') c = '\'';
                        else if (f[i + 1] == 'l') c = '<';
                        else if (f[i + 1] == 'g') c = '>';
                        else if (f[i + 1] == 'q') c = '"';
                        i = (int)(semi - f);
                    }
                }
                d.name[j++] = (c >= 0x20 && c < 0x7f) ? c : '?';
            }
            d.name[j] = 0;
        }
        const char *c = find(p, de, "<key>DeviceClass</key>");
        if (c && (c = find(c, de, "<data>"))) {
            c += 6;
            const char *ce = find(c, de, "</data>");
            uint8_t cod[4] = { 0 };
            if (ce && b64_decode4(c, ce, cod) >= 3) {
                uint32_t v = cod[0] | (cod[1] << 8) | ((uint32_t)cod[2] << 16);
                d.is_phone = ((v >> 8) & 0x1f) == 0x02;   /* major class: Phone */
            }
        }
        s_dev[s_ndev++] = d;
        p = de;
    }
    /* Phones first, keeping file order otherwise. */
    for (int i = 1; i < s_ndev; i++) {
        device_t t = s_dev[i];
        int j = i - 1;
        while (j >= 0 && !s_dev[j].is_phone && t.is_phone) {
            s_dev[j + 1] = s_dev[j];
            j--;
        }
        s_dev[j + 1] = t;
    }
    return s_ndev;
}

int hb_tether_device_count(void) { return s_ndev; }

const hb_tether_dev_t *hb_tether_device(int index)
{
    return (index >= 0 && index < s_ndev) ? &s_dev[index] : 0;
}

static int same_addr(const uint8_t *a, const uint8_t *b)
{
    for (int j = 0; j < 6; j++)
        if (a[j] != b[j])
            return 0;
    return 1;
}

int hb_tether_selected(void)
{
    char txt[24];
    uint32_t n = hb_fs_read(PHONE_FILE, txt, sizeof txt - 1);
    uint8_t a[6];
    if (n >= 17 && parse_addr(txt, 17, a))
        for (int i = 0; i < s_ndev; i++)
            if (same_addr(s_dev[i].addr, a))
                return i;
    for (int i = 0; i < s_ndev; i++)
        if (s_dev[i].is_phone)
            return i;
    return -1;
}

void hb_tether_select(int index)
{
    if (index < 0 || index >= s_ndev)
        return;
    char txt[20];
    char *e = put_addr(txt, s_dev[index].addr);
    *e++ = '\n';
    hb_fs_mkdir(DATA_DIR);
    hb_fs_write(PHONE_FILE, txt, (uint32_t)(e - txt));
}

int hb_tether_select_next_phone(void)
{
    int cur = hb_tether_selected(), next = -1;
    for (int k = 1; k <= s_ndev && next < 0; k++) {
        int i = ((cur < 0 ? -1 : cur) + k) % s_ndev;
        if (s_dev[i].is_phone)
            next = i;
    }
    if (next >= 0)
        hb_tether_select(next);
    return next;
}

int hb_tether_want_on(void)
{
    char c[4] = { 0 };
    return hb_fs_read(WANT_FILE, c, sizeof c - 1) >= 1 && c[0] == '1';
}

void hb_tether_set_want_on(int on)
{
    if (on == hb_tether_want_on())
        return;
    hb_fs_mkdir(DATA_DIR);
    hb_fs_write(WANT_FILE, on ? "1\n" : "0\n", 2);
}

/* ---- Status wording ------------------------------------------------------------- */

const char *hb_tether_state_text(uint32_t st)
{
    switch (st) {
    case HB_NET_OFF:         return "Off";
    case HB_NET_UNSUPPORTED: return "Unsupported";
    case HB_NET_WAIT_BT:     return "Bluetooth off";
    case HB_NET_CONNECTING:  return "Connecting";
    case HB_NET_SETUP:       return "Linking";
    case HB_NET_DHCP:        return "Getting IP";
    case HB_NET_UP:          return "Online";
    case HB_NET_RETRY:       return "Retrying";
    default:                 return "?";
    }
}

const char *hb_tether_fail_text(uint32_t e)
{
    switch (e) {
    case HB_NET_FAIL_CONNECT:   return "Phone refused: tethering on?";
    case HB_NET_FAIL_TIMEOUT:   return "Phone not answering";
    case HB_NET_FAIL_SETUP:     return "Phone refused PAN setup";
    case HB_NET_FAIL_LINK_LOST: return "Connection dropped";
    case HB_NET_FAIL_DHCP:      return "No IP from phone";
    case HB_NET_FAIL_BT_OFF:    return "Bluetooth turned off";
    case HB_NET_FAIL_TX_STALL:  return "Link stalled";
    default:                    return "";
    }
}


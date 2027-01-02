/*
 * hb_net.h — networking for homebrew apps over Bluetooth tethering (PAN).
 *
 * netd (system/netd, installed as /Library/netd.hbapp) connects to a paired
 * phone that has Bluetooth tethering switched on, runs DHCP and DNS, and gives
 * apps BSD-style IPv4 sockets. The resident loads netd on first use and keeps it
 * for the rest of the boot, so a connection outlives the app that started it.
 *
 *     const hb_net_api_t *net = hb_net();
 *     if (!net) { ... netd missing or resident too old ... }
 *     net->start(phone_addr);            // keeps reconnecting until stop()
 *     hb_net_status_t st; net->get_status(&st);
 *     if (st.state == HB_NET_UP) { int s = net->socket(HB_AF_INET, HB_SOCK_STREAM, 0); ... }
 *
 * Rules:
 *   - Call the socket functions from your app's own (UI) task only.
 *   - Socket calls block by default. Use set_nonblocking() + poll(), or the
 *     HB_SO_RCVTIMEO / HB_SO_SNDTIMEO options, so the UI never freezes.
 *   - Every function returns >= 0 on success and a negative HB_E* code on error.
 *   - Sockets an app leaves open are closed by the resident when the app exits.
 *   - Addresses and ports in hb_sockaddr_in are in network byte order.
 *
 * TLS (TLS 1.3 and 1.2, server certificates checked against a built-in list of
 * roots and the iPod's clock) runs on top of a connected TCP socket:
 *
 *     int s = net->socket(...); net->connect(s, ...);        // plain TCP first
 *     int t = net->tls_open(s, "example.com");               // SNI + name check
 *     while ((r = net->tls_handshake(t)) == -HB_EAGAIN) wait_for_socket(s);
 *     net->tls_send(t, "GET / HTTP/1.1\r\n...", n);
 *     n = net->tls_recv(t, buf, sizeof buf);                  // 0 = closed by the peer
 *     net->tls_close(t);  net->close(s);
 *
 * Names: resolve_nb() looks a host name up without blocking (call it again until it
 * stops returning -HB_EAGAIN); resolve() waits and must not be used on the UI task.
 * Two lookups can be in flight at once, and names longer than 63 characters are
 * refused with -HB_EINVAL.
 *
 * Repeat connections to a host resume the previous TLS session when the server
 * offers a ticket: no certificate check and much less CPU (tls_info().resumed).
 * Extra trusted roots can be added by putting PEM certificates in
 * /Data/Tethering/roots.pem on the iPod (up to 32 KB; read when TLS first starts).
 *
 * The TLS calls follow the socket's blocking mode: on a non-blocking socket they
 * return -HB_EAGAIN instead of waiting (poll the socket, then call again). A
 * handshake takes a few hundred milliseconds of CPU on the iPod; a few TLS sessions
 * (HB_TLS_MAX) can be open at once.
 *
 * A word on randomness: the iPod has no hardware random generator we can reach, so
 * the TLS keys are seeded from physical noise instead (accelerometer and battery
 * readings, timer jitter, the clock). That is fine for poking at the web from an
 * iPod, but it has not been checked the way a real RNG would be, so don't trust it
 * with anything that matters.
 */
#ifndef HB_NET_H
#define HB_NET_H

#include <stdint.h>
#include <stddef.h>

#define HB_NET_API_MAGIC    0x5444454eu   /* 'NEDT' */
#define HB_NET_API_VERSION  3u          /* 2: TLS calls; 3: non-blocking resolve, TLS resumption */

/* ---- Connection state ------------------------------------------------------ */

typedef enum {
    HB_NET_OFF = 0,          /* not started, or stopped                         */
    HB_NET_UNSUPPORTED,      /* firmware did not match netd's verified bindings */
    HB_NET_WAIT_BT,          /* Bluetooth is off; waiting for it to come on     */
    HB_NET_CONNECTING,       /* opening the BNEP channel to the phone           */
    HB_NET_SETUP,            /* BNEP connection setup with the phone            */
    HB_NET_DHCP,             /* link up, waiting for an address                  */
    HB_NET_UP,               /* online                                           */
    HB_NET_RETRY,            /* waiting before the next connection attempt      */
} hb_net_state_t;

/* Why the last attempt failed (hb_net_status_t.last_error). */
#define HB_NET_FAIL_NONE          0u
#define HB_NET_FAIL_CONNECT       1u   /* L2CAP connect refused: tethering off? */
#define HB_NET_FAIL_TIMEOUT       2u   /* phone did not answer                  */
#define HB_NET_FAIL_SETUP         3u   /* phone refused the BNEP setup          */
#define HB_NET_FAIL_LINK_LOST     4u   /* connection dropped                    */
#define HB_NET_FAIL_DHCP          5u   /* no address from the phone             */
#define HB_NET_FAIL_BT_OFF        6u   /* Bluetooth was switched off            */
#define HB_NET_FAIL_TX_STALL      7u   /* writes stopped completing             */

typedef struct {
    uint32_t state;              /* hb_net_state_t                              */
    uint32_t last_error;         /* HB_NET_FAIL_*                               */
    uint32_t last_status;        /* raw Bluetooth stack status of that failure  */
    uint32_t attempts;           /* connection attempts since start()           */
    uint32_t ip, netmask, gateway;   /* network byte order, 0 when not UP       */
    uint32_t dns[2];
    uint8_t  local_addr[6];      /* iPod Bluetooth address (also its MAC)       */
    uint8_t  phone_addr[6];
    uint16_t mtu;                /* IP MTU on the link                          */
    uint16_t reserved;
    uint32_t up_ms;              /* milliseconds online in this connection      */
    uint32_t rx_frames, tx_frames, rx_dropped, tx_dropped;
    uint32_t fw_failures;        /* nonzero = unsupported firmware (bitmask)    */
} hb_net_status_t;

typedef struct {
    uint32_t ms;                 /* netd clock when logged                       */
    char     tag[12];
    uint32_t a, b;
} hb_net_log_entry_t;

/* ---- Sockets (lwIP ABI values) --------------------------------------------- */

#define HB_AF_INET        2
#define HB_SOCK_STREAM    1
#define HB_SOCK_DGRAM     2
#define HB_IPPROTO_TCP    6
#define HB_IPPROTO_UDP    17

#define HB_SOL_SOCKET     0xfff
#define HB_SO_REUSEADDR   0x0004
#define HB_SO_KEEPALIVE   0x0008
#define HB_SO_SNDTIMEO    0x1005  /* value: hb_timeval_t */
#define HB_SO_RCVTIMEO    0x1006  /* value: hb_timeval_t */
#define HB_SO_ERROR       0x1007
#define HB_TCP_NODELAY    0x01    /* level HB_IPPROTO_TCP */

#define HB_MSG_PEEK       0x01
#define HB_MSG_DONTWAIT   0x08

#define HB_SHUT_RD        0
#define HB_SHUT_WR        1
#define HB_SHUT_RDWR      2

#define HB_POLLIN         0x1
#define HB_POLLOUT        0x2
#define HB_POLLERR        0x4
#define HB_POLLNVAL       0x8
#define HB_POLLHUP        0x200

/* Negative return codes (lwIP errno values). */
#define HB_EAGAIN         11
#define HB_ENOMEM         12
#define HB_EINVAL         22
#define HB_EBADF          9
#define HB_EINPROGRESS    115
#define HB_EALREADY       114
#define HB_EISCONN        106
#define HB_ENOTCONN       107
#define HB_ECONNREFUSED   111
#define HB_ECONNRESET     104
#define HB_ECONNABORTED   103
#define HB_ETIMEDOUT      110
#define HB_EHOSTUNREACH   113
#define HB_ENETDOWN       100
#define HB_ENOTSUP        95      /* also: netd unsupported on this firmware     */
#define HB_ENOENT         2       /* resolve(): host not found                   */

/* TLS errors (tls_info() has the details). */
#define HB_ETLS           1000    /* handshake or protocol failure                */
#define HB_ETLS_CERT      1001    /* certificate not trusted, or not for this host */
#define HB_ETLS_TIME      1002    /* certificate expired / not yet valid: iPod clock wrong? */
#define HB_ETLS_NOENT     1003    /* TLS unavailable (no entropy / out of memory)   */
#define HB_TLS_MAX        2
#define HB_TLS_VERSION_12 0x0303
#define HB_TLS_VERSION_13 0x0304

typedef struct {
    uint8_t  sin_len;            /* sizeof(hb_sockaddr_in_t)                     */
    uint8_t  sin_family;         /* HB_AF_INET                                   */
    uint16_t sin_port;           /* network byte order                           */
    uint32_t sin_addr;           /* network byte order                           */
    uint8_t  sin_zero[8];
} hb_sockaddr_in_t;

typedef struct {
    int32_t tv_sec;
    int32_t tv_usec;
} hb_timeval_t;

/* What tls_info() reports about a session. */
typedef struct {
    uint32_t version;            /* HB_TLS_VERSION_*, 0 until the handshake is done */
    uint32_t cipher;             /* IANA cipher suite id (0x1303 = TLS_CHACHA20_POLY1305_SHA256) */
    uint32_t verify_flags;       /* Mbed TLS X.509 verify flags of the server certificate */
    int32_t  last_error;         /* raw Mbed TLS error of the last failure, 0 if none */
    char     error[48];          /* short text for last_error ("" if none) */
    uint32_t resumed;            /* 1 when a saved session was resumed (no certificate check) */
} hb_tls_info_t;

typedef struct {
    int32_t fd;
    int16_t events;
    int16_t revents;
} hb_pollfd_t;

static inline uint16_t hb_htons(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
static inline uint32_t hb_htonl(uint32_t v)
{
    return (v << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | (v >> 24);
}
#define hb_ntohs hb_htons
#define hb_ntohl hb_htonl

static inline hb_sockaddr_in_t hb_sockaddr(uint32_t ip_net_order, uint16_t port)
{
    hb_sockaddr_in_t a = { sizeof(hb_sockaddr_in_t), HB_AF_INET, hb_htons(port),
                           ip_net_order, { 0 } };
    return a;
}

/* ---- The API --------------------------------------------------------------- */

typedef struct hb_net_api {
    uint32_t magic;              /* HB_NET_API_MAGIC                             */
    uint32_t version;            /* HB_NET_API_VERSION                           */
    uint32_t size;               /* sizeof(hb_net_api_t) of the provider         */

    /* Connection control. start() remembers `phone` (most significant byte
     * first, as in "AA:BB:CC:DD:EE:FF") and keeps the link up, reconnecting
     * with backoff, until stop(). Returns 0, or -HB_ENOTSUP on unsupported
     * firmware. */
    int  (*start)(const uint8_t phone[6]);
    void (*stop)(void);
    void (*get_status)(hb_net_status_t *out);
    /* Copy up to `max` most recent log entries, oldest first; returns count. */
    uint32_t (*read_log)(hb_net_log_entry_t *out, uint32_t max);

    /* Blocking DNS lookup (IPv4). *out_ip in network byte order. */
    int  (*resolve)(const char *host, uint32_t *out_ip);

    int  (*socket)(int domain, int type, int protocol);
    int  (*close)(int s);
    int  (*connect)(int s, const hb_sockaddr_in_t *addr);
    int  (*bind)(int s, const hb_sockaddr_in_t *addr);
    int  (*listen)(int s, int backlog);
    int  (*accept)(int s, hb_sockaddr_in_t *addr);
    int  (*send)(int s, const void *buf, uint32_t len, int flags);
    int  (*recv)(int s, void *buf, uint32_t len, int flags);
    int  (*sendto)(int s, const void *buf, uint32_t len, int flags,
                   const hb_sockaddr_in_t *to);
    int  (*recvfrom)(int s, void *buf, uint32_t len, int flags,
                     hb_sockaddr_in_t *from);
    int  (*shutdown)(int s, int how);
    int  (*setsockopt)(int s, int level, int opt, const void *val, uint32_t len);
    int  (*getsockopt)(int s, int level, int opt, void *val, uint32_t *len);
    int  (*set_nonblocking)(int s, int on);
    int  (*poll)(hb_pollfd_t *fds, uint32_t nfds, int timeout_ms);

    /* Close every open socket (the resident calls this when an app exits). */
    void (*close_all)(void);

    /* ---- TLS (version 2) ---- */

    /* Start a TLS client session on the connected TCP socket `sock`; `host` is sent as
     * the server name and checked against the certificate. Returns a session id
     * (>= 0) or a negative error. Does no I/O: call tls_handshake() next. */
    int  (*tls_open)(int sock, const char *host);
    /* Run the handshake. 0 = done, -HB_EAGAIN = call again once the socket is
     * readable or writable, other negative = failed (-HB_ETLS_CERT, -HB_ETLS_TIME, ...). */
    int  (*tls_handshake)(int tls);
    /* Like send/recv; recv returns 0 once the peer has closed the session. */
    int  (*tls_send)(int tls, const void *buf, uint32_t len);
    int  (*tls_recv)(int tls, void *buf, uint32_t len);
    /* Close the session (sends close_notify when it can). Does not close the socket. */
    int  (*tls_close)(int tls);
    int  (*tls_info)(int tls, hb_tls_info_t *out);

    /* ---- Version 3 ---- */

    /* Non-blocking DNS lookup (IPv4): 0 = done (*out_ip, network byte order),
     * -HB_EAGAIN = in progress, call again with the same name, -HB_ENOENT = no such
     * host / no answer. Results are cached by the stack. */
    int  (*resolve_nb)(const char *host, uint32_t *out_ip);

    /* For the resident only; apps must not call it. Shuts netd down so the resident can
     * free its memory: call repeatedly (from the UI tick) until it stops returning 0.
     * 1 = done, free the image now. -2 = could not stop in time, netd is still usable.
     * -1 = stopped half way, netd is unusable; leave the image alone. Needs the API
     * to be at least HB_NET_API_UNLOAD_SIZE bytes; older netd builds end before it. */
    int  (*unload)(void);
} hb_net_api_t;

/* Size of the version-1 API (everything before the TLS calls): the least a provider must have. */
#define HB_NET_API_V1_SIZE offsetof(hb_net_api_t, tls_open)
#define HB_NET_API_UNLOAD_SIZE (offsetof(hb_net_api_t, unload) + sizeof(void (*)(void)))

/* The TLS calls exist when the API is big enough; older netd builds end before them. */
#define HB_NET_HAS_TLS(api) ((api) && (api)->version >= 2u && \
                             (api)->size >= offsetof(hb_net_api_t, resolve_nb))
#define HB_NET_HAS_RESOLVE_NB(api) ((api) && (api)->version >= 3u && \
                                    (api)->size >= sizeof(hb_net_api_t))

/* The netd API, loading netd on first use; NULL when unavailable. */
const hb_net_api_t *hb_net(void);

/* ---- Resident <-> netd plumbing --------------------------------------------- */

/* Appended to hb_shared_t (hb_shared.h) with its own magic. */
#define HB_NET_SLOT_MAGIC   0x54454e48u   /* 'HNET' */
typedef struct {
    uint32_t magic;
    const hb_net_api_t *(*get)(void);
} hb_net_slot_t;

/* What the resident hands netd's entry point. */
#define HB_NETD_HOST_MAGIC  0x54534f48u   /* 'HOST' */
typedef struct {
    uint32_t magic;
    uint32_t version;            /* 3 */
    void (*trace)(const char *tag, uint32_t a, uint32_t b);
    /* version 2: Unix time in seconds from the iPod's clock (0 if unknown), used to
     * check certificate dates, and a source of physical entropy (accelerometer and
     * battery noise, timer jitter) that seeds TLS's random generator. */
    uint32_t (*unix_time)(void);
    void (*entropy)(uint8_t *out, uint32_t len);
    /* Reserved for diagnostics; the resident passes 0. */
    uint32_t debug_flags;
    /* version 3: read a file (returns the bytes read, 0 if missing) for the extra roots. */
    uint32_t (*read_file)(const char *path, void *buf, uint32_t max);
} hb_netd_host_t;

typedef const hb_net_api_t *(*hb_netd_entry_t)(const hb_netd_host_t *host);

#endif

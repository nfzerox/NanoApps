/*
 * fw.h — the firmware 1.1.2 services netd uses: BLUEmagic L2CAP, the Bluetooth
 * stack lock, and the OS pthread layer. Every address is checked against its
 * expected first code bytes by fw_verify() (fw_table.h) before any call.
 *
 * Reverse-engineering notes: re/BLUETOOTH_L2CAP.md in the parent folder.
 */
#ifndef NETD_FW_H
#define NETD_FW_H

#include <stdint.h>
#include <stddef.h>

/* BLUEmagic status codes observed in the L2CAP code. */
#define FW_OK                  0
#define FW_ERR_INVALID_PARAM   0x65
#define FW_ERR_NO_RESOURCES    0x68
#define FW_ERR_PSM_IN_USE      0x192
#define FW_ERR_BAD_CID         0x194
#define FW_ERR_BAD_STATE       0x198
#define FW_ERR_WRITE_PENDING   0x19a
/* netd's own: Bluetooth is off (stack not running); nothing was called. */
#define FW_ERR_STACK_DOWN      0xffffu

/* cond_timedwait result for a timeout. */
#define FW_COND_TIMEOUT        0x70

/* Opaque OS objects. Their exact sizes are unknown, so give each one ample,
 * aligned storage (the OS writes only the leading words it owns). */
typedef struct { uint32_t w[32]; } fw_mutex_t;
typedef struct { uint32_t w[32]; } fw_cond_t;
typedef struct { uint32_t w[8];  } fw_thread_t;

/* L2CAP connect parameters (24 bytes, layout from 0x0810ba18 / 0x084e5a78). */
typedef struct {
    uint16_t in_mtu;          /* >= 128 and <= the stack's 2048 maximum      */
    uint16_t flush_timeout;   /* 0xffff = infinite                           */
    uint16_t link_timeout;    /* 0 = stack default                           */
    uint8_t  byte6;           /* 0 = stack default                           */
    uint8_t  byte7;           /* 0 = stack default                           */
    uint8_t  rest[16];        /* zero                                        */
} fw_l2cap_params_t;

/* Callback shapes. Arguments are passed through as raw words where the exact
 * order is not yet proven; netd only ever has one channel open. */
typedef void (*fw_connect_ind_t)(uint32_t psm, const uint8_t *bdaddr, uint32_t cid,
                                 uint32_t a3);
typedef void (*fw_connect_cfm_t)(uint32_t cid, uint32_t out_mtu, uint32_t in_mtu,
                                 uint32_t result);
typedef void (*fw_disconnect_ind_t)(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
typedef void (*fw_recv_ind_t)(uint32_t cid, uint8_t *buf, uint32_t len);
typedef void (*fw_write_cfm_t)(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);

/* 1 when every binding matched the firmware; must be checked before use. */
int fw_verify(void);
/* Bitmask of bindings that failed verification (bit n = table entry n). */
uint32_t fw_verify_failures(void);

/* Bluetooth stack: recursive stackAccessMutex. Every L2CAP call below takes it
 * through fw_stack_enter() and returns FW_ERR_STACK_DOWN while Bluetooth is off.
 * Turning Bluetooth off terminates the stack and destroys the mutex, so never
 * call fw_stack_lock() without fw_stack_enter()'s running checks. */
int  fw_stack_running(void);
int  fw_stack_enter(void);      /* 1 = locked and running; 0 = not running */
void fw_stack_lock(void);
void fw_stack_unlock(void);

uint32_t fw_l2cap_register(uint16_t psm, fw_connect_ind_t cb);
uint32_t fw_l2cap_deregister(uint16_t psm);
uint32_t fw_l2cap_connect(fw_connect_cfm_t cfm, fw_disconnect_ind_t disc, fw_recv_ind_t recv,
                          uint16_t psm, const uint8_t bdaddr[6],
                          const fw_l2cap_params_t *params, uint16_t *out_cid,
                          const void *policy);
uint32_t fw_l2cap_write(fw_write_cfm_t cfm, uint16_t cid, const uint8_t *buf, uint16_t len);
uint32_t fw_l2cap_disconnect(uint16_t cid);

/* Local controller address, most significant byte first. Returns 0 on success. */
int fw_local_bdaddr(uint8_t out[6]);

/* A connect policy equal to the firmware's AVDTP one with `service_uuid`. */
const void *fw_policy_for(uint32_t service_uuid);

/* OS threads. */
int  fw_thread_create(fw_thread_t *t, int prio, void *(*entry)(void *), void *arg);
void fw_thread_set_name(fw_thread_t *t, const char *name);
void fw_thread_exit(void);
uint32_t fw_thread_self(void);

/* A thread that detaches itself is reaped by the OS when it exits; call this from the
 * thread, last thing before leaving. */
void fw_thread_detach(fw_thread_t *t);

/* Recursive mutex and condition variable. Destroy frees the OS handles behind them
 * (the objects are otherwise leaked); it fails while the object is locked or waited on. */
int  fw_mutex_destroy(fw_mutex_t *m);
int  fw_cond_destroy(fw_cond_t *c);
/* Drop netd's clock lock; only for unloading, after every netd thread has stopped. */
void fw_clock_shutdown(void);

/* Recursive mutex and condition variable. */
int  fw_mutex_init(fw_mutex_t *m);
void fw_mutex_lock(fw_mutex_t *m);
void fw_mutex_unlock(fw_mutex_t *m);
int  fw_cond_init(fw_cond_t *c);
void fw_cond_signal(fw_cond_t *c);
/* Wait with `m` held for at most `ms` milliseconds. Returns 0 when signalled
 * (or spuriously woken) and FW_COND_TIMEOUT on timeout. */
int  fw_cond_wait_ms(fw_cond_t *c, fw_mutex_t *m, uint32_t ms);

void fw_sleep_ms(uint32_t ms);

/* Monotonic milliseconds from the SoC microsecond counter; thread-safe. */
uint32_t fw_now_ms(void);

#endif

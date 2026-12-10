/*
 * hb_tether — the Tethering feature's phone list, selection and status text,
 * used by the Settings screen in the resident.
 *
 * Paired devices come from the iPod's own Bluetooth database; the chosen phone is
 * remembered in /Data/Tethering/phone.txt. Everything here is plain C on the SDK's
 * file API, so it runs on the UI task.
 */
#ifndef HB_TETHER_H
#define HB_TETHER_H

#include <stdint.h>
#include "hb_net.h"

#define HB_TETHER_MAX_DEVICES 8
#define HB_TETHER_NAME_MAX    24

typedef struct {
    uint8_t addr[6];                   /* most significant byte first */
    char    name[HB_TETHER_NAME_MAX];
    uint8_t is_phone;                  /* Bluetooth major class: Phone */
} hb_tether_dev_t;

/* Re-read the paired devices (phones first). Returns the count, or -1 when the
 * database is unreadable. */
int hb_tether_load_devices(void);
int hb_tether_device_count(void);
const hb_tether_dev_t *hb_tether_device(int index);

/* The chosen phone's index (the remembered one, else the first phone), or -1. */
int  hb_tether_selected(void);
/* Choose `index` and remember it. */
void hb_tether_select(int index);
/* Step to the next paired phone (wrapping) and remember it; returns the index. */
int  hb_tether_select_next_phone(void);

/* Whether the user left Tethering switched on (default off). The resident reconnects
 * at boot when it is, so the link comes back without opening Settings. */
int  hb_tether_want_on(void);
void hb_tether_set_want_on(int on);

/* Status wording. */
const char *hb_tether_state_text(uint32_t state);
const char *hb_tether_fail_text(uint32_t last_error);

/* String building (each returns the end of what it wrote, always NUL-terminated). */
char *hb_tether_put_str(char *p, const char *s);
char *hb_tether_put_u32(char *p, uint32_t v);
char *hb_tether_put_ip(char *p, uint32_t ip_net_order);
char *hb_tether_put_addr(char *p, const uint8_t addr[6]);

#endif

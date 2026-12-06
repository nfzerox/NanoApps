#ifndef NANO_COMPAT_FIXES_H
#define NANO_COMPAT_FIXES_H

/* 0 = stock bytes did not match (or opted out); 1 = applied; 2 = already applied. */
int hb_bluetooth_fix(void);
int hb_dock_fix(void);
void hb_dock_on_detach(void);
void hb_dock_ui_poll(void);
int hb_earpods_fix(void);
void hb_earpods_ui_poll(void);

#endif

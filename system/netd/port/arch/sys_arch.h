/*
 * arch/sys_arch.h — lwIP OS abstraction types on the firmware pthread layer.
 */
#ifndef NETD_ARCH_SYS_ARCH_H
#define NETD_ARCH_SYS_ARCH_H

#include "../../fw.h"

#define SYS_MBOX_NULL NULL
#define SYS_SEM_NULL  NULL

#define NETD_SYS_VALID 0x5641u   /* 'VA' */

typedef struct {
    fw_mutex_t lock;
    fw_cond_t  cond;
    volatile uint32_t count;
    uint32_t   valid;
} sys_sem_t;

typedef struct {
    fw_mutex_t lock;
    uint32_t   valid;
} sys_mutex_t;

#define NETD_MBOX_MAX 64
typedef struct {
    fw_mutex_t lock;
    fw_cond_t  not_empty;
    fw_cond_t  not_full;
    void      *slots[NETD_MBOX_MAX];
    uint32_t   size;
    uint32_t   head;
    uint32_t   count;
    uint32_t   valid;
} sys_mbox_t;

typedef fw_thread_t *sys_thread_t;
typedef uint32_t     sys_prot_t;

#define sys_sem_valid(s)          ((s) != NULL && (s)->valid == NETD_SYS_VALID)
#define sys_sem_set_invalid(s)    do { if ((s) != NULL) (s)->valid = 0; } while (0)
#define sys_mutex_valid(m)        ((m) != NULL && (m)->valid == NETD_SYS_VALID)
#define sys_mutex_set_invalid(m)  do { if ((m) != NULL) (m)->valid = 0; } while (0)
#define sys_mbox_valid(b)         ((b) != NULL && (b)->valid == NETD_SYS_VALID)
#define sys_mbox_set_invalid(b)   do { if ((b) != NULL) (b)->valid = 0; } while (0)

#endif

/*
 * lwipopts.h — lwIP 2.2.1 configuration for netd (Bluetooth PAN, IPv4).
 *
 * Threaded lwIP (NO_SYS = 0) on the firmware pthread layer (sys_arch.c). All
 * memory is static .bss inside the netd image: lwIP never calls the OS heap.
 */
#ifndef NETD_LWIPOPTS_H
#define NETD_LWIPOPTS_H

/* ---- OS integration ------------------------------------------------------- */
#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1
#define LWIP_TCPIP_CORE_LOCKING         1
#define LWIP_TCPIP_CORE_LOCKING_INPUT   0
#define LWIP_NETCONN_SEM_PER_THREAD     0
#define TCPIP_THREAD_NAME               "netd-tcpip"
#define TCPIP_THREAD_STACKSIZE          0      /* firmware threads get 64 KiB  */
#define TCPIP_THREAD_PRIO               0x3a   /* as the BT L2CAP TX loop      */
#define TCPIP_MBOX_SIZE                 64
#define DEFAULT_TCP_RECVMBOX_SIZE       32
#define DEFAULT_UDP_RECVMBOX_SIZE       16
#define DEFAULT_RAW_RECVMBOX_SIZE       8
#define DEFAULT_ACCEPTMBOX_SIZE         8
#define DEFAULT_THREAD_STACKSIZE        0
#define DEFAULT_THREAD_PRIO             0x3a

/* ---- Memory --------------------------------------------------------------- */
#define MEM_LIBC_MALLOC                 0
#define MEMP_MEM_MALLOC                 0
#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        (96 * 1024)
#define MEMP_NUM_PBUF                   32
#define MEMP_NUM_UDP_PCB                8
#define MEMP_NUM_TCP_PCB                12
#define MEMP_NUM_TCP_PCB_LISTEN         4
#define MEMP_NUM_TCP_SEG                64
#define MEMP_NUM_REASSDATA              4
#define MEMP_NUM_FRAG_PBUF              8
#define MEMP_NUM_ARP_QUEUE              8
#define MEMP_NUM_NETBUF                 16
#define MEMP_NUM_NETCONN                16
#define MEMP_NUM_SELECT_CB              4
#define MEMP_NUM_TCPIP_MSG_API          16
#define MEMP_NUM_TCPIP_MSG_INPKT        32
#define MEMP_NUM_SYS_TIMEOUT            (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 4)
#define PBUF_POOL_SIZE                  32
#define PBUF_POOL_BUFSIZE               1600

/* ---- Protocols ------------------------------------------------------------ */
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define ETHARP_SUPPORT_STATIC_ENTRIES   0
#define IP_REASSEMBLY                   1
#define IP_FRAG                         1
#define LWIP_ICMP                       1
#define LWIP_RAW                        0
#define LWIP_DHCP                       1
#define LWIP_DHCP_DOES_ACD_CHECK        0
#define LWIP_AUTOIP                     0
#define LWIP_ACD                        0
#define LWIP_IGMP                       0
#define LWIP_DNS                        1
#define DNS_MAX_SERVERS                 2
#define DNS_TABLE_SIZE                  8
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define TCP_MSS                         1460
#define TCP_WND                         (8 * TCP_MSS)
#define TCP_SND_BUF                     (8 * TCP_MSS)
#define TCP_SND_QUEUELEN                ((4 * TCP_SND_BUF) / TCP_MSS)
#define TCP_QUEUE_OOSEQ                 1
#define LWIP_TCP_KEEPALIVE              1
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_HOSTNAME             1
#define LWIP_SINGLE_NETIF               1

/* ---- APIs ----------------------------------------------------------------- */
#define LWIP_NETCONN                    1
#define LWIP_SOCKET                     1
#define LWIP_COMPAT_SOCKETS             0
#define LWIP_POSIX_SOCKETS_IO_NAMES     0
#define LWIP_SOCKET_POLL                1
#define LWIP_SOCKET_SELECT              0
#define LWIP_SO_RCVTIMEO                1
#define LWIP_SO_SNDTIMEO                1
#define LWIP_SO_RCVBUF                  0
#define SO_REUSE                        1
#define LWIP_TIMEVAL_PRIVATE            1
#define LWIP_SOCKET_OFFSET              0
#define LWIP_PROVIDE_ERRNO              1
#define LWIP_DNS_API_DEFINE_ERRORS      1
#define LWIP_DNS_API_DECLARE_H_ERRNO    1
#define LWIP_DNS_API_DECLARE_STRUCTS    1

/* ---- Misc ----------------------------------------------------------------- */
#define LWIP_STATS                      0
#define LWIP_DEBUG                      0
#define LWIP_PERF                       0
#define CHECKSUM_GEN_IP                 1
#define CHECKSUM_GEN_UDP                1
#define CHECKSUM_GEN_TCP                1
#define CHECKSUM_CHECK_IP               1
#define CHECKSUM_CHECK_UDP              1
#define CHECKSUM_CHECK_TCP              1

/* Random numbers for ports, ISNs and DNS ids (sys_arch.c). */
unsigned int netd_rand(void);
#define LWIP_RAND()                     ((u32_t)netd_rand())

#endif

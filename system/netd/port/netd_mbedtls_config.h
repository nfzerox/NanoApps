/*
 * Mbed TLS configuration for netd: a TLS 1.2 + 1.3 client and nothing else,
 * tuned for the iPod nano 7G (Cortex-A8, 32-bit, soft-float ABI, no AES or SHA
 * hardware, a few MB of free heap).
 *
 *   - ChaCha20-Poly1305 is preferred over AES-GCM (netd_tls.c): without AES
 *     hardware ChaCha is several times faster and has no table lookups.
 *   - Curves: X25519 (fast), P-256, P-384. RSA and ECDSA certificate chains.
 *   - All memory comes from one static arena (NETD_TLS_ARENA in netd_tls.c); PSA key
 *     slots are few, tables are ROM-based, windows are small.
 *   - No file system, sockets, threads, printf or libc beyond the freestanding
 *     string.h. Entropy and the clock come from the resident (hb_netd_host_t).
 *   - Certificate times are checked in netd_tls.c's verify callback (the OS clock is
 *     not a libc clock, so MBEDTLS_HAVE_TIME_DATE is off).
 */
#ifndef NETD_MBEDTLS_CONFIG_H
#define NETD_MBEDTLS_CONFIG_H

/* ---- System ------------------------------------------------------------------ */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_NO_STD_FUNCTIONS
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO netd_snprintf   /* only reached from text-printing paths netd never uses */
/* Clocks for session tickets (netd_tls.c): mbedtls_ms_time() is ours; time() is the
 * iPod's calendar clock. Certificate dates are still checked in the verify callback. */
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_PLATFORM_MS_TIME_ALT
#define MBEDTLS_PLATFORM_TIME_TYPE_MACRO long long
#define MBEDTLS_PLATFORM_MS_TIME_TYPE_MACRO long long
#define MBEDTLS_PLATFORM_TIME_MACRO     netd_time
#define MBEDTLS_PLATFORM_EXIT_MACRO     netd_abort
#define MBEDTLS_PLATFORM_FPRINTF_MACRO  netd_fprintf    /* the allocator's debug diagnostics only */
#define MBEDTLS_PRINTF_MS_TIME          "lld"
#define MBEDTLS_MEMORY_BUFFER_ALLOC_C
#define MBEDTLS_MEMORY_DEBUG            /* high-water mark for the TLSMEM log line */
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C

/* ---- Crypto ------------------------------------------------------------------ */
#define MBEDTLS_AES_C
#define MBEDTLS_GCM_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_MD_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_WINDOW_SIZE 3
#define MBEDTLS_MPI_WINDOW_SIZE 2
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AES_FEWER_TABLES

/* ---- PSA (TLS 1.3 runs on it); the legacy modules above stay for TLS 1.2 and X.509 ---- */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_KEY_SLOT_COUNT 8

/* ---- ASN.1, keys and certificates ---------------------------------------------- */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_PEM_PARSE_C            /* extra roots from /Data/Tethering/roots.pem */
#define MBEDTLS_BASE64_C
#define MBEDTLS_X509_CHECK_KEY_USAGE
#define MBEDTLS_X509_CHECK_EXTENDED_KEY_USAGE

/* ---- TLS ----------------------------------------------------------------------- */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_PSK_EPHEMERAL_ENABLED   /* resumption */
#define MBEDTLS_SSL_SESSION_TICKETS
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_ENCRYPT_THEN_MAC
/* Servers may send full 16 KB records; we send small ones. */
#define MBEDTLS_SSL_IN_CONTENT_LEN   16384
#define MBEDTLS_SSL_OUT_CONTENT_LEN  4096

#endif

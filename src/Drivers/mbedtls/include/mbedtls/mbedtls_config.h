/*
 * Minimal mbedTLS 3.6 config for OTA HTTPS client on STM32H723.
 *
 * Targeted scenario: TLS 1.2 client only, connecting to assets.kef.com
 * (GoDaddy Secure CA — RSA-SHA256 chain). Goal: minimum Flash + RAM.
 *
 * Disabled:
 *   - Server side (LWIP-only HTTP server uses no TLS today)
 *   - DTLS / SSL 3.0 / TLS 1.0 / 1.1 / 1.3
 *   - Self-test / debug helpers (production)
 *   - All EC curves except SECP256R1 (covers ECDHE-RSA-AES128-GCM-SHA256)
 *   - DHE (we use ECDHE only)
 *   - DES / 3DES / RC4 / ARC4 / Camellia / ARIA
 *   - Most file I/O (no fs on MCU)
 */

#ifndef MBEDTLS_CONFIG_H
#define MBEDTLS_CONFIG_H

/* ===== System / platform ===== */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY        /* mbedtls_platform_set_calloc_free() */
#define MBEDTLS_NO_PLATFORM_ENTROPY    /* 用 STM32 RNG，不靠 platform syscall */
#define MBEDTLS_ENTROPY_HARDWARE_ALT   /* 提供 mbedtls_hardware_poll() */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_AES_ROM_TABLES         /* AES tables go in flash, save RAM */
#define MBEDTLS_AES_FEWER_TABLES       /* even smaller AES tables */
#define MBEDTLS_HAVE_TIME              /* mbedtls_time() — for cert validity */
#define MBEDTLS_PLATFORM_MS_TIME_ALT   /* 我們自己提供 mbedtls_ms_time() (xTaskGetTickCount) */
/* 不用 MBEDTLS_HAVE_TIME_DATE — 不需 timezone */

/* ===== Crypto primitives ===== */
#define MBEDTLS_AES_C
#define MBEDTLS_GCM_C                  /* AES-GCM */
#define MBEDTLS_CIPHER_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA224_C               /* SHA256 dep */
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA512_C               /* GoDaddy intermediate may use SHA-384 */
#define MBEDTLS_SHA384_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_OID_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C           /* X.509 needs this */
#define MBEDTLS_BASE64_C               /* PEM parsing */
#define MBEDTLS_PEM_PARSE_C            /* root cert in PEM */
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21              /* RSA-OAEP / PSS */

/* ECDHE + curve */
#define MBEDTLS_ECP_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED  /* 部分 CA 用 P-384 */
/* (其他 curves disabled by omission) */

/* HMAC / KDF */
#define MBEDTLS_CHACHAPOLY_C           /* optional but small, common cipher */
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ENTROPY_C

/* ===== X.509 ===== */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
/* 不要 CRL / CSR / write */

/* ===== TLS ===== */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
/* TLS 1.3 disabled to save code: server still supports 1.2 fallback */

/* TLS extensions */
/* ALPN disabled: HTTP/1.1 only, 沒設 protocols 但 #define 開可能讓 server 嘗試 negotiate */
/* #define MBEDTLS_SSL_ALPN */
#define MBEDTLS_SSL_SERVER_NAME_INDICATION  /* SNI — assets.kef.com */
#define MBEDTLS_SSL_MAX_FRAGMENT_LENGTH      /* 縮 record buffer */
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
/* CDN 大檔 download 時可能送 HelloRequest 要求 renegotiate. 開 SSL_RENEGOTIATION
 * 是「knowingly handle HelloRequest」, 然後 conf 設 DISABLED policy → 回 alert
 * 而不是 BAD_INPUT_DATA bail. 不開的話 ssl_read 直接 -0x7100 失敗. */
#define MBEDTLS_SSL_RENEGOTIATION

/* Ciphersuite enabled by these key exchanges + ciphers */
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* ===== Memory tuning =====
 * IN buffer 必須裝下 server 任何 TLS record. TLS 1.2 max plaintext=16384,
 * 但配 max_frag_len ext 可協商縮到 4KB (省 RAM).
 * 我們同時 (a) 設 IN_CONTENT_LEN=16384 為 fallback (b) 在 conf 設
 *   max_frag_len(2048) 要求 server 用 ≤2KB record. 如果 server 同意, 實際
 *   配置 ~2KB; 不同意, 走 16K fallback. */
#define MBEDTLS_SSL_IN_CONTENT_LEN     16384
#define MBEDTLS_SSL_OUT_CONTENT_LEN    2048    /* HTTP request small */

/* check_config.h auto-included by build_info.h in mbedTLS 3.0+ */

#endif /* MBEDTLS_CONFIG_H */

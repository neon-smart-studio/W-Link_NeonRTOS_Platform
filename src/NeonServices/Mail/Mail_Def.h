#ifndef MAIL_DEF_H
#define MAIL_DEF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAIL_LINE_SIZE 1024
#define MAIL_RX_SIZE 512
#define MAIL_TIMEOUT_MS 10000

#define MAIL_SMTP_PORT 465
#define MAIL_IMAP_PORT 993
#define MAIL_SMTP_STARTTLS_PORT 587
#define MAIL_IMAP_STARTTLS_PORT 143

/* AUTO: SMTP 25/587/2525 and IMAP 143 use STARTTLS. Other ports use
 * implicit TLS (including the default 465 and 993).
 * No mode permits plaintext authentication or plaintext mail transfer. */
typedef enum
{
    Mail_TLS_Auto = 0,
    Mail_TLS_Implicit,
    Mail_TLS_StartTLS
} Mail_TLSMode;

typedef struct
{
    int tls_error;         /* Raw Mbed TLS error (or PSA status). */
    uint32_t verify_flags; /* X.509 verification flags; UINT32_MAX means unavailable. */
} Mail_TLS_Diagnostics;

typedef enum
{
    Mail_OK = 0,
    Mail_InvalidParameter = -1,
    Mail_InvalidState = -2,
    Mail_IO_Error = -3,
    Mail_ProtocolError = -4,
    Mail_ExceedLimit = -5,
    Mail_ServerError = -6,
    Mail_NoCallback = -7,
    Mail_MemoryError = -8,
    Mail_MutexTimeout = -9,
    Mail_TLS_Error = -10,
    Mail_TLS_VerifyError = -11,
    Mail_TLS_ConfigError = -12,
} Mail_OpResult;

static inline bool Mail_SafeLine(const char *s)
{
    if (!s)
    {
        return false;
    }
    for (; *s; s++)
    {
        if ((unsigned char)*s < 32 || (unsigned char)*s == 127)
        {
            return false;
        }
    }
    return true;
}

#endif

#ifndef MAIL_DEF_H
#define MAIL_DEF_H

#include <stdbool.h>

#define MAIL_LINE_SIZE 1024
#define MAIL_RX_SIZE 512
#define MAIL_TIMEOUT_MS 10000

#define MAIL_SMTP_PORT 25
#define MAIL_IMAP_PORT 143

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

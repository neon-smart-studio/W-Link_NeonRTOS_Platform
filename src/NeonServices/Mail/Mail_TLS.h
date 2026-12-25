#ifndef MAIL_TLS_H
#define MAIL_TLS_H

#include "Mail_Def.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Mail_TLS_Session Mail_TLS_Session;

/* Internal transport state. Zero initialize before use.
 * The CA bytes are borrowed from the caller; they must remain valid until
 * replaced or the client is deinitialized. A session owns its parsed CA. */
typedef struct
{
    Mail_TLS_Session *session;
    const uint8_t *ca;
    size_t ca_len;
    bool allow_cleartext; /* Only while a mandatory STARTTLS is pending. */
    Mail_TLS_Diagnostics diagnostic;
} Mail_TLS;

Mail_OpResult Mail_TLS_SetCA(Mail_TLS *tls, const uint8_t *ca, size_t len);
Mail_OpResult Mail_TLS_Start(Mail_TLS *tls, int fd, const char *host);
void Mail_TLS_Close(Mail_TLS *tls);
bool Mail_TLS_IsActive(const Mail_TLS *tls);

/* Cleartext is allowed internally only during the STARTTLS negotiation.
 * The public client state machines do not authorize commands/login until
 * TLS verification completes. Return a positive count or <= 0 on failure. */
int Mail_TLS_Write(Mail_TLS *tls, int fd, const void *data, size_t len);
int Mail_TLS_Read(Mail_TLS *tls, int fd, void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif

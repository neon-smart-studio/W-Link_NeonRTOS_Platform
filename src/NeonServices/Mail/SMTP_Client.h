#ifndef SMTP_CLIENT_H
#define SMTP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "Mail_Def.h"

#include "NeonRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    const char *filename;
    const char *content_type;
    const uint8_t *data;
    size_t length;
} Mail_Attachment;

typedef struct
{
    const char *from;
    const char *to;
    const char *subject;
    const char *date;
    const char *body;
    int html;
    const Mail_Attachment *attachments;
    size_t attachment_count;
    const char *boundary;
} Mail_Message;

typedef struct SMTP_Client SMTP_Client;
SMTP_Client *SMTP_EventClient(void);

/* Zero-initialize caller-owned client storage before use. Init/DeInit require exclusive lifecycle
 * ownership; do not copy a client and destroy it via multiple aliases.
 * Blocking socket calls run in caller context, not ISR or lwIP core thread.
 * Each client owns its own socket and buffers. Concurrent or recursive
 * operations on the same client return Mail_MutexTimeout. Different clients
 * may run independently. Caller data remains valid until return.
 * TLS 1.2+ with mandatory CA and hostname verification. Before connecting,
 * configure a trusted CA (PEM including final NUL, or DER exact length).
 * CA bytes must remain valid until replaced or DeInit. port=0 uses default.
 * Connect() auto-selects TLS mode; ConnectEx() allows explicit selection. */
Mail_OpResult SMTP_Init(SMTP_Client *client);
Mail_OpResult SMTP_DeInit(SMTP_Client *client);
Mail_OpResult SMTP_SetTLSCA(SMTP_Client *client, const uint8_t *ca, size_t len);
Mail_OpResult SMTP_GetTLSDiagnostics(SMTP_Client *client, Mail_TLS_Diagnostics *diagnostic);
Mail_OpResult SMTP_Connect(SMTP_Client *client, const char *host, uint16_t port, const char *helo);
Mail_OpResult SMTP_ConnectEx(SMTP_Client *client, const char *host, uint16_t port, const char *helo, Mail_TLSMode mode);
Mail_OpResult SMTP_Disconnect(SMTP_Client *client);
Mail_OpResult SMTP_Login(SMTP_Client *client, const char *user, const char *password);
Mail_OpResult SMTP_AuthLogin(SMTP_Client *client, const char *user, const char *password);
Mail_OpResult SMTP_Send(SMTP_Client *client, const char *from, const char *const *recipients, size_t count, const Mail_Message *message);
Mail_OpResult SMTP_SendRaw(SMTP_Client *client, const char *from, const char *const *recipients, size_t count, const void *message, size_t length);
Mail_OpResult SMTP_Quit(SMTP_Client *client);
Mail_OpResult SMTP_Close(SMTP_Client *client);
Mail_OpResult SMTP_GetLastCode(SMTP_Client *client, int *p_code);

#ifdef __cplusplus
}
#endif

#endif

#ifndef IMAP_CLIENT_H
#define IMAP_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "Mail_Def.h"

#include "NeonRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    IMAP_LINE,
    IMAP_LITERAL
} IMAP_Event;

/* Called synchronously in the caller's context. Data is temporary.
 * IMAP_LITERAL may contain NUL bytes. Return zero to continue. */
typedef Mail_OpResult (*IMAP_Callback)(void *ctx, IMAP_Event event, const uint8_t *data, size_t length);

typedef struct IMAP_Client IMAP_Client;

typedef enum
{
    IMAP_State_Disconnected = 0,
    IMAP_State_NotAuthenticated,
    IMAP_State_Authenticated,
    IMAP_State_Selected
} IMAP_State;

/* Zero-initialize caller-owned client storage before use. Init/DeInit require exclusive lifecycle
 * ownership; do not copy a client and destroy it via multiple aliases.
 * Blocking socket calls run in caller context, not ISR or lwIP core thread.
 * Each client owns its own socket and buffers. Concurrent or recursive
 * operations on the same client return Mail_MutexTimeout. Different clients
 * may run independently. Caller data remains valid until return.
 * Plaintext protocol; no TLS. */
Mail_OpResult IMAP_Init(IMAP_Client *client);
Mail_OpResult IMAP_DeInit(IMAP_Client *client);
Mail_OpResult IMAP_Connect(IMAP_Client *client, const char *host, uint16_t port);
Mail_OpResult IMAP_Disconnect(IMAP_Client *client);
Mail_OpResult IMAP_Login(IMAP_Client *client, const char *user, const char *password);
Mail_OpResult IMAP_Capability(IMAP_Client *client, IMAP_Callback cb, void *ctx);
Mail_OpResult IMAP_List(IMAP_Client *client, IMAP_Callback cb, void *ctx);
Mail_OpResult IMAP_Select(IMAP_Client *client, const char *mailbox, int read_only,
                        IMAP_Callback cb, void *ctx);
Mail_OpResult IMAP_Search(IMAP_Client *client, const char *criteria, int uid, IMAP_Callback cb, void *ctx);
Mail_OpResult IMAP_Fetch(IMAP_Client *client, const char *seq, const char *items, int uid,
                       IMAP_Callback cb, void *ctx);
Mail_OpResult IMAP_Append(IMAP_Client *client, const char *mailbox, const void *msg, size_t len);
Mail_OpResult IMAP_Command(IMAP_Client *client, const char *cmd, IMAP_Callback cb, void *ctx);
Mail_OpResult IMAP_Logout(IMAP_Client *client);
Mail_OpResult IMAP_Close(IMAP_Client *client);

#ifdef __cplusplus
}
#endif

#endif

#ifndef TELNET_CLIENT_H
#define TELNET_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lwip/ip_addr.h"
#include "Utils/cJSON/cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Telnet_Client Telnet_Client;

typedef enum
{
    Telnet_OK = 0,
    Telnet_WouldBlock = 1,
    Telnet_InvalidParameter = -1,
    Telnet_InvalidState = -2,
    Telnet_MemoryError = -3,
    Telnet_MutexTimeout = -4,
    Telnet_IO_Error = -5,
    Telnet_Timeout = -6,
    Telnet_Disconnected = -7,
    Telnet_ExceedLimit = -8
} Telnet_OpResult;

/* Opaque client: allocate via Telnet_Create(), or allocate
 * Telnet_SizeOfClient() bytes of suitably aligned, zeroed storage.
 * Init/DeInit/Destroy require exclusive lifecycle ownership.
 * Do not invoke from ISR or lwIP core thread. Same-client concurrent API
 * operations may return Telnet_MutexTimeout; different clients are independent.
 * Callbacks run after unlocking, in caller context; they may call Send.
 * Do not destroy/deinitialize the client in a callback or while APIs are active.
 * Serialize polling and lifecycle/event operations per client when ordering
 * of callbacks matters. Callback message storage is valid until callback returns.
 */
size_t Telnet_SizeOfClient(void);
Telnet_Client *Telnet_Create(void);
/* Destroy is only for objects allocated by Telnet_Create(). */
Telnet_OpResult Telnet_Destroy(Telnet_Client *client);

Telnet_OpResult Telnet_Init(Telnet_Client *client);
/* DeInit closes silently; use Disconnect/Close first to notify callbacks. */
Telnet_OpResult Telnet_DeInit(Telnet_Client *client);

/* IPv4 only; port 0 selects TELNET_PORT. DNS resolution is synchronous. */
Telnet_OpResult Telnet_Connect(Telnet_Client *client, const char *host, uint16_t port);
Telnet_OpResult Telnet_ConnectByIP(Telnet_Client *client, const ip_addr_t *ip, uint16_t port);
Telnet_OpResult Telnet_Disconnect(Telnet_Client *client);
Telnet_OpResult Telnet_Close(Telnet_Client *client);

Telnet_OpResult Telnet_Send(Telnet_Client *client, const void *data,
                            size_t length, bool send_new_line);
/* If need_delete_json is true, ownership is transferred even on failure. */
Telnet_OpResult Telnet_SendJSON(Telnet_Client *client, cJSON *data, bool need_delete_json);

/* Poll/Receive never wait for new network data, but heartbeat/response
 * writes can block for the configured socket send timeout.
 * Call regularly even if not expecting messages; drain while returning OK.
 * Poll dispatches at most one application line to the registered callback;
 * without a callback the line is consumed.
 * Receive instead copies one CRLF-terminated line, including CRLF, and
 * appends NUL (capacity >= length + 1). It does not call the message callback.
 * WouldBlock means no complete application line; ping/pong still serviced.
 * ExceedLimit with nonzero length means caller buffer too small: retry with
 * a larger buffer. Oversized wire lines close the connection.
 */
Telnet_OpResult Telnet_Poll(Telnet_Client *client);
Telnet_OpResult Telnet_Receive(Telnet_Client *client, uint8_t *data,
                               size_t capacity, size_t *length);

Telnet_OpResult Telnet_IsConnected(Telnet_Client *client, bool *connected);
Telnet_OpResult Telnet_GetServerAddr(Telnet_Client *client, ip_addr_t *ip);

#ifdef __cplusplus
}
#endif

#endif

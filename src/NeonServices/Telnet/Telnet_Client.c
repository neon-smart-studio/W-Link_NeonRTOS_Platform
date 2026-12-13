#include "Telnet_Client.h"
#include "Telnet_Def.h"
#include "NeonRTOS.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/sys.h"

#ifndef TELNET_CLIENT_RX_CHUNK
#define TELNET_CLIENT_RX_CHUNK 256
#endif

#ifndef TELNET_CLIENT_NOW_MS
#define TELNET_CLIENT_NOW_MS() sys_now()
#endif

#ifndef TELNET_CLIENT_SEND_TIMEOUT_MS
#define TELNET_CLIENT_SEND_TIMEOUT_MS TELNET_CLIENT_CONN_TIMEOUT
#endif

struct Telnet_Client
{
    int socket_id;
    NeonRTOS_LockObj_t gate;
    struct sockaddr_in server_addr;

    size_t rx_pos;
    size_t rx_end;
    uint8_t rx[TELNET_CLIENT_RX_CHUNK];

    size_t line_len;
    bool line_ready;
    uint8_t line[TELNET_CLIENT_DAT_BUF_SIZE + 1];

    uint32_t last_ping;
    bool waiting_pong;
};

static Telnet_OpResult Telnet_Enter(Telnet_Client *client)
{
    if (client == NULL)
    {
        return Telnet_InvalidParameter;
    }
    if (client->gate == NULL)
    {
        return Telnet_InvalidState;
    }
    if (NeonRTOS_LockObjLock(&client->gate, NEONRT_NO_WAIT) != NeonRTOS_OK)
    {
        return Telnet_MutexTimeout;
    }
    return Telnet_OK;
}

static void Telnet_Leave(Telnet_Client *client)
{
    NeonRTOS_LockObjUnlock(&client->gate);
}

static void Telnet_ResetStream(Telnet_Client *client)
{
    client->rx_pos = 0;
    client->rx_end = 0;
    client->line_len = 0;
    client->line_ready = false;
    client->waiting_pong = false;
    client->last_ping = 0;
    memset(&client->server_addr, 0, sizeof client->server_addr);
}

static void Telnet_Close_Socket(Telnet_Client *client)
{
    if (client->socket_id >= 0)
    {
        close(client->socket_id);
        client->socket_id = -1;
    }
    Telnet_ResetStream(client);
}

/* Caller holds gate. Notify after releasing it, including error paths. */
static Telnet_OpResult Telnet_Finish(Telnet_Client *client, Telnet_OpResult r)
{
    Telnet_Leave(client);

    return r;
}

static Telnet_OpResult Telnet_TCPConnect(int fd, const struct sockaddr *addr,
                                        socklen_t addrlen)
{
    uint32_t mode = 1;
    int r;

    if (ioctl(fd, FIONBIO, &mode) < 0)
    {
        return Telnet_IO_Error;
    }

    r = connect(fd, addr, addrlen);
    if (r < 0)
    {
        if (errno != EINPROGRESS && errno != EWOULDBLOCK &&
            errno != EAGAIN && errno != EALREADY)
        {
            return Telnet_IO_Error;
        }

        fd_set wfds;
        fd_set efds;
        struct timeval tv;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(fd, &wfds);
        FD_SET(fd, &efds);
        tv.tv_sec = TELNET_CLIENT_CONN_TIMEOUT / 1000;
        tv.tv_usec = (TELNET_CLIENT_CONN_TIMEOUT % 1000) * 1000;

        r = select(fd + 1, NULL, &wfds, &efds, &tv);
        if (r == 0)
        {
            return Telnet_Timeout;
        }
        if (r < 0)
        {
            return Telnet_IO_Error;
        }

        int error = 0;
        socklen_t len = sizeof error;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 ||
            error != 0)
        {
            return Telnet_IO_Error;
        }
    }

    /* Restore blocking sends, bounded by SO_SNDTIMEO. */
    mode = 0;
    if (ioctl(fd, FIONBIO, &mode) < 0)
    {
        return Telnet_IO_Error;
    }
    return Telnet_OK;
}

static Telnet_OpResult Telnet_Open_Socket(Telnet_Client *client,
                                         const char *host, uint16_t port)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *p;
    char service[6];
    Telnet_OpResult r = Telnet_IO_Error;

    if (client->socket_id >= 0)
    {
        return Telnet_InvalidState;
    }

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(service, sizeof service, "%u", (unsigned)port);

    if (getaddrinfo(host, service, &hints, &res) != 0)
    {
        return Telnet_IO_Error;
    }

    for (p = res; p != NULL; p = p->ai_next)
    {
        int fd;
        int enable = 1;

        if (p->ai_addrlen < sizeof(struct sockaddr_in))
        {
            continue;
        }
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0)
        {
            continue;
        }

#if defined(LWIP_SO_SNDRCVTIMEO_NONSTANDARD) && LWIP_SO_SNDRCVTIMEO_NONSTANDARD
        int tv = TELNET_CLIENT_SEND_TIMEOUT_MS;
#else
        struct timeval tv;
        tv.tv_sec = TELNET_CLIENT_SEND_TIMEOUT_MS / 1000;
        tv.tv_usec = (TELNET_CLIENT_SEND_TIMEOUT_MS % 1000) * 1000;
#endif
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) < 0)
        {
            close(fd);
            continue;
        }

        /* Optional TCP options: application heartbeat is independent. */
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof enable);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof enable);
#ifdef TCP_KEEPIDLE
        int keep_idle = 20;
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keep_idle, sizeof keep_idle);
#endif
#ifdef TCP_KEEPINTVL
        int keep_interval = 5;
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keep_interval, sizeof keep_interval);
#endif
#ifdef TCP_KEEPCNT
        int keep_count = 3;
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keep_count, sizeof keep_count);
#endif

        r = Telnet_TCPConnect(fd, p->ai_addr, p->ai_addrlen);
        if (r == Telnet_OK)
        {
            Telnet_ResetStream(client);
            client->socket_id = fd;
            memcpy(&client->server_addr, p->ai_addr, sizeof client->server_addr);
            client->last_ping = TELNET_CLIENT_NOW_MS();
            break;
        }
        close(fd);
    }

    freeaddrinfo(res);
    return client->socket_id >= 0 ? Telnet_OK : r;
}

static Telnet_OpResult Telnet_Socket_Write(Telnet_Client *client,
                                          const void *data, size_t len)
{
    const uint8_t *p = data;

    while (len != 0)
    {
        size_t chunk = len > 4096 ? 4096 : len;
#ifdef MSG_NOSIGNAL
        int n = send(client->socket_id, p, chunk, MSG_NOSIGNAL);
#else
        int n = send(client->socket_id, p, chunk, 0);
#endif
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            Telnet_Close_Socket(client);
            return Telnet_IO_Error;
        }
        p += n;
        len -= (size_t)n;
    }
    return Telnet_OK;
}

static Telnet_OpResult Telnet_DoSend(Telnet_Client *client,
                                    const void *data, size_t len, bool newline)
{
    Telnet_OpResult r;

    if (client->socket_id < 0)
    {
        return Telnet_InvalidState;
    }
    r = Telnet_Socket_Write(client, data, len);
    if (r == Telnet_OK && newline)
    {
        r = Telnet_Socket_Write(client, "\r\n", 2);
    }
    return r;
}

static bool Telnet_IsCommand(Telnet_Client *client, const char *cmd)
{
    size_t n = strlen(cmd);

    return client->line_len >= 2 && client->line_len - 2 == n &&
           memcmp(client->line, cmd, n) == 0;
}

static void Telnet_ConsumeLine(Telnet_Client *client)
{
    client->line_len = 0;
    client->line_ready = false;
}

/* Read at most one socket chunk per call; preserve partial CRLF and any
 * remaining bytes for the next call. Do not treat idle socket as disconnect. */
static Telnet_OpResult Telnet_ReadLine(Telnet_Client *client)
{
    bool read_socket = false;

    if (client->socket_id < 0)
    {
        return Telnet_InvalidState;
    }

    for (;;)
    {
        if (client->line_ready)
        {
            return Telnet_OK;
        }

        if (client->rx_pos == client->rx_end)
        {
            if (read_socket)
            {
                return Telnet_WouldBlock;
            }

            fd_set rfds;
            struct timeval tv = {0, 0};
            FD_ZERO(&rfds);
            FD_SET(client->socket_id, &rfds);

            int n = select(client->socket_id + 1, &rfds, NULL, NULL, &tv);
            if (n == 0 || (n < 0 && errno == EINTR))
            {
                return Telnet_WouldBlock;
            }
            if (n < 0)
            {
                Telnet_Close_Socket(client);
                return Telnet_IO_Error;
            }

#ifdef MSG_DONTWAIT
            n = recv(client->socket_id, client->rx, sizeof client->rx, MSG_DONTWAIT);
#else
            n = recv(client->socket_id, client->rx, sizeof client->rx, 0);
#endif
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            {
                return Telnet_WouldBlock;
            }
            if (n <= 0)
            {
                Telnet_OpResult r = n == 0 ? Telnet_Disconnected : Telnet_IO_Error;
                Telnet_Close_Socket(client);
                return r;
            }

            client->rx_pos = 0;
            client->rx_end = (size_t)n;
            read_socket = true;
        }

        uint8_t ch = client->rx[client->rx_pos++];

        if (client->line_len >= TELNET_CLIENT_DAT_BUF_SIZE)
        {
            Telnet_Close_Socket(client);
            return Telnet_ExceedLimit;
        }
        client->line[client->line_len++] = ch;

        if (client->line_len >= 2 &&
            client->line[client->line_len - 2] == '\r' && ch == '\n')
        {
            client->line[client->line_len] = '\0';

            if (Telnet_IsCommand(client, Telnet_Exit_Command))
            {
                Telnet_Close_Socket(client);
                return Telnet_Disconnected;
            }
            if (Telnet_IsCommand(client, Telnet_Pong_Command))
            {
                client->waiting_pong = false;
                Telnet_ConsumeLine(client);
                continue;
            }
            if (Telnet_IsCommand(client, Telnet_Ping_Command))
            {
                Telnet_ConsumeLine(client);
                Telnet_OpResult r = Telnet_DoSend(client, Telnet_Pong_Command,
                                                  strlen(Telnet_Pong_Command), true);
                if (r != Telnet_OK)
                {
                    return r;
                }
                continue;
            }

            client->line_ready = true;
            return Telnet_OK;
        }

        if (client->line_len == TELNET_CLIENT_DAT_BUF_SIZE)
        {
            Telnet_Close_Socket(client);
            return Telnet_ExceedLimit;
        }
    }
}

static Telnet_OpResult Telnet_ServiceHeartbeat(Telnet_Client *client)
{
    uint32_t now = TELNET_CLIENT_NOW_MS();

    /* Unsigned subtraction handles the 32-bit millisecond counter wrap. */
    if (client->waiting_pong)
    {
        if ((uint32_t)(now - client->last_ping) >= TELNET_CLIENT_PING_SERVER_TIMEOUT)
        {
            Telnet_Close_Socket(client);
            return Telnet_Timeout;
        }
        return Telnet_OK;
    }

    if ((uint32_t)(now - client->last_ping) >= TELNET_CLIENT_PING_SERVER_INTERVAL)
    {
        Telnet_OpResult r = Telnet_DoSend(client, Telnet_Ping_Command,
                                          strlen(Telnet_Ping_Command), true);
        if (r != Telnet_OK)
        {
            return r;
        }

        client->last_ping = TELNET_CLIENT_NOW_MS();
        client->waiting_pong = true;
    }
    return Telnet_OK;
}

static Telnet_OpResult Telnet_Process(Telnet_Client *client)
{
    Telnet_OpResult r = Telnet_ReadLine(client);

    if (r < Telnet_OK)
    {
        return r;
    }

    Telnet_OpResult heartbeat = Telnet_ServiceHeartbeat(client);
    return heartbeat < Telnet_OK ? heartbeat : r;
}

/* Public client API. No worker, queue, semaphore or software timer. */
size_t Telnet_SizeOfClient(void)
{
    return sizeof(Telnet_Client);
}

Telnet_Client *Telnet_Create(void)
{
    Telnet_Client *client = mem_Malloc(sizeof *client);
    if (client == NULL)
    {
        return NULL;
    }

    memset(client, 0, sizeof *client);
    if (Telnet_Init(client) != Telnet_OK)
    {
        mem_Free(client);
        return NULL;
    }
    return client;
}

Telnet_OpResult Telnet_Destroy(Telnet_Client *client)
{
    Telnet_OpResult r = Telnet_DeInit(client);

    if (r == Telnet_OK)
    {
        mem_Free(client);
    }
    return r;
}

Telnet_OpResult Telnet_Init(Telnet_Client *client)
{
    if (client == NULL)
    {
        return Telnet_InvalidParameter;
    }
    if (client->gate != NULL)
    {
        return Telnet_OK;
    }

    memset(client, 0, sizeof *client);
    client->socket_id = -1;
    if (NeonRTOS_LockObjCreate(&client->gate) != NeonRTOS_OK)
    {
        return Telnet_MemoryError;
    }
    return Telnet_OK;
}

Telnet_OpResult Telnet_DeInit(Telnet_Client *client)
{
    if (client == NULL)
    {
        return Telnet_InvalidParameter;
    }
    if (client->gate == NULL)
    {
        return Telnet_OK;
    }

    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    /* Lifecycle owner must ensure no other task is using this object. */
    Telnet_Close_Socket(client);
    Telnet_Leave(client);

    if (NeonRTOS_LockObjDelete(&client->gate) != NeonRTOS_OK)
    {
        return Telnet_InvalidState;
    }
    memset(client, 0, sizeof *client);
    client->socket_id = -1;
    return Telnet_OK;
}

Telnet_OpResult Telnet_Connect(Telnet_Client *client, const char *host, uint16_t port)
{
    if (host == NULL || *host == '\0')
    {
        return Telnet_InvalidParameter;
    }
    if (port == 0)
    {
        return Telnet_InvalidParameter;
    }

    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    r = Telnet_Open_Socket(client, host, port);
    
    Telnet_Leave(client);

    return r;
}

Telnet_OpResult Telnet_ConnectByIP(Telnet_Client *client, const ip_addr_t *ip, uint16_t port)
{
    char host[16];

    if (ip == NULL || !IP_IS_V4(ip) || ip_addr_isany(ip))
    {
        return Telnet_InvalidParameter;
    }

    if (ipaddr_ntoa_r(ip, host, sizeof host) == NULL)
    {
        return Telnet_InvalidParameter;
    }
    return Telnet_Connect(client, host, port);
}

Telnet_OpResult Telnet_Disconnect(Telnet_Client *client)
{
    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    bool was_connected = client->socket_id >= 0;
    if (was_connected)
    {
        r = Telnet_DoSend(client, Telnet_Exit_Command, strlen(Telnet_Exit_Command), true);
        Telnet_Close_Socket(client);
    }
    return Telnet_Finish(client, r);
}

Telnet_OpResult Telnet_Close(Telnet_Client *client)
{
    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    Telnet_Close_Socket(client);
    return Telnet_Finish(client, Telnet_OK);
}

Telnet_OpResult Telnet_Send(Telnet_Client *client, const void *data,
                            size_t length, bool send_new_line)
{
    if (data == NULL || length == 0)
    {
        return Telnet_InvalidParameter;
    }

    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    r = Telnet_DoSend(client, data, length, send_new_line);

    return Telnet_Finish(client, r);
}

Telnet_OpResult Telnet_SendJSON(Telnet_Client *client, cJSON *data, bool need_delete_json)
{
    if (data == NULL)
    {
        return Telnet_InvalidParameter;
    }

    char *json = cJSON_PrintUnformatted(data);
    if (need_delete_json)
    {
        cJSON_Delete(data);
    }
    if (json == NULL)
    {
        return Telnet_MemoryError;
    }

    Telnet_OpResult r = Telnet_Send(client, json, strlen(json), true);
    /* Same allocator convention as the original W-Link Telnet client. */
    mem_Free(json);
    return r;
}

Telnet_OpResult Telnet_Poll(Telnet_Client *client)
{
    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    uint8_t *message = NULL;
    uint16_t len = 0;

    r = Telnet_Process(client);
    if (r == Telnet_OK)
    {
        if (client->line_len > UINT16_MAX)
        {
            r = Telnet_ExceedLimit;
        }
        else
        {
            len = (uint16_t)client->line_len;
            message = mem_Malloc((size_t)len + 1);
            if (message == NULL)
            {
                r = Telnet_MemoryError;
            }
            else
            {
                memcpy(message, client->line, (size_t)len + 1);
            }
        }

        if (r == Telnet_OK)
        {
            Telnet_ConsumeLine(client);
        }
    }

    r = Telnet_Finish(client, r);
    if (message != NULL)
    {
        mem_Free(message);
    }
    return r;
}

Telnet_OpResult Telnet_Receive(Telnet_Client *client, uint8_t *data,
                               size_t capacity, size_t *length)
{
    if (length == NULL)
    {
        return Telnet_InvalidParameter;
    }
    *length = 0;
    if (data == NULL || capacity == 0)
    {
        return Telnet_InvalidParameter;
    }

    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    bool was_connected = client->socket_id >= 0;
    r = Telnet_Process(client);
    if (r == Telnet_OK)
    {
        *length = client->line_len;
        if (capacity <= client->line_len)
        {
            r = Telnet_ExceedLimit;
        }
        else
        {
            memcpy(data, client->line, client->line_len + 1);
            Telnet_ConsumeLine(client);
        }
    }
    return Telnet_Finish(client, r);
}

Telnet_OpResult Telnet_IsConnected(Telnet_Client *client, bool *connected)
{
    if (connected == NULL)
    {
        return Telnet_InvalidParameter;
    }

    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }
    *connected = client->socket_id >= 0;
    Telnet_Leave(client);
    return Telnet_OK;
}

Telnet_OpResult Telnet_GetServerAddr(Telnet_Client *client, ip_addr_t *ip)
{
    if (ip == NULL)
    {
        return Telnet_InvalidParameter;
    }

    Telnet_OpResult r = Telnet_Enter(client);
    if (r != Telnet_OK)
    {
        return r;
    }

    if (client->socket_id < 0)
    {
        r = Telnet_InvalidState;
    }
    else
    {
        ip_addr_set_ip4_u32(ip, client->server_addr.sin_addr.s_addr);
    }

    Telnet_Leave(client);
    return r;
}

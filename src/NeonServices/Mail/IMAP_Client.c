
#include "IMAP_Client.h"
#include "Mail_TLS.h"
#include "NeonRTOS.h"
#include <string.h>
#include <stdio.h>
#include <stdint.h>

#include <stdarg.h>
#include <errno.h>
#include <sys/time.h>

#include "lwip/sockets.h"
#include "lwip/netdb.h"

struct IMAP_Client
{
    int socket_id;
    Mail_TLS tls;
    NeonRTOS_LockObj_t gate;
    size_t rx_pos;
    size_t rx_end;
    uint8_t rx[MAIL_RX_SIZE];
    unsigned tag;
    IMAP_State state;
    char response[MAIL_LINE_SIZE];
    char tx[MAIL_LINE_SIZE];
};

static Mail_OpResult IMAP_Open_Socket(IMAP_Client *client, const char *host, uint16_t port)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (host == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (port == 0)
    {
        return Mail_InvalidParameter;
    }

    if (client->socket_id >= 0)
    {
        return Mail_InvalidState;
    }

    struct addrinfo hints, *res, *p;
    char service[6];

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(service, sizeof service, "%u", (unsigned)port);

    if (getaddrinfo(host, service, &hints, &res) != 0)
    {
        return Mail_IO_Error;
    }

    for (p = res; p; p = p->ai_next)
    {
        int fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0)
        {
            continue;
        }

#if defined(LWIP_SO_SNDRCVTIMEO_NONSTANDARD) && LWIP_SO_SNDRCVTIMEO_NONSTANDARD
        int tv = MAIL_TIMEOUT_MS;
#else
        struct timeval tv;
        tv.tv_sec = MAIL_TIMEOUT_MS / 1000;
        tv.tv_usec = (MAIL_TIMEOUT_MS % 1000) * 1000;
#endif

        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) < 0 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) < 0)
        {
            close(fd);
            continue;
        }

        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0)
        {
            client->socket_id = fd;
            client->rx_pos = 0;
            client->rx_end = 0;
            break;
        }

        close(fd);
    }

    freeaddrinfo(res);

    return client->socket_id < 0 ? Mail_IO_Error : Mail_OK;
}

static Mail_OpResult IMAP_Close_Socket(IMAP_Client *client)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (client->socket_id >= 0)
    {
        Mail_TLS_Close(&client->tls);
        close(client->socket_id);
    }

    client->socket_id = -1;
    client->rx_pos = 0;
    client->rx_end = 0;
    client->state = IMAP_State_Disconnected;

    return Mail_OK;
}

static Mail_OpResult IMAP_Socket_Write(IMAP_Client *client, const void *data, size_t len)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (data == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (len == 0)
    {
        return Mail_InvalidParameter;
    }

    if (client->socket_id < 0)
    {
        return Mail_InvalidState;
    }

    const uint8_t *p = data;

    while (len)
    {
        size_t chunk = len > 4096 ? 4096 : len;

        int n = Mail_TLS_Write(&client->tls, client->socket_id, p, chunk);

        if (n <= 0)
        {
            IMAP_Close_Socket(client);
            return Mail_IO_Error;
        }

        p += n;
        len -= (size_t)n;
    }

    return Mail_OK;
}

static Mail_OpResult IMAP_Socket_Read(IMAP_Client *client, void *data, size_t len)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (data == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (len == 0)
    {
        return Mail_InvalidParameter;
    }

    if (client->socket_id < 0)
    {
        return Mail_InvalidState;
    }

    uint8_t *p = data;

    while (len)
    {
        if (client->rx_pos == client->rx_end)
        {
            int n = Mail_TLS_Read(&client->tls, client->socket_id, client->rx, sizeof client->rx);

            if (n <= 0)
            {
                IMAP_Close_Socket(client);
                return Mail_IO_Error;
            }

            client->rx_pos = 0;
            client->rx_end = (size_t)n;
        }

        size_t n = client->rx_end - client->rx_pos;
        if (n > len)
        {
            n = len;
        }

        memcpy(p, client->rx + client->rx_pos, n);
        p += n;
        len -= n;
        client->rx_pos += n;
    }

    return Mail_OK;
}

static Mail_OpResult IMAP_Socket_Line(IMAP_Client *client, char *line, size_t cap)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (line == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (cap < 3)
    {
        return Mail_InvalidParameter;
    }

    size_t n = 0;
    uint8_t ch;
    Mail_OpResult r;

    for (;;)
    {
        r = IMAP_Socket_Read(client, &ch, 1);
        if (r < Mail_OK)
        {
            return r;
        }

        if (ch == '\n')
        {
            if (n && line[n - 1] == '\r')
            {
                --n;
            }
            line[n] = 0;

            return Mail_OK;
        }

        if (!ch || n >= cap - 1)
        {
            IMAP_Close_Socket(client);

            return Mail_ExceedLimit;
        }

        line[n++] = (char)ch;
    }
}

static Mail_OpResult IMAP_Socket_Printf(IMAP_Client *client, const char *fmt, ...)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (fmt == NULL)
    {
        return Mail_InvalidParameter;
    }

    char *b = client->tx;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof client->tx, fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t)n >= sizeof client->tx)
    {
        return Mail_ExceedLimit;
    }

    return IMAP_Socket_Write(client, b, (size_t)n);
}

static bool IMAP_Atom(const char *s, const char *a)
{
    while (*a)
    {
        unsigned char x = *s++, y = *a++;
        if (x >= 'a' && x <= 'z')
        {
            x -= 32;
        }
        if (y >= 'a' && y <= 'z')
        {
            y -= 32;
        }
        if (x != y)
        {
            return false;
        }
    }
    return !*s || *s == ' ';
}

static Mail_OpResult IMAP_Quote(const char *s, char *out, size_t cap)
{
    if (s == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (out == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (cap < 3)
    {
        return Mail_InvalidParameter;
    }

    if (!Mail_SafeLine(s))
    {
        return Mail_InvalidParameter;
    }
    
    size_t n = 0;

    out[n++] = '"';
    for (; *s; s++)
    {
        if (n + 3 >= cap)
        {
            return Mail_ExceedLimit;
        }
        if (*s == '"' || *s == '\\')
        {
            out[n++] = '\\';
        }
        out[n++] = *s;
    }
    out[n++] = '"';
    out[n] = 0;
    
    return Mail_OK;
}

static Mail_OpResult IMAP_Start(IMAP_Client *client, const char *cmd, char *tag, size_t cap)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (cmd == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (tag == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (cap < 3)
    {
        return Mail_InvalidParameter;
    }

    if (!Mail_SafeLine(cmd) || !*cmd)
    {
        return Mail_InvalidParameter;
    }

    if (client->state == IMAP_State_Disconnected || client->socket_id < 0)
    {
        return Mail_InvalidParameter;
    }

    if (++client->tag == 0)
    {
        client->tag = 1;
    }

    snprintf(tag, cap, "A%08lX", (unsigned long)client->tag);

    Mail_OpResult r;
    
    r = IMAP_Socket_Printf(client, "%s %s\r\n", tag, cmd);
    if (r < Mail_OK)
    {
        IMAP_Close_Socket(client);

        return r;
    }
    
    return Mail_OK;
}

/* Detect a literal count at the end of a response line. */
static int IMAP_Literal(const char *s, size_t *n)
{
    size_t len = strlen(s);

    if (!len || s[len - 1] != '}')
    {
        return 0;
    }

    const char *p = strrchr(s, '{');
    if (!p)
    {
        return 0;
    }

    p++;
    size_t v = 0;

    if (*p < '0' || *p > '9')
    {
        return 0;
    }

    while (*p >= '0' && *p <= '9')
    {
        unsigned d = (unsigned)(*p++ - '0');
        if (v > (SIZE_MAX - d) / 10)
        {
            return -1;
        }
        v = v * 10 + d;
    }

    if (*p == '+')
    {
        p++;
    }

    if (strcmp(p, "}"))
    {
        return 0;
    }

    *n = v;
    
    return 1;
}

static Mail_OpResult IMAP_Receive(IMAP_Client *client, const char *tag, IMAP_Callback cb, void *ctx, int continuation, int logout)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (tag == NULL)
    {
        return Mail_InvalidParameter;
    }

    size_t tn = strlen(tag);
    int tail = 0;
    
    for (;;)
    {
        Mail_OpResult r;
        
        r = IMAP_Socket_Line(client, client->response, sizeof client->response);
        if (r < Mail_OK)
        {
            IMAP_Close_Socket(client);

            return r;
        }
        
        char *s = client->response;
        if (!tail && strncmp(s, tag, tn) == 0 && s[tn] == ' ')
        {
            const char *status = s + tn + 1;

            if (IMAP_Atom(status, "OK"))
            {
                if(continuation)
                {
                    IMAP_Close_Socket(client);
                    return Mail_ProtocolError;
                }
                else
                {
                    return Mail_OK;
                }
            }

            if (IMAP_Atom(status, "NO") || IMAP_Atom(status, "BAD"))
            {
                return Mail_ServerError;
            }

            IMAP_Close_Socket(client);

            return Mail_ProtocolError;
        }

        if (!tail && s[0] == '+')
        {
            if(continuation)
            {
                return Mail_OK;
            }
            else
            {
                IMAP_Close_Socket(client);

                return Mail_ProtocolError;
            }
        }

        if (!tail && s[0] == '*' && s[1] == ' ' && IMAP_Atom(s + 2, "BYE") && !logout)
        {
            IMAP_Close_Socket(client);

            return Mail_ServerError;
        }

        if (cb)
        {
            r = cb(ctx, IMAP_LINE, (const uint8_t *)s, strlen(s));
            if (r < Mail_OK)
            {
                IMAP_Close_Socket(client);

                return r;
            }
        }

        size_t n;

        int l = IMAP_Literal(s, &n);
        if (l < 0)
        {
            IMAP_Close_Socket(client);

            return Mail_ExceedLimit;
        }

        tail = l > 0;
        if (l > 0)
        {
            uint8_t b[256];

            while (n)
            {
                size_t k = n > sizeof b ? sizeof b : n;

                r = IMAP_Socket_Read(client, b, k);
                if (r < Mail_OK)
                {
                    IMAP_Close_Socket(client);
                    return r;
                }

                if (cb)
                {
                    r = cb(ctx, IMAP_LITERAL, b, k);
                    if (r < Mail_OK)
                    {
                        IMAP_Close_Socket(client);

                        return r;
                    }
                }
                n -= k;
            }
        }
    }
}

static Mail_OpResult IMAP_DoConnect(IMAP_Client *client, const char *host, uint16_t port, Mail_TLSMode mode)
{
    if (client == NULL || !Mail_SafeLine(host) || !*host)
    {
        return Mail_InvalidParameter;
    }
    if (mode != Mail_TLS_Auto && mode != Mail_TLS_Implicit && mode != Mail_TLS_StartTLS)
    {
        return Mail_InvalidParameter;
    }
    if (client->socket_id >= 0)
    {
        return Mail_InvalidState;
    }

    memset(&client->tls.diagnostic, 0, sizeof(client->tls.diagnostic));
    if (client->tls.ca == NULL || client->tls.ca_len == 0)
    {
        return Mail_TLS_ConfigError;
    }

    if (port == 0)
    {
        port = mode == Mail_TLS_StartTLS ? MAIL_IMAP_STARTTLS_PORT : MAIL_IMAP_PORT;
    }
    if (mode == Mail_TLS_Auto)
    {
        mode = port == MAIL_IMAP_STARTTLS_PORT ? Mail_TLS_StartTLS : Mail_TLS_Implicit;
    }

    Mail_OpResult r = IMAP_Open_Socket(client, host, port);
    if (r < Mail_OK)
    {
        return r;
    }

    client->tls.allow_cleartext = mode == Mail_TLS_StartTLS;

    client->tag = 0;

    /* IMAPS (993): TLS first, then read the IMAP greeting. */
    if (mode == Mail_TLS_Implicit)
    {
        r = Mail_TLS_Start(&client->tls, client->socket_id, host);
        if (r < Mail_OK)
        {
            goto failed;
        }
    }

    r = IMAP_Socket_Line(client, client->response, sizeof client->response);
    if (r < Mail_OK)
    {
        goto failed;
    }

    if (strncmp(client->response, "* ", 2) != 0)
    {
        r = Mail_ProtocolError;
        goto failed;
    }

    if (IMAP_Atom(client->response + 2, "PREAUTH"))
    {
        /* Never trust a plaintext PREAUTH greeting. STARTTLS is legal only
         * in the not-authenticated state. */
        if (mode != Mail_TLS_Implicit)
        {
            r = Mail_TLS_Error;
            goto failed;
        }
        client->state = IMAP_State_Authenticated;
        return Mail_OK;
    }

    if (!IMAP_Atom(client->response + 2, "OK"))
    {
        r = Mail_ServerError;
        goto failed;
    }

    client->state = IMAP_State_NotAuthenticated;

    if (mode == Mail_TLS_StartTLS)
    {
        char tag[16];

        r = IMAP_Start(client, "STARTTLS", tag, sizeof tag);
        if (r < Mail_OK)
        {
            goto failed;
        }
        r = IMAP_Receive(client, tag, NULL, NULL, 0, 0);
        if (r < Mail_OK)
        {
            goto failed;
        }
        if (client->rx_pos != client->rx_end)
        {
            r = Mail_ProtocolError;
            goto failed;
        }

        client->rx_pos = client->rx_end = 0;
        r = Mail_TLS_Start(&client->tls, client->socket_id, host);
        if (r < Mail_OK)
        {
            goto failed;
        }
        /* No pre-TLS capabilities are cached. State remains NotAuthenticated. */
    }

    return Mail_OK;

failed:
    IMAP_Close_Socket(client);
    return r;
}

static Mail_OpResult IMAP_DoCommand(IMAP_Client *client, const char *cmd, IMAP_Callback cb, void *ctx)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (cmd == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (!Mail_TLS_IsActive(&client->tls))
    {
        return Mail_InvalidState;
    }

    char tag[16];

    Mail_OpResult r;
    
    r = IMAP_Start(client, cmd, tag, sizeof tag);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_Receive(client, tag, cb, ctx, 0, 0);
    if (r < Mail_OK)
    {
        return r;
    }

    return Mail_OK;
}

static Mail_OpResult IMAP_DoLogin(IMAP_Client *client, const char *user, const char *password)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (user == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (password == NULL)
    {
        return Mail_InvalidParameter;
    }

    char u[MAIL_LINE_SIZE], p[MAIL_LINE_SIZE], cmd[MAIL_LINE_SIZE];

    if (client->state != IMAP_State_NotAuthenticated || !Mail_TLS_IsActive(&client->tls))
    {
        return Mail_InvalidState;
    }

    Mail_OpResult r;
    
    r = IMAP_Quote(user, u, sizeof u);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_Quote(password, p, sizeof p);
    if (r < Mail_OK)
    {
        return r;
    }

    int n = snprintf(cmd, sizeof cmd, "LOGIN %s %s", u, p);
    if (n < 0 || (size_t)n >= sizeof cmd)
    {
        return Mail_ExceedLimit;
    }

    r = IMAP_DoCommand(client, cmd, NULL, NULL);
    if (r == Mail_OK)
    {
        client->state = IMAP_State_Authenticated;
    }

    return r;
}

static Mail_OpResult IMAP_DoCapability(IMAP_Client *client, IMAP_Callback cb, void *ctx)
{
    return IMAP_DoCommand(client, "CAPABILITY", cb, ctx);
}

static Mail_OpResult IMAP_DoList(IMAP_Client *client, IMAP_Callback cb, void *ctx)
{
    return IMAP_DoCommand(client, "LIST \"\" \"*\"", cb, ctx);
}

static Mail_OpResult IMAP_DoSelect(IMAP_Client *client, const char *mailbox, int ro, IMAP_Callback cb, void *ctx)
{
    char m[MAIL_LINE_SIZE], cmd[MAIL_LINE_SIZE];
    if (client->state != IMAP_State_Authenticated &&
        client->state != IMAP_State_Selected)
    {
        return Mail_InvalidState;
    }
    Mail_OpResult r = IMAP_Quote(mailbox, m, sizeof m);
    if (r < Mail_OK)
    {
        return r;
    }
    int n = snprintf(cmd, sizeof cmd, "%s %s", ro ? "EXAMINE" : "SELECT", m);
    if (n < 0 || (size_t)n >= sizeof cmd)
    {
        return Mail_ExceedLimit;
    }
    client->state = IMAP_State_Authenticated;
    r = IMAP_DoCommand(client, cmd, cb, ctx);
    if (r == Mail_OK)
    {
        client->state = IMAP_State_Selected;
    }
    return r;
}

static Mail_OpResult IMAP_DoSearch(IMAP_Client *client, const char *criteria, int uid, IMAP_Callback cb, void *ctx)
{
    char cmd[MAIL_LINE_SIZE];
    if (client->state != IMAP_State_Selected)
    {
        return Mail_InvalidState;
    }
    if (!Mail_SafeLine(criteria) || !*criteria)
    {
        return Mail_InvalidParameter;
    }
    int n = snprintf(cmd, sizeof cmd, "%sSEARCH %s", uid ? "UID " : "", criteria);
    if (n < 0 || (size_t)n >= sizeof cmd)
    {
        return Mail_ExceedLimit;
    }
    return IMAP_DoCommand(client, cmd, cb, ctx);
}

static Mail_OpResult IMAP_DoFetch(IMAP_Client *client, const char *seq, const char *items, int uid, IMAP_Callback cb, void *ctx)
{
    char cmd[MAIL_LINE_SIZE];
    if (client->state != IMAP_State_Selected)
    {
        return Mail_InvalidState;
    }
    if (!Mail_SafeLine(seq) || !*seq || strspn(seq, "0123456789*,: ") != strlen(seq) ||
        !Mail_SafeLine(items) || !*items)
    {
        return Mail_InvalidParameter;
    }
    int n = snprintf(cmd, sizeof cmd, "%sFETCH %s %s", uid ? "UID " : "", seq, items);
    if (n < 0 || (size_t)n >= sizeof cmd)
    {
        return Mail_ExceedLimit;
    }
    return IMAP_DoCommand(client, cmd, cb, ctx);
}

static Mail_OpResult IMAP_DoAppend(IMAP_Client *client, const char *mailbox, const void *msg, size_t len)
{
    char m[MAIL_LINE_SIZE], cmd[MAIL_LINE_SIZE], tag[16];

    if (client->state != IMAP_State_Authenticated &&
        client->state != IMAP_State_Selected)
    {
        return Mail_InvalidState;
    }

    if (!msg && len)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r;
    
    r = IMAP_Quote(mailbox, m, sizeof m);
    if (r < Mail_OK)
    {
        return r;
    }

    int n = snprintf(cmd, sizeof cmd, "APPEND %s {%zu}", m, len);
    if (n < 0 || (size_t)n >= sizeof cmd)
    {
        return Mail_ExceedLimit;
    }

    r = IMAP_Start(client, cmd, tag, sizeof tag);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_Receive(client, tag, NULL, NULL, 1, 0);
    if (r < Mail_OK)
    {
        return r;
    }

    r = len ? IMAP_Socket_Write(client, msg, len) : Mail_OK;
    if (r == Mail_OK)
    {
        r = IMAP_Socket_Write(client, "\r\n", 2);
    }

    if (r < Mail_OK)
    {
        IMAP_Close_Socket(client);
        return r;
    }

    r = IMAP_Receive(client, tag, NULL, NULL, 0, 0);
    if (r < Mail_OK)
    {
        return r;
    }

    return Mail_OK;
}

static Mail_OpResult IMAP_DoLogout(IMAP_Client *client)
{
    char tag[16];

    Mail_OpResult r = IMAP_Start(client, "LOGOUT", tag, sizeof tag);
    if (r == Mail_OK)
    {
        r = IMAP_Receive(client, tag, NULL, NULL, 0, 1);
    }

    IMAP_Close_Socket(client);

    return r;
}

static Mail_OpResult IMAP_Enter(IMAP_Client *client)
{
    if (!client)
    {
        return Mail_InvalidParameter;
    }

    if (!client->gate)
    {
        return Mail_InvalidState;
    }

    if (NeonRTOS_LockObjLock(&client->gate, NEONRT_NO_WAIT) != NeonRTOS_OK)
    {
        return Mail_MutexTimeout;
    }

    return Mail_OK;
}

Mail_OpResult IMAP_Init(IMAP_Client *client)
{
    if (!client)
    {
        return Mail_InvalidParameter;
    }

    if (client->gate)
    {
        return Mail_OK;
    }

    memset(client, 0, sizeof(IMAP_Client));

    client->socket_id = -1;
    client->state = IMAP_State_Disconnected;

    if (NeonRTOS_LockObjCreate(&client->gate) != NeonRTOS_OK || !client->gate)
    {
        if (client->gate)
        {
            NeonRTOS_LockObjDelete(&client->gate);
            client->gate = NULL;
        }

        return Mail_MemoryError;
    }

    return Mail_OK;
}

Mail_OpResult IMAP_DeInit(IMAP_Client *client)
{
    Mail_OpResult r;

    if (!client)
    {
        return Mail_InvalidParameter;
    }

    if (!client->gate)
    {
        return Mail_OK;
    }

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    IMAP_Close_Socket(client);

    NeonRTOS_LockObjUnlock(&client->gate);

    if (NeonRTOS_LockObjDelete(&client->gate) != NeonRTOS_OK)
    {
        return Mail_InvalidState;
    }

    memset(client, 0, sizeof(IMAP_Client));

    client->socket_id = -1;
    client->state = IMAP_State_Disconnected;

    return Mail_OK;
}

Mail_OpResult IMAP_SetTLSCA(IMAP_Client *client, const uint8_t *ca, size_t len)
{
    Mail_OpResult r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = client->socket_id >= 0 ? Mail_InvalidState : Mail_TLS_SetCA(&client->tls, ca, len);
    NeonRTOS_LockObjUnlock(&client->gate);
    return r;
}

Mail_OpResult IMAP_GetTLSDiagnostics(IMAP_Client *client, Mail_TLS_Diagnostics *diagnostic)
{
    if (diagnostic == NULL)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    *diagnostic = client->tls.diagnostic;
    NeonRTOS_LockObjUnlock(&client->gate);
    return Mail_OK;
}

Mail_OpResult IMAP_Connect(IMAP_Client *client, const char *host, uint16_t port)
{
    return IMAP_ConnectEx(client, host, port, Mail_TLS_Auto);
}

Mail_OpResult IMAP_ConnectEx(IMAP_Client *client, const char *host, uint16_t port, Mail_TLSMode mode)
{
    Mail_OpResult r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoConnect(client, host, port, mode);
    NeonRTOS_LockObjUnlock(&client->gate);
    return r;
}

Mail_OpResult IMAP_Disconnect(IMAP_Client *client)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_Close_Socket(client);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Login(IMAP_Client *client, const char *user, const char *password)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoLogin(client, user, password);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Capability(IMAP_Client *client, IMAP_Callback cb, void *ctx)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoCapability(client, cb, ctx);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_List(IMAP_Client *client, IMAP_Callback cb, void *ctx)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoList(client, cb, ctx);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Select(IMAP_Client *client, const char *mailbox, int read_only,
                        IMAP_Callback cb, void *ctx)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoSelect(client, mailbox, read_only, cb, ctx);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Search(IMAP_Client *client, const char *criteria, int uid, IMAP_Callback cb, void *ctx)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoSearch(client, criteria, uid, cb, ctx);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Fetch(IMAP_Client *client, const char *seq, const char *items, int uid,
                       IMAP_Callback cb, void *ctx)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoFetch(client, seq, items, uid, cb, ctx);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Append(IMAP_Client *client, const char *mailbox, const void *msg, size_t len)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoAppend(client, mailbox, msg, len);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Command(IMAP_Client *client, const char *cmd, IMAP_Callback cb, void *ctx)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoCommand(client, cmd, cb, ctx);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Logout(IMAP_Client *client)
{
    Mail_OpResult r;
    
    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_DoLogout(client);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult IMAP_Close(IMAP_Client *client)
{
    Mail_OpResult r;

    r = IMAP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = IMAP_Close_Socket(client);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

/* Optional factory for the opaque public client type. */
IMAP_Client *IMAP_Create(void)
{
    IMAP_Client *client = mem_Malloc(sizeof(*client));
    if (client == NULL)
    {
        return NULL;
    }

    memset(client, 0, sizeof(*client));
    if (IMAP_Init(client) != Mail_OK)
    {
        mem_Free(client);
        return NULL;
    }

    return client;
}

Mail_OpResult IMAP_Destroy(IMAP_Client *client)
{
    Mail_OpResult r = IMAP_DeInit(client);
    if (r == Mail_OK)
    {
        mem_Free(client);
    }
    return r;
}

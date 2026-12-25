#include "SMTP_Client.h"
#include "Mail_TLS.h"
#include "Utils/Base64/Base64.h"
#include "NeonRTOS.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>

#include <stdarg.h>
#include <errno.h>
#include <sys/time.h>

#include "lwip/sockets.h"
#include "lwip/netdb.h"

struct SMTP_Client
{
    int socket_id;
    Mail_TLS tls;
    NeonRTOS_LockObj_t gate;
    size_t rx_pos;
    size_t rx_end;
    uint8_t rx[MAIL_RX_SIZE];
    int ready;
    int last_code;
    bool starttls_advertised;
    char response[MAIL_LINE_SIZE];
    char tx[MAIL_LINE_SIZE];
};

typedef struct
{
    SMTP_Client *client;
    int bol, cr;
    size_t used;
    uint8_t buf[256];
} SMTP_Data;

static Mail_OpResult SMTP_Open_Socket(SMTP_Client *client, const char *host, uint16_t port)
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

static Mail_OpResult SMTP_Close_Socket(SMTP_Client *client)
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
    client->ready = 0;
    client->starttls_advertised = false;
    return Mail_OK;
}

static Mail_OpResult SMTP_Socket_Write(SMTP_Client *client, const void *data, size_t len)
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
            SMTP_Close_Socket(client);
            return Mail_IO_Error;
        }

        p += n;
        len -= (size_t)n;
    }
    
    return Mail_OK;
}

static Mail_OpResult SMTP_Socket_Read(SMTP_Client *client, void *data, size_t len)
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
                SMTP_Close_Socket(client);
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

static Mail_OpResult SMTP_Socket_Line(SMTP_Client *client, char *line, size_t cap)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (line == NULL || cap < 3)
    {
        return Mail_InvalidParameter;
    }

    size_t n = 0;
    uint8_t ch;
    Mail_OpResult r;

    for (;;)
    {
        r = SMTP_Socket_Read(client, &ch, 1);
        if(r < Mail_OK)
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
            SMTP_Close_Socket(client);

            return Mail_ExceedLimit;
        }

        line[n++] = (char)ch;
    }
}

static Mail_OpResult SMTP_Socket_Printf(SMTP_Client *client, const char *fmt, ...)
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

    return SMTP_Socket_Write(client, b, (size_t)n);
}

static Mail_OpResult SMTP_Reply(SMTP_Client *client, int *p_code)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }
    
    if (p_code == NULL)
    {
        return Mail_InvalidParameter;
    }

    int code = -1;
    client->starttls_advertised = false;

    for (;;)
    {
        Mail_OpResult r;

        r = SMTP_Socket_Line(client, client->response, sizeof client->response);
        if(r < Mail_OK)
        {
            return r;
        }

        char *s = client->response;
        if (strlen(s) < 3 || s[0] < '1' || s[0] > '5' || s[1] < '0' || s[1] > '9' || s[2] < '0' || s[2] > '9')
        {
            return Mail_ProtocolError;
        }

        int n = (s[0] - '0') * 100 + (s[1] - '0') * 10 + s[2] - '0';
        if (code >= 0 && code != n)
        {
            return Mail_ProtocolError;
        }

        code = n;
        client->last_code = n;

        if (n == 250 && (s[3] == '-' || s[3] == ' '))
        {
            static const char keyword[] = "STARTTLS";
            size_t i = 0;
            const char *extension = s + 4;
            while (keyword[i] && extension[i] &&
                   toupper((unsigned char)extension[i]) == keyword[i])
            {
                ++i;
            }
            if (!keyword[i] &&
                (extension[i] == 0 || extension[i] == ' ' || extension[i] == '\t'))
            {
                client->starttls_advertised = true;
            }
        }

        if (!s[3] || s[3] == ' ')
        {
            *p_code = n;
            return Mail_OK;
        }

        if (s[3] != '-')
        {
            return Mail_ProtocolError;
        }
    }
}

static Mail_OpResult SMTP_Command(SMTP_Client *client, const char *fmt, const char *s, int *p_code)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }
    
    if (fmt == NULL)
    {
        return Mail_InvalidParameter;
    }
    
    if (s == NULL)
    {
        return Mail_InvalidParameter;
    }
    
    if (p_code == NULL)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r;

    r = SMTP_Socket_Printf(client, fmt, s);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }
    
    return SMTP_Reply(client, p_code);
}

static Mail_OpResult SMTP_DoConnect(SMTP_Client *client, const char *host, uint16_t port, const char *helo, Mail_TLSMode mode)
{
    if (client == NULL || !Mail_SafeLine(host) || !*host ||
        !Mail_SafeLine(helo) || !*helo)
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
        port = mode == Mail_TLS_StartTLS ? MAIL_SMTP_STARTTLS_PORT : MAIL_SMTP_PORT;
    }
    if (mode == Mail_TLS_Auto)
    {
        mode = (port == 25 || port == MAIL_SMTP_STARTTLS_PORT || port == 2525)
               ? Mail_TLS_StartTLS : Mail_TLS_Implicit;
    }

    Mail_OpResult r = SMTP_Open_Socket(client, host, port);
    if (r < Mail_OK)
    {
        return r;
    }

    client->tls.allow_cleartext = mode == Mail_TLS_StartTLS;

    client->last_code = 0;
    int code = 0;

    /* Port 465 (implicit TLS): TLS handshake precedes server greeting. */
    if (mode == Mail_TLS_Implicit)
    {
        r = Mail_TLS_Start(&client->tls, client->socket_id, host);
        if (r < Mail_OK)
        {
            goto failed;
        }
    }

    r = SMTP_Reply(client, &code);
    if (r < Mail_OK)
    {
        goto failed;
    }
    if (code != 220)
    {
        r = Mail_ServerError;
        goto failed;
    }

    r = SMTP_Command(client, "EHLO %s\r\n", helo, &code);
    if (r < Mail_OK)
    {
        goto failed;
    }
    if (code != 250)
    {
        r = Mail_ServerError;
        goto failed;
    }

    if (mode == Mail_TLS_StartTLS)
    {
        /* Mandatory upgrade: do not send AUTH or mail on a clear connection. */
        if (!client->starttls_advertised)
        {
            r = Mail_TLS_Error;
            goto failed;
        }

        r = SMTP_Command(client, "STARTTLS\r\n", "", &code);
        if (r < Mail_OK)
        {
            goto failed;
        }
        if (code != 220 || client->rx_pos != client->rx_end)
        {
            r = code != 220 ? Mail_ServerError : Mail_ProtocolError;
            goto failed;
        }

        client->rx_pos = client->rx_end = 0;
        client->starttls_advertised = false;
        r = Mail_TLS_Start(&client->tls, client->socket_id, host);
        if (r < Mail_OK)
        {
            goto failed;
        }

        /* RFC 3207: discard pre-TLS capabilities and EHLO again. */
        r = SMTP_Command(client, "EHLO %s\r\n", helo, &code);
        if (r < Mail_OK)
        {
            goto failed;
        }
        if (code != 250)
        {
            r = Mail_ServerError;
            goto failed;
        }
    }

    client->ready = 1;
    return Mail_OK;

failed:
    SMTP_Close_Socket(client);
    return r;
}

static Mail_OpResult SMTP_EncodeBase64(const void *input, size_t length, char *output, size_t capacity)
{
    if (input == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (length == 0)
    {
        return Mail_InvalidParameter;
    }

    if (output == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (capacity == 0)
    {
        return Mail_InvalidParameter;
    }

    size_t groups = length / 3 + (length % 3 != 0);

    if (!capacity || groups > (capacity - 1) / 4)
    {
        return Mail_ExceedLimit;
    }

    size_t encoded = groups * 4;
    memset(output, 0, encoded + 1);

    if (length && base64_encode(length, (const unsigned char *)input, encoded + 1, output) < 0)
    {
        return Mail_ProtocolError;
    }

    output[encoded] = '\0';

    if (strspn(output, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != encoded)
    {
        return Mail_ProtocolError;
    }

    return Mail_OK;
}

static Mail_OpResult SMTP_DoAuthLogin(SMTP_Client *client, const char *user, const char *password)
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

    if (!client->ready || !Mail_TLS_IsActive(&client->tls))
    {
        return Mail_InvalidState;
    }
    
    if (client->socket_id < 0)
    {
        return Mail_InvalidState;
    }
    
    char u[MAIL_LINE_SIZE], p[MAIL_LINE_SIZE];

    Mail_OpResult r;
    int code = 0;
    
    r = SMTP_EncodeBase64(user, strlen(user), u, sizeof u);
    if(r < Mail_OK)
    {
        return r;
    }

    r = SMTP_EncodeBase64(password, strlen(password), p, sizeof p);
    if(r < Mail_OK)
    {
        return r;
    }

    r = SMTP_Command(client, "AUTH LOGIN\r\n", "", &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }
    if (code != 334)
    {
        SMTP_Close_Socket(client);
        return Mail_ServerError;
    }

    r = SMTP_Command(client, "%s\r\n", u, &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }
    if (code != 334)
    {
        SMTP_Close_Socket(client);
        return Mail_ServerError;
    }

    r = SMTP_Command(client, "%s\r\n", p, &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }
    if (code != 235)
    {
        SMTP_Close_Socket(client);
        return Mail_ServerError;
    }

    return Mail_OK;
}

static bool SMTP_ValidAddress(const char *s)
{
    return Mail_SafeLine(s) && *s && !strpbrk(s, "<> \t");
}

static Mail_OpResult SMTP_Begin(SMTP_Client *client, const char *from, const char *const *to, size_t n)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (from == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (to == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (n == 0)
    {
        return Mail_InvalidParameter;
    }

    if (!SMTP_ValidAddress(from))
    {
        return Mail_InvalidParameter;
    }

    if (!client->ready || !Mail_TLS_IsActive(&client->tls))
    {
        return Mail_InvalidState;
    }

    if (client->socket_id < 0)
    {
        return Mail_InvalidState;
    }

    for (size_t i = 0; i < n; i++)
    {
        if (!SMTP_ValidAddress(to[i]))
        {
            return Mail_InvalidParameter;
        }
    }

    Mail_OpResult r;
    int code = 0;

    r = SMTP_Command(client, "MAIL FROM:<%s>\r\n", from, &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }
    if (code != 250)
    {
        SMTP_Close_Socket(client);
        return Mail_ServerError;
    }

    for (size_t i = 0; i < n; i++)
    {
        r = SMTP_Command(client, "RCPT TO:<%s>\r\n", to[i], &code);
        if(r < Mail_OK)
        {
            SMTP_Close_Socket(client);
            return r;
        }
        if (code != 250 && code != 251 && code != 252)
        {
            SMTP_Close_Socket(client);
            return Mail_ServerError;
        }
    }

    r = SMTP_Command(client, "DATA\r\n", "", &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }
    if (code != 354)
    {
        SMTP_Close_Socket(client);
        return Mail_ServerError;
    }

    return Mail_OK;
}

static Mail_OpResult SMTP_DataFlush(SMTP_Data *data)
{
    if (data == NULL)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r = SMTP_Socket_Write(data->client, data->buf, data->used);
    data->used = 0;
    return r;
}

static Mail_OpResult SMTP_DataPut(SMTP_Data *data, uint8_t c)
{
    if (data == NULL)
    {
        return Mail_InvalidParameter;
    }

    data->buf[data->used++] = c;
    return data->used == sizeof data->buf ? SMTP_DataFlush(data) : Mail_OK;
}

static Mail_OpResult SMTP_DataNewline(SMTP_Data *data)
{
    if (data == NULL)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r;

    r = SMTP_DataPut(data, '\r');
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DataPut(data, '\n');
    if (r < Mail_OK)
    {
        return r;
    }

    data->bol = 1;

    return Mail_OK;
}

static Mail_OpResult SMTP_DataWrite(SMTP_Data *data, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        uint8_t c = p[i];
        Mail_OpResult r;

        if (data->cr)
        {
            data->cr = 0;
            r = SMTP_DataNewline(data);
            if(r < Mail_OK)
            {
                return r;
            }
            if (c == '\n')
            {
                continue;
            }
        }
        if (c == '\r')
        {
            data->cr = 1;
            continue;
        }
        if (c == '\n')
        {
            r = SMTP_DataNewline(data);
            if(r < Mail_OK)
            {
                return r;
            }
            continue;
        }
        
        if (!c)
        {
            return Mail_InvalidParameter;
        }

        if (data->bol && c == '.')
        {
            r = SMTP_DataPut(data, '.');
            if(r < Mail_OK)
            {
                return r;
            }
        }

        r = SMTP_DataPut(data, c);
        if(r < Mail_OK)
        {
            return r;
        }

        data->bol = 0;
    }
    return Mail_OK;
}

/* Format into the existing client TX buffer, then pass through DATA framing. */
static Mail_OpResult SMTP_DataPrintf(SMTP_Data *stream, const char *format, ...)
{
    if (stream == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (format == NULL)
    {
        return Mail_InvalidParameter;
    }

    char *buffer = stream->client->tx;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buffer, sizeof stream->client->tx, format, args);
    va_end(args);

    if (n < 0 || (size_t)n >= sizeof stream->client->tx)
    {
        return Mail_ExceedLimit;
    }

    return SMTP_DataWrite(stream, (const uint8_t *)buffer, (size_t)n);
}

static bool SMTP_MIME_ValidToken(const char *s)
{
    return Mail_SafeLine(s) && *s && !strpbrk(s, "\"\\");
}

static Mail_OpResult SMTP_MIME_WriteBase64(SMTP_Data *stream, const void *data, size_t length)
{
    if (stream == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (data == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (length == 0)
    {
        return Mail_InvalidParameter;
    }

    const unsigned char *p = data;
    char line[79];

    while (length)
    {
        Mail_OpResult r;

        size_t n = length > 57 ? 57 : length;
        size_t w = (n / 3 + (n % 3 != 0)) * 4;

        r = SMTP_EncodeBase64(p, n, line, sizeof line - 2);
        if (r < Mail_OK)
        {
            return r;
        }

        line[w++] = '\r';
        line[w++] = '\n';

        r = SMTP_DataWrite(stream, (const uint8_t *)line, w);
        if (r < Mail_OK)
        {
            return r;
        }

        p += n;
        length -= n;
    }
    return Mail_OK;
}

static Mail_OpResult SMTP_MIME_Write(SMTP_Data *stream, const Mail_Message *m)
{
    if (stream == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (m == NULL)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r;

    char subject[79];
    const char *b;
    
    if (!m || !stream || !Mail_SafeLine(m->from) || !Mail_SafeLine(m->to) || \
        !Mail_SafeLine(m->subject) || !m->body || !Mail_SafeLine(m->date) || \
        !*m->date || (m->attachment_count && !m->attachments))
    {
        return Mail_InvalidParameter;
    }

    b = m->boundary;
    if (m->attachment_count)
    {
        if (!b || !*b || strlen(b) > 70)
        {
            return Mail_InvalidParameter;
        }
        for (const char *p = b; *p; p++)
        {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || \
                  (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
            {
                return Mail_InvalidParameter;
            }
        }
    }

    for (size_t i = 0; i < m->attachment_count; i++)
    {
        const Mail_Attachment *a = &m->attachments[i];

        if (!SMTP_MIME_ValidToken(a->filename) || !SMTP_MIME_ValidToken(a->content_type) || (!a->data && a->length))
        {
            return Mail_InvalidParameter;
        }

        for (const unsigned char *p = (const unsigned char *)a->filename; *p; p++)
        {
            if (*p >= 127)
            {
                return Mail_InvalidParameter;
            }
        }
    }

    int utf = 0;
    for (const unsigned char *p = (const unsigned char *)m->subject; *p; p++)
    {
        if (*p >= 128)
        {
            utf = 1;
        }
    }

    r = SMTP_DataPrintf(stream, "From: %s\r\nTo: %s\r\nDate: %s\r\n", m->from, m->to, m->date);
    if (r < Mail_OK)
    {
        return r;
    }

    if (utf)
    {
        const char *cursor=m->subject;
        while(*cursor){
            size_t n=strlen(cursor);
            if(n>42)n=42;
            while(n&&((unsigned char)cursor[n]&0xc0)==0x80)n--;
            if(!n)return Mail_InvalidParameter;
            r=SMTP_EncodeBase64(cursor,n,subject,sizeof subject);
            if(r<Mail_OK)return r;
            r=SMTP_DataPrintf(stream,"%s=?UTF-8?B?%s?=\r\n",cursor==m->subject?"Subject: ":" ",subject);
            if(r<Mail_OK)return r;
            cursor+=n;
        }
    }
    else
    {
        r = SMTP_DataPrintf(stream, "Subject: %s\r\n", m->subject);
        if (r < Mail_OK)
        {
            return r;
        }
    }

    r = SMTP_DataPrintf(stream, "MIME-Version: 1.0\r\n");
    if (r < Mail_OK)
    {
        return r;
    }

    if (m->attachment_count)
    {
        r = SMTP_DataPrintf(stream, "Content-Type: multipart/mixed; boundary=\"%s\"\r\n\r\n--%s\r\n", b, b);
        if (r < Mail_OK)
        {
            return r;
        }
    }

    r = SMTP_DataPrintf(stream, "Content-Type: text/%s; charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n", m->html ? "html" : "plain");
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_MIME_WriteBase64(stream, m->body, strlen(m->body));
    if (r < Mail_OK)
    {
        return r;
    }

    for (size_t i = 0; i < m->attachment_count; i++)
    {
        const Mail_Attachment *a = &m->attachments[i];
        r = SMTP_DataPrintf(stream, "--%s\r\nContent-Type: %s\r\nContent-Disposition: attachment; " \
                 "filename=\"%s\"\r\nContent-Transfer-Encoding: base64\r\n\r\n", \
                 b, \
                 a->content_type, \
                 a->filename);
        if (r < Mail_OK)
        {
            return r;
        }

        r = SMTP_MIME_WriteBase64(stream, a->data, a->length);
        if (r < Mail_OK)
        {
            return r;
        }
    }

    if (m->attachment_count)
    {
        r = SMTP_DataPrintf(stream, "--%s--\r\n", b);
        if (r < Mail_OK)
        {
            return r;
        }
    }

    return Mail_OK;
}

static Mail_OpResult SMTP_Finish(SMTP_Data *data, Mail_OpResult r)
{
    int code = 0;

    if(r < Mail_OK)
    {
        SMTP_Close_Socket(data->client);
        return r;
    }
    
    if (data->cr != 0 || data->bol == 0)
    {
        r = SMTP_DataNewline(data);
        if(r < Mail_OK)
        {
            SMTP_Close_Socket(data->client);
            return r;
        }
    }

    r = SMTP_DataFlush(data);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(data->client);
        return r;
    }
    
    r = SMTP_Socket_Write(data->client, ".\r\n", 3);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(data->client);
        return r;
    }

    r = SMTP_Reply(data->client, &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(data->client);

        return r;
    }
    if(code != 250)
    {
        SMTP_Close_Socket(data->client);

        return Mail_ServerError;
    }

    return Mail_OK;
}

static Mail_OpResult SMTP_DoSend(SMTP_Client *client, const char *from, const char *const *to, size_t n, const Mail_Message *m)
{
    if (!m)
    {
        return Mail_InvalidParameter;
    }
    Mail_OpResult r;

    r = SMTP_Begin(client, from, to, n);
    if(r < Mail_OK)
    {
        return r;
    }

    SMTP_Data d = {.client = client, .bol = 1};

    return SMTP_Finish(&d, SMTP_MIME_Write(&d, m));
}

static Mail_OpResult SMTP_DoSendRaw(SMTP_Client *client, const char *from, const char *const *to, size_t n, const void *msg, size_t len)
{
    if (!msg && len)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r;
    
    r = SMTP_Begin(client, from, to, n);
    if(r < Mail_OK)
    {
        return r;
    }

    SMTP_Data d = {.client = client, .bol = 1};

    return SMTP_Finish(&d, SMTP_DataWrite(&d, msg, len));
}

static Mail_OpResult SMTP_DoQuit(SMTP_Client *client)
{
    if (client->socket_id < 0)
    {
        SMTP_Close_Socket(client);
        return Mail_InvalidState;
    }

    int code = 0;
    Mail_OpResult r;
    
    r = SMTP_Command(client, "QUIT\r\n", "", &code);
    if(r < Mail_OK)
    {
        SMTP_Close_Socket(client);
        return r;
    }

    SMTP_Close_Socket(client);

    if (code != 221)
    {
        return Mail_ServerError;
    }

    return Mail_OK;
}

static Mail_OpResult SMTP_Enter(SMTP_Client *client)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (client->gate == NULL)
    {
        return Mail_InvalidState;
    }

    if (NeonRTOS_LockObjLock(&client->gate, NEONRT_NO_WAIT) != NeonRTOS_OK)
    {
        return Mail_MutexTimeout;
    }

    return Mail_OK;
}

/* Public client API. No worker, request queue or completion semaphore. */
Mail_OpResult SMTP_Init(SMTP_Client *client)
{
    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (client->gate != NULL)
    {
        return Mail_OK;
    }

    memset(client, 0, sizeof(SMTP_Client));

    client->socket_id = -1;

    if (NeonRTOS_LockObjCreate(&client->gate) != NeonRTOS_OK)
    {
        return Mail_MemoryError;
    }

    return Mail_OK;
}

Mail_OpResult SMTP_DeInit(SMTP_Client *client)
{
    Mail_OpResult r;

    if (client == NULL)
    {
        return Mail_InvalidParameter;
    }

    if (client->gate == NULL)
    {
        return Mail_OK;
    }

    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    SMTP_Close_Socket(client);

    NeonRTOS_LockObjUnlock(&client->gate);

    if (NeonRTOS_LockObjDelete(&client->gate) != NeonRTOS_OK)
    {
        return Mail_InvalidState;
    }

    memset(client, 0, sizeof(SMTP_Client));

    client->socket_id = -1;

    return Mail_OK;
}

Mail_OpResult SMTP_SetTLSCA(SMTP_Client *client, const uint8_t *ca, size_t len)
{
    Mail_OpResult r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = client->socket_id >= 0 ? Mail_InvalidState : Mail_TLS_SetCA(&client->tls, ca, len);
    NeonRTOS_LockObjUnlock(&client->gate);
    return r;
}

Mail_OpResult SMTP_GetTLSDiagnostics(SMTP_Client *client, Mail_TLS_Diagnostics *diagnostic)
{
    if (diagnostic == NULL)
    {
        return Mail_InvalidParameter;
    }

    Mail_OpResult r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    *diagnostic = client->tls.diagnostic;
    NeonRTOS_LockObjUnlock(&client->gate);
    return Mail_OK;
}

Mail_OpResult SMTP_Connect(SMTP_Client *client, const char *host, uint16_t port, const char *helo)
{
    return SMTP_ConnectEx(client, host, port, helo, Mail_TLS_Auto);
}

Mail_OpResult SMTP_ConnectEx(SMTP_Client *client, const char *host, uint16_t port, const char *helo, Mail_TLSMode mode)
{
    Mail_OpResult r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DoConnect(client, host, port, helo, mode);
    NeonRTOS_LockObjUnlock(&client->gate);
    return r;
}

Mail_OpResult SMTP_Disconnect(SMTP_Client *client)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_Close_Socket(client);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult SMTP_Login(SMTP_Client *client, const char *user, const char *password)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DoAuthLogin(client, user, password);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult SMTP_AuthLogin(SMTP_Client *client, const char *user, const char *password)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DoAuthLogin(client, user, password);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult SMTP_Send(SMTP_Client *client, const char *from, const char *const *recipients, size_t count, const Mail_Message *message)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DoSend(client, from, recipients, count, message);
    if (r < Mail_OK)
    {
        return r;
    }
    
    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult SMTP_SendRaw(SMTP_Client *client, const char *from, const char *const *recipients, size_t count, const void *message, size_t length)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DoSendRaw(client, from, recipients, count, message, length);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);
    
    return Mail_OK;
}

Mail_OpResult SMTP_Quit(SMTP_Client *client)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_DoQuit(client);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult SMTP_Close(SMTP_Client *client)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    r = SMTP_Close_Socket(client);
    if (r < Mail_OK)
    {
        return r;
    }

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

Mail_OpResult SMTP_GetLastCode(SMTP_Client *client, int *p_code)
{
    Mail_OpResult r;
    
    r = SMTP_Enter(client);
    if (r < Mail_OK)
    {
        return r;
    }

    *p_code = client->last_code;

    NeonRTOS_LockObjUnlock(&client->gate);

    return Mail_OK;
}

/* Single owner: Socket Event mail worker. Client layout stays private. */
SMTP_Client *SMTP_EventClient(void){
    SMTP_Client *client=mem_Malloc(sizeof(*client));
    if(!client)return NULL;
    memset(client,0,sizeof(*client));
    if(SMTP_Init(client)==Mail_OK)return client;
    mem_Free(client);return NULL;
}

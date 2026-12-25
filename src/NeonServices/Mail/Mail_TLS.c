#include "Mail_TLS.h"
#include "NeonRTOS.h"

#include <errno.h>
#include <limits.h>
#include <string.h>

#include "lwip/sockets.h"
#include "lwip/sys.h"

#include "mbedtls/version.h"
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"

#if defined(MBEDTLS_USE_PSA_CRYPTO) || defined(MBEDTLS_SSL_PROTO_TLS1_3)
#include "psa/crypto.h"
#endif

struct Mail_TLS_Session
{
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config config;
    mbedtls_x509_crt ca;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    int fd;
    uint32_t io_start;
    bool active;
};

static bool Mail_TLS_Expired(const Mail_TLS_Session *s)
{
    /* Unsigned subtraction works across sys_now() wraparound. */
    return (uint32_t)(sys_now() - s->io_start) >= MAIL_TIMEOUT_MS;
}

static bool Mail_TLS_TimeoutError(int e)
{
    return e == EAGAIN || e == EWOULDBLOCK || e == ETIMEDOUT;
}

static int Mail_TLS_BioSend(void *ctx, const unsigned char *data, size_t len)
{
    Mail_TLS_Session *s = ctx;
    int n;

    if (Mail_TLS_Expired(s))
    {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }

    if (len > INT_MAX)
    {
        len = INT_MAX;
    }

#ifdef MSG_NOSIGNAL
    n = send(s->fd, data, len, MSG_NOSIGNAL);
#else
    n = send(s->fd, data, len, 0);
#endif
    if (n < 0)
    {
        if (errno == EINTR)
        {
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        if (Mail_TLS_TimeoutError(errno))
        {
            return MBEDTLS_ERR_SSL_TIMEOUT;
        }
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return n == 0 && len ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : n;
}

static int Mail_TLS_BioRecv(void *ctx, unsigned char *data, size_t len)
{
    Mail_TLS_Session *s = ctx;
    int n;

    if (Mail_TLS_Expired(s))
    {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }

    if (len > INT_MAX)
    {
        len = INT_MAX;
    }

    n = recv(s->fd, data, len, 0);
    if (n < 0)
    {
        if (errno == EINTR)
        {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
        if (Mail_TLS_TimeoutError(errno))
        {
            return MBEDTLS_ERR_SSL_TIMEOUT;
        }
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return n;
}

static bool Mail_TLS_Retry(int ret)
{
    return ret == MBEDTLS_ERR_SSL_WANT_READ ||
           ret == MBEDTLS_ERR_SSL_WANT_WRITE;
}

static void Mail_TLS_FreeSession(Mail_TLS *tls)
{
    Mail_TLS_Session *s = tls->session;
    if (s == NULL)
    {
        return;
    }

    mbedtls_ssl_free(&s->ssl);
    mbedtls_ssl_config_free(&s->config);
    mbedtls_x509_crt_free(&s->ca);
    mbedtls_ctr_drbg_free(&s->drbg);
    mbedtls_entropy_free(&s->entropy);
    mem_Free(s);
    tls->session = NULL;
}

Mail_OpResult Mail_TLS_SetCA(Mail_TLS *tls, const uint8_t *ca, size_t len)
{
    if (tls == NULL || (ca == NULL) != (len == 0))
    {
        return Mail_InvalidParameter;
    }
    if (tls->session != NULL)
    {
        return Mail_InvalidState;
    }

    tls->ca = ca;
    tls->ca_len = len;
    return Mail_OK;
}

bool Mail_TLS_IsActive(const Mail_TLS *tls)
{
    return tls != NULL && tls->session != NULL && tls->session->active;
}

Mail_OpResult Mail_TLS_Start(Mail_TLS *tls, int fd, const char *host)
{
    static const unsigned char personalization[] = "NeonRTOS-Mail-TLS";
    Mail_TLS_Session *s;
    Mail_OpResult result = Mail_TLS_Error;
    int ret;

    if (tls == NULL || fd < 0 || host == NULL || !*host)
    {
        return Mail_InvalidParameter;
    }
    if (tls->session != NULL)
    {
        return Mail_InvalidState;
    }

    tls->allow_cleartext = false;
    memset(&tls->diagnostic, 0, sizeof(tls->diagnostic));
    if (tls->ca == NULL || tls->ca_len == 0)
    {
        return Mail_TLS_ConfigError;
    }

#if defined(MBEDTLS_USE_PSA_CRYPTO) || defined(MBEDTLS_SSL_PROTO_TLS1_3)
    {
        psa_status_t status = psa_crypto_init();
        if (status != PSA_SUCCESS)
        {
            tls->diagnostic.tls_error = (int)status;
            return Mail_TLS_ConfigError;
        }
    }
#endif

    s = mem_Malloc(sizeof(*s));
    if (s == NULL)
    {
        return Mail_MemoryError;
    }
    memset(s, 0, sizeof(*s));
    s->fd = fd;
    tls->session = s;

    mbedtls_ssl_init(&s->ssl);
    mbedtls_ssl_config_init(&s->config);
    mbedtls_x509_crt_init(&s->ca);
    mbedtls_entropy_init(&s->entropy);
    mbedtls_ctr_drbg_init(&s->drbg);

    /* The MCU port MUST provide a real entropy source (e.g. hardware RNG).
     * No predictable PRNG, bypass or verification-disabled fallback. */
    ret = mbedtls_ctr_drbg_seed(&s->drbg, mbedtls_entropy_func, &s->entropy,
                               personalization, sizeof(personalization) - 1);
    if (ret != 0)
    {
        result = Mail_TLS_ConfigError;
        goto failed;
    }

    /* PEM: include final NUL in ca_len. DER: use exact binary length. */
    ret = mbedtls_x509_crt_parse(&s->ca, tls->ca, tls->ca_len);
    if (ret != 0)
    {
        result = Mail_TLS_ConfigError;
        goto failed;
    }

    ret = mbedtls_ssl_config_defaults(&s->config, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0)
    {
        result = Mail_TLS_ConfigError;
        goto failed;
    }

#if MBEDTLS_VERSION_NUMBER >= 0x03060000
    mbedtls_ssl_conf_min_tls_version(&s->config, MBEDTLS_SSL_VERSION_TLS1_2);
#else
    mbedtls_ssl_conf_min_version(&s->config, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);
#endif

    mbedtls_ssl_conf_authmode(&s->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&s->config, &s->ca, NULL);
    mbedtls_ssl_conf_rng(&s->config, mbedtls_ctr_drbg_random, &s->drbg);

    ret = mbedtls_ssl_setup(&s->ssl, &s->config);
    if (ret != 0)
    {
        goto failed;
    }

    /* SNI + certificate hostname verification. Pass the DNS name, not IP. */
    ret = mbedtls_ssl_set_hostname(&s->ssl, host);
    if (ret != 0)
    {
        goto failed;
    }

    mbedtls_ssl_set_bio(&s->ssl, s, Mail_TLS_BioSend, Mail_TLS_BioRecv, NULL);

    s->io_start = sys_now();
    do
    {
        ret = mbedtls_ssl_handshake(&s->ssl);
        if (Mail_TLS_Retry(ret) && Mail_TLS_Expired(s))
        {
            ret = MBEDTLS_ERR_SSL_TIMEOUT;
            break;
        }
    } while (Mail_TLS_Retry(ret));

    tls->diagnostic.verify_flags = mbedtls_ssl_get_verify_result(&s->ssl);
    if (ret != 0)
    {
        if (ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ||
            (tls->diagnostic.verify_flags != 0 &&
             tls->diagnostic.verify_flags != UINT32_MAX))
        {
            result = Mail_TLS_VerifyError;
        }
        goto failed;
    }

    if (tls->diagnostic.verify_flags != 0)
    {
        ret = MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
        result = Mail_TLS_VerifyError;
        goto failed;
    }

    s->active = true;
    return Mail_OK;

failed:
    tls->diagnostic.tls_error = ret;
    Mail_TLS_FreeSession(tls);
    return result;
}

void Mail_TLS_Close(Mail_TLS *tls)
{
    if (tls == NULL)
    {
        return;
    }
    tls->allow_cleartext = false;
    if (tls->session == NULL)
    {
        return;
    }

    Mail_TLS_Session *s = tls->session;

    /* Best effort, only for a healthy established connection.
     * A broken TLS stream must not block while attempting shutdown. */
    if (s->active && tls->diagnostic.tls_error == 0)
    {
        s->io_start = sys_now();
        (void)mbedtls_ssl_close_notify(&s->ssl);
    }

    Mail_TLS_FreeSession(tls);
}

int Mail_TLS_Write(Mail_TLS *tls, int fd, const void *data, size_t len)
{
    int ret;

    if (tls->session == NULL)
    {
        if (!tls->allow_cleartext)
        {
            return -1;
        }
        /* Before STARTTLS only. Never used after a failed handshake. */
        do
        {
#ifdef MSG_NOSIGNAL
            ret = send(fd, data, len, MSG_NOSIGNAL);
#else
            ret = send(fd, data, len, 0);
#endif
        } while (ret < 0 && errno == EINTR);
        return ret;
    }

    Mail_TLS_Session *s = tls->session;
    if (!s->active || s->fd != fd)
    {
        return -1;
    }

    s->io_start = sys_now();
    do
    {
        ret = mbedtls_ssl_write(&s->ssl, data, len);
        if (Mail_TLS_Retry(ret) && Mail_TLS_Expired(s))
        {
            ret = MBEDTLS_ERR_SSL_TIMEOUT;
            break;
        }
    } while (Mail_TLS_Retry(ret));

    if (ret <= 0)
    {
        tls->diagnostic.tls_error = ret ? ret : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return ret;
}

int Mail_TLS_Read(Mail_TLS *tls, int fd, void *data, size_t len)
{
    int ret;

    if (tls->session == NULL)
    {
        if (!tls->allow_cleartext)
        {
            return -1;
        }
        do
        {
            ret = recv(fd, data, len, 0);
        } while (ret < 0 && errno == EINTR);
        return ret;
    }

    Mail_TLS_Session *s = tls->session;
    if (!s->active || s->fd != fd)
    {
        return -1;
    }

    s->io_start = sys_now();
    do
    {
        ret = mbedtls_ssl_read(&s->ssl, data, len);
        if (Mail_TLS_Retry(ret) && Mail_TLS_Expired(s))
        {
            ret = MBEDTLS_ERR_SSL_TIMEOUT;
            break;
        }
    } while (Mail_TLS_Retry(ret));

    if (ret <= 0)
    {
        /* A zero return indicates EOF (without TLS close_notify). */
        tls->diagnostic.tls_error = ret ? ret : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return ret;
}

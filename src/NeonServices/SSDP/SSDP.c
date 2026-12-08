/*
ESP8266 Simple Service Discovery
Copyright (c) 2015 Hristo Gochkov

Original (Arduino) version by Filippo Sallemi, July 23, 2014.
Can be found at: https://github.com/nomadnt/uSSDP

License (MIT license):
  Permission is hereby granted, free of charge, to any person obtaining a copy
  of this software and associated documentation files (the "Software"), to deal
  in the Software without restriction, including without limitation the rights
  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  copies of the Software, and to permit persons to whom the Software is
  furnished to do so, subject to the following conditions:

  The above copyright notice and this permission notice shall be included in
  all copies or substantial portions of the Software.

  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
  THE SOFTWARE.

*/

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <limits.h>

#include "lwip/opt.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "SSDP.h"
#include "NeonServices/HTTPd/HTTPd.h"
#include "NeonTCPIP.h"
#include "ethernet_if/ethernet_if_lwip.h"

#if !LWIP_IGMP
#error "SSDP requires LWIP_IGMP=1 and NETIF_FLAG_IGMP on the Ethernet netif"
#endif

#define SSDP_HEADER_BUF_SIZE  1536U
#define SSDP_TX_BUF_SIZE      1400U
#define SSDP_PORT             1900
#define SSDP_MULTICAST_ADDRESS "239.255.255.250"
#define SSDP_MULTICAST_TTL    2
#define SSDP_POLL_MS          50U
#define SSDP_RETRY_MS         1000U
#define SSDP_TARGET_SIZE      128U
#define SSDP_PENDING_MAX      8U
#define SSDP_XML_SIZE         4096U
#define SSDP_DEFAULT_TYPE     "urn:schemas-upnp-org:device:Basic:1"
#ifndef SSDP_TASK_STACK_SIZE
#define SSDP_TASK_STACK_SIZE  (4 * 1024)
#endif
#ifndef SSDP_TASK_PRIORITY
#define SSDP_TASK_PRIORITY    3
#endif
#ifndef SSDP_DEBUG
#define SSDP_DEBUG(...)       ((void)0)
#endif

/* Kept for compatibility with applications referencing these symbols. */
const char SSDP_HTTP_Method_NOTIFY[] = "NOTIFY";
const char SSDP_HTTP_Method_M_SEARCH[] = "M-SEARCH";
const char SSDP_HTTP_Method_RESPONSE[] = "RESPONSE";
const char SSDP_Ext[] = "EXT";
const char SSDP_Host_Addr[] = "HOST";
const char SSDP_Notify_State[] = "NTS";
const char SSDP_All[] = "ssdp:all";
const char SSDP_Alive[] = "ssdp:alive";
const char SSDP_Updatee[] = "ssdp:update";
const char SSDP_Discover[] = "ssdp:discover";
const char SSDP_Cache_Control[] = "CACHE-CONTROL";
const char SSDP_Server_Name[] = "SERVER";
const char SSDP_Unique_Serial_Number[] = "USN";
const char SSDP_Notify_Target[] = "NT";
const char SSDP_Search_Target[] = "ST";
const char SSDP_URI_Location[] = "LOCATION";
const char SSDP_MAN[] = "MAN";
const char SSDP_MX[] = "MX";
const char SSDP_Model[] = "Model";
const char SSDP_Device_Type[] = "DeviceType";
const char SSDP_Device_ID[] = "DeviceID";

typedef struct {
    char uuid[SSDP_UUID_SIZE]; /* UUID only, without uuid: */
    char type[SSDP_DEVICE_TYPE_SIZE];
    char url[SSDP_SERVICE_URL_SIZE];
    char model[SSDP_MODEL_NAME_SIZE];
    char version[SSDP_MODEL_VERSION_SIZE];
    char manufacturer[SSDP_MANUFACTURER_NAME_SIZE];
    char manufacturer_url[SSDP_MANUFACTURER_URL_SIZE];
    char device_id[SSDP_DEVICE_TYPE_SIZE];
    uint16_t port;
} SSDP_Config;

static SSDP_Config config = {
    .type = SSDP_DEFAULT_TYPE, .url = "/",
    .model = "NeonRTOS", .version = "1.0",
    .manufacturer = "NeonRTOS", .port = 80
};
static NeonRTOS_LockObj_t state_mutex;
static bool initialized;
static bool routes_registered;
static bool network_ready;
static SSDP_Status SSDP_Current_Status = SSDP_Status_Idle;
static SSDP_Search_Node_List SSDP_Search_Result;
static SSDP_On_Send_Notify_Ind_CB On_Send_Notify_Ind_Callback;
static SSDP_On_Recv_Notify_Ind_CB On_Recv_Notify_Ind_Callback;
static SSDP_On_Recv_Search_Req_CB On_Recv_Search_Req_Callback;
static SSDP_On_Search_Nodes_Done_CB On_Search_Nodes_Done_Callback;
static char active_target[SSDP_TARGET_SIZE];
static uint32_t active_duration;
static bool search_pending;
static bool notify_pending;
static bool search_started;
static uint32_t search_deadline, result_deadline;
static uint32_t retry_search_at;
static bool retry_search;

/* Only the SSDP task accesses sockets and pending response queue. */
static int listen_fd = -1, search_fd = -1;
static uint32_t joined_ip;
static uint32_t random_state = 1;
typedef struct {
    bool used;
    uint32_t due;
    struct sockaddr_in from;
    char target[SSDP_TARGET_SIZE];
} PendingResponse;
/* Allocated once by SSDP_Init; retained across network reconnects. */
static PendingResponse *responses = NULL;

static bool due(uint32_t now, uint32_t deadline) { return (int32_t)(now - deadline) >= 0; }

static unsigned char ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool eq_n(const char *a, const char *b, size_t n)
{
    while (n--) {
        if (ascii_lower((unsigned char)*a++) != ascii_lower((unsigned char)*b++))
            return false;
    }
    return true;
}

static bool equal(const char *a, const char *b)
{
    return a && b && strlen(a) == strlen(b) && eq_n(a, b, strlen(a));
}

static bool starts(const char *s, const char *prefix)
{
    return s && strlen(s) >= strlen(prefix) && eq_n(s, prefix, strlen(prefix));
}

static bool safe_value(const char *s)
{
    if (!s) return false;
    for (; *s; ++s)
        if ((unsigned char)*s < 32 || *s == 127) return false;
    return true;
}

static void set_value(char *dst, size_t cap, const char *src)
{
    const bool lock_required = initialized;
    if (!src || !safe_value(src)) return;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    snprintf(dst, cap, "%s", src);
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
}

void SSDP_SetServicePort(uint16_t port)
{
    const bool lock_required = initialized;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    config.port = port ? port : 80;
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
}
void SSDP_SetServiceURL(const char *url)
{
    if (!url || !*url) url = "/";
    if (url[0] != '/' || url[1] == '/' || strlen(url) >= sizeof(config.url)) return;
    /* Presentation URL must be a local path without raw whitespace. */
    if (strpbrk(url, " \t#") != NULL) return;
    set_value(config.url, sizeof(config.url), url);
}
void SSDP_SetDeviceType(const char *s) { set_value(config.type, sizeof(config.type), s); }
void SSDP_SetDeviceID(const char *s) { set_value(config.device_id, sizeof(config.device_id), s); }
void SSDP_SetModelName(const char *s) { set_value(config.model, sizeof(config.model), s); }
void SSDP_SetModelVersion(const char *s) { set_value(config.version, sizeof(config.version), s); }
void SSDP_SetManufacturerName(const char *s) { set_value(config.manufacturer, sizeof(config.manufacturer), s); }
void SSDP_SetManufacturerURL(const char *s) { set_value(config.manufacturer_url, sizeof(config.manufacturer_url), s); }

void SSDP_Register_OnSendNotifyIndCallBack(SSDP_On_Send_Notify_Ind_CB cb)
{
    const bool lock_required = initialized;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    On_Send_Notify_Ind_Callback = cb;
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
}
void SSDP_Register_OnRecvNotifyIndCallback(SSDP_On_Recv_Notify_Ind_CB cb)
{
    const bool lock_required = initialized;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    On_Recv_Notify_Ind_Callback = cb;
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
}
void SSDP_Register_OnRecvSearchReqCallBack(SSDP_On_Recv_Search_Req_CB cb)
{
    const bool lock_required = initialized;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    On_Recv_Search_Req_Callback = cb;
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
}

static SSDP_Config get_config(void)
{
    const bool lock_required = initialized;
    SSDP_Config c;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    c = config;
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
    return c;
}

/* Standard type advertised even when the legacy type is an application label. */
static const char *device_type(const SSDP_Config *c)
{
    return starts(c->type, "urn:") && strstr(c->type, ":device:") ?
           c->type : SSDP_DEFAULT_TYPE;
}

/* Legacy public formatting helpers cannot know the caller's buffer capacity. */
uint8_t* SSDP_Parse_Reguest_Method(uint8_t* buf, SSDP_Method method, uint8_t* path)
{
    const char *m = method == SSDP_Method_NOTIFY ? "NOTIFY" :
                    method == SSDP_Method_M_SEARCH ? "M-SEARCH" : NULL;
    if (!buf || !path || !m || !safe_value((char *)path)) return NULL;
    return buf + sprintf((char *)buf, "%s %s HTTP/1.1\r\n", m, (char *)path);
}
uint8_t* SSDP_Parse_Headers(uint8_t* buf, const char* name, const char* val)
{
    if (!buf || !safe_value(name) || !safe_value(val) || !*name || strchr(name, ':')) return NULL;
    return buf + sprintf((char*)buf, "%s: %s\r\n", name, val);
}
uint8_t* SSDP_Parse_End_Of_Headers(uint8_t* buf)
{
    if (!buf) return NULL;
    memcpy(buf, "\r\n", 3);
    return buf + 2;
}

/* Exact, case-insensitive field-name matching; never searches the body. */
typedef struct { const char *ptr; size_t len; } Field;
static Field get_field(const char *headers, const char *name)
{
    Field f = {NULL, 0};
    if (!headers || !name) return f;
    while (*headers) {
        const char *end = strstr(headers, "\r\n");
        const char *colon;
        const char *start, *tail;
        if (!end || end == headers) break;
        colon = memchr(headers, ':', (size_t)(end - headers));
        if (colon && (size_t)(colon - headers) == strlen(name) &&
            eq_n(headers, name, strlen(name))) {
            start = colon + 1; tail = end;
            while (start < tail && (*start == ' ' || *start == '\t')) ++start;
            while (tail > start && (tail[-1] == ' ' || tail[-1] == '\t')) --tail;
            f.ptr = start; f.len = (size_t)(tail - start);
            break;
        }
        headers = end + 2;
    }
    return f;
}
uint8_t* SSDP_Get_Header_Value(uint8_t* buf, uint8_t* name)
{ return (uint8_t*)get_field((const char*)buf, (const char*)name).ptr; }
int SSDP_Get_Header_Value_Length(uint8_t* value)
{
    const char *end;
    if (!value || !(end = strstr((char*)value, "\r\n"))) return -1;
    while (end > (char*)value && (end[-1] == ' ' || end[-1] == '\t')) --end;
    return end - (char*)value <= INT_MAX ? (int)(end - (char*)value) : -1;
}
static bool field_equal(Field f, const char *s)
{ return f.ptr && f.len == strlen(s) && eq_n(f.ptr, s, f.len); }
static bool field_copy(Field f, char *out, size_t cap)
{
    if (!f.ptr || f.len >= cap) return false;
    memcpy(out, f.ptr, f.len); out[f.len] = '\0';
    return safe_value(out);
}

/* All internal formatting is bounded. */
typedef struct { char *data; size_t cap, len; bool ok; } Builder;
static void append(Builder *b, const char *fmt, ...)
{
    int n; va_list ap;
    if (!b->ok || b->len >= b->cap) { b->ok = false; return; }
    va_start(ap, fmt);
    n = vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= b->cap - b->len) b->ok = false;
    else b->len += (size_t)n;
}

static void header(Builder *b, const char *key, const char *value)
{
    if (!safe_value(value)) { b->ok = false; return; }
    append(b, "%s: %s\r\n", key, value);
}

/* Optional headers must never replace protocol headers. Accept LF-free,
 * complete CRLF-terminated lines and a final optional empty line. */
static void custom_headers(Builder *b, uint8_t *raw, bool device_id_configured)
{
    static const char *const reserved[] = {
        "HOST","CACHE-CONTROL","LOCATION","NT","NTS","SERVER","USN",
        "ST","EXT","MAN","MX","DATE","Model","DeviceType",
        "BOOTID.UPNP.ORG","CONFIGID.UPNP.ORG","SEARCHPORT.UPNP.ORG"
    };
    const char *p = (const char*)raw;
    size_t total = 0;
    if (!raw) return;
    while (total < SSDP_HEADER_BUF_SIZE && *p) {
        size_t n = 0, k, i;
        bool skip = false;
        while (total + n < SSDP_HEADER_BUF_SIZE && p[n] && p[n] != '\r' && p[n] != '\n') ++n;
        if (total + n + 2 > SSDP_HEADER_BUF_SIZE || p[n] != '\r' || p[n+1] != '\n' || !n) break;
        for (k = 0; k < n && p[k] != ':'; ++k) {
            unsigned char ch = (unsigned char)p[k];
            if (ch <= 32 || ch >= 127) { skip = true; break; }
        }
        if (!k || k == n) skip = true;
        for (i = k+1; i < n; ++i)
            if ((unsigned char)p[i] < 32 && p[i] != '\t') skip = true;
        for (i = 0; i < sizeof(reserved)/sizeof(reserved[0]); ++i)
            if (strlen(reserved[i]) == k && eq_n(p, reserved[i], k)) skip = true;
        if (device_id_configured && k == strlen("DeviceID") && eq_n(p, "DeviceID", k)) skip = true;
        if (!skip && b->ok && n+4 < b->cap-b->len) append(b, "%.*s\r\n", (int)n, p);
        p += n+2; total += n+2;
    }
    mem_Free(raw);
}

static void make_addr(struct sockaddr_in *addr, uint32_t ip, uint16_t port)
{
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_len = sizeof(*addr);
    addr->sin_addr.s_addr = ip;
    addr->sin_port = htons(port);
}
static void multicast_dst(struct sockaddr_in *addr)
{ make_addr(addr, inet_addr(SSDP_MULTICAST_ADDRESS), SSDP_PORT); }

static void location(Builder *b, const SSDP_Config *c, uint32_t ip)
{
    uint32_t h = ntohl(ip);
    append(b, "LOCATION: http://%u.%u.%u.%u:%u%s\r\n",
           (unsigned)((h>>24)&255), (unsigned)((h>>16)&255),
           (unsigned)((h>>8)&255), (unsigned)(h&255),
           (unsigned)c->port, SSDP_DESCRIPTION_PATH);
}
static void uuid_target(char *out, size_t cap, const SSDP_Config *c)
{ snprintf(out, cap, "uuid:%s", c->uuid); }

static bool send_packet(int fd, Builder *b, const struct sockaddr_in *dst)
{
    if (!b->ok || fd < 0) return false;
    if (sendto(fd, b->data, b->len, 0, (const struct sockaddr*)dst, sizeof(*dst)) != (int)b->len) {
        SSDP_DEBUG("SSDP sendto failed\n"); return false;
    }
    return true;
}

static void advertise_one(const SSDP_Config *c, const char *target,
                          const struct sockaddr_in *dst, bool notify)
{
    char *packet = mem_Malloc(SSDP_TX_BUF_SIZE);
    char uuid[SSDP_UUID_SIZE+5];
    const char *os_version = (const char*)NeonRTOS_GetOsVersion();
    SSDP_On_Send_Notify_Ind_CB notify_cb;
    SSDP_On_Recv_Search_Req_CB response_cb;
    Builder b = {packet, SSDP_TX_BUF_SIZE, 0, packet != NULL};
    if (!packet) return;
    uuid_target(uuid, sizeof(uuid), c);
    if (notify) {
        append(&b, "NOTIFY * HTTP/1.1\r\nHOST: " SSDP_MULTICAST_ADDRESS ":1900\r\n");
        header(&b, "NT", target);
        header(&b, "NTS", "ssdp:alive");
    } else {
        append(&b, "HTTP/1.1 200 OK\r\nEXT:\r\n");
        header(&b, "ST", target);
    }
    append(&b, "CACHE-CONTROL: max-age=%u\r\n", (unsigned)SSDP_CACHE_MAX_AGE);
    location(&b, c, joined_ip);
    /* UPnP/1.0 discovery/description profile (no fabricated 1.1 boot IDs). */
    if (!safe_value(os_version) || !*os_version ||
        strspn(os_version,"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.-_") != strlen(os_version))
        os_version = "1.0";
    append(&b, "SERVER: NeonRTOS/%.32s UPnP/1.0 NeonSSDP/1.0\r\n", os_version);
    if (equal(target, uuid) || starts(target, "device_type:") ||
        starts(target, "device_ID:") || starts(target, "model:"))
        header(&b, "USN", uuid);
    else append(&b, "USN: %s::%s\r\n", uuid, target);

    append(&b, "Model: %s/%s\r\n", c->model, c->version);
    header(&b, "DeviceType", c->type);
    if (*c->device_id) header(&b, "DeviceID", c->device_id);
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    notify_cb = On_Send_Notify_Ind_Callback;
    response_cb = On_Recv_Search_Req_Callback;
    NeonRTOS_LockObjUnlock(&state_mutex);
    if (notify && notify_cb) custom_headers(&b, notify_cb(), *c->device_id != '\0');
    if (!notify && response_cb) custom_headers(&b, response_cb(), *c->device_id != '\0');
    append(&b, "\r\n");
    send_packet(listen_fd, &b, dst);
    mem_Free(packet);
}

static void advertise_targets(const char *target, const struct sockaddr_in *dst, bool notify)
{
    SSDP_Config c = get_config();
    char uuid[SSDP_UUID_SIZE+5];
    uuid_target(uuid, sizeof(uuid), &c);
    if (notify || equal(target, SSDP_All)) {
        advertise_one(&c, "upnp:rootdevice", dst, notify);
        advertise_one(&c, uuid, dst, notify);
        advertise_one(&c, device_type(&c), dst, notify);
    } else advertise_one(&c, target, dst, false);
}
static void notify_now(void)
{
    struct sockaddr_in dst;
    multicast_dst(&dst);
    advertise_targets(NULL, &dst, true);
}
/* Preserve the original callable symbol; never use a socket from a timer/task. */
void SSDP_Send_Notify(void)
{
    const bool lock_required = initialized;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    notify_pending = true;
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
}

static bool compatible_urn(const char *target, const char *actual)
{
    const char *a = strrchr(actual, ':'), *t = strrchr(target, ':');
    unsigned long requested, offered;
    if (!starts(target,"urn:") || !a || !t || a-actual != t-target ||
        !eq_n(target,actual,(size_t)(a-actual)) ||
        !a[1] || !t[1] || strspn(a+1,"0123456789") != strlen(a+1) ||
        strspn(t+1,"0123456789") != strlen(t+1)) return false;
    requested=strtoul(t+1,NULL,10); offered=strtoul(a+1,NULL,10);
    return requested > 0 && requested <= offered;
}

static bool target_matches(const SSDP_Config *c, const char *target)
{
    char uuid[SSDP_UUID_SIZE+5];
    uuid_target(uuid, sizeof(uuid), c);
    if (equal(target, SSDP_All) || equal(target, "upnp:rootdevice") ||
        equal(target, uuid) || equal(target, device_type(c)) ||
        compatible_urn(target,device_type(c))) return true;
    if (starts(target, "device_type:"))
        return *c->type && equal(target+12, c->type);
    if (starts(target, "device_ID:"))
        return *c->device_id && equal(target+10, c->device_id);
    if (starts(target, "model:"))
        return *c->model && equal(target+6, c->model);
    return false;
}

static uint32_t random32(void)
{
#ifdef LWIP_RAND
    return (uint32_t)LWIP_RAND();
#else
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
#endif
}
static void handle_search_request(const char *headers, const struct sockaddr_in *from)
{
    char target[SSDP_TARGET_SIZE];
    char mx[12];
    Field man = get_field(headers, "MAN");
    Field f = get_field(headers, "MX");
    unsigned long seconds = 0;
    uint32_t delay;
    SSDP_Config c;
    size_t i;
    if (!field_equal(man, "\"ssdp:discover\"") && !field_equal(man, "ssdp:discover")) return;
    if (!field_copy(get_field(headers, "ST"), target, sizeof(target)) || !*target) return;
    if (f.ptr) {
        char *end;
        if (!field_copy(f, mx, sizeof(mx)) || !*mx || strspn(mx, "0123456789") != strlen(mx)) return;
        seconds = strtoul(mx, &end, 10);
        if (*end || seconds == 0) return;
        if (seconds > 5) seconds = 5;
    }
    c = get_config();
    if (!target_matches(&c, target)) return;
    /* Coalesce repeated requests from the same endpoint; bounded pending queue. */
    for (i=0; i<SSDP_PENDING_MAX; ++i)
        if (responses[i].used && responses[i].from.sin_addr.s_addr == from->sin_addr.s_addr &&
            responses[i].from.sin_port == from->sin_port && equal(responses[i].target, target)) return;
    delay = seconds ? random32() % ((uint32_t)seconds * 1000U) : 0;
    /* Leave enough margin for the polling task to transmit within MX. */
    if (delay > SSDP_POLL_MS) delay -= SSDP_POLL_MS;
    for (i=0; i<SSDP_PENDING_MAX; ++i) {
        if (!responses[i].used) {
            responses[i].used = true;
            responses[i].from = *from;
            responses[i].due = sys_now() + delay;
            memcpy(responses[i].target, target, strlen(target)+1);
            return;
        }
    }
}
static void run_responses(uint32_t now)
{
    size_t i;
    for (i=0; i<SSDP_PENDING_MAX; ++i)
        if (responses[i].used && due(now, responses[i].due)) {
            responses[i].used = false;
            advertise_targets(responses[i].target, &responses[i].from, false);
        }
}

static SSDP_Search_Target_Type classify_st(const char *st)
{
    if (equal(st, SSDP_All) || equal(st, "upnp:rootdevice")) return SSDP_Search_Target_All;
    if (starts(st, "uuid:")) return SSDP_Search_Target_UUID;
    if (starts(st, "device_ID:")) return SSDP_Search_Target_Device_ID;
    if (starts(st, "model:")) return SSDP_Search_Target_Model_Name;
    if (starts(st, "device_type:") || starts(st, "urn:")) return SSDP_Search_Target_Device_Type;
    return SSDP_Search_Target_None;
}

static char *copy_field(char **out, Field f)
{
    char *begin = *out;
    if (f.ptr && f.len) memcpy(begin, f.ptr, f.len);
    begin[f.len] = '\0';
    *out += f.len+1;
    return begin;
}
static size_t fields_size(const Field *fields, size_t n)
{
    size_t sum = 0, i;
    for (i=0; i<n; ++i) sum += fields[i].len+1;
    return sum;
}
static bool same_device(const char *usn, Field f, const char *url, Field loc)
{
    const char *suffix = strstr(usn, "::");
    size_t len = suffix ? (size_t)(suffix-usn) : strlen(usn);
    size_t other = 0;
    if (!f.ptr || !loc.ptr) return false;
    while (other < f.len && !(other+1 < f.len && f.ptr[other] == ':' && f.ptr[other+1] == ':')) ++other;
    return len == other && eq_n(usn, f.ptr, len) &&
           strlen(url) == loc.len && memcmp(url, loc.ptr, loc.len) == 0;
}
static void handle_search_response(const char *headers)
{
    Field f[] = {
        get_field(headers, "CACHE-CONTROL"), get_field(headers, "EXT"),
        get_field(headers, "LOCATION"), get_field(headers, "SERVER"),
        get_field(headers, "ST"), get_field(headers, "Model"),
        get_field(headers, "DeviceType"), get_field(headers, "DeviceID"),
        get_field(headers, "USN")
    };
    char st[SSDP_TARGET_SIZE], self[SSDP_UUID_SIZE+5];
    SSDP_Search_Response_Item *node, *replaced = NULL, **tail;
    char *out;
    size_t n = sizeof(f)/sizeof(f[0]);
    SSDP_Search_Target_Type mode;
    if (!f[2].len || !f[8].len || !field_copy(f[4], st, sizeof(st)) || !*st) return;
    mode = classify_st(st);
    if (!f[6].ptr && starts(st, "urn:") && strstr(st, ":device:")) f[6] = f[4];

    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    if (SSDP_Current_Status != SSDP_Status_Searching || !search_started ||
        due(sys_now(), search_deadline) ||
        (!equal(active_target, SSDP_All) && !equal(active_target, st)) ||
        (!equal(active_target, SSDP_All) && mode == SSDP_Search_Target_None)) {
        NeonRTOS_LockObjUnlock(&state_mutex); return;
    }
    uuid_target(self, sizeof(self), &config);
    if (f[8].len >= strlen(self) && eq_n(f[8].ptr, self, strlen(self)) &&
        (f[8].len == strlen(self) ||
         (f[8].len >= strlen(self)+2 && f[8].ptr[strlen(self)] == ':' &&
          f[8].ptr[strlen(self)+1] == ':'))) {
        NeonRTOS_LockObjUnlock(&state_mutex); return; /* our own multicast search */
    }
    for (tail = &SSDP_Search_Result.start; *tail; tail = &(*tail)->next)
        if (same_device((char*)(*tail)->UUID, f[8], (char*)(*tail)->Location, f[2])) {
            /* Prefer the device-type reply when an earlier root/UUID reply
             * lacked type information. Do not add three rows for one device. */
            if (!*(*tail)->DeviceType && f[6].len) { replaced = *tail; break; }
            NeonRTOS_LockObjUnlock(&state_mutex); return;
        }
    if (!replaced && SSDP_Search_Result.num_found_nodes >= SSDP_MAX_SEARCH_RESULTS) {
        NeonRTOS_LockObjUnlock(&state_mutex); return;
    }
    node = mem_Malloc(sizeof(*node)+fields_size(f, n));
    if (!node) { NeonRTOS_LockObjUnlock(&state_mutex); return; }
    memset(node, 0, sizeof(*node));
    out = (char*)(node+1);
    node->Cache_Controll = (uint8_t*)copy_field(&out,f[0]);
    node->EXT = (uint8_t*)copy_field(&out,f[1]);
    node->Location = (uint8_t*)copy_field(&out,f[2]);
    node->Server_Name = (uint8_t*)copy_field(&out,f[3]);
    node->Search_Target = (uint8_t*)copy_field(&out,f[4]);
    node->Model = (uint8_t*)copy_field(&out,f[5]);
    node->DeviceType = (uint8_t*)copy_field(&out,f[6]);
    node->DeviceID = (uint8_t*)copy_field(&out,f[7]);
    node->UUID = (uint8_t*)copy_field(&out,f[8]);
    node->Search_Target_Mode = mode;
    if (replaced) {
        node->next = replaced->next;
        *tail = node;
        mem_Free(replaced);
    } else {
        *tail = node;
        SSDP_Search_Result.num_found_nodes++;
    }
    NeonRTOS_LockObjUnlock(&state_mutex);
}

static void handle_notify(const char *headers)
{
    SSDP_Notify_Inf info;
    SSDP_On_Recv_Notify_Ind_CB cb;
    Field f[] = {
        get_field(headers,"HOST"), get_field(headers,"CACHE-CONTROL"),
        get_field(headers,"LOCATION"), get_field(headers,"NT"), get_field(headers,"NTS"),
        get_field(headers,"SERVER"), get_field(headers,"Model"), get_field(headers,"DeviceType"),
        get_field(headers,"DeviceID"), get_field(headers,"USN")
    };
    char *copy, *out;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    cb = On_Recv_Notify_Ind_Callback;
    NeonRTOS_LockObjUnlock(&state_mutex);
    if (!cb || !f[3].len || !f[4].len || !f[9].len) return;
    if (!field_equal(f[4],"ssdp:byebye") && !f[2].len) return;
    copy = mem_Malloc(fields_size(f,sizeof(f)/sizeof(f[0])));
    if (!copy) return;
    out = copy;
    info.Host_Address = (uint8_t*)copy_field(&out,f[0]);
    info.Cache_Controll = (uint8_t*)copy_field(&out,f[1]);
    info.Location = (uint8_t*)copy_field(&out,f[2]);
    info.Notify_Target = (uint8_t*)copy_field(&out,f[3]);
    info.Notify_State = (uint8_t*)copy_field(&out,f[4]);
    info.Server_Name = (uint8_t*)copy_field(&out,f[5]);
    info.Model = (uint8_t*)copy_field(&out,f[6]);
    info.DeviceType = (uint8_t*)copy_field(&out,f[7]);
    info.DeviceID = (uint8_t*)copy_field(&out,f[8]);
    info.UUID = (uint8_t*)copy_field(&out,f[9]);
    cb(&info, (uint8_t*)headers);
    mem_Free(copy);
}

static bool valid_headers(const char *p)
{
    while (*p) {
        const char *end=strstr(p,"\r\n"), *colon, *q;
        if (!end) return false;
        if (p==end) return true;
        colon=memchr(p,':',(size_t)(end-p));
        if (!colon || colon==p) return false;
        for (q=p; q<colon; ++q)
            if ((unsigned char)*q<=32 || (unsigned char)*q>=127) return false;
        for (q=colon+1; q<end; ++q)
            if (((unsigned char)*q<32 && *q!='\t') || *q==127) return false;
        p=end+2;
    }
    return false;
}

static void handle_datagram(int fd, char *buf)
{
    struct sockaddr_in from;
    socklen_t len = sizeof(from);
    int count;
    char *line, *headers, *end;
    memset(&from, 0, sizeof(from));
    /* Allocate an extra byte and reject full buffers (possible truncation). */
    count = recvfrom(fd, buf, SSDP_HEADER_BUF_SIZE, 0, (struct sockaddr*)&from, &len);
    if (count <= 0 || count >= (int)SSDP_HEADER_BUF_SIZE || from.sin_family != AF_INET) return;
    if (memchr(buf, '\0', (size_t)count)) return;
    buf[count] = '\0';
    end = strstr(buf, "\r\n\r\n");
    line = strstr(buf, "\r\n");
    if (!end || !line || line == end) return;
    headers = line+2;
    end[4] = '\0'; /* discard unexpected body; header bytes remain intact */
    *line = '\0';
    if (!valid_headers(headers)) return;
    if (fd == listen_fd && equal(buf, "M-SEARCH * HTTP/1.1"))
        handle_search_request(headers, &from);
    else if (fd == listen_fd && equal(buf, "NOTIFY * HTTP/1.1"))
        handle_notify(headers);
    else if (fd == search_fd &&
             starts(buf, "HTTP/1.1 200") && (buf[12] == ' ' || buf[12] == '\0'))
        handle_search_response(headers);
}

static void delete_results_locked(void)
{
    SSDP_Search_Response_Item *p = SSDP_Search_Result.start;
    while (p) {
        SSDP_Search_Response_Item *next = p->next;
        mem_Free(p);
        p = next;
    }
    SSDP_Search_Result.start = NULL;
    SSDP_Search_Result.num_found_nodes = 0;
}

static int request_search(SSDP_Search_Target_Type mode, const uint8_t *target,
                          NeonRTOS_Time_t duration, SSDP_On_Search_Nodes_Done_CB cb)
{
    const char *prefix = "", *arg = (const char*)target;
    char st[SSDP_TARGET_SIZE];
    int n;
    if (!initialized) return -3;
    if (mode != SSDP_Search_Target_All && (!safe_value(arg) || !*arg)) return -1;
    switch (mode) {
    case SSDP_Search_Target_All: arg = SSDP_All; break;
    case SSDP_Search_Target_Device_Type:
        if (!starts(arg, "urn:") && !starts(arg, "device_type:") &&
            !equal(arg,"upnp:rootdevice")) prefix = "device_type:";
        break;
    case SSDP_Search_Target_Device_ID:
        if (!starts(arg, "device_ID:")) prefix = "device_ID:";
        break;
    case SSDP_Search_Target_Model_Name:
        if (!starts(arg, "model:")) prefix = "model:";
        break;
    case SSDP_Search_Target_UUID:
        if (!starts(arg, "uuid:")) prefix = "uuid:";
        break;
    default: return -1;
    }
    n = snprintf(st,sizeof(st),"%s%s",prefix,arg);
    if (n < 0 || (size_t)n >= sizeof(st)) return -1;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    if (!network_ready) { NeonRTOS_LockObjUnlock(&state_mutex); return -3; }
    if (SSDP_Current_Status != SSDP_Status_Idle) { NeonRTOS_LockObjUnlock(&state_mutex); return -2; }
    delete_results_locked();
    memcpy(active_target, st, (size_t)n+1);
    active_duration = duration ? (uint32_t)duration : SSDP_DEFAULT_SEARCH_TIMEOUT;
    if (active_duration < 1200U) active_duration = 1200U;
    if (active_duration > 60000U) active_duration = 60000U;
    On_Search_Nodes_Done_Callback = cb;
    search_pending = true;
    search_started = false;
    SSDP_Current_Status = SSDP_Status_Searching;
    NeonRTOS_LockObjUnlock(&state_mutex);
    return 0;
}

int SSDP_Search_NodesEx(SSDP_Search_Target_Type mode, const uint8_t* target,
                        NeonRTOS_Time_t duration, SSDP_On_Search_Nodes_Done_CB cb)
{ return request_search(mode, target, duration, cb); }

bool SSDP_IsReady(void)
{
    bool ready;
    if (!initialized) return false;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    ready=network_ready;
    NeonRTOS_LockObjUnlock(&state_mutex);
    return ready;
}

void SSDP_Search_Nodes(SSDP_Search_Target_Type mode, uint8_t* target,
                       NeonRTOS_Time_t duration, SSDP_On_Search_Nodes_Done_CB cb)
{ (void)SSDP_Search_NodesEx(mode, target, duration, cb); }

static void finish_search(void)
{
    SSDP_On_Search_Nodes_Done_CB cb = NULL;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    if (SSDP_Current_Status == SSDP_Status_Searching) {
        search_pending = search_started = retry_search = false;
        SSDP_Current_Status = SSDP_Status_KeepingResult;
        cb = On_Search_Nodes_Done_Callback;
        On_Search_Nodes_Done_Callback = NULL;
        result_deadline = sys_now() + SSDP_SEARCH_RESULT_DEL_TIME;
    }
    NeonRTOS_LockObjUnlock(&state_mutex);
    if (cb) {
        cb(&SSDP_Search_Result);
        /* Results remain valid throughout slow callbacks. */
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
        result_deadline = sys_now() + SSDP_SEARCH_RESULT_DEL_TIME;
        NeonRTOS_LockObjUnlock(&state_mutex);
    }
}

static bool transmit_search(const char *target, uint32_t duration)
{
    uint32_t mx;
    char packet[320];
    struct sockaddr_in dst;
    Builder b = {packet,sizeof(packet),0,true};
    /* Leave at least 200 ms to collect replies after the advertised MX. */
    mx = (duration-200U)/1000U;
    if (mx < 1) mx = 1;
    if (mx > 5) mx = 5;
    append(&b,"M-SEARCH * HTTP/1.1\r\n"
              "HOST: " SSDP_MULTICAST_ADDRESS ":1900\r\n"
              "MAN: \"ssdp:discover\"\r\nMX: %u\r\n"
              "ST: %s\r\n\r\n",(unsigned)mx,target);
    multicast_dst(&dst);
    return send_packet(search_fd,&b,&dst);
}

static void start_pending_search(void)
{
    char target[SSDP_TARGET_SIZE];
    uint32_t duration;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    if (!search_pending) { NeonRTOS_LockObjUnlock(&state_mutex); return; }
    search_pending = false;
    duration = active_duration;
    memcpy(target, active_target, sizeof(target));
    NeonRTOS_LockObjUnlock(&state_mutex);
    if (!transmit_search(target,duration)) { finish_search(); return; }
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    search_started = true;
    search_deadline = sys_now()+duration;
    retry_search_at = sys_now()+100U;
    retry_search = true;
    NeonRTOS_LockObjUnlock(&state_mutex);
}

static void repeat_search_if_due(uint32_t now)
{
    char target[SSDP_TARGET_SIZE];
    uint32_t duration;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    if (!retry_search || !search_started || !due(now,retry_search_at) ||
        due(now,search_deadline)) { NeonRTOS_LockObjUnlock(&state_mutex); return; }
    retry_search=false;
    duration=active_duration;
    memcpy(target,active_target,sizeof(target));
    NeonRTOS_LockObjUnlock(&state_mutex);
    (void)transmit_search(target,duration);
}

/* HTTP status and callbacks are synchronized with the owner task. */
int SSDP_Get_Search_Result(cJSON *rsp_json)
{
    const bool lock_required = initialized;
    cJSON *result, *array, *item;
    SSDP_Search_Response_Item *p;
    SSDP_Status status;
    static const char *const modes[] = {
        "All","Specific Device Type","Specific Device ID","Specific Model","UUID"
    };
    if (!rsp_json || !(result = cJSON_CreateObject())) return -1;
    if (lock_required) {
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
    }
    status = SSDP_Current_Status;
    if (status == SSDP_Status_KeepingResult) {
        cJSON_AddStringToObject(result,"status","search done");
        array = cJSON_CreateArray();
        if (!array) goto fail;
        cJSON_AddItemToObject(result,"Searched_Nodes",array);
        for (p=SSDP_Search_Result.start; p; p=p->next) {
            item = cJSON_CreateObject();
            if (!item) goto fail;
            cJSON_AddItemToArray(array,item);
            cJSON_AddStringToObject(item,"Search_Target_Mode",
                p->Search_Target_Mode >= 0 && p->Search_Target_Mode < SSDP_Search_Target_MAX ?
                modes[p->Search_Target_Mode] : "Unknown");
            cJSON_AddStringToObject(item,"Cache_Control",(char*)p->Cache_Controll);
            cJSON_AddStringToObject(item,"EXT",(char*)p->EXT);
            cJSON_AddStringToObject(item,"Location",(char*)p->Location);
            cJSON_AddStringToObject(item,"Server_Name",(char*)p->Server_Name);
            cJSON_AddStringToObject(item,"Search_Target",(char*)p->Search_Target);
            cJSON_AddStringToObject(item,"Model",(char*)p->Model);
            cJSON_AddStringToObject(item,"DeviceType",(char*)p->DeviceType);
            cJSON_AddStringToObject(item,"DeviceID",(char*)p->DeviceID);
            cJSON_AddStringToObject(item,"UUID",(char*)p->UUID);
        }
    } else cJSON_AddStringToObject(result,"status",
                status == SSDP_Status_Searching ? "searching" : "idle");
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
    cJSON_AddItemToObject(rsp_json,"result",result);
    return 0;
fail:
    if (lock_required) NeonRTOS_LockObjUnlock(&state_mutex);
    cJSON_Delete(result);
    return -1;
}

int Process_SSDP_JSON_POST_Msg(cJSON *message)
{
    cJSON *cmd, *type;
    SSDP_Config c;
    if (!message || !(cmd=cJSON_GetObjectItem(message,"command")) ||
        cmd->type != cJSON_String || !cmd->valuestring) return -1;
    if (!strcmp(cmd->valuestring,"search nearby devices"))
        return request_search(SSDP_Search_Target_All,NULL,SSDP_SEARCHNEARBY_TIME,NULL);
    if (!strcmp(cmd->valuestring,"search nearby same model nodes")) {
        c = get_config();
        return request_search(SSDP_Search_Target_Model_Name,(uint8_t*)c.model,SSDP_SEARCHNEARBY_TIME,NULL);
    }
    if (!strcmp(cmd->valuestring,"search WiFiIOT specific type node")) {
        type=cJSON_GetObjectItem(message,"device_type");
        if (type && type->type == cJSON_String && type->valuestring)
            return request_search(SSDP_Search_Target_Device_Type,(uint8_t*)type->valuestring,SSDP_SEARCHNEARBY_TIME,NULL);
    }
    return -1;
}

int Process_SSDP_JSON_GET_Msg(cJSON *message, cJSON *rsp_json)
{
    cJSON *cmd;
    int result;
    if (!message || !rsp_json || !(cmd=cJSON_GetObjectItem(message,"command")) ||
        cmd->type != cJSON_String || !cmd->valuestring ||
        strcmp(cmd->valuestring,"get search result")) return -1;
    result=SSDP_Get_Search_Result(rsp_json);
    if (!result) cJSON_AddStringToObject(rsp_json,"command","get search result");
    return result;
}

int SSDP_CGI_Root(HTTPd_WebSocked_Client_Connection *conn)
{
    cJSON *req, *rsp, *same, *type;
    SSDP_Config c;
    int status;
    if (!conn) return HTTPD_CGI_DONE;
    if (HTTPd_Get_CGI_Request_Type(conn)==HTTPd_Method_POST) {
        const uint8_t *data=HTTPd_Get_CGI_Request_Data(conn);
        if (!data) return HTTPd_Send_CGI_Response(conn,400,"txt",NULL,0);
        req=cJSON_Parse((const char*)data);
        if (!req) return HTTPd_Send_CGI_Response(conn,422,"txt",NULL,0);
        same=cJSON_GetObjectItem(req,"same_model");
        type=cJSON_GetObjectItem(req,"device_type");
        if (!same || (same->type!=cJSON_True && same->type!=cJSON_False) ||
            (same->type==cJSON_False && type &&
             (type->type!=cJSON_String || !type->valuestring || !*type->valuestring))) {
            cJSON_Delete(req); return HTTPd_Send_CGI_Response(conn,400,"txt",NULL,0);
        }
        rsp=cJSON_CreateObject();
        if (!rsp) { cJSON_Delete(req); return HTTPd_Send_CGI_Response(conn,500,"txt",NULL,0); }
        if (same->type==cJSON_True) {
            c = get_config();
            status=request_search(SSDP_Search_Target_Model_Name,(uint8_t*)c.model,SSDP_SEARCHNEARBY_TIME,NULL);
            cJSON_AddTrueToObject(rsp,"same_model");
        } else {
            status=request_search(type ? SSDP_Search_Target_Device_Type : SSDP_Search_Target_All,
                                  type ? (uint8_t*)type->valuestring : NULL,SSDP_SEARCHNEARBY_TIME,NULL);
            cJSON_AddFalseToObject(rsp,"same_model");
            cJSON_AddStringToObject(rsp,"device_type",type ? type->valuestring : "Not Specific");
        }
        cJSON_Delete(req); /* only after the last access to child fields */
        if (status) {
            cJSON_Delete(rsp);
            return HTTPd_Send_CGI_Response(conn,status == -3 ? 503 : (status == -2 ? 409 : 400),"txt",NULL,0);
        }
        return HTTPd_Send_CGI_JSON_Response(conn,201,rsp,true);
    }
    if (HTTPd_Get_CGI_Request_Type(conn)==HTTPd_Method_GET) {
        rsp=cJSON_CreateObject();
        if (!rsp) return HTTPd_Send_CGI_Response(conn,500,"txt",NULL,0);
        if (SSDP_Get_Search_Result(rsp)<0) {
            cJSON_Delete(rsp); return HTTPd_Send_CGI_Response(conn,500,"txt",NULL,0);
        }
        return HTTPd_Send_CGI_JSON_Response(conn,200,rsp,true);
    }
    return HTTPd_Send_CGI_Response(conn,404,"txt",NULL,0);
}

static void xml_text(Builder *b, const char *s)
{
    while (*s && b->ok) {
        switch (*s) {
        case '&': append(b,"&amp;"); break;
        case '<': append(b,"&lt;"); break;
        case '>': append(b,"&gt;"); break;
        case '"': append(b,"&quot;"); break;
        case '\'': append(b,"&apos;"); break;
        default: append(b,"%c",*s); break;
        }
        ++s;
    }
}
static void xml_element(Builder *b, const char *tag, const char *value)
{
    append(b,"<%s>",tag);
    xml_text(b,value);
    append(b,"</%s>",tag);
}
static void build_description(Builder *b, const SSDP_Config *c)
{
    char uuid[SSDP_UUID_SIZE+5];
    uuid_target(uuid,sizeof(uuid),c);
    append(b,"<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
             "<specVersion><major>1</major><minor>0</minor></specVersion><device>");
    xml_element(b,"deviceType",device_type(c));
    xml_element(b,"friendlyName",*c->model ? c->model : "NeonRTOS");
    xml_element(b,"manufacturer",*c->manufacturer ? c->manufacturer : "NeonRTOS");
    if (*c->manufacturer_url) xml_element(b,"manufacturerURL",c->manufacturer_url);
    xml_element(b,"modelName",*c->model ? c->model : "NeonRTOS");
    if (*c->version) xml_element(b,"modelNumber",c->version);
    if (*c->device_id) xml_element(b,"serialNumber",c->device_id);
    xml_element(b,"UDN",uuid);
    xml_element(b,"presentationURL",c->url);
    append(b,"</device></root>");
}
static int description_cgi(HTTPd_WebSocked_Client_Connection *conn)
{
    SSDP_Config c;
    char *xml;
    Builder b;
    int status;
    if (!conn) return HTTPD_CGI_DONE;
    if (HTTPd_Get_CGI_Request_Type(conn)!=HTTPd_Method_GET)
        return HTTPd_Send_CGI_Response(conn,404,"txt",NULL,0);
    c=get_config();
    if (!*c.uuid) return HTTPd_Send_CGI_Response(conn,503,"txt",NULL,0);
    xml=mem_Malloc(SSDP_XML_SIZE);
    if (!xml) return HTTPd_Send_CGI_Response(conn,500,"txt",NULL,0);
    b.data=xml; b.cap=SSDP_XML_SIZE; b.len=0; b.ok=true;
    build_description(&b,&c);
    if (!b.ok) { mem_Free(xml); return HTTPd_Send_CGI_Response(conn,500,"txt",NULL,0); }
    /* HTTPd_Send_CGI_Response must consume/copy body before returning. */
    status=HTTPd_Send_CGI_Response(conn,200,"xml",(uint8_t*)xml,b.len);
    mem_Free(xml);
    return status;
}

static bool configure_multicast(int fd, uint32_t ip)
{
#if LWIP_MULTICAST_TX_OPTIONS
    struct in_addr iface;
    unsigned char ttl=SSDP_MULTICAST_TTL;
    iface.s_addr=ip;
    if (setsockopt(fd,IPPROTO_IP,IP_MULTICAST_IF,&iface,sizeof(iface))<0 ||
        setsockopt(fd,IPPROTO_IP,IP_MULTICAST_TTL,&ttl,sizeof(ttl))<0) return false;
#else
    (void)fd; (void)ip;
#endif
    return true;
}

static void close_network(void)
{
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    network_ready=false;
    NeonRTOS_LockObjUnlock(&state_mutex);
    /* lwIP removes socket-owned IGMP memberships on close. */
    if (listen_fd>=0) { close(listen_fd); listen_fd=-1; }
    if (search_fd>=0) { close(search_fd); search_fd=-1; }
    joined_ip=0;
    memset(responses,0,sizeof(*responses) * SSDP_PENDING_MAX);
    finish_search();
}

static bool open_network(uint32_t ip)
{
    struct sockaddr_in addr;
    struct ip_mreq group;
    listen_fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if (listen_fd<0) goto fail;
#if SO_REUSE
    {
        int yes=1;
        if (setsockopt(listen_fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes))<0) goto fail;
    }
#endif
    make_addr(&addr,htonl(INADDR_ANY),SSDP_PORT);
    if (bind(listen_fd,(struct sockaddr*)&addr,sizeof(addr))<0 ||
        !configure_multicast(listen_fd,ip)) goto fail;
    memset(&group,0,sizeof(group));
    group.imr_multiaddr.s_addr=inet_addr(SSDP_MULTICAST_ADDRESS);
    /* ANY keeps the membership tied to existing IGMP-enabled netifs even
     * if DHCP changes their address before socket close. NeonTCPIP supplies
     * the selected IPv4 address for TX and LOCATION. */
    group.imr_interface.s_addr=htonl(INADDR_ANY);
    /* Socket API performs join on the TCP/IP core, once per interface/IP. */
    if (setsockopt(listen_fd,IPPROTO_IP,IP_ADD_MEMBERSHIP,&group,sizeof(group))<0) goto fail;
    search_fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if (search_fd<0) goto fail;
    make_addr(&addr,ip,0); /* ephemeral source port for unicast replies */
    if (bind(search_fd,(struct sockaddr*)&addr,sizeof(addr))<0 ||
        !configure_multicast(search_fd,ip)) goto fail;
    joined_ip=ip;
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    network_ready=true;
    NeonRTOS_LockObjUnlock(&state_mutex);
    return true;
fail:
    SSDP_DEBUG("SSDP socket/bind/join failed; retrying\n");
    close_network();
    return false;
}

static uint32_t current_ip(void)
{
    uint32_t ip;
    if (!NeonTCPIP_IF_isLinkUp()) return 0;
    /* Do not gate static IPv4 on DHCP_ADDRESS_ASSIGNED. */
    ip=NeonTCPIP_IF_Get_IP_Address();
    if (ip == htonl(INADDR_NONE) || (ntohl(ip)&0xf0000000UL)==0xe0000000UL) return 0;
    return ip;
}

void SSDP_Task(void *param)
{
    uint8_t mac[6];
    char *rx;
    uint32_t next_notify=0;
    (void)param;
    ethernetif_get_hardware_mac(mac);
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    snprintf(config.uuid,sizeof(config.uuid),"38323636-4558-4dda-9188-%02x%02x%02x%02x%02x%02x",
             (unsigned)mac[0],(unsigned)mac[1],(unsigned)mac[2],
             (unsigned)mac[3],(unsigned)mac[4],(unsigned)mac[5]);
    NeonRTOS_LockObjUnlock(&state_mutex);
    random_state=sys_now() ^ ((uint32_t)mac[2]<<24 | (uint32_t)mac[3]<<16 |
                            (uint32_t)mac[4]<<8 | mac[5]);
    if (!random_state) random_state=1;
    for (;;) {
        bool registered;
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
        registered=routes_registered;
        NeonRTOS_LockObjUnlock(&state_mutex);
        if (registered) break;
        NeonRTOS_Sleep(SSDP_POLL_MS);
    }
    while (!(rx=mem_Malloc(SSDP_HEADER_BUF_SIZE+1))) NeonRTOS_Sleep(SSDP_RETRY_MS);
    for (;;) {
        uint32_t ip=current_ip(), now=sys_now();
        bool force_notify, timeout;
        fd_set readfds;
        struct timeval tv;
        int ret, maxfd;
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
        timeout=search_started && due(now,search_deadline);
        if (SSDP_Current_Status==SSDP_Status_KeepingResult && due(now,result_deadline)) {
            delete_results_locked();
            SSDP_Current_Status=SSDP_Status_Idle;
        }
        NeonRTOS_LockObjUnlock(&state_mutex);
        if (timeout) finish_search();

        if (joined_ip && joined_ip!=ip) close_network();
        if (!ip) { NeonRTOS_Sleep(SSDP_POLL_MS); continue; }
        if (listen_fd<0) {
            if (!open_network(ip)) { NeonRTOS_Sleep(SSDP_RETRY_MS); continue; }
            next_notify=sys_now(); /* first advertisement immediately after join */
        }
        start_pending_search();
        now=sys_now();
        repeat_search_if_due(now);
        while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
            NeonRTOS_Sleep(1);
        force_notify=notify_pending; notify_pending=false;
        NeonRTOS_LockObjUnlock(&state_mutex);
        if (force_notify || due(now,next_notify)) {
            notify_now();
            next_notify=sys_now()+SSDP_NOTIFY_INTERVAL;
        }
        run_responses(sys_now());
        FD_ZERO(&readfds);
        FD_SET(listen_fd,&readfds);
        FD_SET(search_fd,&readfds);
        maxfd=listen_fd>search_fd ? listen_fd : search_fd;
        tv.tv_sec=0; tv.tv_usec=SSDP_POLL_MS*1000U;
        ret=select(maxfd+1,&readfds,NULL,NULL,&tv);
        if (ret<0) {
            SSDP_DEBUG("SSDP select failed; reopening sockets\n");
            close_network(); NeonRTOS_Sleep(SSDP_RETRY_MS);
        } else if (ret>0) {
            if (FD_ISSET(listen_fd,&readfds)) handle_datagram(listen_fd,rx);
            if (FD_ISSET(search_fd,&readfds)) handle_datagram(search_fd,rx);
        }
    }
}

int SSDP_Init(void)
{
    /* Call once from application init before concurrent use. */
    if (initialized) return 0;
    if (NeonRTOS_LockObjCreate(&state_mutex) != NeonRTOS_OK) return -1;
    /* Match W-Link driver convention: release newly created lock. */
    NeonRTOS_LockObjUnlock(&state_mutex);
    responses = mem_Malloc(sizeof(*responses) * SSDP_PENDING_MAX);
    if (!responses) {
        NeonRTOS_LockObjDelete(&state_mutex);
        return -1;
    }
    memset(responses, 0, sizeof(*responses) * SSDP_PENDING_MAX);
    initialized=true;
    if (NeonRTOS_TaskCreate(SSDP_Task,(signed const char*)"SSDP",SSDP_TASK_STACK_SIZE,
                            NULL,SSDP_TASK_PRIORITY,NULL)!=NeonRTOS_OK) {
        initialized=false;
        mem_Free(responses);
        responses = NULL;
        NeonRTOS_LockObjDelete(&state_mutex);
        return -1;
    }
    HTTPd_Register_CGI_URL_Callback("/SSDP",SSDP_CGI_Root,NULL);
    HTTPd_Register_CGI_URL_Callback(SSDP_DESCRIPTION_PATH,description_cgi,NULL);
    while (NeonRTOS_LockObjLock(&state_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK)
        NeonRTOS_Sleep(1);
    routes_registered=true;
    NeonRTOS_LockObjUnlock(&state_mutex);
    return 0;
}

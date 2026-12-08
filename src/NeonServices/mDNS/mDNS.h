/**
 * @file
 * MDNS responder
 */

 /*
 * Copyright (c) 2015 Verisure Innovation AB
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
 * SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
 * OF SUCH DAMAGE.
 *
 * This file is part of the lwIP TCP/IP stack.
 *
 * Author: Erik Ekman <erik@kryo.se>
 *
 */
#ifndef LWIP_HDR_MDNS_H
#define LWIP_HDR_MDNS_H

#include <stdbool.h>
#include "lwip/apps/mdns_opts.h"
#include "lwip/arch.h"

#ifdef __cplusplus
extern "C" {
#endif

enum mdns_sd_proto {
  DNSSD_PROTO_UDP = 0,
  DNSSD_PROTO_TCP = 1
};

#define MDNS_LABEL_MAXLEN  63

struct mdns_host;
struct mdns_service;

/* TXT callback runs in the mDNS task under its configuration lock.
 * Only call MDNS_AddServiceTxtItem from this callback. Keep userdata alive
 * until MDNS_DeInit returns successfully. Do not block or call other MDNS APIs.
 */
typedef void (*service_get_txt_fn_t)(struct mdns_service *service, void *txt_userdata);

/* Task/socket implementation. Call from ordinary NeonRTOS application tasks,
 * not from ISR or tcpip_thread. Initial configuration/startup must be serialized.
 * MDNS_Init starts a task; it may return before link/IP/socket is ready.
 * Services may be added immediately after a successful Init.
 * MDNS_IsReady indicates at least one joined, usable socket.
 * MDNS_DeInit requests stop and waits for task-owned socket/heap cleanup.
 * Lifecycle calls Init/DeInit must be serialized by the application.
 * Status values use lwIP err_t (0 = ERR_OK).
 */
int MDNS_Init(void);
int MDNS_DeInit(void);
bool MDNS_IsReady(void);

/* Host configuration persists across DeInit/Init. Defaults to lwIP hostname
 * or W-Link-<MAC>, with TTL 120 seconds. Active changes queue an announcement.
 */
int MDNS_SetHostName(const char *hostname);
int MDNS_SetHostTTL(u32_t dns_ttl);

int MDNS_AddService(const char *name, const char *service,
                    enum mdns_sd_proto proto, u16_t port, u32_t dns_ttl,
                    service_get_txt_fn_t txt_fn, void *txt_userdata);
int MDNS_AddServiceTxtItem(struct mdns_service *service, const char *txt, u8_t txt_len);

/* Queue an announcement; the task sends it after a socket becomes ready.
 * The task also detects DHCP/address/link changes automatically.
 */
void MDNS_Send_Notify(void);

#ifdef __cplusplus
}
#endif

#endif /* LWIP_HDR_MDNS_H */

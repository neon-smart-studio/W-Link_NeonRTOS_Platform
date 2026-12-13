/*
ESP8266 Simple Service Discovery
Copyright (c) 2015 Hristo Gochkov

Original (Arduino) version by Filippo Sallemi, July 23, 2014.
Can be found at: https://github.com/nomadnt/uHTTP_CLIENT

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
#include <stdlib.h>

#include "osi.h"

#include "wifi_conf.h"
#include "lwip/opt.h"
#include "lwip/ip_addr.h"
#include "lwip/udp.h"
#include "lwip/inet.h"
#include "lwip/igmp.h"
#include "lwip/sockets.h"
#include "lwip_netconf.h"

#include "device_type/device_inf.h"
#include "Memory/pgmspace.h"

#include "cJSON.h"
#include "WiFi/WiFi.h"
#include "HTTPc.h"

#ifdef HTTPC_USE_SSL
#include <polarssl/config.h>
#include <polarssl/memory.h>
#include <polarssl/ssl.h>
#endif //HTTPC_USE_SSL

#ifdef DEVICE_RTL8710AF
#define HTTP_CLIENT_TASK_STACK_SIZE    2*1024
#endif
#ifdef DEVICE_RTL8195AM
#define HTTP_CLIENT_TASK_STACK_SIZE    3*1024
#endif

#define HTTP_CLIENT_TASK_PRIORITY      3

#define max(a,b) ((a)>(b)?(a):(b))  /**< Find the maximum of 2 numbers. */

HTTP_Client_On_Connect_Server_CB HTTPc_On_Connect_Server_CallBack = NULL;
HTTP_Client_On_Disconnect_Server_CB HTTPc_On_Disconnect_Server_CallBack = NULL;
HTTP_Client_On_Server_Message_CB HTTPc_On_Server_Message_CallBack = NULL;

typedef struct HTTPc_Conn_Server_Session
{
	int conn_socket_id;
        bool connected_to_server;
	bool connection_timeout_flag;
        OsiMsgQ_t conn_sockaddr_QueueHandle;
        OsiSyncObj_t client_conn_SyncHandle;
        OsiSyncObj_t client_disconn_SyncHandle;
	struct sockaddr server_socket_addr;
}HTTPc_Conn_Server_Session;

SDRAM_ATTR HTTPc_Conn_Server_Session HTTPc_Connect_Server_Session;

uint16_t Size_Of_HTTP_Client_Conn_Server_Session_Obj(){return sizeof(HTTPc_Connect_Server_Session);}

bool HTTP_Client_Initialized = false;
OsiTaskHandle HTTP_Client_TaskHandle = NULL;
OsiSyncObj_t HTTP_Client_Stop_SyncHandle = NULL;
OsiSyncObj_t HTTP_Client_DeInit_SyncHandle = NULL;

void HTTP_Client_Register_OnConnectServerCallback(HTTP_Client_On_Connect_Server_CB cb)
{
    HTTPc_On_Connect_Server_CallBack = cb;
}

void HTTP_Client_Register_OnDisconnectServerCallback(HTTP_Client_On_Disconnect_Server_CB cb)
{
    HTTPc_On_Disconnect_Server_CallBack = cb;
}

void HTTP_Client_Register_OnServerMessageCallback(HTTP_Client_On_Server_Message_CB cb)
{
    HTTPc_On_Server_Message_CallBack = cb;
}

void HTTPc_DNS_Found(const char* hostname, ip_addr_t *ipaddr, void *arg)
{
    if (ipaddr != NULL) {
        /* Address resolved, send request */
        HTTP_Client_Connect_To_Server_ByIP(ipaddr);
    }
}

int HTTP_Client_Connect_To_Server_ByIP(ip_addr_t *ipaddr)
{
      if (ipaddr == NULL) {
            return -1;
      }
      
      if(ipaddr->addr == IPADDR_NONE ||
         ipaddr->addr == IPADDR_LOOPBACK ||
         ipaddr->addr == IPADDR_ANY ||
         ipaddr->addr == IPADDR_BROADCAST)
      {
            return -1;
      }
      //printf("HTTP_DNS_Found: Server address resolved --> connect\n");
      
      if(HTTPc_Connect_Server_Session.connected_to_server){return -1;}
      
      struct sockaddr_in conn_server;
      conn_server.sin_family = AF_INET;
      conn_server.sin_port = htons(HTTP_PORT);
      conn_server.sin_addr.s_addr = htonl(ipaddr->addr);
      
      osi_MsgQWrite(&HTTPc_Connect_Server_Session.conn_sockaddr_QueueHandle, (void*)(&conn_server), 0);
      
      if(osi_SyncObjWait(&HTTPc_Connect_Server_Session.client_conn_SyncHandle, HTTP_CLIENT_CONN_TIMEOUT)!=OSI_OK){return -1;}
      
      return 0;
}

int HTTP_Client_Connect_To_Server(const char* hostname)
{
      if(hostname==NULL){return -1;}
      
      if(HTTPc_Connect_Server_Session.connected_to_server){return -1;}
      
      ip_addr_t server_ip;
      if (dns_gethostbyname(hostname, &server_ip, HTTPc_DNS_Found, NULL) == ERR_INPROGRESS) {
            /* DNS request sent, wait for sntp_dns_found being called */
            //printf("HTTP Client: Waiting for server address to be resolved.\n");
            return -1;
      }
      
      return 0;
}

void HTTP_Client_Disconnect_From_Server()
{
      if(!HTTPc_Connect_Server_Session.connected_to_server){return;}
      
      printf("HTTP Client request Disconnect From Server\n");
      osi_SyncObjSignalFromISR(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
}

HTTPc_Conn_Server_Session* HTTP_Client_Get_Current_Server_Connection()
{
      if(!HTTPc_Connect_Server_Session.connected_to_server){return NULL;}
      
      return &HTTPc_Connect_Server_Session;
}

int HTTP_Client_Get_Server_Addr(HTTPc_Conn_Server_Session* session, ip_addr_t* server_ip)
{
      if(session==NULL || server_ip==NULL)
      {
              return -1;
      }
      
      if(session->conn_socket_id<0)
      {
              return -1;
      }
      
      struct sockaddr_in* server_sockaddr_in = (struct sockaddr_in*)&session->server_socket_addr;
      
      server_ip->addr = htonl(server_sockaddr_in->sin_addr.s_addr);
      
      return 0;
}

void HTTPc_Connection_Timeout_CB(OsiTimerHandle connection_timeout_timer_handle)
{
	osi_TimerStop(&connection_timeout_timer_handle);
        if(HTTPc_Connect_Server_Session.conn_socket_id>=0 && HTTPc_Connect_Server_Session.connected_to_server)
        {
              HTTPc_Connect_Server_Session.connection_timeout_flag = true;
        }
}

#ifdef HTTPC_USE_SSL
static int HTTPS_Client_Random(void *p_rng, unsigned char *output, size_t output_len)
{
	rtw_get_random_bytes(output, output_len);
	return 0;
}

int HTTPS_Client_Recv(void* socket_fd, unsigned char* dat, size_t len)
{
        return recv(*(int*)socket_fd, dat, len, 0);
}

int HTTPS_Client_Send(void* socket_fd, const unsigned char* dat, size_t len)
{
        return send(*(int*)socket_fd, dat, len, 0);
}

#endif //HTTPC_USE_SSL

void HTTP_Client_Task(void* param)
{
      int ret;
      bool disconnected_from_server;
      HTTPc_Connect_Server_Session.connected_to_server = false;
      HTTPc_Connect_Server_Session.connection_timeout_flag = false;
      HTTPc_Connect_Server_Session.conn_socket_id = -1;
      int recvBlockTime = 1000;
      
#ifdef HTTPC_USE_SSL
      ssl_context httpc_ssl;
      memset(&httpc_ssl, 0, sizeof(ssl_context));
#endif //HTTPC_USE_SSL
      
      while(osi_SyncObjWait(&HTTP_Client_Stop_SyncHandle, 0)!=OSI_OK)
      {
          if(HTTPc_Connect_Server_Session.conn_socket_id<0)
          {
                HTTPc_Connect_Server_Session.connected_to_server = false;
                HTTPc_Connect_Server_Session.connection_timeout_flag = false;
                
                osi_SyncObjClear(&HTTPc_Connect_Server_Session.client_conn_SyncHandle);
                
                HTTPc_Connect_Server_Session.conn_socket_id = socket(AF_INET, SOCK_STREAM, 0);
                if (HTTPc_Connect_Server_Session.conn_socket_id < 0)
                {
                        osi_Sleep(500);
                        continue;
                }
                
                int enable = 1;
                int keepIdle = 20; //60s
                int keepInterval = 5; //5s
                int keepCount = 3; //retry times
                
                ret = setsockopt(HTTPc_Connect_Server_Session.conn_socket_id, SOL_SOCKET, SO_RCVTIMEO, &recvBlockTime, sizeof(recvBlockTime));
                if (ret < 0) {
                        close(HTTPc_Connect_Server_Session.conn_socket_id);
                        HTTPc_Connect_Server_Session.conn_socket_id = -1;
                        osi_Sleep(500);
                        continue;
                }
                
                ret = setsockopt(HTTPc_Connect_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_NODELAY, (void *)&enable, sizeof(enable));
                if (ret < 0) {
                        close(HTTPc_Connect_Server_Session.conn_socket_id);
                        HTTPc_Connect_Server_Session.conn_socket_id = -1;
                        osi_Sleep(500);
                        continue;
                }
                
                ret = setsockopt(HTTPc_Connect_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_KEEPIDLE, (void*)&keepIdle, sizeof(keepIdle));
                if (ret < 0) {
                        close(HTTPc_Connect_Server_Session.conn_socket_id);
                        HTTPc_Connect_Server_Session.conn_socket_id = -1;
                        osi_Sleep(500);
                        continue;
                }
                
                ret = setsockopt(HTTPc_Connect_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_KEEPINTVL, (void *)&keepInterval, sizeof(keepInterval));
                if (ret < 0) {
                        close(HTTPc_Connect_Server_Session.conn_socket_id);
                        HTTPc_Connect_Server_Session.conn_socket_id = -1;
                        osi_Sleep(500);
                        continue;
                }
                
                ret = setsockopt(HTTPc_Connect_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_KEEPCNT, (void *)&keepCount, sizeof(keepCount));
                if (ret < 0) {
                        close(HTTPc_Connect_Server_Session.conn_socket_id);
                        HTTPc_Connect_Server_Session.conn_socket_id = -1;
                        osi_Sleep(500);
                        continue;
                }
                
                printf("HTTP Client Socket ID:%d\n", HTTPc_Connect_Server_Session.conn_socket_id);
          }
          
          if (osi_MsgQRead(&HTTPc_Connect_Server_Session.conn_sockaddr_QueueHandle, &HTTPc_Connect_Server_Session.server_socket_addr, 500)==OSI_OK)
          {
              struct sockaddr_in* server_socket_addr_in = (struct sockaddr_in*)&HTTPc_Connect_Server_Session.server_socket_addr;
              printf("HTTP Client Conn Server IP: %d.%d.%d.%d:%d\n", (server_socket_addr_in->sin_addr.s_addr)>>24, ((server_socket_addr_in->sin_addr.s_addr)>>16)&0xFF, ((server_socket_addr_in->sin_addr.s_addr)>>8)&0xFF, (server_socket_addr_in->sin_addr.s_addr)&0xFF, server_socket_addr_in->sin_port);
              
              disconnected_from_server = false;
              HTTPc_Connect_Server_Session.connection_timeout_flag = false;
              while(!disconnected_from_server)
              {
                    ret = connect(HTTPc_Connect_Server_Session.conn_socket_id, (const struct sockaddr *)(&HTTPc_Connect_Server_Session.server_socket_addr), sizeof(HTTPc_Connect_Server_Session.server_socket_addr));
                    if (ret < 0)
                    {
                            HTTPc_Connect_Server_Session.connected_to_server = false;
                            close(HTTPc_Connect_Server_Session.conn_socket_id);
                            HTTPc_Connect_Server_Session.conn_socket_id = -1;
                            break;
                    }
                    
#ifdef HTTPC_USE_SSL
                    if((ret = ssl_init(&httpc_ssl)) != 0) {
                            ssl_free(&httpc_ssl);
                            HTTPc_Connect_Server_Session.connected_to_server = false;
                            close(HTTPc_Connect_Server_Session.conn_socket_id);
                            HTTPc_Connect_Server_Session.conn_socket_id = -1;
                            break;
                    }
                    
                    ssl_set_endpoint(&httpc_ssl, SSL_IS_CLIENT);
                    ssl_set_authmode(&httpc_ssl, SSL_VERIFY_NONE);
                    ssl_set_rng(&httpc_ssl, HTTPS_Client_Random, NULL);
                    ssl_set_bio(&httpc_ssl, HTTPS_Client_Recv, &HTTPc_Connect_Server_Session.conn_socket_id, HTTPS_Client_Send, &HTTPc_Connect_Server_Session.conn_socket_id);

                    if((ret = ssl_handshake(&httpc_ssl)) != 0) {
                            ssl_free(&httpc_ssl);
                            HTTPc_Connect_Server_Session.connected_to_server = false;
                            close(HTTPc_Connect_Server_Session.conn_socket_id);
                            HTTPc_Connect_Server_Session.conn_socket_id = -1;
                            break;
                    }
#endif //HTTPC_USE_SSL
                    
                    HTTPc_Connect_Server_Session.connected_to_server = true;
                    osi_SyncObjSignal(&HTTPc_Connect_Server_Session.client_conn_SyncHandle);
                    
                    osi_SyncObjClear(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
                    
                    if(HTTPc_On_Connect_Server_CallBack!=NULL)
                    {
                          HTTPc_On_Connect_Server_CallBack(&HTTPc_Connect_Server_Session);
                    }
                    
                    while(!disconnected_from_server)
                    {
                            if(HTTPc_Connect_Server_Session.connection_timeout_flag)
                            {
                                    disconnected_from_server = true;
                                    break;
                            }
                            
                            uint8_t* telnetc_dat_buf = mem_Malloc(HTTP_CLIENT_DAT_BUF_SIZE);
                            if (telnetc_dat_buf == NULL)
                            {
                                    osi_Sleep(1000);
                                    continue;
                            }
                            memset(telnetc_dat_buf, 0, HTTP_CLIENT_DAT_BUF_SIZE);
                            
                            uint16_t recv_len = 0;
                            do{
#ifdef HTTPC_USE_SSL
                                  ret = ssl_read(&httpc_ssl, &telnetc_dat_buf[recv_len], 1);
#else //HTTPC_USE_SSL
                                  ret = recv(HTTPc_Connect_Server_Session.conn_socket_id, &telnetc_dat_buf[recv_len], 1, 0);
#endif //HTTPC_USE_SSL
                  
                                  if (ret <= 0)
                                  {
                                          break;
                                  }
                                  
                                  recv_len+=ret;
                            }
                            while((uint8_t*)strstr((char*)telnetc_dat_buf, "\r\n")==NULL && recv_len<HTTP_CLIENT_DAT_BUF_SIZE);
                            
                            if(recv_len>0)
                            {
                                  if(HTTPc_On_Server_Message_CallBack!=NULL)
                                  {
                                        HTTPc_On_Server_Message_CallBack(&HTTPc_Connect_Server_Session, telnetc_dat_buf, recv_len);
                                  }
                            }
                            
                            mem_Free(telnetc_dat_buf);
                            
                            if(osi_SyncObjWait(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle, 0)==OSI_OK)
                            {
                                  printf("HTTP Client do Disconnect From Server\n");
                                  disconnected_from_server = true;
                            }
                    }
                    
                    if(disconnected_from_server)
                    {
                          HTTPc_Connect_Server_Session.connection_timeout_flag = false;
                          HTTPc_Connect_Server_Session.connected_to_server = false;
                          
                          osi_SyncObjClear(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
                          
                          close(HTTPc_Connect_Server_Session.conn_socket_id);
                          
                          if(HTTPc_On_Disconnect_Server_CallBack!=NULL)
                          {
                                HTTPc_On_Disconnect_Server_CallBack(&HTTPc_Connect_Server_Session);
                          }
                          
                          HTTPc_Connect_Server_Session.conn_socket_id = -1;
                    }
              }
          }
      }
      
      if(HTTPc_Connect_Server_Session.conn_socket_id>=0)
      {
            close(HTTPc_Connect_Server_Session.conn_socket_id);
            HTTPc_Connect_Server_Session.conn_socket_id = -1;
      }
      
      if(HTTPc_Connect_Server_Session.client_disconn_SyncHandle!=NULL)
      {
            osi_SyncObjDelete(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
      }
      
      if(HTTPc_Connect_Server_Session.conn_sockaddr_QueueHandle!=NULL)
      {
            osi_MsgQDelete(&HTTPc_Connect_Server_Session.conn_sockaddr_QueueHandle);
      }
      
      if(HTTP_Client_Stop_SyncHandle!=NULL)
      {
            osi_SyncObjDelete(&HTTP_Client_Stop_SyncHandle);
            HTTP_Client_Stop_SyncHandle = NULL;
      }
      
      if(HTTP_Client_DeInit_SyncHandle!=NULL)
      {
            osi_SyncObjSignal(&HTTP_Client_DeInit_SyncHandle);
      }
      
      HTTP_Client_TaskHandle = NULL;
      
      OsiTaskHandle self = NULL;
      osi_TaskDelete(&self);
}

int HTTP_Client_Init()
{
    if(HTTP_Client_Initialized){return 0;}
    
    HTTP_Client_Initialized = true;
    
    HTTPc_Connect_Server_Session.conn_socket_id = -1;
    HTTPc_Connect_Server_Session.connected_to_server = false;
    
    if(HTTP_Client_DeInit_SyncHandle==NULL)
    {
          osi_SyncObjCreate(&HTTP_Client_DeInit_SyncHandle); // initialize sync to 0 - binary semaphore
          if (HTTP_Client_DeInit_SyncHandle == NULL)
          {
                  HTTP_Client_Initialized = false;
                  return -1;
          }
          osi_SyncObjClear(&HTTP_Client_DeInit_SyncHandle);
    }
    else
    {
          if(osi_SyncObjWait(&HTTP_Client_DeInit_SyncHandle, 5000)!=OSI_OK)
          {
                if(HTTP_Client_TaskHandle!=NULL)
                {
                      osi_TaskDelete(&HTTP_Client_TaskHandle);
                      HTTP_Client_TaskHandle = NULL;
                }
          }
    }
    
    osi_SyncObjCreate(&HTTP_Client_Stop_SyncHandle); // initialize sync to 0 - binary semaphore
    if (HTTP_Client_Stop_SyncHandle == NULL)
    {
            HTTP_Client_Initialized = false;
            return -1;
    }
    osi_SyncObjClear(&HTTP_Client_Stop_SyncHandle);
    
    osi_SyncObjCreate(&HTTPc_Connect_Server_Session.client_conn_SyncHandle); // initialize sync to 0 - binary semaphore
    if (HTTPc_Connect_Server_Session.client_conn_SyncHandle == NULL)
    {
            osi_SyncObjDelete(&HTTP_Client_Stop_SyncHandle);
            HTTP_Client_Stop_SyncHandle = NULL;
            HTTP_Client_Initialized = false;
            return -1;
    }
    osi_SyncObjClear(&HTTPc_Connect_Server_Session.client_conn_SyncHandle);
    
    osi_SyncObjCreate(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle); // initialize sync to 0 - binary semaphore
    if (HTTPc_Connect_Server_Session.client_disconn_SyncHandle == NULL)
    {
            osi_SyncObjDelete(&HTTP_Client_Stop_SyncHandle);
            osi_SyncObjDelete(&HTTPc_Connect_Server_Session.client_conn_SyncHandle);
            HTTP_Client_Stop_SyncHandle = NULL;
            HTTP_Client_Initialized = false;
            return -1;
    }
    osi_SyncObjClear(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
    
    if(osi_MsgQCreate(&HTTPc_Connect_Server_Session.conn_sockaddr_QueueHandle, "telnet conn queue", sizeof(struct sockaddr), 1)!=OSI_OK)
    {
            osi_SyncObjDelete(&HTTP_Client_Stop_SyncHandle);
            HTTP_Client_Stop_SyncHandle = NULL;
            osi_SyncObjDelete(&HTTPc_Connect_Server_Session.client_conn_SyncHandle);
            osi_SyncObjDelete(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
            HTTP_Client_Initialized = false;
            return -1;
    }
    
    if(osi_TaskCreate(HTTP_Client_Task, (signed const char *)"HTTP Client", HTTP_CLIENT_TASK_STACK_SIZE, NULL, HTTP_CLIENT_TASK_PRIORITY, &HTTP_Client_TaskHandle)!=OSI_OK)
    {
            osi_SyncObjDelete(&HTTP_Client_Stop_SyncHandle);
            HTTP_Client_Stop_SyncHandle = NULL;
            osi_SyncObjDelete(&HTTPc_Connect_Server_Session.client_conn_SyncHandle);
            osi_SyncObjDelete(&HTTPc_Connect_Server_Session.client_disconn_SyncHandle);
            osi_MsgQDelete((void*)&HTTPc_Connect_Server_Session.conn_sockaddr_QueueHandle);
            HTTP_Client_Initialized = false;
            return -1;
    }
    return 0;
}

int HTTP_Client_DeInit()
{
    if(!HTTP_Client_Initialized){return 0;}
    
    HTTP_Client_Initialized = false;
    
    if(HTTP_Client_Stop_SyncHandle!=NULL)
    {
          osi_SyncObjSignalFromISR(&HTTP_Client_Stop_SyncHandle);
    }
    
    return 0;
}

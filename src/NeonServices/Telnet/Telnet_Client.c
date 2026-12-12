
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "lwip/opt.h"
#include "lwip/ip_addr.h"
#include "lwip/udp.h"
#include "lwip/inet.h"
#include "lwip/igmp.h"
#include "lwip/sockets.h"

#include "Utils/cJSON/cJSON.h"

#include "Telnet_Def.h"

#include "Telnet_Client.h"

#include "NeonRTOS.h"

#define TELNET_TASK_STACK_SIZE    2*1024

#define TELNET_TASK_PRIORITY      3

#define max(a,b) ((a)>(b)?(a):(b))  /**< Find the maximum of 2 numbers. */

Telnet_Client_On_Connect_Server_CB Telnetc_On_Connect_Server_CallBack = NULL;
Telnet_Client_On_Disconnect_Server_CB Telnetc_On_Disconnect_Server_CallBack = NULL;
Telnet_Client_On_Server_Message_CB Telnetc_On_Server_Message_CallBack = NULL;

typedef struct Telnetc_Server_Session
{
	int conn_socket_id;
        bool connected_to_server;
	bool connection_timeout_flag;
	NeonRTOS_TimerHandle ping_server_interval_timer;
	NeonRTOS_TimerHandle ping_server_timeout_timer;
        NeonRTOS_MsgQ_t conn_sockaddr_QueueHandle;
        NeonRTOS_SyncObj_t client_conn_SyncHandle;
        NeonRTOS_SyncObj_t client_disconn_SyncHandle;
	struct sockaddr server_socket_addr;
}Telnetc_Server_Session;

Telnetc_Server_Session Telnetc_Conn_Server_Session;

uint16_t Size_Of_Telnet_Client_Conn_Server_Session_Obj(){return sizeof(Telnetc_Server_Session);}

void Telnet_Client_Register_OnConnectServerCallback(Telnet_Client_On_Connect_Server_CB cb)
{
    Telnetc_On_Connect_Server_CallBack = cb;
}

void Telnet_Client_Register_OnDisconnectServerCallback(Telnet_Client_On_Disconnect_Server_CB cb)
{
    Telnetc_On_Disconnect_Server_CallBack = cb;
}

void Telnet_Client_Register_OnServerMessageCallback(Telnet_Client_On_Server_Message_CB cb)
{
    Telnetc_On_Server_Message_CallBack = cb;
}

void Telnetc_DNS_Found(const char* hostname, ip_addr_t *ipaddr, void *arg)
{
    if (ipaddr != NULL) {
        /* Address resolved, send request */
        Telnet_Client_Connect_To_Server_ByIP(ipaddr);
    }
}

int Telnet_Client_Connect_To_Server_ByIP(ip_addr_t *ipaddr)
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
      //printf("Telnet_DNS_Found: Server address resolved --> connect\n");
      
      if(Telnetc_Conn_Server_Session.connected_to_server){return -1;}
      
      struct sockaddr_in conn_server;
      conn_server.sin_family = AF_INET;
      conn_server.sin_port = htons(TELNET_PORT);
      conn_server.sin_addr.s_addr = htonl(ipaddr->addr);
      
      NeonRTOS_MsgQWrite(&Telnetc_Conn_Server_Session.conn_sockaddr_QueueHandle, (void*)(&conn_server), 0);
      
      if(NeonRTOS_SyncObjWait(&Telnetc_Conn_Server_Session.client_conn_SyncHandle, TELNET_CLIENT_CONN_TIMEOUT)!=NeonRTOS_OK){return -1;}
      
      return 0;
}

int Telnet_Client_Connect_To_Server(const char* hostname)
{
      if(hostname==NULL){return -1;}
      
      if(Telnetc_Conn_Server_Session.connected_to_server){return -1;}
      
      ip_addr_t server_ip;
      if (dns_gethostbyname(hostname, &server_ip, Telnetc_DNS_Found, NULL) == ERR_INPROGRESS) {
            /* DNS request sent, wait for sntp_dns_found being called */
            //printf("Telnet Client: Waiting for server address to be resolved.\n");
            return -1;
      }
      
      return 0;
}

void Telnet_Client_Disconnect_From_Server()
{
      if(!Telnetc_Conn_Server_Session.connected_to_server){return;}
      
      Telnet_Client_Send_Msg(&Telnetc_Conn_Server_Session, (uint8_t*)Telnet_Exit_Command, strlen(Telnet_Exit_Command), true);
      
      //printf("Telnet Client request Disconnect From Server\n");
      NeonRTOS_SyncObjSignalFromISR(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
}

Telnetc_Server_Session* Telnet_Client_Get_Current_Server_Connection()
{
      if(!Telnetc_Conn_Server_Session.connected_to_server){return NULL;}
      
      return &Telnetc_Conn_Server_Session;
}

int Telnet_Client_Get_Server_Addr(Telnetc_Server_Session* session, ip_addr_t* server_ip)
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

void Telnet_Client_Send_Msg(Telnetc_Server_Session* conn_client, uint8_t* dat, uint16_t len, bool send_new_line)
{
    if(dat==NULL || len==0){return;}
    
    if(conn_client->conn_socket_id<0){return;}
    
    if(!conn_client->connected_to_server){return;}
    
    send(conn_client->conn_socket_id, dat, len, 0);
    
    if(send_new_line)
    {
      send(conn_client->conn_socket_id, "\r\n", strlen("\r\n"), 0);
    }
}

void Telnet_Client_Send_JSON_Msg(Telnetc_Server_Session* conn_client, cJSON* dat, bool need_delete_json) 
{
      if (dat == NULL){return;}
      
      char* json_str = cJSON_Print(dat);
      
      cJSON_Minify(json_str);
      
      if (need_delete_json == true)
      {
            cJSON_Delete(dat);
      }
      
      Telnet_Client_Send_Msg(conn_client, (uint8_t*)json_str, strlen(json_str), true);
      
      mem_Free(json_str);
}

void Telnetc_Ping_Server_Interval_CB(NeonRTOS_TimerHandle ping_server_interval_timer_handle)
{
	NeonRTOS_TimerStop(&ping_server_interval_timer_handle);
        
      Telnet_Client_Send_Msg(&Telnetc_Conn_Server_Session, (uint8_t*)Telnet_Ping_Command, strlen(Telnet_Ping_Command), true);
        
	NeonRTOS_TimerReStart(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
        
	NeonRTOS_TimerReStart(&ping_server_interval_timer_handle);
}

void Telnetc_Ping_Server_Timeout_CB(NeonRTOS_TimerHandle ping_server_timeout_timer_handle)
{
	NeonRTOS_TimerStop(&ping_server_timeout_timer_handle);
        
      Telnetc_Conn_Server_Session.connection_timeout_flag = true;
}

void Telnet_Client_Task(void* param)
{
      int ret;
      bool disconnected_from_server;
      Telnetc_Conn_Server_Session.connected_to_server = false;
      Telnetc_Conn_Server_Session.connection_timeout_flag = false;
      Telnetc_Conn_Server_Session.conn_socket_id = -1;
      
      int socket_errno;
      const uint32_t socket_errno_optlen = sizeof(socket_errno);
      
      int recvBlockTime = TELNETC_RECV_BLOCK_INTERVAL;

      while(1)
      {
            if(Telnetc_Conn_Server_Session.conn_socket_id<0)
            {
                  Telnetc_Conn_Server_Session.connected_to_server = false;
                  Telnetc_Conn_Server_Session.connection_timeout_flag = false;
                  
                  NeonRTOS_SyncObjClear(&Telnetc_Conn_Server_Session.client_conn_SyncHandle);
                  
                  Telnetc_Conn_Server_Session.conn_socket_id = socket(AF_INET, SOCK_STREAM, 0);
                  if (Telnetc_Conn_Server_Session.conn_socket_id < 0)
                  {
                        NeonRTOS_Sleep(500);
                        continue;
                  }
                
                  int enable = 1;
                  int keepIdle = 20; //60s
                  int keepInterval = 5; //5s
                  int keepCount = 3; //retry times
                
                  ret = setsockopt(Telnetc_Conn_Server_Session.conn_socket_id, SOL_SOCKET, SO_RCVTIMEO, &recvBlockTime, sizeof(recvBlockTime));
                  if (ret < 0)
                  {
                        close(Telnetc_Conn_Server_Session.conn_socket_id);
                        Telnetc_Conn_Server_Session.conn_socket_id = -1;
                        NeonRTOS_Sleep(500);
                        continue;
                  }
                
                  ret = setsockopt(Telnetc_Conn_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_NODELAY, (void *)&enable, sizeof(enable));
                  if (ret < 0){
                        close(Telnetc_Conn_Server_Session.conn_socket_id);
                        Telnetc_Conn_Server_Session.conn_socket_id = -1;
                        NeonRTOS_Sleep(500);
                        continue;
                  }
                
                  ret = setsockopt(Telnetc_Conn_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_KEEPIDLE, (void*)&keepIdle, sizeof(keepIdle));
                  if (ret < 0)
                  {
                        close(Telnetc_Conn_Server_Session.conn_socket_id);
                        Telnetc_Conn_Server_Session.conn_socket_id = -1;
                        NeonRTOS_Sleep(500);
                        continue;
                  }
                
                  ret = setsockopt(Telnetc_Conn_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_KEEPINTVL, (void *)&keepInterval, sizeof(keepInterval));
                  if (ret < 0)
                  {
                        close(Telnetc_Conn_Server_Session.conn_socket_id);
                        Telnetc_Conn_Server_Session.conn_socket_id = -1;
                        NeonRTOS_Sleep(500);
                        continue;
                  }
                  
                  ret = setsockopt(Telnetc_Conn_Server_Session.conn_socket_id, IPPROTO_TCP, TCP_KEEPCNT, (void *)&keepCount, sizeof(keepCount));
                  if (ret < 0)
                  {
                        close(Telnetc_Conn_Server_Session.conn_socket_id);
                        Telnetc_Conn_Server_Session.conn_socket_id = -1;
                        NeonRTOS_Sleep(500);
                        continue;
                  }
            }
            
            if (NeonRTOS_MsgQRead(&Telnetc_Conn_Server_Session.conn_sockaddr_QueueHandle, &Telnetc_Conn_Server_Session.server_socket_addr, 500)==NeonRTOS_OK)
            {
                  struct sockaddr_in* server_socket_addr_in = (struct sockaddr_in*)&Telnetc_Conn_Server_Session.server_socket_addr;
                  //printf("Telnet Client Conn Server IP: %d.%d.%d.%d:%d\n", (server_socket_addr_in->sin_addr.s_addr)&0xFF, ((server_socket_addr_in->sin_addr.s_addr)>>8)&0xFF, ((server_socket_addr_in->sin_addr.s_addr)>>16)&0xFF, (server_socket_addr_in->sin_addr.s_addr)>>24, server_socket_addr_in->sin_port);
                  
                  disconnected_from_server = false;
                  Telnetc_Conn_Server_Session.connection_timeout_flag = false;

                  while(!disconnected_from_server)
                  {
                        ret = connect(Telnetc_Conn_Server_Session.conn_socket_id, (const struct sockaddr *)(&Telnetc_Conn_Server_Session.server_socket_addr), sizeof(Telnetc_Conn_Server_Session.server_socket_addr));
                        if (ret < 0)
                        {
                              Telnetc_Conn_Server_Session.connected_to_server = false;
                              close(Telnetc_Conn_Server_Session.conn_socket_id);
                              Telnetc_Conn_Server_Session.conn_socket_id = -1;
                              break;
                        }

                        Telnetc_Conn_Server_Session.connected_to_server = true;
                        NeonRTOS_SyncObjSignal(&Telnetc_Conn_Server_Session.client_conn_SyncHandle);
                        
                        NeonRTOS_SyncObjClear(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
                        
                        if(Telnetc_On_Connect_Server_CallBack!=NULL)
                        {
                              Telnetc_On_Connect_Server_CallBack(&Telnetc_Conn_Server_Session);
                        }
                        
                        NeonRTOS_TimerReStart(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
                        
                        while(!disconnected_from_server)
                        {
                              if(Telnetc_Conn_Server_Session.connection_timeout_flag)
                              {
                                    disconnected_from_server = true;
                                    break;
                              }
                              
                              uint8_t* telnetc_dat_buf = mem_Malloc(TELNET_CLIENT_DAT_BUF_SIZE);
                              if (telnetc_dat_buf == NULL)
                              {
                                    NeonRTOS_Sleep(1000);
                                    continue;
                              }
                              memset(telnetc_dat_buf, 0, TELNET_CLIENT_DAT_BUF_SIZE);
                              
                              uint16_t recv_len = 0;
                              do{
                                    ret = recv(Telnetc_Conn_Server_Session.conn_socket_id, &telnetc_dat_buf[recv_len], 1, 0);
                        
                                    if (ret <= 0)
                                    {
                                          ret = getsockopt(Telnetc_Conn_Server_Session.conn_socket_id, SOL_SOCKET, SO_ERROR, &socket_errno, &socket_errno_optlen);
                                          if(ret<0)
                                          {
                                                disconnected_from_server = true;
                                          }
                                          
                                          if(socket_errno == EAGAIN)
                                          {
                                                continue;
                                          }
                                          
                                          disconnected_from_server = true;

                                          break;
                                    }
                                    
                                    recv_len+=ret;
                              }
                              while((uint8_t*)strstr((char*)telnetc_dat_buf, "\r\n")==NULL && recv_len<TELNET_CLIENT_DAT_BUF_SIZE);
                              
                              if(recv_len>0)
                              {
                                    //found exit command
                                    if(strncmp((const char*)telnetc_dat_buf, Telnet_Exit_Command, strlen(Telnet_Exit_Command))==0)
                                    {
                                          uint8_t* exit_cmd_new_line_ptr = telnetc_dat_buf+strlen(Telnet_Exit_Command);
                                          if(strncmp((const char*)exit_cmd_new_line_ptr, "\r\n", strlen("\r\n"))==0)
                                          {
                                                disconnected_from_server = true;
                                          }
                                    }
                                    //found exit command
                                    else if(strncmp((const char*)telnetc_dat_buf, Telnet_Pong_Command, strlen(Telnet_Pong_Command))==0)
                                    {
                                          uint8_t* exit_cmd_new_line_ptr = telnetc_dat_buf+strlen(Telnet_Pong_Command);
                                          if(strncmp((const char*)exit_cmd_new_line_ptr, "\r\n", strlen("\r\n"))==0)
                                          {
                                                NeonRTOS_TimerStop(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
                                          }
                                    }
                                    else{
                                          if(Telnetc_On_Server_Message_CallBack!=NULL)
                                          {
                                                Telnetc_On_Server_Message_CallBack(&Telnetc_Conn_Server_Session, telnetc_dat_buf, recv_len);
                                          }
                                    }
                              }
                              
                              mem_Free(telnetc_dat_buf);
                              
                              if(NeonRTOS_SyncObjWait(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle, 0)==NeonRTOS_OK)
                              {
                                    //printf("Telnet Client do Disconnect From Server\n");
                                    disconnected_from_server = true;
                              }
                              //printf("Telnet Client Task OnLine\n");
                        }
                        
                        NeonRTOS_TimerStop(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
                        
                        if(disconnected_from_server)
                        {
                              Telnetc_Conn_Server_Session.connection_timeout_flag = false;
                              Telnetc_Conn_Server_Session.connected_to_server = false;
                              
                              NeonRTOS_SyncObjClear(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
                              
                              close(Telnetc_Conn_Server_Session.conn_socket_id);
                              
                              if(Telnetc_On_Disconnect_Server_CallBack!=NULL)
                              {
                                    Telnetc_On_Disconnect_Server_CallBack(&Telnetc_Conn_Server_Session);
                              }
                              
                              Telnetc_Conn_Server_Session.conn_socket_id = -1;
                        }
                  }
            }
      }
      
      if(Telnetc_Conn_Server_Session.conn_socket_id>=0)
      {
            close(Telnetc_Conn_Server_Session.conn_socket_id);
            Telnetc_Conn_Server_Session.conn_socket_id = -1;
      }
      
      if(Telnetc_Conn_Server_Session.client_disconn_SyncHandle!=NULL)
      {
            NeonRTOS_SyncObjDelete(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
      }
      
      if(Telnetc_Conn_Server_Session.conn_sockaddr_QueueHandle!=NULL)
      {
            NeonRTOS_MsgQDelete(&Telnetc_Conn_Server_Session.conn_sockaddr_QueueHandle);
      }
      
      NeonRTOS_TaskDelete(NULL);
}

int Telnet_Client_Init()
{
      Telnetc_Conn_Server_Session.conn_socket_id = -1;
      Telnetc_Conn_Server_Session.connected_to_server = false;
      
      if(NeonRTOS_TimerCreate(&Telnetc_Conn_Server_Session.ping_server_interval_timer, "Ping Server Interval", TELNET_CLIENT_PING_SERVER_INTERVAL, 1, 0, Telnetc_Ping_Server_Interval_CB)!=NeonRTOS_OK)
      {
            return -1;
      }
      NeonRTOS_TimerStop(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
      
      if(NeonRTOS_TimerCreate(&Telnetc_Conn_Server_Session.ping_server_timeout_timer, "Ping Server Timeoot", TELNET_CLIENT_PING_SERVER_TIMEOUT, 1, 1, Telnetc_Ping_Server_Timeout_CB)!=NeonRTOS_OK)
      {
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
            return -1;
      }
      NeonRTOS_TimerStop(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
      
      NeonRTOS_SyncObjCreate(&Telnetc_Conn_Server_Session.client_conn_SyncHandle); // initialize sync to 0 - binary semaphore
      if (Telnetc_Conn_Server_Session.client_conn_SyncHandle == NULL)
      {
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
            return -1;
      }
      NeonRTOS_SyncObjClear(&Telnetc_Conn_Server_Session.client_conn_SyncHandle);
      
      NeonRTOS_SyncObjCreate(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle); // initialize sync to 0 - binary semaphore
      if (Telnetc_Conn_Server_Session.client_disconn_SyncHandle == NULL)
      {
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
            NeonRTOS_SyncObjDelete(&Telnetc_Conn_Server_Session.client_conn_SyncHandle);
            return -1;
      }
      NeonRTOS_SyncObjClear(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
      
      if(NeonRTOS_MsgQCreate(&Telnetc_Conn_Server_Session.conn_sockaddr_QueueHandle, "telnet conn queue", sizeof(struct sockaddr), 1)!=NeonRTOS_OK)
      {
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
            NeonRTOS_SyncObjDelete(&Telnetc_Conn_Server_Session.client_conn_SyncHandle);
            NeonRTOS_SyncObjDelete(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
            return -1;
      }
    
      if(NeonRTOS_TaskCreate(Telnet_Client_Task, (signed const char *)"Telnet Client", TELNET_TASK_STACK_SIZE, NULL, TELNET_TASK_PRIORITY, NULL)!=NeonRTOS_OK)
      {
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_interval_timer);
            NeonRTOS_TimerDelete(&Telnetc_Conn_Server_Session.ping_server_timeout_timer);
            NeonRTOS_SyncObjDelete(&Telnetc_Conn_Server_Session.client_conn_SyncHandle);
            NeonRTOS_SyncObjDelete(&Telnetc_Conn_Server_Session.client_disconn_SyncHandle);
            NeonRTOS_MsgQDelete((void*)&Telnetc_Conn_Server_Session.conn_sockaddr_QueueHandle);
            return -1;
      }
      return 0;
}

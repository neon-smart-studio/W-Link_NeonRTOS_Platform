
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

#include "Telnetd.h"

#include "NeonRTOS.h"

#define TELNETD_TASK_STACK_SIZE    2*1024

#define TELNETD_TASK_PRIORITY      3

#define max(a,b) ((a)>(b)?(a):(b))  /**< Find the maximum of 2 numbers. */

Telnetd_On_Client_Message_CB Telnetd_On_Client_Message_CallBack = NULL;

typedef struct Telnetd_Client_Connection
{
	int socket_id;
	struct sockaddr client_socket_addr;
	bool connection_destruct_flag;
	NeonRTOS_TimerHandle connection_timeout_timer;
	bool log_print_terminal;
}Telnetd_Client_Connection;

Telnetd_Client_Connection* Telnetd_Client_List[TELNETD_MAX_CLIENTS];

int Telnetd_Socket = -1;

static void Telnetd_Connection_Timeout_CB(NeonRTOS_TimerHandle connection_timeout_timer_handle)
{
      uint32_t TimerID;

      if (NeonRTOS_GetTimerID(&connection_timeout_timer_handle, &TimerID) != NeonRTOS_OK)
      {
            return;
      }

      if (TimerID >= TELNETD_MAX_CLIENTS)
      {
            return;
      }

      Telnetd_Client_Connection *client = Telnetd_Client_List[TimerID];
      if (client == NULL)
      {
            return;
      }
    
      NeonRTOS_TimerStop(&connection_timeout_timer_handle);
      client->connection_destruct_flag = true;
}

static void Telnetd_Restore_Variables(uint8_t client_index)
{
      Telnetd_Client_Connection *c = Telnetd_Client_List[client_index];

	c->socket_id = -1;
	c->connection_destruct_flag = false;
	c->log_print_terminal = false;
      c->connection_timeout_timer = NULL;

      memset(&c->client_socket_addr, 0, sizeof(struct sockaddr));
}

static void Telnetd_Release_Client(uint8_t client_index)
{
      if (client_index >= TELNETD_MAX_CLIENTS)
      {
            return;
      }

      Telnetd_Client_Connection *client = Telnetd_Client_List[client_index];
      if (client == NULL)
      {
            return;
      }

      if (client->connection_timeout_timer != NULL)
      {
            NeonRTOS_TimerStop(&client->connection_timeout_timer);
            NeonRTOS_TimerDelete(&client->connection_timeout_timer);
            client->connection_timeout_timer = NULL;
      }

      /* Default linger behavior flushes queued data and terminates
      * with FIN. shutdown(SHUT_RDWR) plus linger=0 caused RST. */
      close(client->socket_id);
      client->socket_id = -1;

      mem_Free(Telnetd_Client_List[client_index]);
      Telnetd_Client_List[client_index] = NULL;
}

static uint8_t GetNumOfTelnetdClient()
{
	uint8_t current_telnet_client = 0;
	for (uint8_t i = 0;i < TELNETD_MAX_CLIENTS; i++)
	{
		if (Telnetd_Client_List[i]==NULL)
		{
			continue;
		}
		current_telnet_client++;
	}
	return current_telnet_client;
}

int Telnetd_Get_Client_Addr(Telnetd_Client_Connection* conn_client, ip_addr_t* client_ip)
{
      if(conn_client==NULL || client_ip==NULL)
	{
		return -1;
	}
        
      struct sockaddr_in* client_sockaddr_in = (struct sockaddr_in*)&conn_client->client_socket_addr;

      client_ip->addr = htonl(client_sockaddr_in->sin_addr.s_addr);

      return 0;
}

Telnetd_Client_Connection* Telnetd_Get_Client_Conn_Session_By_Addr(ip_addr_t* client_ip)
{
      if(client_ip==NULL)
	{
            return NULL;
	}
        
      Telnetd_Client_Connection* conn_session = NULL;
      struct sockaddr_in* client_sockaddr_in = NULL;
      
      for(uint8_t i = 0; i<TELNETD_MAX_CLIENTS; i++)
      {
		if (Telnetd_Client_List[i]==NULL)
		{
			continue;
		}

            client_sockaddr_in = (struct sockaddr_in*)&Telnetd_Client_List[i]->client_socket_addr;
            
            if(client_ip->addr == htonl(client_sockaddr_in->sin_addr.s_addr))
            {
                  conn_session = Telnetd_Client_List[i];
                  break;
            }
      }
      
      return conn_session;
}

void Telnetd_Register_OnClientMessageCallback(Telnetd_On_Client_Message_CB cb)
{
	Telnetd_On_Client_Message_CallBack = cb;
}

void Telnetd_Send_Msg(Telnetd_Client_Connection* conn_client, uint8_t* dat, uint16_t len, bool send_new_line)
{
      if(dat==NULL || len==0){return;}
      
      if(conn_client->socket_id<0){return;}
      
      send(conn_client->socket_id, dat, len, 0);
      
      if(send_new_line)
      {
            send(conn_client->socket_id, "\r\n", strlen("\r\n"), 0);
      }
}

void Telnetd_Print_Log_To_Clients(uint8_t* dat, uint16_t len)
{
      if(dat==NULL || len==0){return;}
      
      for(uint8_t i = 0; i<TELNETD_MAX_CLIENTS; i++)
      {
            if(Telnetd_Client_List[i]==NULL){continue;}

            if(Telnetd_Client_List[i]->log_print_terminal)
            {
                  Telnetd_Send_Msg(Telnetd_Client_List[i], dat, len, false);
            }
      }
}

void Telnetd_Send_JSON_Msg(Telnetd_Client_Connection* conn_client, cJSON* dat, bool need_delete_json) 
{
      if (dat == NULL){return;}
        
	char* json_str = cJSON_Print(dat);
        
      cJSON_Minify(json_str);
        
	if (need_delete_json == true)
	{
		cJSON_Delete(dat);
	}
        
	Telnetd_Send_Msg(conn_client, (uint8_t*)json_str, strlen(json_str), true);
        
	mem_Free(json_str);
}

void Telnetd_Remove_Client(Telnetd_Client_Connection* conn_client)
{
	Telnetd_Send_Msg(conn_client, (uint8_t*)Telnet_Exit_Command, strlen(Telnet_Exit_Command), true);
        
      conn_client->connection_destruct_flag = true;
}

void Telnetd_Task(void* param)
{
      int32_t ret;
      bool add_Telnet_client;
      
      //struct timeval timeout;
      struct sockaddr_in server_addr;
      int current_telnet_socketID;
      struct sockaddr current_telnet_socket_addr;
      socklen_t sin_size = sizeof(current_telnet_socket_addr);
      
      /* Construct local address structure */
      memset(&server_addr, 0, sizeof(server_addr)); /* Zero out structure */
      server_addr.sin_family = AF_INET;            /* Internet address family */
      server_addr.sin_addr.s_addr = INADDR_ANY;   /* Any incoming interface */
      server_addr.sin_len = sizeof(server_addr);
      server_addr.sin_port = htons(TELNET_PORT); /* Local port */
      int socket_errno;
      socklen_t socket_errno_optlen = sizeof(socket_errno);
      
      if(Telnetd_Socket>=0)
      {
            NeonRTOS_TaskDelete(NULL);
            return;
      }
    
      /* Create socket for incoming connections */
      Telnetd_Socket = socket(AF_INET, SOCK_STREAM, 0);
      if (Telnetd_Socket < 0)
      {
            close(Telnetd_Socket);
            NeonRTOS_TaskDelete(NULL);
            return;
      }

        /* Bind to the local port */
      ret = bind(Telnetd_Socket, (struct sockaddr *)&server_addr, sizeof(server_addr));
      if (ret < 0)
      {
            close(Telnetd_Socket);
            NeonRTOS_TaskDelete(NULL);
            return;
      }

      /* Listen to the local connection */
      ret = listen(Telnetd_Socket, TELNETD_MAX_CLIENTS);
      if (ret < 0)
      {
            close(Telnetd_Socket);
            NeonRTOS_TaskDelete(NULL);
            return;
      }
      
      ret = fcntl(Telnetd_Socket, F_GETFL, 0);
      if (ret < 0)
      {
            close(Telnetd_Socket);
            NeonRTOS_TaskDelete(NULL);
            return;
      }
      ret = fcntl(Telnetd_Socket, F_SETFL, ret | O_NONBLOCK); 
      if (ret < 0)
      {
            close(Telnetd_Socket);
            NeonRTOS_TaskDelete(NULL);
            return;
      }
    
      while(1)
      {
            add_Telnet_client = false;
            
            do{
                  socket_errno = 0;
                  ret = accept(Telnetd_Socket, (struct sockaddr *) &current_telnet_socket_addr, &sin_size);
                  if (ret >= 0) 
                  {
                        add_Telnet_client = true;
                  }
                  else{
                        ret = getsockopt(Telnetd_Socket, SOL_SOCKET, SO_ERROR, &socket_errno, &socket_errno_optlen);
                        if(ret<0)
                        {
                              NeonRTOS_Sleep(500);
                              continue;
                        }
                        if(socket_errno>0)
                        {
                              if(socket_errno != EAGAIN && socket_errno != EWOULDBLOCK)
                              {
                                    NeonRTOS_Sleep(500);
                                    continue;
                              }
                        }
                  }
            }while(ret<0 && socket_errno>=0);
            
            if(add_Telnet_client)
            {
                  int8_t client_index = -1;
                  
                  current_telnet_socketID = ret;
                  
                  uint8_t j = 0;

                  if (GetNumOfTelnetdClient() < TELNETD_MAX_CLIENTS)
                  {
                        while (j < TELNETD_MAX_CLIENTS)
                        {
                              if(Telnetd_Client_List[j] == NULL || Telnetd_Client_List[j]->socket_id < 0)
                              {
                                    if (Telnetd_Client_List[j] == NULL)
                                    {
                                          Telnetd_Client_List[j] = mem_Malloc(sizeof(Telnetd_Client_Connection));
                                          if (Telnetd_Client_List[j] == NULL)
                                          {
                                                client_index = -1;
                                                break;
                                          }

                                          memset(Telnetd_Client_List[j], 0, sizeof(Telnetd_Client_Connection));
                                    }
                                    
                                    Telnetd_Restore_Variables(j);
                                    
                                    if(NeonRTOS_TimerCreate(&Telnetd_Client_List[j]->connection_timeout_timer, "Connection Timeout", TELNET_SERVER_CONN_TIMEOUT, 1, j, Telnetd_Connection_Timeout_CB)!=NeonRTOS_OK)
                                    {
                                          Telnetd_Restore_Variables(j);
                                          
                                          client_index = -1;

                                          break;
                                    }
                                    NeonRTOS_TimerStop(&Telnetd_Client_List[j]->connection_timeout_timer);
                                    
                                    Telnetd_Client_List[j]->socket_id = current_telnet_socketID;
                                    memcpy(&Telnetd_Client_List[j]->client_socket_addr, &current_telnet_socket_addr, sizeof(struct sockaddr));
                                    Telnetd_Client_List[j]->connection_destruct_flag = false;
                                    Telnetd_Client_List[j]->log_print_terminal = false;
                                    
                                    client_index = j;
                                    break;
                              }
                              j++;
                        }
                  }

                  /* 防止 client_index 仍然是 -1 時後面炸掉 */
                  if (client_index < 0)
                  {
                        close(current_telnet_socketID);
                        continue;
                  }
                  
                  //UART_Printf("[HTTPD Server] AddHttpClient --> client_index = %d\n", client_index);

                  int keepAlive = 1;
                  int ret = setsockopt(current_telnet_socketID, SOL_SOCKET, SO_KEEPALIVE, (void *)&keepAlive, sizeof(keepAlive));
                  if(ret < 0)
                  {
                        Telnetd_Client_List[client_index]->connection_destruct_flag = true;
                        continue;
                  }
                  
                  int enable = 1;
                  
                  ret = setsockopt(current_telnet_socketID, IPPROTO_TCP, TCP_NODELAY, (void *)&enable, sizeof(enable));
                  if(ret < 0)
                  {
                        Telnetd_Client_List[client_index]->connection_destruct_flag = true;
                        continue;
                  }

                  int recvBlockTime = TELNETD_RECV_BLOCK_INTERVAL;

                  ret = setsockopt(current_telnet_socketID, SOL_SOCKET, SO_RCVTIMEO, &recvBlockTime, sizeof(recvBlockTime));

                  if(ret < 0)
                  { 
                        Telnetd_Client_List[client_index]->connection_destruct_flag = true;
                        continue;
                  }
                  
                  NeonRTOS_TimerStart(&Telnetd_Client_List[client_index]->connection_timeout_timer);
            }
            
            if(GetNumOfTelnetdClient()<=0)
            {
                  NeonRTOS_Sleep(500);
                  continue;
            }
            
            for (uint8_t i = 0; i < TELNETD_MAX_CLIENTS; i++)
            {
                  if(Telnetd_Client_List[i]==NULL)
                  {
                        continue;
                  }

                  if (Telnetd_Client_List[i]->connection_destruct_flag == true)
                  {
                          Telnetd_Client_List[i]->connection_destruct_flag = false;
                          Telnetd_Release_Client(i);
                          continue;
                  }
                  
                  uint8_t* telnetd_dat_buf = mem_Malloc(TELNET_SERVER_DAT_BUF_SIZE);
                  if (telnetd_dat_buf == NULL)
                  {
                          Telnetd_Client_List[i]->connection_destruct_flag = true;
                          continue;
                  }
                  memset(telnetd_dat_buf, 0, TELNET_SERVER_DAT_BUF_SIZE);
                  
                  uint16_t recv_len = 0;

                  bool client_close = false;
                  bool client_skip = false;

                  do {
                        int remain = TELNET_SERVER_DAT_BUF_SIZE - recv_len - 1;

                        if (remain <= 0)
                        {
                              client_close = true;
                              break;
                        }

                        ret = recv(Telnetd_Client_List[i]->socket_id, &telnetd_dat_buf[recv_len], remain, 0);

                        if (ret < 0)
                        {
                              ret = getsockopt(Telnetd_Client_List[i]->socket_id, SOL_SOCKET, SO_ERROR, &socket_errno, &socket_errno_optlen);

                              if (ret < 0 || Telnetd_Client_List[i]->connection_destruct_flag)
                              {
                                    client_close = true;
                                    break;
                              }

                              if (socket_errno == EAGAIN || socket_errno == EWOULDBLOCK || socket_errno == 0)
                              {
                                    client_skip = true;
                                    break;
                              }

                              client_close = true;
                              break;
                        }

                        if (ret == 0) {
                              client_close = true;
                              break;
                        }

                        recv_len += ret;
                        telnetd_dat_buf[recv_len] = '\0';

                  } while ((uint8_t *)strstr((char *)telnetd_dat_buf, "\r\n") == NULL);

                  if(client_skip)
                  {
                        mem_Free(telnetd_dat_buf);
                        
                        continue;
                  }
                  
                  if(client_close)
                  {
                        mem_Free(telnetd_dat_buf);
                        
                        Telnetd_Client_List[i]->connection_destruct_flag = true;

                        continue;
                  }
                  
                  if(recv_len>0)
                  {
                        NeonRTOS_TimerStop(&Telnetd_Client_List[i]->connection_timeout_timer);
                        
                        //found exit command
                        if(strncmp((const char*)telnetd_dat_buf, Telnet_Exit_Command, strlen(Telnet_Exit_Command))==0)
                        {
                              uint8_t* telnetd_dat_buf_ptr = telnetd_dat_buf+strlen(Telnet_Exit_Command);
                              if(strncmp((const char*)telnetd_dat_buf_ptr, "\r\n", strlen("\r\n"))==0)
                              {
                                    Telnetd_Client_List[i]->connection_destruct_flag = true;
                              }
                        }
                        //found ping command
                        else if(strncmp((const char*)telnetd_dat_buf, Telnet_Ping_Command, strlen(Telnet_Ping_Command))==0)
                        {
                              uint8_t* telnetd_dat_buf_ptr = telnetd_dat_buf+strlen(Telnet_Ping_Command);
                              if(strncmp((const char*)telnetd_dat_buf_ptr, "\r\n", strlen("\r\n"))==0)
                              {
                                    Telnetd_Send_Msg(Telnetd_Client_List[i], (uint8_t*)Telnet_Pong_Command, strlen(Telnet_Pong_Command), true);
                              }
                        }
                        //found log command
                        else if(strncmp((const char*)telnetd_dat_buf, Telnet_Log_Print_Command, strlen(Telnet_Log_Print_Command))==0)
                        {
                              uint8_t* telnetd_dat_buf_ptr = telnetd_dat_buf+strlen(Telnet_Log_Print_Command);
                              if(strncmp((const char*)telnetd_dat_buf_ptr, "\r\n", strlen("\r\n"))==0)
                              {
                                    Telnetd_Client_List[i]->log_print_terminal = true;
                              }
                        }
                        else{
                              if(Telnetd_On_Client_Message_CallBack!=NULL)
                              {
                                    Telnetd_On_Client_Message_CallBack(&Telnetd_Client_List[i], telnetd_dat_buf, recv_len);
                              }
                        }
                  }
                  else{
                        NeonRTOS_Sleep(100);
                  }
                  
                  mem_Free(telnetd_dat_buf);
            }
      }
    
      if(Telnetd_Socket>=0)
      {
            close(Telnetd_Socket);
            Telnetd_Socket = -1;
      }
    
      NeonRTOS_TaskDelete(NULL);
}

int Telnetd_Init()
{
      if(NeonRTOS_TaskCreate(Telnetd_Task, (signed const char *)"Telnet Server", TELNETD_TASK_STACK_SIZE, NULL, TELNETD_TASK_PRIORITY, NULL)!=NeonRTOS_OK)
      {
            return -1;
      }

      return 0;
}

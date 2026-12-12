
#ifndef TELNET_CLIENT_H
#define TELNET_CLIENT_H

#include "Utils/cJSON/cJSON.h"

typedef struct Telnetc_Server_Session Telnetc_Server_Session;

typedef void(*Telnet_Client_On_Connect_Server_CB)(Telnetc_Server_Session* sessiom);
typedef void(*Telnet_Client_On_Disconnect_Server_CB)(Telnetc_Server_Session* sessiom);
typedef void(*Telnet_Client_On_Server_Message_CB)(Telnetc_Server_Session* sessiom, uint8_t* msg, uint16_t len);

uint16_t Size_Of_Telnet_Client_Conn_Server_Session_Obj();

int Telnet_Client_Init();

void Telnet_Client_Register_OnConnectServerCallback(Telnet_Client_On_Connect_Server_CB cb);
void Telnet_Client_Register_OnDisconnectServerCallback(Telnet_Client_On_Disconnect_Server_CB cb);
void Telnet_Client_Register_OnServerMessageCallback(Telnet_Client_On_Server_Message_CB cb);
int Telnet_Client_Connect_To_Server(const char* hostname);
void Telnet_Client_Disconnect_From_Server();
Telnetc_Server_Session* Telnet_Client_Get_Current_Server_Connection();
void Telnet_Client_Send_Msg(Telnetc_Server_Session* conn_client, uint8_t* dat, uint16_t len, bool send_new_line);
void Telnet_Client_Send_JSON_Msg(Telnetc_Server_Session* conn_client, cJSON* dat, bool need_delete_json) ;
int Telnet_Client_Get_Server_Addr(Telnetc_Server_Session* session, ip_addr_t* server_ip);

#endif //TELNET_CLIENT_H
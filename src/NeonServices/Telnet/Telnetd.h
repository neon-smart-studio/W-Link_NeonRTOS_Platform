
#ifndef TELNETD_H
#define TELNETD_H

#include "Utils/cJSON/cJSON.h"

typedef struct Telnetd_Client_Connection Telnetd_Client_Connection;

typedef void(*Telnetd_On_Client_Connect_CB)(Telnetd_Client_Connection* conn);
typedef void(*Telnetd_On_Client_Disconnect_CB)(Telnetd_Client_Connection* conn);
typedef void(*Telnetd_On_Client_Message_CB)(Telnetd_Client_Connection* conn, uint8_t* msg, uint16_t len);

uint16_t Size_Of_Telnetd_Client_Connection_Obj();
uint16_t Size_Of_Telnet_Client_Conn_Server_Session_Obj();

int Telnetd_Init();

void Telnetd_Register_OnClientConnectCallback(Telnetd_On_Client_Connect_CB cb);
void Telnetd_Register_OnClientDisconnectCallback(Telnetd_On_Client_Disconnect_CB cb);
void Telnetd_Register_OnClientMessageCallback(Telnetd_On_Client_Message_CB cb);
void Telnetd_Remove_Client(Telnetd_Client_Connection* conn_client);
Telnetd_Client_Connection* Telnetd_Get_Client_Conn_Session_By_Addr(ip_addr_t* client_ip);
void Telnetd_Send_Msg(Telnetd_Client_Connection* conn_client, uint8_t* dat, uint16_t len, bool send_new_line);
void Telnetd_Send_JSON_Msg(Telnetd_Client_Connection* conn_client, cJSON* dat, bool need_delete_json);
void Telnetd_Print_Log_To_Clients(uint8_t* dat, uint16_t len);
int Telnetd_Get_Client_Addr(Telnetd_Client_Connection* conn_client, ip_addr_t* client_ip);
void Telnetd_Client_Conn_Time_Unlimit_Enable(Telnetd_Client_Connection* conn_client);
void Telnetd_Client_Conn_Time_Unlimit_Disable(Telnetd_Client_Connection* conn_client);

#endif //TELNETD_H
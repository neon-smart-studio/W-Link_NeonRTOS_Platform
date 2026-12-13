
#define HTTPC_USE_SSL

#define HTTP_PORT                           80
#define HTTPS_PORT                          443

#define HTTP_CLIENT_CONN_TIMEOUT            5000

#define HTTPD_RECV_BLOCK_INTERVAL           500

#ifdef DEVICE_RTL8710AF
#define HTTP_CLIENT_DAT_BUF_SIZE            4*1024
#endif
#ifdef DEVICE_RTL8195AM
#define HTTP_CLIENT_DAT_BUF_SIZE            8*1024
#endif

typedef struct HTTPc_Conn_Server_Session HTTPc_Conn_Server_Session;

typedef void(*HTTP_Client_On_Connect_Server_CB)(HTTPc_Conn_Server_Session* sessiom);
typedef void(*HTTP_Client_On_Disconnect_Server_CB)(HTTPc_Conn_Server_Session* sessiom);
typedef void(*HTTP_Client_On_Server_Message_CB)(HTTPc_Conn_Server_Session* sessiom, uint8_t* msg, uint16_t len);

uint16_t Size_Of_HTTP_Client_Conn_Server_Session_Obj();

int HTTP_Client_Init();
int HTTP_Client_DeInit();

void HTTP_Client_Register_OnConnectServerCallback(HTTP_Client_On_Connect_Server_CB cb);
void HTTP_Client_Register_OnDisconnectServerCallback(HTTP_Client_On_Disconnect_Server_CB cb);
void HTTP_Client_Register_OnServerMessageCallback(HTTP_Client_On_Server_Message_CB cb);
int HTTP_Client_Connect_To_Server(const char* hostname);
void HTTP_Client_Disconnect_From_Server();
HTTPc_Conn_Server_Session* HTTP_Client_Get_Current_Server_Connection();
int HTTP_Client_Get_Server_Addr(HTTPc_Conn_Server_Session* session, ip_addr_t* server_ip);
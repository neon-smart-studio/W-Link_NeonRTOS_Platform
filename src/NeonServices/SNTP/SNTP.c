
#include <stdbool.h>
#include <stdint.h>

#include "time.h"
#include "string.h"

#include "lwip/opt.h"
#include "lwip/dns.h"

#include "lwip/ip_addr.h"
#include "lwip/udp.h"
#include "lwip/inet.h"
#include "lwip/igmp.h"
#include "lwip/sockets.h"

#include "SNTP.h"

#include "NeonRTOS.h"
#include "NeonTCPIP.h"

#define SNTP_TASK_STACK_SIZE    2048
#define SNTP_TASK_PRIORITY      4

#define SNTP_NUM_SERVERS_SUPPORTED 5
#define SNTP_SERVER_URL_LEN        30

/* the various debug levels for this file */
#define SNTP_DEBUG_TRACE        (SNTP_DEBUG | LWIP_DBG_TRACE)
#define SNTP_DEBUG_STATE        (SNTP_DEBUG | LWIP_DBG_STATE)
#define SNTP_DEBUG_WARN         (SNTP_DEBUG | LWIP_DBG_LEVEL_WARNING)
#define SNTP_DEBUG_WARN_STATE   (SNTP_DEBUG | LWIP_DBG_LEVEL_WARNING | LWIP_DBG_STATE)
#define SNTP_DEBUG_SERIOUS      (SNTP_DEBUG | LWIP_DBG_LEVEL_SERIOUS)

#define SNTP_ERR_KOD                1

/* SNTP protocol defines */
#define SNTP_MSG_LEN                48

#define SNTP_OFFSET_LI_VN_MODE      0
#define SNTP_LI_MASK                0xC0
#define SNTP_LI_NO_WARNING          0x00
#define SNTP_LI_LAST_MINUTE_61_SEC  0x01
#define SNTP_LI_LAST_MINUTE_59_SEC  0x02
#define SNTP_LI_ALARM_CONDITION     0x03 /* (clock not synchronized) */

#define SNTP_VERSION_MASK           0x38
#define SNTP_VERSION                (4/* NTP Version 4*/<<3) 

#define SNTP_MODE_MASK              0x07
#define SNTP_MODE_CLIENT            0x03
#define SNTP_MODE_SERVER            0x04
#define SNTP_MODE_BROADCAST         0x05

#define SNTP_OFFSET_STRATUM         1
#define SNTP_STRATUM_KOD            0x00

#define SNTP_OFFSET_ORIGINATE_TIME  24
#define SNTP_OFFSET_RECEIVE_TIME    32
#define SNTP_OFFSET_TRANSMIT_TIME   40

/* number of seconds between 1900 and 1970 */
#define DIFF_SEC_1900_1970         (2208988800UL)

PACK_STRUCT_BEGIN
typedef struct SNTP_Msg {
        PACK_STRUCT_FIELD(uint8_t li_vn_mode);
        PACK_STRUCT_FIELD(uint8_t stratum);
        PACK_STRUCT_FIELD(uint8_t poll);
        PACK_STRUCT_FIELD(uint8_t precision);
        PACK_STRUCT_FIELD(uint32_t root_delay);
        PACK_STRUCT_FIELD(uint32_t root_dispersion);
        PACK_STRUCT_FIELD(uint32_t reference_identifier);
        PACK_STRUCT_FIELD(uint32_t reference_timestamp[2]);
        PACK_STRUCT_FIELD(uint32_t originate_timestamp[2]);
        PACK_STRUCT_FIELD(uint32_t receive_timestamp[2]);
        PACK_STRUCT_FIELD(uint32_t transmit_timestamp[2]);
} PACK_STRUCT_STRUCT SNTP_Msg;
PACK_STRUCT_END

const char SNTP_Server_URL_List[SNTP_NUM_SERVERS_SUPPORTED][SNTP_SERVER_URL_LEN] = {
	"tick.stdtime.gov.tw",
	"tock.stdtime.gov.tw",
	"time.stdtime.gov.tw",
	"clock.stdtime.gov.tw",
	"watch.stdtime.gov.tw"
};

static bool SNTP_Found_Server = false;
static uint8_t SNTP_Current_Server_Index;
static NeonRTOS_MsgQ_t DnsFoundIp_Queue_Handle;
static SNTP_On_Time_Update_CB SNTP_On_Update_Time_CallBack = NULL;

static void SNTP_Try_Next_Server()
{
        SNTP_Current_Server_Index++;
        if (SNTP_Current_Server_Index >= SNTP_NUM_SERVERS_SUPPORTED)
        {
                SNTP_Current_Server_Index = 0;
        }
        /* instantly send a request to the next server */
}

static void SNTP_DNS_Found(const char* hostname, ip_addr_t *ipaddr, void *arg)
{
	if (ipaddr != NULL)
        {
		/* Address resolved, send request */
		//printf("Sntp Dns Found: Server address \"%x\" has Resolved, so Sending Request\n", ipaddr->addr);
		NeonRTOS_MsgQWrite(&DnsFoundIp_Queue_Handle, ipaddr, NEONRT_NO_WAIT);
	}
	else
        {
		/* DNS resolving failed -> try another server */
		//printf("Sntp Dns Found: Failed to Resolve Server Aaddress, Trying Next Server\n");
		SNTP_Try_Next_Server();
	}
}

void SNTP_Register_On_Time_Update_Callback(SNTP_On_Time_Update_CB cb)
{
	SNTP_On_Update_Time_CallBack = cb;
}

void SNTP_Task(void *p)
{
        int32_t ret;

	int SNTP_Socket_ID = -1;
        ip_addr_t sntp_server_address;

        struct sockaddr_in node;
        memset(&node, 0, sizeof(node));
        node.sin_family      = AF_INET;
        node.sin_port        = PP_HTONS(INADDR_ANY);
        node.sin_addr.s_addr = PP_HTONL(INADDR_ANY);

        if(SNTP_Socket_ID>=0)
        {
                NeonRTOS_TaskDelete(NULL);
                return;
        }
    
        SNTP_Socket_ID = socket(AF_INET, SOCK_DGRAM, 0);
        if (SNTP_Socket_ID < 0)
        {
	        NeonRTOS_TaskDelete(NULL);
                return;
        }

        ret = bind(SNTP_Socket_ID, (struct sockaddr *)&node, sizeof(node));
        if (ret < 0)
        {
                close(SNTP_Socket_ID);
	        NeonRTOS_TaskDelete(NULL);
                return;
        }

        int timeout = SNTP_RECV_TIMEOUT;
        setsockopt(SNTP_Socket_ID, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
                
        while(1)
        {
                while(NeonTCPIP_Get_DHCP_State()!=DHCP_ADDRESS_ASSIGNED)
                {
                        NeonRTOS_Sleep(1000);
                }

                if (!SNTP_Found_Server)
                {
                        SNTP_Current_Server_Index = 0;

                        do
                        {
                                err_t err = dns_gethostbyname(SNTP_Server_URL_List[SNTP_Current_Server_Index], &sntp_server_address, SNTP_DNS_Found, NULL);
                                if (err == ERR_INPROGRESS)
                                {
                                        if (NeonRTOS_MsgQRead(&DnsFoundIp_Queue_Handle, &sntp_server_address, 5000)==NeonRTOS_OK)
                                        {
                                                SNTP_Found_Server = true;
                                                break;
                                        }
                                        else
                                        {
                                                NeonRTOS_Sleep(SNTP_RETRY_TIMEOUT);
                                                SNTP_Try_Next_Server();
                                        }
                                }
                                else
                                {
                                        NeonRTOS_Sleep(SNTP_RETRY_TIMEOUT);
                                        SNTP_Try_Next_Server();
                                        NeonRTOS_Sleep(SNTP_RETRY_TIMEOUT);
                                }
                
                        } while (1);
                }

                if (SNTP_Found_Server)
                {
                        struct sockaddr_in server;

                        memset(&server, 0, sizeof(server));
                        server.sin_family      = AF_INET;
                        server.sin_port        = PP_HTONS(SNTP_PORT);
                    
                        SNTP_Msg sntpmsg;
                        socklen_t msg_len;
                        
                        server.sin_addr.s_addr = ip_2_ip4(&sntp_server_address)->addr;    
                        
                        memset(&sntpmsg, 0, SNTP_MSG_LEN);
                        sntpmsg.li_vn_mode = SNTP_LI_NO_WARNING | SNTP_VERSION | SNTP_MODE_CLIENT;
                        
                        ret = sendto(SNTP_Socket_ID, &sntpmsg, SNTP_MSG_LEN, 0, (struct sockaddr *)&server, sizeof(server));
                        if (ret < 0)
                        {
                                NeonRTOS_Sleep(500);
                                continue;
                        }

                        msg_len = sizeof(server);

                        ret = recvfrom(SNTP_Socket_ID, &sntpmsg, SNTP_MSG_LEN, 0, (struct sockaddr *)&server, (socklen_t *)&msg_len);
                        if (ret < 0)
                        {
                                SNTP_Found_Server = false;
                                SNTP_Try_Next_Server(NULL);
                                NeonRTOS_Sleep(500);
                                continue;
                        }
                        msg_len = ret;
                                
                        if (msg_len != SNTP_MSG_LEN)
                        {
                                SNTP_Found_Server = false;
                                SNTP_Try_Next_Server(NULL);
                                NeonRTOS_Sleep(500);
                                continue;
                        }

                        if (((sntpmsg.li_vn_mode & SNTP_MODE_MASK) != SNTP_MODE_SERVER) && ((sntpmsg.li_vn_mode & SNTP_MODE_MASK) != SNTP_MODE_BROADCAST))
                        {
                                SNTP_Found_Server = false;
                                SNTP_Try_Next_Server(NULL);
                                NeonRTOS_Sleep(500);
                                continue;
                        }

                        NeonRTOS_Time_t last_update_time = NeonRTOS_Millis();

                        time_t t = (ntohl(sntpmsg.receive_timestamp[0]) - DIFF_SEC_1900_1970);

                        u32_t us = ntohl(sntpmsg.receive_timestamp[1]) / 4295;
                        
                        UART_Printf("SNTP: Time Updated: %d.%d\n", t, us);

                        if(SNTP_On_Update_Time_CallBack!=NULL)
                        {
                                SNTP_On_Update_Time_CallBack(t, us);
                        }
                        
                        while ((NeonRTOS_Millis() - last_update_time) < SNTP_UPDATE_INTERVAL)
                        {
                                NeonRTOS_Sleep(1000);
                                
                                if(NeonTCPIP_Get_DHCP_State()!=DHCP_ADDRESS_ASSIGNED)
                                {
                                        SNTP_Found_Server = false;

                                        break;
                                }
                        }
                }
        }
        
        if(SNTP_Socket_ID>=0)
        {
                close(SNTP_Socket_ID);
        }

	NeonRTOS_TaskDelete(NULL);
}

int SNTP_Init(void)
{
	SNTP_Found_Server = false;
	 
        if(NeonRTOS_MsgQCreate(&DnsFoundIp_Queue_Handle, "SNTP DNS", sizeof(ip_addr_t), 1)!=NeonRTOS_OK)
        {
                return -1;
        }
        
	if(NeonRTOS_TaskCreate(SNTP_Task, (signed char *)"SNTP", SNTP_TASK_STACK_SIZE, NULL, SNTP_TASK_PRIORITY, NULL)!=NeonRTOS_OK)
        {
                return -1;
        }
        
        return 0;
}
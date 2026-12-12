#ifndef TELNETD_DEF_H
#define TELNETD_DEF_H

#include <stdbool.h>

#define TELNET_PORT                           23
#define TELNET_SERVER_CONN_TIMEOUT            10000
#define TELNET_CLIENT_CONN_TIMEOUT            5000
#define TELNET_CLIENT_PING_SERVER_INTERVAL    5000
#define TELNET_CLIENT_PING_SERVER_TIMEOUT     2000

#define TELNETD_RECV_BLOCK_INTERVAL           500
#define TELNETC_RECV_BLOCK_INTERVAL           500

#define TELNET_SERVER_DAT_BUF_SIZE            4*1024
#define TELNET_CLIENT_DAT_BUF_SIZE            4*1024

#define TELNETD_MAX_CLIENTS                   5

static const char Telnet_Ping_Command[] = "ping";
static const char Telnet_Pong_Command[] = "pong";
static const char Telnet_Exit_Command[] = "exit";
static const char Telnet_Log_Print_Command[] = "log_print";

#endif

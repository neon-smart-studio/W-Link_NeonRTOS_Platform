
#ifndef SNTP_H
#define SNTP_H

 /** SNTP server port */
#define SNTP_PORT                   123

#define SNTP_RECV_TIMEOUT           3000
#define SNTP_RETRY_TIMEOUT          SNTP_RECV_TIMEOUT

#define SNTP_UPDATE_INTERVAL        10*1000 //12*60*60*1000

typedef void(*SNTP_On_Time_Update_CB)(time_t time, uint32_t microseconds);

int SNTP_Init(void);

void SNTP_Register_On_Time_Update_Callback(SNTP_On_Time_Update_CB cb);

#endif //SNTP_H
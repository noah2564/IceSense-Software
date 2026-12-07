#pragma once
#include <sys/time.h>
typedef void (*sntp_sync_time_cb_t)(struct timeval* tv);
extern sntp_sync_time_cb_t g_sntp_cb;   // harness can fire it to simulate an NTP sync
inline void sntp_set_time_sync_notification_cb(sntp_sync_time_cb_t cb) { g_sntp_cb = cb; }

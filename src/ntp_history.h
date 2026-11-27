#ifndef NTP_HISTORY_H
#define NTP_HISTORY_H

#include <net/if.h>
#include <stdint.h>
#include <time.h>

#define NTP_HISTORY_DB "/var/lib/ntp-client-history/history.sqlite3"
#define NTP_HISTORY_DAYS 30
#define NTP_HISTORY_PAGE_SIZE 50
#define NTP_HISTORY_MAX_INTERFACES 64

typedef struct {
    char nic[IFNAMSIZ];
    uint32_t ip;                    /* host byte order */
    int64_t first_seen, last_seen, requests;
} NtpHistoryRow;

typedef struct {
    int64_t from_day, to_day;
    const char *nic;                /* empty for all interfaces */
    int64_t ip;                     /* -1 for all addresses */
    int page;
} NtpHistoryQuery;

typedef struct {
    int64_t total;
    int count, interface_count;
    NtpHistoryRow rows[NTP_HISTORY_PAGE_SIZE];
    char interfaces[NTP_HISTORY_MAX_INTERFACES][IFNAMSIZ];
} NtpHistoryPage;

int64_t ntp_history_day(time_t ts);
int ntp_history_parse_day(const char *text, int64_t *day);
int ntp_history_read(const char *path, const NtpHistoryQuery *query, NtpHistoryPage *result);

int ntp_history_start(const char *path);
void ntp_history_record(const char *nic, uint32_t ip, time_t ts);
const char *ntp_history_state(uint64_t *dropped);
void ntp_history_stop(void);

#endif

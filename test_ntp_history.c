#define _GNU_SOURCE
#include "ntp_history.h"
#include "sqlite3.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void wait_for_state(const char *expected) {
    for (int i = 0; i < 80; i++) {
        uint64_t dropped;
        if (strcmp(ntp_history_state(&dropped), expected) == 0) return;
        usleep(100000);
    }
    fprintf(stderr, "history state did not become %s\n", expected);
    assert(0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *dir = argv[1];
    char path[4096];
    assert(snprintf(path, sizeof(path), "%s/history.sqlite3", dir) < (int)sizeof(path));
    int64_t today = ntp_history_day(time(NULL));
    time_t midnight = today * 86400 - 8 * 3600;
    int64_t parsed_day;
    assert(ntp_history_parse_day("2024-02-29", &parsed_day) == 0);
    assert(ntp_history_day(parsed_day * 86400 - 8 * 3600) == parsed_day);
    assert(ntp_history_parse_day("2026-02-29", &parsed_day) == -1);
    assert(ntp_history_day(midnight - 1) == today - 1);

    assert(ntp_history_start(path) == 0);
    wait_for_state("degraded");       /* parent directory does not exist yet */
    for (uint32_t i = 1; i <= 1000; i++)
        ntp_history_record("eth0", 0x0a000000u + i, midnight + 10);
    ntp_history_record("eth0", 0x0a000001u, midnight - 1);
    ntp_history_record("eth0", 0x0a000001u, midnight + 20);
    ntp_history_record("eth1", 0x0a000001u, midnight + 30);
    ntp_history_record("eth0", 0x0a001000u, midnight - 29 * 86400);
    ntp_history_record("eth0", 0x0a001001u, midnight - 30 * 86400);
    assert(mkdir(dir, 0700) == 0);
    wait_for_state("ok");             /* writer retries without service restart */
    ntp_history_record("eth0", 0x0a000001u, midnight + 40);
    ntp_history_stop();              /* also commits the final in-memory batch */

    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    char insert[256];
    snprintf(insert, sizeof(insert), "INSERT INTO client_days VALUES(%lld,'eth0',167776258,1,1,1)",
             (long long)(today - 30));
    assert(sqlite3_exec(db, insert, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);

    assert(ntp_history_start(path) == 0);
    wait_for_state("ok");
    ntp_history_stop();

    NtpHistoryQuery query = { .from_day = today - 1, .to_day = today,
                              .nic = "eth0", .ip = -1, .page = 1 };
    NtpHistoryPage result;
    uint32_t expected = 0x0a000001u;
    for (query.page = 1; query.page <= 20; query.page++) {
        assert(ntp_history_read(path, &query, &result) == 0);
        assert(result.total == 1000 && result.count == 50);
        for (int i = 0; i < result.count; i++)
            assert(result.rows[i].ip == expected++);
    }
    assert(expected == 0x0a0003e9u);
    query.nic = "";
    query.ip = 0x0a000001u;
    query.page = 1;
    assert(ntp_history_read(path, &query, &result) == 0 && result.total == 2);
    assert(result.rows[0].requests == 4 && result.rows[1].requests == 1);
    assert(result.rows[0].first_seen == midnight - 1 && result.rows[0].last_seen == midnight + 40);
    query.from_day = today - 31;
    query.to_day = today - 28;
    query.ip = -1;
    assert(ntp_history_read(path, &query, &result) == 0 && result.total == 1);
    assert(result.rows[0].ip == 0x0a001000u);
    puts("history writer restart, retry, flush, date, retention and pagination passed");
    return 0;
}

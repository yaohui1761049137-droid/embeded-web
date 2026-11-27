#define _GNU_SOURCE
#include "ntp_history.h"
#include "sqlite3.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define SECONDS_PER_DAY 86400
#define BEIJING_OFFSET (8 * 3600)
#define HISTORY_SLOTS 16384
#define HISTORY_KEYS (HISTORY_SLOTS * 3 / 4)
#define FLUSH_SECONDS 5

typedef struct {
    int64_t day;
    NtpHistoryRow row;
} DayEntry;

typedef struct {
    DayEntry entries[HISTORY_SLOTS];
    int count;
} HistoryBatch;

/* Only the writer touches SQLite. The receive loop only updates the active
 * batch. Swapping batches takes the lock briefly and never waits for I/O. */
static pthread_t writer_thread;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake;
static int started, stopping, ready, failed;
static uint64_t dropped;
static HistoryBatch batches[2];
static HistoryBatch *active = &batches[0];

int64_t ntp_history_day(time_t ts) {
    int64_t seconds = (int64_t)ts + BEIJING_OFFSET;
    return (seconds - (seconds < 0 ? SECONDS_PER_DAY - 1 : 0)) / SECONDS_PER_DAY;
}

int ntp_history_parse_day(const char *text, int64_t *day) {
    struct tm parsed = {0}, normalized;
    char canonical[11];
    time_t midnight;
    int i;

    if (strlen(text) != 10 || text[4] != '-' || text[7] != '-')
        return -1;
    for (i = 0; i < 10; i++) {
        if (i != 4 && i != 7 && (text[i] < '0' || text[i] > '9'))
            return -1;
    }
    if (!strptime(text, "%Y-%m-%d", &parsed) || parsed.tm_year < -1899)
        return -1;
    midnight = timegm(&parsed);
    if (!gmtime_r(&midnight, &normalized) ||
        strftime(canonical, sizeof(canonical), "%Y-%m-%d", &normalized) != 10 ||
        strcmp(canonical, text) != 0)
        return -1;
    *day = ntp_history_day(midnight);
    return 0;
}

static int open_writer(const char *path, sqlite3 **db) {
    static const char schema[] =
        "CREATE TABLE IF NOT EXISTS client_days ("
        "day INTEGER NOT NULL, nic TEXT NOT NULL, ip INTEGER NOT NULL,"
        "first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, requests INTEGER NOT NULL,"
        "PRIMARY KEY (day, nic, ip)) WITHOUT ROWID;"
        "CREATE INDEX IF NOT EXISTS client_days_client ON client_days(nic, ip, day);";

    if (sqlite3_open_v2(path, db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
        return -1;
    sqlite3_busy_timeout(*db, 500);
    if (chmod(path, 0640) != 0 ||
        sqlite3_exec(*db, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL;",
                     NULL, NULL, NULL) != SQLITE_OK)
        return -1;
    return sqlite3_exec(*db, schema, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static int write_batch(sqlite3 *db, const HistoryBatch *batch, int64_t cutoff, int prune) {
    static const char upsert[] =
        "INSERT INTO client_days VALUES(?1, ?2, ?3, ?4, ?5, ?6)"
        " ON CONFLICT(day, nic, ip) DO UPDATE SET"
        " first_seen=min(first_seen, excluded.first_seen),"
        " last_seen=max(last_seen, excluded.last_seen), requests=requests+excluded.requests";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);

    if (rc != SQLITE_OK) {
        fprintf(stderr, "NTP history: cannot begin database write: %s\n", sqlite3_errmsg(db));
        return -1;
    }
    if (batch && batch->count) {
        rc = sqlite3_prepare_v2(db, upsert, -1, &stmt, NULL);
        for (int i = 0; i < HISTORY_SLOTS && rc == SQLITE_OK; i++) {
            const DayEntry *entry = &batch->entries[i];
            const NtpHistoryRow *row = &entry->row;
            if (!row->requests || entry->day < cutoff) continue;
            sqlite3_bind_int64(stmt, 1, entry->day);
            sqlite3_bind_text(stmt, 2, row->nic, -1, SQLITE_STATIC);
            sqlite3_bind_int64(stmt, 3, row->ip);
            sqlite3_bind_int64(stmt, 4, row->first_seen);
            sqlite3_bind_int64(stmt, 5, row->last_seen);
            sqlite3_bind_int64(stmt, 6, row->requests);
            sqlite3_step(stmt);
            rc = sqlite3_reset(stmt);
        }
        sqlite3_finalize(stmt);
        stmt = NULL;
    }
    if (rc == SQLITE_OK && prune) {
        rc = sqlite3_prepare_v2(db, "DELETE FROM client_days WHERE day < ?", -1, &stmt, NULL);
        if (rc == SQLITE_OK) {
            sqlite3_bind_int64(stmt, 1, cutoff);
            sqlite3_step(stmt);
            rc = sqlite3_reset(stmt);
        }
        sqlite3_finalize(stmt);
    }
    if (rc == SQLITE_OK && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
        return 0;
    fprintf(stderr, "NTP history: database commit failed: %s\n", sqlite3_errmsg(db));
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return -1;
}

static void *write_history(void *argument) {
    const char *path = argument;
    HistoryBatch *pending = NULL;
    sqlite3 *db = NULL;
    int64_t last_prune = INT64_MIN;
    int first = 1;

    for (;;) {
        int stop, rc = 0;
        int64_t today;
        pthread_mutex_lock(&lock);
        if (!first && !stopping) {
            struct timespec deadline;
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_sec += FLUSH_SECONDS;
            pthread_cond_timedwait(&wake, &lock, &deadline);
        }
        first = 0;
        stop = stopping;
        if (!pending && active->count) {
            pending = active;
            active = active == &batches[0] ? &batches[1] : &batches[0];
        }
        pthread_mutex_unlock(&lock);

        if (!db && open_writer(path, &db) != 0) {
            fprintf(stderr, "NTP history: cannot initialize database %s: %s\n",
                    path, db ? sqlite3_errmsg(db) : "open failed");
            sqlite3_close(db);
            db = NULL;
            rc = -1;
        }
        today = ntp_history_day(time(NULL));
        if (db && (pending || last_prune != today)) {
            rc = write_batch(db, pending, today - NTP_HISTORY_DAYS + 1, last_prune != today);
            if (rc == 0) last_prune = today;
        }
        if (rc == 0 && pending) {
            memset(pending, 0, sizeof(*pending));
            pending = NULL;
        }

        pthread_mutex_lock(&lock);
        ready = ready || rc == 0;
        failed = rc != 0;
        int done = stop && (rc != 0 || active->count == 0);
        pthread_mutex_unlock(&lock);
        if (done) {
            if (rc != 0) fprintf(stderr, "NTP history: stopped with uncommitted requests\n");
            break;
        }
    }
    sqlite3_close(db);
    return NULL;
}

int ntp_history_start(const char *path) {
    pthread_condattr_t attr;
    int rc;
    ready = stopping = failed = 0;
    dropped = 0;
    active = &batches[0];
    memset(batches, 0, sizeof(batches));

    rc = pthread_condattr_init(&attr);
    if (rc == 0) {
        rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        if (rc == 0) rc = pthread_cond_init(&wake, &attr);
        pthread_condattr_destroy(&attr);
        if (rc == 0) {
            rc = pthread_create(&writer_thread, NULL, write_history, (void *)path);
            if (rc == 0) started = 1;
            else pthread_cond_destroy(&wake);
        }
    }
    if (rc != 0) {
        failed = 1;
        fprintf(stderr, "NTP history: writer startup failed: %s\n", strerror(rc));
    }
    return rc == 0 ? 0 : -1;
}

void ntp_history_record(const char *nic, uint32_t ip, time_t ts) {
    int64_t day = ntp_history_day(ts);
    uint32_t hash = (uint32_t)day ^ ip;
    int i;

    if (!started) return;
    for (const unsigned char *p = (const unsigned char *)nic; *p; p++)
        hash = (hash ^ *p) * 16777619u;
    hash ^= hash >> 16;

    pthread_mutex_lock(&lock);
    for (i = 0; i < HISTORY_SLOTS; i++) {
        DayEntry *entry = &active->entries[(hash + i) & (HISTORY_SLOTS - 1)];
        NtpHistoryRow *row = &entry->row;
        if (!row->requests) {
            if (active->count >= HISTORY_KEYS) break;
            entry->day = day;
            snprintf(row->nic, sizeof(row->nic), "%s", nic);
            row->ip = ip;
            row->first_seen = row->last_seen = ts;
            row->requests = 1;
            active->count++;
            pthread_mutex_unlock(&lock);
            return;
        }
        if (entry->day == day && row->ip == ip && strcmp(row->nic, nic) == 0) {
            if (ts < row->first_seen) row->first_seen = ts;
            if (ts > row->last_seen) row->last_seen = ts;
            row->requests++;
            pthread_mutex_unlock(&lock);
            return;
        }
    }
    uint64_t losses = ++dropped;
    pthread_mutex_unlock(&lock);
    if (losses == 1)
        fprintf(stderr, "NTP history: capture buffer full, some requests were not recorded\n");
}

const char *ntp_history_state(uint64_t *losses) {
    const char *state;
    pthread_mutex_lock(&lock);
    *losses = dropped;
    state = (failed || dropped) ? "degraded" : !started ? "stopped" : ready ? "ok" : "starting";
    pthread_mutex_unlock(&lock);
    return state;
}

void ntp_history_stop(void) {
    if (!started) return;
    pthread_mutex_lock(&lock);
    stopping = 1;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
    pthread_join(writer_thread, NULL);
    pthread_cond_destroy(&wake);
    started = 0;
}

static int select_clients(sqlite3 *db, const NtpHistoryQuery *query, int count,
                          sqlite3_stmt **stmt) {
    char sql[512];
    int pos = snprintf(sql, sizeof(sql), "%s FROM client_days WHERE day BETWEEN ?1 AND ?2%s%s%s",
                       count ? "SELECT count(*) FROM (SELECT 1" :
                           "SELECT nic, ip, min(first_seen), max(last_seen), sum(requests)",
                       *query->nic ? " AND nic=?3" : "", query->ip >= 0 ? " AND ip=?4" : "",
                       count ? " GROUP BY nic, ip)" :
                           " GROUP BY nic, ip ORDER BY nic, ip LIMIT ?5 OFFSET ?6");
    if (pos < 0 || pos >= (int)sizeof(sql) ||
        sqlite3_prepare_v2(db, sql, -1, stmt, NULL) != SQLITE_OK)
        return -1;

    sqlite3_bind_int64(*stmt, 1, query->from_day);
    sqlite3_bind_int64(*stmt, 2, query->to_day);
    if (*query->nic) sqlite3_bind_text(*stmt, 3, query->nic, -1, SQLITE_STATIC);
    if (query->ip >= 0) sqlite3_bind_int64(*stmt, 4, query->ip);
    if (!count) {
        sqlite3_bind_int(*stmt, 5, NTP_HISTORY_PAGE_SIZE);
        sqlite3_bind_int64(*stmt, 6, (int64_t)(query->page - 1) * NTP_HISTORY_PAGE_SIZE);
    }
    return 0;
}

int ntp_history_read(const char *path, const NtpHistoryQuery *query, NtpHistoryPage *result) {
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    int rc = -1, step;

    memset(result, 0, sizeof(*result));
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) goto done;
    sqlite3_busy_timeout(db, 750);
    if (sqlite3_exec(db, "BEGIN", NULL, NULL, NULL) != SQLITE_OK) goto done;
    if (select_clients(db, query, 1, &stmt) != 0 || sqlite3_step(stmt) != SQLITE_ROW) goto done;
    result->total = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (select_clients(db, query, 0, &stmt) != 0) goto done;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        NtpHistoryRow *row = &result->rows[result->count++];
        snprintf(row->nic, sizeof(row->nic), "%s", sqlite3_column_text(stmt, 0));
        row->ip = (uint32_t)sqlite3_column_int64(stmt, 1);
        row->first_seen = sqlite3_column_int64(stmt, 2);
        row->last_seen = sqlite3_column_int64(stmt, 3);
        row->requests = sqlite3_column_int64(stmt, 4);
    }
    if (step != SQLITE_DONE) goto done;
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT DISTINCT nic FROM client_days ORDER BY nic LIMIT ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        goto done;
    sqlite3_bind_int(stmt, 1, NTP_HISTORY_MAX_INTERFACES);
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        snprintf(result->interfaces[result->interface_count++], IFNAMSIZ,
                 "%s", sqlite3_column_text(stmt, 0));
    }
    if (step == SQLITE_DONE) rc = 0;

done:
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rc;
}

/* ntpmon.cgi — NTP access control + traffic stats for the
 * 「服务监控及报警」tab.
 *
 * GET  ?action=stats                        (any session) → JSON
 * GET  ?action=history                      (any session) → JSON
 * POST ?action=acl_op&op=add|remove&...     (root only, CSRF) → JSON
 *
 * ACL semantics (chrony 3.4): additions apply at run time via `chronyc
 * allow|deny` (instant, no restart) and persist to the managed file;
 * removals rewrite the file and restart chronyd — see ntpmon.h.
 */
#include "common.h"
#include "auth.h"
#include "gate.h"
#include "ntpmon.h"
#include "ntp_history.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <string.h>

#define NTPMON_JSON_MAX 262144

static void json_escape_into(const char *src, char *dst, int max) {
    int i, j;
    for (i = 0, j = 0; src[i] && j < max - 4; i++) {
        unsigned char c = src[i];
        if (c == '"')       { dst[j++] = '\\'; dst[j++] = '"';  }
        else if (c == '\\') { dst[j++] = '\\'; dst[j++] = '\\'; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n';  }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r';  }
        else if (c < 0x20)  { dst[j++] = ' ';                  }
        else                 { dst[j++] = c;                     }
    }
    dst[j] = '\0';
}

static int handle_stats(void) {
    static char out[NTPMON_JSON_MAX];
    if (ntpmon_stats_json(out, sizeof(out)) < 0) {
        cgi_header("application/json");
        printf("{\"status\":\"error\",\"message\":\"统计数据过大\"}");
        return 0;
    }
    cgi_header("application/json");
    printf("%s", out);
    return 0;
}

/* The history filters are short URL values. Reject truncation, ambiguous
 * repeated parameters, and malformed escapes before interpreting them. */
static int history_param(const char *name, char *out, size_t size) {
    const char *query = get_env("QUERY_STRING");
    size_t length = strlen(name);
    int seen = 0;
    *out = '\0';
    while (*query) {
        const char *end = query + strcspn(query, "&");
        if ((size_t)(end - query) > length && query[length] == '=' &&
            strncmp(query, name, length) == 0) {
            const char *p = query + length + 1;
            size_t n = 0;
            if (seen++) return -1;
            while (p < end) {
                unsigned char c = *p++;
                if (c == '%') {
                    if (end - p < 2 || !isxdigit((unsigned char)p[0]) ||
                        !isxdigit((unsigned char)p[1])) return -1;
                    char digits[] = { p[0], p[1], 0 };
                    c = (unsigned char)strtoul(digits, NULL, 16);
                    p += 2;
                } else if (c == '+') {
                    c = ' ';
                }
                if (c == 0 || n + 1 >= size) return -1;
                out[n++] = (char)c;
            }
            out[n] = '\0';
        }
        query = *end ? end + 1 : end;
    }
    return 0;
}

static const char *history_status(uint64_t *dropped) {
    const char *path = get_env("NTPMON_NIC_FILE");
    FILE *file = fopen(*path ? path : "/var/db/ntp_nic.json", "r");
    char prefix[256], reported[16];
    long long ts;
    int interval;
    *dropped = 0;
    if (!file) return "stopped";
    if (!fgets(prefix, sizeof(prefix), file)) prefix[0] = '\0';
    fclose(file);
    if (sscanf(prefix, "{\"ts\":%lld,\"history\":{\"state\":\"%15[a-z]\",\"dropped\":%" SCNu64
                       ",\"interval\":%d}", &ts, reported, dropped, &interval) != 4)
        return "stopped";
    if (interval < 1 || llabs((long long)time(NULL) - ts) > 10 + 3LL * interval)
        return "stopped";
    if (strcmp(reported, "starting") == 0) return "starting";
    if (strcmp(reported, "degraded") == 0) return "degraded";
    if (strcmp(reported, "ok") == 0) return "ok";
    return "stopped";
}

static int history_error(const char *message) {
    cgi_header("application/json");
    printf("{\"status\":\"error\",\"message\":\"%s\"}", message);
    return 0;
}

static int handle_history(void) {
    time_t now = time(NULL);
    int64_t today = ntp_history_day(now);
    NtpHistoryQuery query = { .from_day = today - 6, .to_day = today, .ip = -1, .page = 1 };
    NtpHistoryPage result;
    char nic[IFNAMSIZ], ip[INET_ADDRSTRLEN], from[11], to[11], page[12];
    struct in_addr addr;
    struct stat info;
    uint64_t dropped;
    const char *state, *path = get_env("NTP_HISTORY_DB");

    printf("Cache-Control: no-store\r\n");
    if (strcmp(get_env("REQUEST_METHOD"), "GET") != 0)
        return history_error("请使用 GET 查询历史记录");
    if (history_param("nic", nic, sizeof(nic)) || history_param("ip", ip, sizeof(ip)) ||
        history_param("from", from, sizeof(from)) || history_param("to", to, sizeof(to)) ||
        history_param("page", page, sizeof(page)))
        return history_error("查询参数无效");
    if (strpbrk(nic, "/: \t\r\n")) return history_error("网口名称无效");
    query.nic = nic;
    if (*ip) {
        if (inet_pton(AF_INET, ip, &addr) != 1) return history_error("请输入完整 IPv4 地址");
        query.ip = ntohl(addr.s_addr);
    }
    if ((*from && ntp_history_parse_day(from, &query.from_day) != 0) ||
        (*to && ntp_history_parse_day(to, &query.to_day) != 0) || query.from_day > query.to_day)
        return history_error("日期范围无效");
    if (*page) {
        long number;
        if (strspn(page, "0123456789") != strlen(page)) return history_error("页码无效");
        errno = 0;
        number = strtol(page, NULL, 10);
        if (errno || number < 1 || number > INT_MAX) return history_error("页码无效");
        query.page = (int)number;
    }
    if (query.from_day < today - NTP_HISTORY_DAYS + 1)
        query.from_day = today - NTP_HISTORY_DAYS + 1;
    if (query.to_day > today) query.to_day = today;

    state = history_status(&dropped);
    if (!*path) path = NTP_HISTORY_DB;
    if (stat(path, &info) != 0 && errno == ENOENT) {
        memset(&result, 0, sizeof(result));
        if (!strcmp(state, "ok")) state = "degraded";
    } else if (ntp_history_read(path, &query, &result) != 0) {
        if (strcmp(state, "starting") != 0)
            return history_error("历史记录暂时无法读取，请稍后重试");
        memset(&result, 0, sizeof(result));
    }

    cgi_header("application/json");
    printf("{\"status\":\"ok\",\"total\":%" PRId64 ",\"page\":%d,\"page_size\":%d,\"server_ts\":%" PRId64 ","
           "\"history_state\":\"%s\",\"dropped\":%" PRIu64 ",\"interfaces\":[",
           result.total, query.page, NTP_HISTORY_PAGE_SIZE, (int64_t)now, state, dropped);
    for (int i = 0; i < result.interface_count; i++) {
        char escaped[IFNAMSIZ * 4];
        json_escape_into(result.interfaces[i], escaped, sizeof(escaped));
        printf("%s\"%s\"", i ? "," : "", escaped);
    }
    printf("],\"rows\":[");
    for (int i = 0; i < result.count; i++) {
        const NtpHistoryRow *row = &result.rows[i];
        char escaped[IFNAMSIZ * 4];
        json_escape_into(row->nic, escaped, sizeof(escaped));
        addr.s_addr = htonl(row->ip);
        inet_ntop(AF_INET, &addr, ip, sizeof(ip));
        printf("%s{\"nic\":\"%s\",\"ip\":\"%s\",\"first_seen\":%" PRId64
               ",\"last_seen\":%" PRId64 ",\"requests\":%" PRId64 "}",
               i ? "," : "", escaped, ip, row->first_seen, row->last_seen, row->requests);
    }
    puts("]}");
    return 0;
}

static int handle_acl_op(const SessionInfo *session) {
    char *op     = get_post_param("op");
    char *action = get_post_param("action");
    char *cidr   = get_post_param("cidr");

    cgi_header("application/json");
    if (!op || (!strcmp(op, "add") && !action) || !cidr || !*cidr) {
        printf("{\"status\":\"error\",\"message\":\"缺少参数\"}");
        return 0;
    }
    if (strcmp(op, "add") != 0 && strcmp(op, "remove") != 0) {
        printf("{\"status\":\"error\",\"message\":\"无效的操作\"}");
        return 0;
    }
    if (strcmp(op, "add") == 0 &&
        strcmp(action, "allow") != 0 && strcmp(action, "deny") != 0) {
        printf("{\"status\":\"error\",\"message\":\"动作必须是 allow 或 deny\"}");
        return 0;
    }
    /* remove may carry an action to disambiguate when both actions exist for
     * the same prefix; when present it must still be well-formed. */
    if (strcmp(op, "remove") == 0 && action && *action &&
        strcmp(action, "allow") != 0 && strcmp(action, "deny") != 0) {
        printf("{\"status\":\"error\",\"message\":\"动作必须是 allow 或 deny\"}");
        return 0;
    }
    if (!ntpmon_cidr_valid(cidr)) {
        printf("{\"status\":\"error\",\"message\":\"无效的 CIDR 格式\"}");
        return 0;
    }

    /* clear pre-checks against the managed file (helper re-validates) */
    NtpAclRule rules[NTPMON_MAX_RULES];
    int n = ntpmon_acl_load(rules, NTPMON_MAX_RULES);
    int idx = (n >= 0) ? ntpmon_acl_find(rules, n, action, cidr) : -1;
    if (strcmp(op, "add") == 0 && idx >= 0) {
        printf("{\"status\":\"error\",\"message\":\"规则已存在\"}");
        return 0;
    }
    if (strcmp(op, "remove") == 0 && idx < 0) {
        printf("{\"status\":\"error\",\"message\":\"规则不存在\"}");
        return 0;
    }

    /* A remove without an explicit action still resolves to the matched
     * rule's action, so the helper never has to guess between two lines. */
    if (strcmp(op, "remove") == 0 && (!action || !*action) && idx >= 0)
        action = rules[idx].action;

    char err[512], esc[1024];
    if (ntpmon_acl_apply(op, action, cidr, err, sizeof(err)) < 0) {
        json_escape_into(err, esc, sizeof(esc));
        printf("{\"status\":\"error\",\"message\":\"%s\"}", esc);
        return 0;
    }

    char detail[160];
    if (strcmp(op, "add") == 0)
        snprintf(detail, sizeof(detail), "新增 %s %s", action, cidr);
    else
        snprintf(detail, sizeof(detail), "删除 %s %s（chrony 已重启重载）",
                 (action && *action) ? action : "", cidr);
    auth_audit_log(session->user_id, "ntp_acl_change", session->user_id,
                   detail, getenv("REMOTE_ADDR"));

    printf("{\"status\":\"ok\",\"message\":\"%s\"}",
           strcmp(op, "add") == 0 ? "规则已添加并即时生效" : "规则已删除（chrony 已重启）");
    return 0;
}

int main(void) {
    SessionInfo session;
    if (!gate_json_session(&session)) return 0;

    const char *qs = get_env("QUERY_STRING");
    char action[16] = "";
    if (strncmp(qs, "action=", 7) == 0) {
        int i;
        for (i = 0; i < 15 && qs[7+i] && qs[7+i] != '&'; i++)
            action[i] = qs[7+i];
        action[i] = '\0';
    }

    if (strcmp(action, "stats") == 0) {
        auth_cleanup();
        return handle_stats();
    }
    if (strcmp(action, "history") == 0) {
        auth_cleanup();
        return handle_history();
    }

    if (strcmp(action, "acl_op") == 0) {
        if (!gate_require_role(&session, "root")) {
            auth_cleanup();
            return 0;
        }
        const char *csrf = get_post_param("csrf_token");
        if (!gate_require_csrf(&session, csrf)) {
            auth_cleanup();
            return 0;
        }
        int rc = handle_acl_op(&session);
        auth_cleanup();
        return rc;
    }

    cgi_header("application/json");
    printf("{\"status\":\"error\",\"message\":\"Invalid action\"}");
    auth_cleanup();
    return 0;
}

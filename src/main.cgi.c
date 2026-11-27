/* main.cgi — Phase 2: auth gate using SQLite sessions
 * Validates session_id cookie, outputs control panel HTML template.
 */
#include "common.h"
#include "auth.h"
#include "gate.h"

int main(void) {
    /* Request gate (page mode): emits 302 → /index.html on failure.
     * No cookie → reject without touching the DB (cheap path preserved). */
    SessionInfo session;
    if (!gate_page_session(&session)) return 0;

    /* ADR-0002: days until expiry for the warning banner (needs g_db) */
    int days_left = auth_user_days_left(session.user_id);

    auth_cleanup();//断开数据库链接，省资源

    printf("Cache-Control: no-store\r\n");
    cgi_header("text/html; charset=utf-8");

    /* Inject current user info for frontend JS */
    printf("<script>window._currentUser={id:%d,username:\"%s\",role:\"%s\",csrf:\"%s\",daysLeft:%d};</script>\n",
           session.user_id, session.username, session.role, session.csrf_token,
           days_left);

    FILE *fp = fopen("/home/www/control_panel.html", "r");
    if (!fp) {
        printf("<html><body><h2>Error</h2><p>Page template not found</p></body></html>");
        return 0;
    }

    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        fwrite(buf, 1, n, stdout);
    fclose(fp);

    return 0;
}

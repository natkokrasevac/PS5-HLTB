/*
 * PlayTime - PS5 payload that serves a web UI listing installed games and their play time.
 *
 *   main.c    wiring: routes requests to the modules below
 *   games.c   goal: reads installed games from app.db
 *   hltb.c    native PS5 HowLongToBeat login, per-game selection & background auto-sync
 *   server.c  minimal HTTP server (GET, plus POST for play time edits and HLTB sync)
 *   web/index.html  the web page, embedded into the payload at build time
 *
 * Open the UI on the PS5 browser (launched automatically) or from any device
 * on the same network at http://<ps5-ip>:<PS5_HLTB_PORT from config.h>
 */

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "config.h"
#include "games.h"
#include "hltb.h"
#include "server.h"
#include "shortcut.h"

/*
 * Embed web/index.html into the payload at build time (no external tools
 * needed). Defines: const uint8_t web_index_html[]; const size_t web_index_html_size;
 * The path is relative to the directory `make` runs in.
 */
#define INCASSET(name, file)                    \
    __asm__(".section .rodata\n"                \
            ".global " #name "\n"               \
            ".global " #name "_end\n"           \
            ".global " #name "_size\n"          \
            ".align 16\n"                       \
            #name ":\n"                         \
            ".incbin \"" file "\"\n"            \
            #name "_end:\n"                     \
            #name "_size:\n"                    \
            ".quad " #name "_end - " #name "\n" \
            ".previous\n");                     \
    extern const uint8_t name[];                \
    extern const size_t name##_size;

INCASSET(web_index_html, "web/index.html");
INCASSET(res_ps4_logo, "resources/ps4_logo.webp");
INCASSET(res_ps5_logo, "resources/ps5_logo.png");
INCASSET(res_app_icon, "resources/app_icon_sm.png");

/* Titles that are NOT listed: edit PS5_HLTB_EXCLUDED_TITLES in config.h. */
static const char *const EXCLUDED_TITLES[] = {PS5_HLTB_EXCLUDED_TITLES};

int sceUserServiceInitialize(void *arg);
int sceUserServiceGetUserName(int user_id, char *name, size_t size);
int sceSystemServiceLaunchWebBrowser(const char *uri, void *arg);

typedef struct {
    const char *database_path;
    const char *hltb_database_path;
    int port;
    int auto_browser;
    int listen_fd;
    int rebind_requested;
    uint32_t firmware_version;
} context_t;

#define PORT_CONFIG_PATH "/data/ps5_hltb.port"
#define AUTO_BROWSER_CONFIG_PATH "/data/ps5_hltb.autobrowser"
#define PORT_FALLBACK_MAX 20

enum {
    PORT_FREE = 0,
    PORT_IS_HLTB = 1,
    PORT_IN_USE_OTHER = 2
};

static int probe_port(int port);
static int load_configured_port(void);
static int save_configured_port(int port);
static int load_auto_browser(void);
static int save_auto_browser(int enabled);

static void format_firmware(char *buffer, size_t size, uint32_t version) {
    unsigned int major = ((version >> 28) & 0xFu) * 10u + ((version >> 24) & 0xFu);
    unsigned int minor = ((version >> 20) & 0xFu) * 10u + ((version >> 16) & 0xFu);

    snprintf(buffer, size, "%02u.%02u", major, minor);
}

static void send_json_error(int fd, int status, const char *message) {
    char body[384];
    char escaped[256];
    size_t pos = 0;

    for(; *message && pos + 2 < sizeof escaped; message++) {
        if(*message == '"' || *message == '\\') {
            escaped[pos++] = '\\';
            escaped[pos++] = *message;
        } else if((unsigned char)*message >= 0x20u) {
            escaped[pos++] = *message;
        }
    }
    escaped[pos] = '\0';
    snprintf(body, sizeof body, "{\"error\":\"%s\"}", escaped);
    server_send(fd, status, "application/json; charset=utf-8", body,
                strlen(body), 0);
}

static int hex_val(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Looks up key in a raw query/form string ("a=1&b=2") and percent-decodes it. */
static int query_get(const char *query, const char *key, char *value,
                     size_t value_size) {
    size_t key_len = strlen(key);
    const char *p = query;

    if(!p) {
        return -1;
    }

    while(*p) {
        const char *end = strchr(p, '&');
        size_t span = end ? (size_t)(end - p) : strlen(p);

        if(span >= key_len + 1 && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            const char *src = p + key_len + 1;
            const char *src_end = p + span;
            size_t out = 0;

            while(src < src_end) {
                char c = *src++;
                if(c == '+') {
                    c = ' ';
                } else if(c == '%' && src + 2 <= src_end) {
                    int hi = hex_val(src[0]);
                    int lo = hex_val(src[1]);
                    if(hi >= 0 && lo >= 0) {
                        c = (char)((hi << 4) | lo);
                        src += 2;
                    }
                }
                if(out + 1 >= value_size) {
                    return -1;
                }
                value[out++] = c;
            }
            value[out] = '\0';
            return 0;
        }
        if(!end) {
            break;
        }
        p = end + 1;
    }
    return -1;
}

/* Looks up key in either req->body (form-urlencoded) or req->query. */
static int param_get(const server_request_t *req, const char *key, char *value,
                     size_t value_size) {
    if(req->body && req->body[0] &&
       query_get(req->body, key, value, value_size) == 0) {
        return 0;
    }
    return query_get(req->query, key, value, value_size);
}

/* POST /api/playtime?id=<TITLEID>&user=<userId>&value=<units> */
static void handle_set_playtime(int fd, const server_request_t *req,
                                const context_t *ctx) {
    char id[32];
    char user[24];
    char number[24];
    char error[256];
    char *end = NULL;
    long long value;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(query_get(req->query, "id", id, sizeof id) != 0 ||
       query_get(req->query, "user", user, sizeof user) != 0 ||
       query_get(req->query, "value", number, sizeof number) != 0 ||
       number[0] == '\0') {
        send_json_error(fd, 400, "Missing or invalid parameters.");
        return;
    }
    value = strtoll(number, &end, 10);
    if(!end || *end != '\0') {
        send_json_error(fd, 400, "Value must be a whole number.");
        return;
    }
    if(games_set_playtime(ctx->database_path, id, user, value, error,
                          sizeof error) != 0) {
        send_json_error(fd, 500, error);
        return;
    }
    hltb_update_snapshot_entry(ctx->hltb_database_path, user, id, value);
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* POST /api/hltb/config?user=<userId>&auto=<0|1> */
static void handle_hltb_config(int fd, const server_request_t *req,
                               const context_t *ctx) {
    char user[24] = {0};
    char auto_str[8] = {0};
    char error[256];
    int auto_sync = 1;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    (void)param_get(req, "user", user, sizeof user);
    if(param_get(req, "auto", auto_str, sizeof auto_str) == 0) {
        auto_sync = strcmp(auto_str, "0") != 0;
    }
    if(hltb_save_config(ctx->hltb_database_path, user, auto_sync, error,
                        sizeof error) != 0) {
        send_json_error(fd, 500, error);
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* POST /api/hltb/login  (form-urlencoded body: user, username, password, token, cookie, ua) */
static void handle_hltb_login(int fd, const server_request_t *req,
                              const context_t *ctx) {
    char user[24] = {0};
    char username[128] = {0};
    char password[256] = {0};
    char token[4096] = {0};
    char cookie[2048] = {0};
    char ua[256] = {0};
    char error[256] = {0};

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    (void)param_get(req, "user", user, sizeof user);
    (void)param_get(req, "username", username, sizeof username);
    (void)param_get(req, "password", password, sizeof password);
    (void)param_get(req, "token", token, sizeof token);
    (void)param_get(req, "cookie", cookie, sizeof cookie);
    (void)param_get(req, "ua", ua, sizeof ua);

    if(hltb_login(ctx->hltb_database_path, user, username, password, token,
                  cookie, ua, error, sizeof error) != 0) {
        send_json_error(fd, 400, error[0] ? error : "HLTB login failed.");
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* POST /api/hltb/logout[?user=<userId>] */
static void handle_hltb_logout(int fd, const server_request_t *req,
                               const context_t *ctx) {
    char user[24] = {0};
    char error[256] = {0};

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    (void)param_get(req, "user", user, sizeof user);
    if(hltb_logout(ctx->hltb_database_path, user, error, sizeof error) != 0) {
        send_json_error(fd, 500, error);
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* POST /api/hltb/select?user=<userId>&id=<TITLEID>[&selected=<0|1>][&hltb_id=<id>][&list=<playing|backlog|completed>] */
static void handle_hltb_select(int fd, const server_request_t *req,
                               const context_t *ctx) {
    char user[24] = {0};
    char id[8192] = {0};
    char title[256] = {0};
    char sel_str[8] = {0};
    char gid_str[24] = {0};
    char list_str[16] = {0};
    char error[256] = {0};
    int selected = 0;
    long long custom_hltb_id = -1;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(param_get(req, "user", user, sizeof user) != 0 ||
       param_get(req, "id", id, sizeof id) != 0 ||
       param_get(req, "selected", sel_str, sizeof sel_str) != 0) {
        send_json_error(fd, 400, "Missing or invalid parameters.");
        return;
    }
    selected = strcmp(sel_str, "0") != 0;
    (void)param_get(req, "title", title, sizeof title);
    if(param_get(req, "hltb_id", gid_str, sizeof gid_str) == 0 && gid_str[0]) {
        custom_hltb_id = strtoll(gid_str, NULL, 10);
    }
    (void)param_get(req, "list", list_str, sizeof list_str);

    if(hltb_select_game(ctx->hltb_database_path, user, id, title, selected,
                        custom_hltb_id, list_str, error, sizeof error) != 0) {
        send_json_error(fd, 500, error);
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* POST /api/hltb/sync[?force=1] */
static void handle_hltb_sync(int fd, const server_request_t *req,
                             const context_t *ctx) {
    char force_str[8] = {0};
    char error[256] = {0};
    char resp[128];
    int force = 0;
    int synced = 0;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(param_get(req, "force", force_str, sizeof force_str) == 0) {
        force = strcmp(force_str, "1") == 0;
    }
    if(hltb_sync_selected(ctx->database_path, ctx->hltb_database_path, force,
                          &synced, error, sizeof error) != 0) {
        if(strstr(error, "session expired") || strstr(error, "401") || strstr(error, "403")) {
            hltb_notify_session_expired();
        }
        send_json_error(fd, 400, error[0] ? error : "HLTB sync failed.");
        return;
    }
    if(synced > 0) {
        ps5_notify("PS5-HLTB: Synced %d game(s) to HowLongToBeat", synced);
    } else {
        ps5_notify("PS5-HLTB: Selected games are up to date");
    }
    snprintf(resp, sizeof resp, "{\"ok\":true,\"synced\":%d}", synced);
    server_send(fd, 200, "application/json; charset=utf-8", resp, strlen(resp), 0);
}

/* POST /api/hltb/pull[?user=<ps5UserId>] */
static void handle_hltb_pull(int fd, const server_request_t *req,
                             const context_t *ctx) {
    char user[32] = {0};
    char error[256] = {0};
    size_t length = 0;
    char *json;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    (void)param_get(req, "user", user, sizeof user);

    json = hltb_pull_from_hltb_json(ctx->database_path, ctx->hltb_database_path,
                                    user, &length, error, sizeof error);
    if(!json) {
        send_json_error(fd, 400, error[0] ? error : "Pull from HLTB failed.");
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
    free(json);
}

/* POST /api/hltb/match-all */
static void handle_hltb_match_all(int fd, const server_request_t *req,
                                  const context_t *ctx) {
    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    (void)hltb_auto_match_library(ctx->database_path, ctx->hltb_database_path, 1);
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* GET /api/hltb/search?q=<query> */
static void handle_hltb_search(int fd, const server_request_t *req,
                               const context_t *ctx) {
    char query[256] = {0};
    char error[256] = {0};
    size_t length = 0;

    (void)ctx;
    if(param_get(req, "q", query, sizeof query) != 0 || !query[0]) {
        send_json_error(fd, 400, "Missing search query parameter 'q'.");
        return;
    }

    char *json = hltb_search_suggestions_json(query, &length, error, sizeof error);
    if(!json) {
        send_json_error(fd, 500, error[0] ? error : "Search failed.");
        return;
    }

    server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
    free(json);
}

/* GET /api/shortcut/status */
static void handle_shortcut_status(int fd, const server_request_t *req,
                                   const context_t *ctx) {
    (void)ctx;
    if(strcmp(req->method, "GET") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    int installed = shortcut_is_installed();
    char resp[64];
    snprintf(resp, sizeof resp, "{\"installed\":%s}", installed ? "true" : "false");
    server_send(fd, 200, "application/json; charset=utf-8", resp, strlen(resp), 0);
}

/* POST /api/shortcut/install */
static void handle_shortcut_install(int fd, const server_request_t *req,
                                    const context_t *ctx) {
    char error[256] = {0};

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }

    if(shortcut_install(ctx->port, res_app_icon, res_app_icon_size, error, sizeof error) != 0) {
        send_json_error(fd, 500, error[0] ? error : "Failed to install shortcut.");
        return;
    }

    ps5_notify("PS5-HLTB\nShortcut added to Media tab!");
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true,\"installed\":true}", 28, 0);
}

/* POST /api/shortcut/remove */
static void handle_shortcut_remove(int fd, const server_request_t *req,
                                   const context_t *ctx) {
    char error[256] = {0};
    (void)ctx;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }

    if(shortcut_uninstall(error, sizeof error) != 0) {
        send_json_error(fd, 500, error[0] ? error : "Failed to remove shortcut.");
        return;
    }

    ps5_notify("PS5-HLTB\nShortcut removed from Media tab");
    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true,\"installed\":false}", 29, 0);
}

/* POST /api/category?id=<titleId>&category=<PS5|PS4|Other|Apps|AUTO> */
static void handle_set_category(int fd, const server_request_t *req,
                                const context_t *ctx) {
    char id[32] = {0};
    char category[32] = {0};
    char error[256] = {0};

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(param_get(req, "id", id, sizeof id) != 0 || !id[0] ||
       param_get(req, "category", category, sizeof category) != 0 || !category[0]) {
        send_json_error(fd, 400, "Missing id or category parameter.");
        return;
    }

    if(hltb_set_title_category(ctx->hltb_database_path, id, category, error, sizeof error) != 0) {
        send_json_error(fd, 500, error[0] ? error : "Failed to set category.");
        return;
    }

    server_send(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, 0);
}

/* GET /api/backup/status */
static void handle_backup_status(int fd, const server_request_t *req,
                                 const context_t *ctx) {
    char error[256] = {0};
    size_t length = 0;
    char *json;

    if(strcmp(req->method, "GET") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    json = hltb_backup_status_json(ctx->database_path, ctx->hltb_database_path,
                                   &length, error, sizeof error);
    if(!json) {
        send_json_error(fd, 500, error[0] ? error : "Failed to read backup status.");
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
    free(json);
}

/* GET /api/backup/export */
static void handle_backup_export(int fd, const server_request_t *req,
                                 const context_t *ctx) {
    char error[256] = {0};
    size_t length = 0;
    char *json;

    if(strcmp(req->method, "GET") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    json = hltb_backup_export_json(ctx->database_path, ctx->hltb_database_path,
                                   &length, error, sizeof error);
    if(!json) {
        send_json_error(fd, 500, error[0] ? error : "Failed to export backup.");
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
    free(json);
}

/* POST /api/backup/restore-snapshot?mode=higher|overwrite */
static void handle_backup_restore_snapshot(int fd, const server_request_t *req,
                                           const context_t *ctx) {
    char mode[16] = {0};
    char error[256] = {0};
    size_t length = 0;
    int overwrite = 0;
    char *json;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(param_get(req, "mode", mode, sizeof mode) == 0 &&
       strcmp(mode, "overwrite") == 0) {
        overwrite = 1;
    }
    json = hltb_backup_restore_snapshot_json(ctx->database_path,
                                             ctx->hltb_database_path,
                                             overwrite, &length,
                                             error, sizeof error);
    if(!json) {
        send_json_error(fd, 500, error[0] ? error : "Failed to restore snapshot.");
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
    free(json);
}

/* POST /api/backup/import?mode=higher|overwrite */
static void handle_backup_import(int fd, const server_request_t *req,
                                 const context_t *ctx) {
    char mode[16] = {0};
    char error[256] = {0};
    size_t length = 0;
    int overwrite = 0;
    char *json;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(!req->body || req->body_length == 0) {
        send_json_error(fd, 400, "Empty backup file.");
        return;
    }
    if(param_get(req, "mode", mode, sizeof mode) == 0 &&
       strcmp(mode, "overwrite") == 0) {
        overwrite = 1;
    }
    json = hltb_backup_import_json(ctx->database_path, ctx->hltb_database_path,
                                   req->body, overwrite, &length,
                                   error, sizeof error);
    if(!json) {
        send_json_error(fd, 500, error[0] ? error : "Failed to import backup.");
        return;
    }
    server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
    free(json);
}

/* POST /api/config/port?port=<1024-65535> */
static void handle_set_port(int fd, const server_request_t *req,
                            context_t *ctx) {
    char port_str[16] = {0};
    char *end = NULL;
    long new_port;
    char resp[128];

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(param_get(req, "port", port_str, sizeof port_str) != 0 || !port_str[0]) {
        send_json_error(fd, 400, "Missing port parameter.");
        return;
    }
    new_port = strtol(port_str, &end, 10);
    if(!end || *end != '\0' || new_port < 1024 || new_port > 65535) {
        send_json_error(fd, 400, "Port must be between 1024 and 65535.");
        return;
    }
    if((int)new_port == ctx->port) {
        (void)save_configured_port((int)new_port);
        snprintf(resp, sizeof resp, "{\"ok\":true,\"port\":%ld,\"changed\":false}", new_port);
        server_send(fd, 200, "application/json; charset=utf-8", resp, strlen(resp), 0);
        return;
    }
    if(probe_port((int)new_port) != PORT_FREE) {
        send_json_error(fd, 400, "That port is already in use.");
        return;
    }
    if(save_configured_port((int)new_port) != 0) {
        send_json_error(fd, 500, "Failed to save port configuration.");
        return;
    }
    if(shortcut_is_installed()) {
        char sc_err[128] = {0};
        (void)shortcut_install((int)new_port, res_app_icon, res_app_icon_size,
                               sc_err, sizeof sc_err);
    }

    snprintf(resp, sizeof resp, "{\"ok\":true,\"port\":%ld,\"changed\":true}", new_port);
    server_send(fd, 200, "application/json; charset=utf-8", resp, strlen(resp), 0);

    ctx->port = (int)new_port;
    ctx->rebind_requested = 1;
    if(ctx->listen_fd >= 0) {
        close(ctx->listen_fd);
        ctx->listen_fd = -1;
    }
}

/* POST /api/config/browser?auto=<0|1> */
static void handle_set_auto_browser(int fd, const server_request_t *req,
                                    context_t *ctx) {
    char auto_str[8] = {0};
    char resp[64];
    int enabled = 1;

    if(strcmp(req->method, "POST") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }
    if(!req->has_custom_header) {
        send_json_error(fd, 403, "Missing " PS5_HLTB_CSRF_HEADER " header.");
        return;
    }
    if(param_get(req, "auto", auto_str, sizeof auto_str) != 0 || !auto_str[0]) {
        send_json_error(fd, 400, "Missing auto parameter.");
        return;
    }
    enabled = strcmp(auto_str, "0") != 0 ? 1 : 0;
    if(save_auto_browser(enabled) != 0) {
        send_json_error(fd, 500, "Failed to save browser setting.");
        return;
    }
    ctx->auto_browser = enabled;
    snprintf(resp, sizeof resp, "{\"ok\":true,\"autoBrowser\":%s}",
             enabled ? "true" : "false");
    server_send(fd, 200, "application/json; charset=utf-8", resp, strlen(resp), 0);
}

static void handle_request(int fd, const server_request_t *req, void *user) {
    context_t *ctx = (context_t *)user;
    const char *path = req->path;

    if(strcmp(path, "/api/config/port") == 0) {
        handle_set_port(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/config/browser") == 0) {
        handle_set_auto_browser(fd, req, ctx);
        return;
    }

    if(strcmp(path, "/api/backup/status") == 0) {
        handle_backup_status(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/backup/export") == 0) {
        handle_backup_export(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/backup/restore-snapshot") == 0) {
        handle_backup_restore_snapshot(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/backup/import") == 0) {
        handle_backup_import(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/category") == 0) {
        handle_set_category(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/shortcut/status") == 0) {
        handle_shortcut_status(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/shortcut/install") == 0) {
        handle_shortcut_install(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/shortcut/remove") == 0) {
        handle_shortcut_remove(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/playtime") == 0) {
        handle_set_playtime(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/config") == 0) {
        handle_hltb_config(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/login") == 0) {
        handle_hltb_login(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/logout") == 0) {
        handle_hltb_logout(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/select") == 0) {
        handle_hltb_select(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/sync") == 0) {
        handle_hltb_sync(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/pull") == 0) {
        handle_hltb_pull(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/match-all") == 0) {
        handle_hltb_match_all(fd, req, ctx);
        return;
    }
    if(strcmp(path, "/api/hltb/search") == 0) {
        handle_hltb_search(fd, req, ctx);
        return;
    }
    if(strcmp(req->method, "GET") != 0) {
        server_send(fd, 405, "text/plain", "Method not allowed", 18, 0);
        return;
    }

    if(strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        server_send(fd, 200, "text/html; charset=utf-8", (const char *)web_index_html,
                    web_index_html_size, 0);
    } else if(strcmp(path, "/resources/ps4_logo.webp") == 0 || strcmp(path, "/ps4_logo.webp") == 0) {
        server_send(fd, 200, "image/webp", (const char *)res_ps4_logo,
                    res_ps4_logo_size, 1);
    } else if(strcmp(path, "/resources/ps5_logo.png") == 0 || strcmp(path, "/ps5_logo.png") == 0) {
        server_send(fd, 200, "image/png", (const char *)res_ps5_logo,
                    res_ps5_logo_size, 1);
    } else if(strcmp(path, "/resources/app_icon.png") == 0 || strcmp(path, "/favicon.ico") == 0) {
        server_send(fd, 200, "image/png", (const char *)res_app_icon,
                    res_app_icon_size, 1);
    } else if(strcmp(path, "/api/info") == 0) {
        char ip[64];
        char firmware[16];
        char body[768];

        /* Branding strings come from config.h; avoid " and \ in them. */
        server_local_ip(ip, sizeof ip);
        format_firmware(firmware, sizeof firmware, ctx->firmware_version);
        snprintf(body, sizeof body,
                 "{\"ip\":\"%s\",\"port\":%d,\"autoBrowser\":%s,\"firmware\":\"%s\","
                 "\"version\":\"%s\",\"name\":\"%s\",\"tagline\":\"%s\","
                 "\"author\":\"%s\",\"repo\":\"%s\",\"csrf\":\"%s\"}",
                 ip, ctx->port, ctx->auto_browser ? "true" : "false",
                 firmware, PAYLOAD_VERSION, PS5_HLTB_APP_NAME,
                 PS5_HLTB_TAGLINE, PS5_HLTB_AUTHOR, PS5_HLTB_REPO_URL,
                 PS5_HLTB_CSRF_HEADER);
        server_send(fd, 200, "application/json; charset=utf-8", body,
                    strlen(body), 0);
    } else if(strcmp(path, "/api/games") == 0) {
        char error[256];
        size_t length = 0;
        char *json = games_list_json(ctx->database_path, ctx->hltb_database_path,
                                     &length, error, sizeof error);

        if(!json) {
            send_json_error(fd, 500, error);
            return;
        }
        hltb_snapshot_playtime(ctx->database_path, ctx->hltb_database_path);
        server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
        free(json);
    } else if(strcmp(path, "/api/hltb") == 0) {
        char error[256];
        size_t length = 0;
        char *json = hltb_state_json(ctx->hltb_database_path, &length, error,
                                     sizeof error);

        if(!json) {
            send_json_error(fd, 500, error);
            return;
        }
        hltb_snapshot_playtime(ctx->database_path, ctx->hltb_database_path);
        server_send(fd, 200, "application/json; charset=utf-8", json, length, 0);
        free(json);
    } else if(strncmp(path, "/icon/", 6) == 0) {
        char title_id[32];
        char icon[256];
        size_t len = strlen(path + 6);

        if(len >= 8 && len <= 24 && strcmp(path + 6 + (len - 4), ".png") == 0) {
            size_t id_len = len - 4;
            if(id_len + 1 < sizeof title_id) {
                memcpy(title_id, path + 6, id_len);
                title_id[id_len] = '\0';
                if(games_icon_path(ctx->database_path, title_id, icon,
                                   sizeof icon) == 0 &&
                   server_send_file(fd, icon, "image/png") == 0) {
                    return;
                }
            }
        }
        server_send(fd, 404, "text/plain", "Not found", 9, 0);
    } else {
        server_send(fd, 404, "text/plain", "Not found", 9, 0);
    }
}

/* User IDs in app.db table names are the decimal console user IDs. */
static int resolve_user_name(const char *user_id, char *name, size_t size) {
    char raw[32] = {0};
    char *end = NULL;
    long id = strtol(user_id, &end, 10);

    if(!end || *end != '\0' || id <= 0 || size < sizeof raw) {
        return -1;
    }
    if(sceUserServiceGetUserName((int)id, raw, sizeof raw) != 0 || !raw[0]) {
        return -1;
    }
    raw[sizeof raw - 1] = '\0';
    snprintf(name, size, "%s", raw);
    return 0;
}

static void launch_ps5_browser(int port) {
    char url[64];

    snprintf(url, sizeof url, "http://127.0.0.1:%d", port);
    (void)sceSystemServiceLaunchWebBrowser(url, NULL);
}

static int load_configured_port(void) {
    FILE *f = fopen(PORT_CONFIG_PATH, "r");
    int port = PS5_HLTB_PORT;

    if(f) {
        int val = 0;
        if(fscanf(f, "%d", &val) == 1 && val >= 1024 && val <= 65535) {
            port = val;
        }
        fclose(f);
    }
    return port;
}

static int save_configured_port(int port) {
    FILE *f = fopen(PORT_CONFIG_PATH, "w");
    if(!f) {
        return -1;
    }
    fprintf(f, "%d\n", port);
    fclose(f);
    return 0;
}

static int load_auto_browser(void) {
    FILE *f = fopen(AUTO_BROWSER_CONFIG_PATH, "r");
    int enabled = 1;

    if(f) {
        int val = 1;
        if(fscanf(f, "%d", &val) == 1) {
            enabled = val ? 1 : 0;
        }
        fclose(f);
    }
    return enabled;
}

static int save_auto_browser(int enabled) {
    FILE *f = fopen(AUTO_BROWSER_CONFIG_PATH, "w");
    if(!f) {
        return -1;
    }
    fprintf(f, "%d\n", enabled ? 1 : 0);
    fclose(f);
    return 0;
}

static int probe_port(int port) {
    int sock;
    struct sockaddr_in addr;
    struct timeval tv;
    int res;

    sock = socket(AF_INET, SOCK_STREAM, 0);
    if(sock < 0) {
        return PORT_FREE;
    }

    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    tv.tv_sec = 0;
    tv.tv_usec = 300000; /* 300ms probe timeout */
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    res = connect(sock, (struct sockaddr *)&addr, sizeof addr);
    if(res == 0) {
        const char probe[] = "GET /api/info HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        char buf[1024];
        size_t total = 0;
        ssize_t n;

        (void)write(sock, probe, sizeof(probe) - 1);
        while(total + 1 < sizeof buf) {
            n = recv(sock, buf + total, sizeof buf - 1 - total, 0);
            if(n <= 0) {
                break;
            }
            total += (size_t)n;
        }
        buf[total] = '\0';
        close(sock);

        if(strstr(buf, "\"name\":\"" PS5_HLTB_APP_NAME "\"") != NULL) {
            return PORT_IS_HLTB;
        }
        return PORT_IN_USE_OTHER;
    }

    close(sock);
    return PORT_FREE;
}

int main(void) {
    context_t ctx;
    int configured_port;
    int listen_fd = -1;
    int offset;

    /* Prevent signal drops (e.g. SIGHUP on network disconnect) from killing the payload */
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);

    configured_port = load_configured_port();
    ctx.database_path = APP_DB_PATH;
    ctx.hltb_database_path = HLTB_DB_PATH;
    ctx.port = configured_port;
    ctx.auto_browser = load_auto_browser();
    ctx.listen_fd = -1;
    ctx.rebind_requested = 0;
    ctx.firmware_version = kernel_get_fw_version();

    /* Probe configured port and fallback range:
     * - If PS5-HLTB is already running on any of them, open browser and exit.
     * - If another payload holds the port, move to the next free port. */
    for(offset = 0; offset < PORT_FALLBACK_MAX; offset++) {
        int candidate = configured_port + offset;
        int state;

        if(candidate > 65535) {
            break;
        }
        state = probe_port(candidate);
        if(state == PORT_IS_HLTB) {
            klog_printf("[PS5-HLTB] PS5-HLTB is already running on port %d (PID %d exiting)\n",
                        candidate, (int)getpid());
            ps5_notify("PS5-HLTB is already running\nOpening browser...");
            launch_ps5_browser(candidate);
            return 0;
        }
        if(state == PORT_IN_USE_OTHER) {
            klog_printf("[PS5-HLTB] Port %d in use by another app, trying next port...\n",
                        candidate);
            continue;
        }
        listen_fd = server_start(candidate);
        if(listen_fd >= 0) {
            ctx.port = candidate;
            ctx.listen_fd = listen_fd;
            break;
        }
        klog_printf("[PS5-HLTB] Could not bind port %d, trying next port...\n", candidate);
    }

    if(listen_fd < 0) {
        klog_printf("[PS5-HLTB] Failed to find a free port starting at %d\n", configured_port);
        ps5_notify("PS5-HLTB: No free port available\nstarting from %d", configured_port);
        return 1;
    }

    /* Name shown in the running-process list (see config.h). */
    syscall(SYS_thr_set_name, -1, PAYLOAD_PROCESS_NAME);

    klog_printf("[PS5-HLTB] Starting %s %s (PID=%d, port=%d)\n",
                PS5_HLTB_APP_NAME, PAYLOAD_VERSION, (int)getpid(), ctx.port);

    (void)sceUserServiceInitialize(NULL);
    games_set_user_name_resolver(resolve_user_name);
    games_set_excluded(EXCLUDED_TITLES,
                       sizeof EXCLUDED_TITLES / sizeof EXCLUDED_TITLES[0]);

    klog_printf("[PS5-HLTB] HTTP server listening on port %d (fd=%d)\n",
                ctx.port, listen_fd);

    if(ctx.port != configured_port) {
        ps5_notify("PS5-HLTB %s\nPort %d busy, using %d",
                   PAYLOAD_VERSION, configured_port, ctx.port);
    } else {
        ps5_notify("PS5-HLTB %s\nReady on port %d", PAYLOAD_VERSION, ctx.port);
    }

    /* Automatically sync selected HLTB games on PS5 ELF startup and in background */
    hltb_start_auto_sync_thread(ctx.database_path, ctx.hltb_database_path);

    if(ctx.auto_browser) {
        launch_ps5_browser(ctx.port);
    } else {
        klog_printf("[PS5-HLTB] Silent launch enabled; skipping auto browser open\n");
    }

    /* Main server loop with live port rebind and automatic recovery across Rest Mode */
    for(;;) {
        server_run(ctx.listen_fd, handle_request, &ctx);

        if(ctx.rebind_requested) {
            ctx.rebind_requested = 0;
            klog_printf("[PS5-HLTB] Rebinding HTTP server to port %d...\n", ctx.port);
            while((listen_fd = server_start(ctx.port)) < 0) {
                usleep(200000);
            }
            ctx.listen_fd = listen_fd;
            klog_printf("[PS5-HLTB] HTTP server rebound on port %d (fd=%d)\n",
                        ctx.port, listen_fd);
            ps5_notify("PS5-HLTB\nPort changed to %d", ctx.port);
            continue;
        }

        klog_printf("[PS5-HLTB] Server loop interrupted (errno=%d), recovering from rest mode...\n", errno);
        if(ctx.listen_fd >= 0) {
            close(ctx.listen_fd);
            ctx.listen_fd = -1;
        }

        /* Wait for PS5 network stack to wake up and stabilize after Rest Mode */
        sleep(2);

        while((listen_fd = server_start(ctx.port)) < 0) {
            sleep(2);
        }
        ctx.listen_fd = listen_fd;

        klog_printf("[PS5-HLTB] HTTP server recovered on port %d (fd=%d)\n",
                    ctx.port, listen_fd);
        ps5_notify("PS5-HLTB: Resumed from Rest Mode\nReady on port %d", ctx.port);

        /* Trigger a sync check after waking up */
        char sync_err[256] = {0};
        int synced = 0;
        (void)hltb_sync_selected(ctx.database_path, ctx.hltb_database_path, 0,
                                 &synced, sync_err, sizeof sync_err);
        (void)hltb_auto_match_library(ctx.database_path, ctx.hltb_database_path, 0);
    }

    return 0;
}

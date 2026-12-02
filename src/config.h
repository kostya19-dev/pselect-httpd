#ifndef CONFIG_H
#define CONFIG_H

#include <limits.h>
#include <stddef.h>

#define SERVER_NAME        "pselect-httpd/1.0"

#define DEFAULT_PORT       8080
#define DEFAULT_BIND       "0.0.0.0"
#define DEFAULT_ROOT       "./www"
#define DEFAULT_LOG        "server.log"
#define DEFAULT_INDEX      "index.html"

#define MAX_WORKERS        64
#define LISTEN_BACKLOG     4096

#define REQ_BUF_SIZE       8192
#define OUT_BUF_SIZE       8192
#define MAX_TARGET_LEN     2048

#define KEEPALIVE_TIMEOUT  10
#define HEADER_TIMEOUT     10
#define SEND_TIMEOUT       30
#define LINGER_TIMEOUT     2
#define SHUTDOWN_GRACE     5
#define RESPAWN_MIN_UPTIME 1

#define ACCEPT_BATCH       64
#define SEND_CHUNK         (256 << 10)
#define SEND_BUDGET        (1 << 20)

struct server_config {
    int         port;
    const char *bind_addr;
    char        root[PATH_MAX];
    size_t      root_len;
    int         workers;
    const char *log_path;
    int         access_log;
    const char *user;
};

extern struct server_config g_cfg;

#endif

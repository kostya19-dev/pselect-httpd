#ifndef CONN_H
#define CONN_H

#include <netinet/in.h>
#include <sys/types.h>
#include <time.h>

#include "config.h"

enum conn_state {
    CS_FREE = 0,
    CS_READING,
    CS_WRITING,
    CS_LINGER
};

struct conn {
    int             fd;
    enum conn_state state;
    char            ip[INET6_ADDRSTRLEN];
    int             port;

    char            req[REQ_BUF_SIZE];
    size_t          req_len;
    int             pipelined;

    char            out[OUT_BUF_SIZE];
    size_t          out_len;
    size_t          out_sent;

    int             file_fd;
    off_t           file_off;
    off_t           file_end;

    int             keep_alive;
    int             linger;
    int             status;
    long long       bytes_sent;
    unsigned        requests;

    char            log_method[16];
    char            log_target[256];
    char            log_version[16];

    struct timespec t_start;
    time_t          last_active;
    time_t          req_started;
};

#endif

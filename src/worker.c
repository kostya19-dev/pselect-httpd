#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "conn.h"
#include "http.h"
#include "log.h"
#include "worker.h"

#define MAX_CONNS (FD_SETSIZE - 8)

static struct conn conns[FD_SETSIZE];
static int nconns;
static int hi_fd = -1;
static time_t now;
static int stopping;
static time_t stop_deadline;
static time_t accept_paused_until;

static volatile sig_atomic_t stop_requested;

static void handle_write(struct conn *c);

static void on_stop_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static double elapsed_ms(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (double)(t1.tv_sec - t0->tv_sec) * 1e3 +
           (double)(t1.tv_nsec - t0->tv_nsec) / 1e6;
}

static void conn_close(struct conn *c)
{
    if (c->file_fd >= 0)
        close(c->file_fd);
    close(c->fd);
    c->file_fd = -1;
    c->state = CS_FREE;
    nconns--;
    while (hi_fd >= 0 && conns[hi_fd].state == CS_FREE)
        hi_fd--;
}

static void addr_to_str(const struct sockaddr_storage *sa, char *buf,
                        size_t n, int *port)
{
    if (sa->ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        inet_ntop(AF_INET, &s4->sin_addr, buf, (socklen_t)n);
        *port = ntohs(s4->sin_port);
    } else if (sa->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        inet_ntop(AF_INET6, &s6->sin6_addr, buf, (socklen_t)n);
        *port = ntohs(s6->sin6_port);
    } else {
        snprintf(buf, n, "?");
        *port = 0;
    }
}

static void accept_new(int lfd)
{
    for (int i = 0; i < ACCEPT_BATCH && nconns < MAX_CONNS; i++) {
        struct sockaddr_storage sa;
        socklen_t slen = sizeof sa;
        int fd = accept4(lfd, (struct sockaddr *)&sa, &slen,
                         SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno == EMFILE || errno == ENFILE) {
                log_msg(LL_WARN, "accept: %s, pausing accept for 1 s",
                        strerror(errno));
                accept_paused_until = now + 1;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                log_msg(LL_WARN, "accept: %s", strerror(errno));
            }
            return;
        }
        if (fd >= FD_SETSIZE) {
            log_msg(LL_WARN, "fd %d >= FD_SETSIZE, connection dropped", fd);
            close(fd);
            continue;
        }

        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        struct conn *c = &conns[fd];
        c->fd = fd;
        c->state = CS_READING;
        c->req_len = 0;
        c->pipelined = 0;
        c->out_len = c->out_sent = 0;
        c->file_fd = -1;
        c->file_off = c->file_end = 0;
        c->keep_alive = 0;
        c->linger = 0;
        c->requests = 0;
        c->last_active = now;
        c->req_started = now;
        addr_to_str(&sa, c->ip, sizeof c->ip, &c->port);

        nconns++;
        if (fd > hi_fd)
            hi_fd = fd;
    }
}

static size_t find_header_end(const char *buf, size_t len)
{
    const char *a = memmem(buf, len, "\r\n\r\n", 4);
    const char *b = memmem(buf, len, "\n\n", 2);
    if (a && (!b || a < b))
        return (size_t)(a - buf) + 4;
    if (b)
        return (size_t)(b - buf) + 2;
    return 0;
}

static int try_parse(struct conn *c)
{
    size_t end = find_header_end(c->req, c->req_len);
    if (end == 0 && c->req_len < sizeof c->req)
        return 0;

    clock_gettime(CLOCK_MONOTONIC, &c->t_start);
    c->bytes_sent = 0;
    c->linger = 0;
    strcpy(c->log_method, "-");
    strcpy(c->log_target, "-");
    strcpy(c->log_version, "-");

    if (end == 0) {
        http_error(c, 431);
        c->req_len = 0;
    } else {
        http_handle_request(c, end);
        c->req_len -= end;
        memmove(c->req, c->req + end, c->req_len);
    }
    c->state = CS_WRITING;
    return 1;
}

static void handle_read(struct conn *c)
{
    if (c->pipelined) {
        c->pipelined = 0;
        if (try_parse(c)) {
            handle_write(c);
            return;
        }
    }

    for (;;) {
        ssize_t n = recv(c->fd, c->req + c->req_len,
                         sizeof c->req - c->req_len, 0);
        if (n > 0) {
            if (c->req_len == 0)
                c->req_started = now;
            c->req_len += (size_t)n;
            c->last_active = now;
            if (try_parse(c)) {
                handle_write(c);
                return;
            }
            continue;
        }
        if (n == 0) {
            conn_close(c);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            conn_close(c);
        return;
    }
}

static void start_linger(struct conn *c)
{
    if (shutdown(c->fd, SHUT_WR) < 0) {
        conn_close(c);
        return;
    }
    c->state = CS_LINGER;
    c->req_len = 0;
    c->pipelined = 0;
    c->req_started = now;
}

static void handle_linger(struct conn *c)
{
    for (int i = 0; i < 16; i++) {
        ssize_t n = recv(c->fd, c->req, sizeof c->req, 0);
        if (n > 0)
            continue;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        conn_close(c);
        return;
    }
}

static void finish_response(struct conn *c)
{
    if (g_cfg.access_log)
        log_access(c->ip, c->port, c->log_method, c->log_target,
                   c->log_version, c->status, c->bytes_sent,
                   elapsed_ms(&c->t_start));

    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    c->requests++;

    if (!c->keep_alive || stopping) {
        if (c->linger)
            start_linger(c);
        else
            conn_close(c);
        return;
    }

    c->state = CS_READING;
    c->out_len = c->out_sent = 0;
    c->last_active = now;
    if (c->req_len > 0) {
        c->pipelined = 1;
        c->req_started = now;
    }
}

static void handle_write(struct conn *c)
{
    while (c->out_sent < c->out_len) {
        int more = c->file_fd >= 0 && c->file_off < c->file_end;
        ssize_t n = send(c->fd, c->out + c->out_sent,
                         c->out_len - c->out_sent,
                         MSG_NOSIGNAL | (more ? MSG_MORE : 0));
        if (n > 0) {
            c->out_sent += (size_t)n;
            c->bytes_sent += n;
            c->last_active = now;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        conn_close(c);
        return;
    }

    size_t budget = SEND_BUDGET;
    while (c->file_fd >= 0 && c->file_off < c->file_end) {
        if (budget == 0)
            return;

        size_t chunk = (size_t)(c->file_end - c->file_off);
        if (chunk > SEND_CHUNK)
            chunk = SEND_CHUNK;
        if (chunk > budget)
            chunk = budget;

        ssize_t n = sendfile(c->fd, c->file_fd, &c->file_off, chunk);
        if (n > 0) {
            c->bytes_sent += n;
            budget -= (size_t)n;
            c->last_active = now;
            continue;
        }
        if (n == 0) {
            log_msg(LL_WARN, "file shrank during transfer: %s", c->log_target);
            conn_close(c);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        conn_close(c);
        return;
    }

    finish_response(c);
}

static void sweep_timeouts(void)
{
    for (int fd = 0; fd <= hi_fd; fd++) {
        struct conn *c = &conns[fd];
        if (c->state == CS_FREE)
            continue;

        if (c->state == CS_READING) {
            if (c->req_len == 0) {
                if (now - c->last_active >= KEEPALIVE_TIMEOUT)
                    conn_close(c);
            } else if (now - c->req_started >= HEADER_TIMEOUT) {
                log_msg(LL_WARN, "%s:%d headers not received in %d s, closed",
                        c->ip, c->port, HEADER_TIMEOUT);
                conn_close(c);
            }
        } else if (c->state == CS_LINGER) {
            if (now - c->req_started >= LINGER_TIMEOUT)
                conn_close(c);
        } else if (now - c->last_active >= SEND_TIMEOUT) {
            log_msg(LL_WARN, "%s:%d send stalled for %d s, closed (%s)",
                    c->ip, c->port, SEND_TIMEOUT, c->log_target);
            conn_close(c);
        }
    }
}

static void begin_shutdown(int *lfd)
{
    stopping = 1;
    stop_deadline = now + SHUTDOWN_GRACE;
    close(*lfd);
    *lfd = -1;

    for (int fd = 0; fd <= hi_fd; fd++) {
        struct conn *c = &conns[fd];
        if (c->state == CS_READING && c->req_len == 0 && !c->pipelined)
            conn_close(c);
    }
    log_msg(LL_INFO, "stop requested, finishing %d active connection(s)",
            nconns);
}

void worker_run(int lfd, int worker_id)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_stop_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &sa, NULL);

    sigset_t blocked, waitmask;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGINT);
    sigprocmask(SIG_BLOCK, &blocked, &waitmask);
    sigdelset(&waitmask, SIGTERM);
    sigdelset(&waitmask, SIGINT);

    now = time(NULL);
    time_t last_sweep = now;
    log_msg(LL_INFO, "worker #%d ready (FD_SETSIZE=%d, max connections=%d)",
            worker_id, FD_SETSIZE, MAX_CONNS);

    for (;;) {
        if (stop_requested && !stopping)
            begin_shutdown(&lfd);
        if (stopping && (nconns == 0 || now >= stop_deadline))
            break;

        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int maxfd = -1;
        int pending = 0;

        if (lfd >= 0 && nconns < MAX_CONNS && now >= accept_paused_until) {
            FD_SET(lfd, &rfds);
            maxfd = lfd;
        }
        for (int fd = 0; fd <= hi_fd; fd++) {
            struct conn *c = &conns[fd];
            if (c->state == CS_READING || c->state == CS_LINGER) {
                FD_SET(fd, &rfds);
                if (c->pipelined)
                    pending = 1;
            } else if (c->state == CS_WRITING) {
                FD_SET(fd, &wfds);
            } else {
                continue;
            }
            if (fd > maxfd)
                maxfd = fd;
        }

        struct timespec timeout = { pending ? 0 : 1, 0 };
        int n = pselect(maxfd + 1, &rfds, &wfds, NULL, &timeout, &waitmask);
        now = time(NULL);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            log_msg(LL_ERROR, "pselect: %s", strerror(errno));
            break;
        }

        if (n > 0 || pending) {
            if (lfd >= 0 && FD_ISSET(lfd, &rfds))
                accept_new(lfd);

            for (int fd = 0; fd <= hi_fd; fd++) {
                struct conn *c = &conns[fd];
                if (c->state == CS_READING &&
                    (FD_ISSET(fd, &rfds) || c->pipelined))
                    handle_read(c);
                else if (c->state == CS_WRITING && FD_ISSET(fd, &wfds))
                    handle_write(c);
                else if (c->state == CS_LINGER && FD_ISSET(fd, &rfds))
                    handle_linger(c);
            }
        }

        if (now != last_sweep) {
            sweep_timeouts();
            last_sweep = now;
        }
    }

    for (int fd = 0; fd <= hi_fd; fd++)
        if (conns[fd].state != CS_FREE)
            conn_close(&conns[fd]);
    log_msg(LL_INFO, "worker #%d stopped", worker_id);
    _exit(0);
}

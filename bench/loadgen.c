#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define RECV_BUF   (256 << 10)
#define MAX_EVENTS 1024

enum cstate { C_CONNECTING, C_SENDING, C_HEADERS, C_BODY, C_IDLE, C_FAILED };

struct client {
    int         fd;
    enum cstate st;
    uint32_t    events;
    int         connected;
    size_t      sent;
    char        hdr[2048];
    size_t      hlen;
    long long   body_left;
    long long   body_bytes;
    long long   responses;
    long long   bad_status;
    double      t_req;
    double      lat_sum;
    double      lat_max;
    double      next_send;
};

struct thread_ctx {
    pthread_t      tid;
    struct client *cl;
    int            n;
    int            ep;
    long long      connect_errors;
    long long      io_errors;
    long long      server_closed;
};

static struct sockaddr_in g_addr;
static char   g_req[1024];
static size_t g_req_len;
static double g_interval;
static double g_t0, g_tend;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void fail(struct client *c)
{
    if (c->fd >= 0) {
        struct linger lg = { 1, 0 };
        setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
        close(c->fd);
        c->fd = -1;
    }
    c->st = C_FAILED;
}

static void set_events(struct thread_ctx *t, struct client *c, uint32_t ev)
{
    if (c->events == ev)
        return;
    struct epoll_event e = { .events = ev, .data.ptr = c };
    epoll_ctl(t->ep, EPOLL_CTL_MOD, c->fd, &e);
    c->events = ev;
}

static void start_connect(struct thread_ctx *t, struct client *c)
{
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (c->fd < 0) {
        t->connect_errors++;
        c->st = C_FAILED;
        return;
    }
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(c->fd, (struct sockaddr *)&g_addr, sizeof g_addr) < 0 &&
        errno != EINPROGRESS) {
        t->connect_errors++;
        fail(c);
        return;
    }
    c->st = C_CONNECTING;
    c->events = EPOLLOUT;
    struct epoll_event e = { .events = EPOLLOUT, .data.ptr = c };
    epoll_ctl(t->ep, EPOLL_CTL_ADD, c->fd, &e);
}

static void do_send(struct thread_ctx *t, struct client *c)
{
    while (c->sent < g_req_len) {
        ssize_t n = send(c->fd, g_req + c->sent, g_req_len - c->sent,
                         MSG_NOSIGNAL);
        if (n > 0) {
            c->sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            set_events(t, c, EPOLLOUT);
            return;
        }
        t->io_errors++;
        fail(c);
        return;
    }
    c->st = C_HEADERS;
    c->hlen = 0;
    set_events(t, c, EPOLLIN);
}

static void send_request(struct thread_ctx *t, struct client *c, double now)
{
    c->st = C_SENDING;
    c->sent = 0;
    c->t_req = now;
    do_send(t, c);
}

static void response_done(struct thread_ctx *t, struct client *c, double now)
{
    double lat = now - c->t_req;
    c->lat_sum += lat;
    if (lat > c->lat_max)
        c->lat_max = lat;
    c->responses++;

    if (now >= g_tend) {
        c->st = C_IDLE;
        c->next_send = 1e300;
    } else if (g_interval <= 0) {
        send_request(t, c, now);
    } else {
        c->st = C_IDLE;
        c->next_send = c->t_req + g_interval;
    }
}

static void on_read(struct thread_ctx *t, struct client *c, char *buf)
{
    for (;;) {
        ssize_t n = recv(c->fd, buf, RECV_BUF, 0);
        if (n == 0) {
            t->server_closed++;
            fail(c);
            return;
        }
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                t->io_errors++;
                fail(c);
            }
            return;
        }

        size_t off = 0, len = (size_t)n;
        while (off < len) {
            if (c->st == C_HEADERS) {
                size_t room = sizeof c->hdr - 1 - c->hlen;
                size_t take = len - off < room ? len - off : room;
                size_t old = c->hlen;
                memcpy(c->hdr + c->hlen, buf + off, take);
                c->hlen += take;
                c->hdr[c->hlen] = '\0';

                char *e = strstr(c->hdr, "\r\n\r\n");
                if (!e) {
                    if (c->hlen >= sizeof c->hdr - 1) {
                        t->io_errors++;
                        fail(c);
                        return;
                    }
                    off += take;
                    continue;
                }
                off += (size_t)(e - c->hdr) + 4 - old;

                int status = 0;
                sscanf(c->hdr, "HTTP/1.%*d %d", &status);
                if (status != 200)
                    c->bad_status++;
                char *cl = strcasestr(c->hdr, "\r\nContent-Length:");
                c->body_left = cl ? atoll(cl + 17) : 0;
                c->st = C_BODY;
                if (c->body_left == 0) {
                    response_done(t, c, now_s());
                    if (c->st == C_FAILED)
                        return;
                }
            } else if (c->st == C_BODY) {
                size_t take = len - off;
                if ((long long)take > c->body_left)
                    take = (size_t)c->body_left;
                c->body_left -= (long long)take;
                c->body_bytes += (long long)take;
                off += take;
                if (c->body_left == 0) {
                    response_done(t, c, now_s());
                    if (c->st == C_FAILED)
                        return;
                }
            } else {
                t->io_errors++;
                fail(c);
                return;
            }
        }
    }
}

static void *thread_main(void *arg)
{
    struct thread_ctx *t = arg;
    char *buf = malloc(RECV_BUF);
    struct epoll_event *evs = malloc(sizeof *evs * MAX_EVENTS);

    t->ep = epoll_create1(EPOLL_CLOEXEC);
    for (int i = 0; i < t->n; i++)
        start_connect(t, &t->cl[i]);

    for (;;) {
        double now = now_s();
        if (now >= g_tend)
            break;
        int ms = (int)((g_tend - now) * 1000) + 1;
        if (ms > 20)
            ms = 20;

        int n = epoll_wait(t->ep, evs, MAX_EVENTS, ms);
        now = now_s();
        for (int i = 0; i < n; i++) {
            struct client *c = evs[i].data.ptr;
            switch (c->st) {
            case C_CONNECTING: {
                int err = 0;
                socklen_t el = sizeof err;
                getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el);
                if (err) {
                    t->connect_errors++;
                    fail(c);
                } else {
                    c->connected = 1;
                    send_request(t, c, now);
                }
                break;
            }
            case C_SENDING:
                do_send(t, c);
                break;
            case C_HEADERS:
            case C_BODY:
            case C_IDLE:
                on_read(t, c, buf);
                break;
            case C_FAILED:
                break;
            }
        }

        if (g_interval > 0) {
            for (int i = 0; i < t->n; i++) {
                struct client *c = &t->cl[i];
                if (c->st == C_IDLE && now >= c->next_send && now < g_tend)
                    send_request(t, c, now);
            }
        }
    }

    free(buf);
    free(evs);
    return NULL;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-H host] [-p port] [-u path] [-c conns] [-t threads]\n"
        "          [-d seconds] [-i interval]\n"
        "  -i 0   request again immediately (throughput test, default)\n"
        "  -i S   one request per S seconds (connection-count test)\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *path = "/";
    int port = 8080, conns = 10, threads = 4;
    double duration = 10;

    int opt;
    while ((opt = getopt(argc, argv, "H:p:u:c:t:d:i:h")) != -1) {
        switch (opt) {
        case 'H': host = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'u': path = optarg; break;
        case 'c': conns = atoi(optarg); break;
        case 't': threads = atoi(optarg); break;
        case 'd': duration = atof(optarg); break;
        case 'i': g_interval = atof(optarg); break;
        default:  usage(argv[0]); return 2;
        }
    }
    if (conns < 1 || threads < 1 || duration <= 0) {
        usage(argv[0]);
        return 2;
    }
    if (threads > conns)
        threads = conns;

    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }

    memset(&g_addr, 0, sizeof g_addr);
    g_addr.sin_family = AF_INET;
    g_addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &g_addr.sin_addr) != 1) {
        fprintf(stderr, "bad IPv4 address: %s\n", host);
        return 2;
    }
    g_req_len = (size_t)snprintf(g_req, sizeof g_req,
        "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: loadgen\r\n\r\n",
        path, host, port);

    struct client *cl = calloc((size_t)conns, sizeof *cl);
    struct thread_ctx *tc = calloc((size_t)threads, sizeof *tc);
    for (int i = 0; i < conns; i++)
        cl[i].fd = -1;

    g_t0 = now_s();
    g_tend = g_t0 + duration;
    int base = 0;
    for (int i = 0; i < threads; i++) {
        tc[i].cl = cl + base;
        tc[i].n = conns / threads + (i < conns % threads);
        base += tc[i].n;
        pthread_create(&tc[i].tid, NULL, thread_main, &tc[i]);
    }
    for (int i = 0; i < threads; i++)
        pthread_join(tc[i].tid, NULL);
    double elapsed = now_s() - g_t0;

    long long connected = 0, served = 0, pending = 0, connecting = 0,
              failed = 0, responses = 0, bad = 0, bytes = 0;
    long long cerr = 0, ioerr = 0, sclosed = 0;
    double lat_sum = 0, lat_max = 0;
    double *speeds = malloc(sizeof(double) * (size_t)conns);
    int ns = 0;

    for (int i = 0; i < conns; i++) {
        struct client *c = &cl[i];
        connected += c->connected;
        if (c->responses > 0) {
            served++;
            speeds[ns++] = (double)c->body_bytes / elapsed / (1 << 20);
        } else if (c->st == C_FAILED) {
            failed++;
        } else if (c->st == C_CONNECTING) {
            connecting++;
        } else {
            pending++;
        }
        responses += c->responses;
        bad += c->bad_status;
        bytes += c->body_bytes;
        lat_sum += c->lat_sum;
        if (c->lat_max > lat_max)
            lat_max = c->lat_max;
    }
    for (int i = 0; i < threads; i++) {
        cerr += tc[i].connect_errors;
        ioerr += tc[i].io_errors;
        sclosed += tc[i].server_closed;
    }

    double pmin = 0, pmed = 0, pavg = 0, pmax = 0, jain = 0;
    if (ns > 0) {
        qsort(speeds, (size_t)ns, sizeof *speeds, cmp_double);
        double s = 0, s2 = 0;
        for (int i = 0; i < ns; i++) {
            s += speeds[i];
            s2 += speeds[i] * speeds[i];
        }
        pmin = speeds[0];
        pmax = speeds[ns - 1];
        pmed = speeds[ns / 2];
        pavg = s / ns;
        jain = s2 > 0 ? s * s / (ns * s2) : 1.0;
    }
    double agg = (double)bytes / elapsed / (1 << 20);
    double rps = (double)responses / elapsed;
    double lat_avg_ms = responses ? lat_sum / (double)responses * 1e3 : 0;

    printf("target       http://%s:%d%s, %d conns, %d threads, %.1f s, interval %.2f s\n",
           host, port, path, conns, threads, elapsed, g_interval);
    printf("connections  connected %lld, served %lld, waiting %lld, connecting %lld, failed %lld\n",
           connected, served, pending, connecting, failed);
    printf("errors       connect %lld, io %lld, closed by server %lld, non-200 %lld\n",
           cerr, ioerr, sclosed, bad);
    printf("requests     %lld total, %.1f req/s, latency avg %.2f ms, max %.1f ms\n",
           responses, rps, lat_avg_ms, lat_max * 1e3);
    printf("throughput   aggregate %.1f MiB/s\n", agg);
    printf("per-conn     min %.2f, median %.2f, avg %.2f, max %.2f MiB/s, Jain %.3f\n",
           pmin, pmed, pavg, pmax, jain);
    printf("CSV,%s,%d,%d,%.2f,%.2f,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,"
           "%.2f,%.1f,%.3f,%.3f,%.3f,%.3f,%.4f,%.3f,%.1f\n",
           path, conns, threads, elapsed, g_interval, connected, served,
           pending, connecting, failed, responses, bad, bytes, agg, rps,
           pmin, pmed, pavg, pmax, jain, lat_avg_ms, lat_max * 1e3);

    free(speeds);
    free(cl);
    free(tc);
    return 0;
}

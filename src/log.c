#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "log.h"

#define LINE_MAX_LEN 1024

static int log_fd = STDERR_FILENO;

int log_open(const char *path)
{
    tzset();
    if (!path || strcmp(path, "-") == 0) {
        log_fd = STDERR_FILENO;
        return 0;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0)
        return -1;
    log_fd = fd;
    return 0;
}

static void vappend(char *buf, size_t *len, const char *fmt, va_list ap)
{
    size_t room = LINE_MAX_LEN - 1 - *len;
    if (room <= 1)
        return;
    int n = vsnprintf(buf + *len, room, fmt, ap);
    if (n > 0)
        *len += (size_t)n < room ? (size_t)n : room - 1;
}

static void append(char *buf, size_t *len, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void append(char *buf, size_t *len, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vappend(buf, len, fmt, ap);
    va_end(ap);
}

static void begin_line(char *buf, size_t *len, const char *tag)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    *len = strftime(buf, LINE_MAX_LEN, "%Y-%m-%d %H:%M:%S", &tm);
    append(buf, len, ".%03ld [%s] [pid %d] ",
           ts.tv_nsec / 1000000, tag, (int)getpid());
}

static void flush_line(char *buf, size_t len)
{
    buf[len++] = '\n';
    ssize_t r;
    do
        r = write(log_fd, buf, len);
    while (r < 0 && errno == EINTR);
}

void log_msg(enum log_level lvl, const char *fmt, ...)
{
    static const char *names[] = { "INFO", "WARN", "ERROR" };
    int saved = errno;
    char buf[LINE_MAX_LEN];
    size_t len;

    begin_line(buf, &len, names[lvl]);
    va_list ap;
    va_start(ap, fmt);
    vappend(buf, &len, fmt, ap);
    va_end(ap);
    flush_line(buf, len);
    errno = saved;
}

void log_access(const char *ip, int port, const char *method,
                const char *target, const char *version,
                int status, long long bytes, double ms)
{
    int saved = errno;
    char buf[LINE_MAX_LEN];
    size_t len;

    begin_line(buf, &len, "ACCESS");
    append(buf, &len, "%s:%d \"%s %s %s\" %d %lld %.3fms",
           ip, port, method, target, version, status, bytes, ms);
    flush_line(buf, len);
    errno = saved;
}

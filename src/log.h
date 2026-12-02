#ifndef LOG_H
#define LOG_H

enum log_level { LL_INFO, LL_WARN, LL_ERROR };

int  log_open(const char *path);

void log_msg(enum log_level lvl, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

void log_access(const char *ip, int port, const char *method,
                const char *target, const char *version,
                int status, long long bytes, double ms);

#endif

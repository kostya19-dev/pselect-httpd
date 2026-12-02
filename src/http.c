#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "http.h"
#include "log.h"

static const char *status_text(int status)
{
    switch (status) {
    case 200: return "OK";
    case 301: return "Moved Permanently";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 505: return "HTTP Version Not Supported";
    default:  return "Unknown";
    }
}

static const struct {
    const char *ext;
    const char *type;
} mime_table[] = {
    { "html",  "text/html; charset=utf-8" },
    { "htm",   "text/html; charset=utf-8" },
    { "css",   "text/css; charset=utf-8" },
    { "js",    "text/javascript; charset=utf-8" },
    { "mjs",   "text/javascript; charset=utf-8" },
    { "json",  "application/json" },
    { "txt",   "text/plain; charset=utf-8" },
    { "xml",   "application/xml" },
    { "svg",   "image/svg+xml" },
    { "png",   "image/png" },
    { "jpg",   "image/jpeg" },
    { "jpeg",  "image/jpeg" },
    { "gif",   "image/gif" },
    { "webp",  "image/webp" },
    { "ico",   "image/x-icon" },
    { "pdf",   "application/pdf" },
    { "zip",   "application/zip" },
    { "gz",    "application/gzip" },
    { "mp3",   "audio/mpeg" },
    { "mp4",   "video/mp4" },
    { "webm",  "video/webm" },
    { "woff",  "font/woff" },
    { "woff2", "font/woff2" },
    { "ttf",   "font/ttf" },
    { "wasm",  "application/wasm" },
};

static const char *mime_type(const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *dot = strrchr(slash ? slash : path, '.');
    if (dot) {
        for (size_t i = 0; i < sizeof mime_table / sizeof mime_table[0]; i++)
            if (strcasecmp(dot + 1, mime_table[i].ext) == 0)
                return mime_table[i].type;
    }
    return "application/octet-stream";
}

static void http_date(char *buf, size_t n, time_t t)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, n, "%a, %d %b %Y %H:%M:%S GMT", &tm);
}

static void out_append(struct conn *c, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void out_append(struct conn *c, const char *fmt, ...)
{
    size_t room = sizeof c->out - c->out_len;
    if (room <= 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(c->out + c->out_len, room, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    c->out_len += (size_t)n < room ? (size_t)n : room - 1;
}

static void start_headers(struct conn *c, int status)
{
    char date[64];
    http_date(date, sizeof date, time(NULL));
    c->status = status;
    c->out_len = c->out_sent = 0;
    c->file_fd = -1;
    c->file_off = c->file_end = 0;
    out_append(c, "HTTP/1.1 %d %s\r\nServer: %s\r\nDate: %s\r\n",
               status, status_text(status), SERVER_NAME, date);
}

static void end_headers(struct conn *c)
{
    out_append(c, "Connection: %s\r\n"
                  "X-Content-Type-Options: nosniff\r\n"
                  "\r\n",
               c->keep_alive ? "keep-alive" : "close");
}

static void respond_error(struct conn *c, int status, int head_only)
{
    char body[512];
    int blen = snprintf(body, sizeof body,
        "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\">"
        "<title>%d %s</title></head>\n<body><h1>%d %s</h1><hr><p>%s</p>"
        "</body></html>\n",
        status, status_text(status), status, status_text(status),
        SERVER_NAME);

    if (status == 400 || status == 414 || status == 431 ||
        status == 500 || status == 505) {
        c->keep_alive = 0;
        c->linger = 1;
    }

    start_headers(c, status);
    if (status == 405)
        out_append(c, "Allow: GET, HEAD\r\n");
    out_append(c, "Content-Type: text/html; charset=utf-8\r\n"
                  "Content-Length: %d\r\n", blen);
    end_headers(c);
    if (!head_only)
        out_append(c, "%s", body);
}

void http_error(struct conn *c, int status)
{
    c->keep_alive = 0;
    respond_error(c, status, 0);
}

static void respond_errno(struct conn *c, int err, int head_only)
{
    switch (err) {
    case EACCES:
    case EPERM:
    case ELOOP:
        respond_error(c, 403, head_only);
        break;
    case ENOENT:
    case ENOTDIR:
        respond_error(c, 404, head_only);
        break;
    case ENAMETOOLONG:
        respond_error(c, 414, head_only);
        break;
    default:
        log_msg(LL_ERROR, "%s: %s", c->log_target, strerror(err));
        respond_error(c, 500, head_only);
        break;
    }
}

static void respond_redirect(struct conn *c, const char *target, int head_only)
{
    char body[256];
    int blen = snprintf(body, sizeof body,
        "<!DOCTYPE html>\n<html><head><title>301 Moved Permanently</title>"
        "</head><body><h1>301 Moved Permanently</h1></body></html>\n");

    start_headers(c, 301);
    out_append(c, "Location: %s/\r\n"
                  "Content-Type: text/html; charset=utf-8\r\n"
                  "Content-Length: %d\r\n", target, blen);
    end_headers(c);
    if (!head_only)
        out_append(c, "%s", body);
}

static void copy_for_log(char *dst, size_t cap, const char *src)
{
    size_t j = 0;
    for (; *src && j + 5 < cap; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch < 0x20 || ch >= 0x7f || ch == '"' || ch == '\\')
            j += (size_t)snprintf(dst + j, cap - j, "\\x%02x", ch);
        else
            dst[j++] = (char)ch;
    }
    if (*src && cap >= 4) {
        if (j > cap - 4)
            j = cap - 4;
        memcpy(dst + j, "...", 3);
        j += 3;
    }
    dst[j] = '\0';
}

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int url_decode(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; src[i]; i++) {
        char ch = src[i];
        if (ch == '%') {
            int hi = hexval(src[i + 1]);
            int lo = hi >= 0 ? hexval(src[i + 2]) : -1;
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0))
                return -1;
            ch = (char)(hi * 16 + lo);
            i += 2;
        }
        if (j + 1 >= cap)
            return -1;
        dst[j++] = ch;
    }
    dst[j] = '\0';
    return 0;
}

static int path_is_safe(const char *path)
{
    for (const char *p = path; *p; p++)
        if (*p == '/' && p[1] == '.')
            return 0;
    return 1;
}

static int inside_root(const char *real)
{
    return strncmp(real, g_cfg.root, g_cfg.root_len) == 0 &&
           (real[g_cfg.root_len] == '/' || real[g_cfg.root_len] == '\0');
}

static int is_token(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr("!#$%&'*+-.^_`|~", *s))
            return 0;
    return 1;
}

static int parse_content_length(const char *v, long long *out)
{
    long long n = 0;
    if (!isdigit((unsigned char)*v))
        return -1;
    for (; isdigit((unsigned char)*v); v++) {
        if (n > (LLONG_MAX - 9) / 10)
            return -1;
        n = n * 10 + (*v - '0');
    }
    if (*v)
        return -1;
    *out = n;
    return 0;
}

static char *strip_absolute_form(char *target)
{
    static char root_path[] = "/";
    size_t skip;

    if (strncasecmp(target, "http://", 7) == 0)
        skip = 7;
    else if (strncasecmp(target, "https://", 8) == 0)
        skip = 8;
    else
        return target;

    char *auth = target + skip;
    char *rest = auth + strcspn(auth, "/?#");
    if (rest == auth)
        return NULL;
    if (*rest != '/') {
        root_path[0] = '/';
        root_path[1] = '\0';
        return root_path;
    }
    return rest;
}

static void serve_path(struct conn *c, char *target, int head_only)
{
    target = strip_absolute_form(target);
    if (!target || target[0] != '/') {
        respond_error(c, 400, head_only);
        return;
    }
    for (const char *s = target; *s; s++) {
        if ((unsigned char)*s <= 0x20 || *s == 0x7f) {
            respond_error(c, 400, head_only);
            return;
        }
    }

    target[strcspn(target, "?#")] = '\0';
    if (strlen(target) > MAX_TARGET_LEN) {
        respond_error(c, 414, head_only);
        return;
    }

    char path[PATH_MAX];
    if (url_decode(target, path, sizeof path) < 0) {
        respond_error(c, 400, head_only);
        return;
    }
    if (!path_is_safe(path)) {
        log_msg(LL_WARN, "%s:%d forbidden path rejected: %s",
                c->ip, c->port, c->log_target);
        respond_error(c, 403, head_only);
        return;
    }

    size_t plen = strlen(path);
    int is_dir_req = path[plen - 1] == '/';

    char full[PATH_MAX];
    int n = snprintf(full, sizeof full, "%s%s%s", g_cfg.root, path,
                     is_dir_req ? DEFAULT_INDEX : "");
    if (n < 0 || (size_t)n >= sizeof full) {
        respond_error(c, 414, head_only);
        return;
    }

    struct stat st;
    if (stat(full, &st) < 0) {
        int err = errno;
        if (err == ENOENT && is_dir_req) {
            full[n - (int)strlen(DEFAULT_INDEX)] = '\0';
            if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
                respond_error(c, 403, head_only);
                return;
            }
        }
        respond_errno(c, err, head_only);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        if (is_dir_req)
            respond_error(c, 403, head_only);
        else
            respond_redirect(c, target, head_only);
        return;
    }
    if (!S_ISREG(st.st_mode)) {
        log_msg(LL_WARN, "%s:%d not a regular file: %s",
                c->ip, c->port, c->log_target);
        respond_error(c, 403, head_only);
        return;
    }

    char real[PATH_MAX];
    if (!realpath(full, real)) {
        respond_errno(c, errno, head_only);
        return;
    }
    if (!inside_root(real)) {
        log_msg(LL_WARN, "%s:%d symlink outside root rejected: %s",
                c->ip, c->port, c->log_target);
        respond_error(c, 403, head_only);
        return;
    }

    int fd = open(real, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NOFOLLOW |
                        O_NONBLOCK);
    if (fd < 0) {
        respond_errno(c, errno, head_only);
        return;
    }
    if (fstat(fd, &st) < 0) {
        int err = errno;
        close(fd);
        respond_errno(c, err, head_only);
        return;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        respond_error(c, 403, head_only);
        return;
    }

    int hi = fcntl(fd, F_DUPFD_CLOEXEC, FD_SETSIZE);
    if (hi >= 0) {
        close(fd);
        fd = hi;
    }

    char lm[64];
    http_date(lm, sizeof lm, st.st_mtime);

    start_headers(c, 200);
    out_append(c, "Content-Type: %s\r\n"
                  "Content-Length: %lld\r\n"
                  "Last-Modified: %s\r\n",
               mime_type(real), (long long)st.st_size, lm);
    end_headers(c);

    if (head_only || st.st_size == 0) {
        close(fd);
    } else {
        c->file_fd = fd;
        c->file_off = 0;
        c->file_end = st.st_size;
    }
}

void http_handle_request(struct conn *c, size_t hdr_end)
{
    char *buf = c->req;
    char *end = c->req + hdr_end;

    c->keep_alive = 0;

    if (end - buf >= 2 && buf[0] == '\r' && buf[1] == '\n')
        buf += 2;
    else if (buf < end && buf[0] == '\n')
        buf++;

    char *eol = memchr(buf, '\n', (size_t)(end - buf));
    if (!eol) {
        respond_error(c, 400, 0);
        return;
    }
    char *le = (eol > buf && eol[-1] == '\r') ? eol - 1 : eol;
    *le = '\0';

    char *method = buf;
    char *sp1 = strchr(method, ' ');
    char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
    if (!sp1 || !sp2 || strchr(sp2 + 1, ' ')) {
        copy_for_log(c->log_target, sizeof c->log_target, buf);
        respond_error(c, 400, 0);
        return;
    }
    *sp1 = '\0';
    *sp2 = '\0';
    char *target = sp1 + 1;
    char *version = sp2 + 1;

    copy_for_log(c->log_method, sizeof c->log_method, method);
    copy_for_log(c->log_target, sizeof c->log_target, target);
    copy_for_log(c->log_version, sizeof c->log_version, version);

    int head_only = strcmp(method, "HEAD") == 0;
    if (!is_token(method) || !*target) {
        respond_error(c, 400, head_only);
        return;
    }

    int minor;
    if (strcmp(version, "HTTP/1.1") == 0) {
        minor = 1;
    } else if (strcmp(version, "HTTP/1.0") == 0) {
        minor = 0;
    } else {
        respond_error(c, strncmp(version, "HTTP/", 5) == 0 ? 505 : 400,
                      head_only);
        return;
    }

    int hosts = 0, has_body = 0, hdr_close = 0, hdr_keep = 0;
    long long clen = -1;
    char *p = eol + 1;
    while (p < end) {
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl)
            break;
        char *hle = (nl > p && nl[-1] == '\r') ? nl - 1 : nl;
        if (hle == p)
            break;
        *hle = '\0';

        char *colon = strchr(p, ':');
        if (!colon || colon == p) {
            respond_error(c, 400, head_only);
            return;
        }
        *colon = '\0';
        if (!is_token(p)) {
            respond_error(c, 400, head_only);
            return;
        }
        char *val = colon + 1;
        while (*val == ' ' || *val == '\t')
            val++;
        char *vend = val + strlen(val);
        while (vend > val && (vend[-1] == ' ' || vend[-1] == '\t'))
            *--vend = '\0';

        if (strcasecmp(p, "Host") == 0) {
            hosts++;
        } else if (strcasecmp(p, "Connection") == 0) {
            if (strcasestr(val, "close"))
                hdr_close = 1;
            else if (strcasestr(val, "keep-alive"))
                hdr_keep = 1;
        } else if (strcasecmp(p, "Content-Length") == 0) {
            long long v;
            if (parse_content_length(val, &v) < 0 ||
                (clen >= 0 && v != clen)) {
                respond_error(c, 400, head_only);
                return;
            }
            clen = v;
            if (v > 0)
                has_body = 1;
        } else if (strcasecmp(p, "Transfer-Encoding") == 0) {
            has_body = 1;
        }
        p = nl + 1;
    }

    c->keep_alive = minor == 1 ? !hdr_close : (hdr_keep && !hdr_close);
    if (has_body) {
        c->keep_alive = 0;
        c->linger = 1;
    }

    if ((minor == 1 && hosts == 0) || hosts > 1) {
        respond_error(c, 400, head_only);
        return;
    }

    if (!head_only && strcmp(method, "GET") != 0) {
        respond_error(c, 405, 0);
        return;
    }

    serve_path(c, target, head_only);
}

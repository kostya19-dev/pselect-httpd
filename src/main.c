#include <arpa/inet.h>
#include <errno.h>
#include <grp.h>
#include <netinet/in.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "log.h"
#include "worker.h"

struct server_config g_cfg;

static volatile sig_atomic_t got_stop;
static volatile sig_atomic_t got_child;
static pid_t workers[MAX_WORKERS];
static time_t started[MAX_WORKERS];
static pid_t master_pid;

static void on_signal(int sig)
{
    if (sig == SIGCHLD)
        got_child = 1;
    else
        got_stop = 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -p PORT    port to listen on (default %d)\n"
        "  -b ADDR    IPv4 address to bind (default %s)\n"
        "  -r DIR     document root (default %s)\n"
        "  -w N       number of worker processes (default: CPU count)\n"
        "  -l FILE    log file, '-' for stderr (default %s)\n"
        "  -u USER    drop privileges to USER when started as root\n"
        "  -q         disable access log (for benchmarks)\n"
        "  -h         show this help\n",
        prog, DEFAULT_PORT, DEFAULT_BIND, DEFAULT_ROOT, DEFAULT_LOG);
}

static int parse_int(const char *s, int lo, int hi, int *out)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || *end || v < lo || v > hi)
        return -1;
    *out = (int)v;
    return 0;
}

static void raise_fd_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
}

static int create_listen_socket(const char *addr, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, addr, &sa.sin_addr) != 1) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        listen(fd, LISTEN_BACKLOG) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static int drop_privileges(const char *user)
{
    if (geteuid() != 0)
        return 0;
    if (!user) {
        log_msg(LL_WARN, "running as root; use -u USER to drop privileges");
        return 0;
    }
    struct passwd *pw = getpwnam(user);
    if (!pw) {
        log_msg(LL_ERROR, "unknown user '%s'", user);
        return -1;
    }
    if (setgroups(0, NULL) < 0 || setgid(pw->pw_gid) < 0 ||
        setuid(pw->pw_uid) < 0) {
        log_msg(LL_ERROR, "cannot drop privileges: %s", strerror(errno));
        return -1;
    }
    log_msg(LL_INFO, "privileges dropped to user '%s'", user);
    return 0;
}

static pid_t spawn_worker(int lfd, int idx)
{
    pid_t pid = fork();
    if (pid < 0) {
        log_msg(LL_ERROR, "fork: %s", strerror(errno));
        return 0;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != master_pid)
            _exit(0);
        worker_run(lfd, idx);
    }
    started[idx] = time(NULL);
    log_msg(LL_INFO, "worker #%d started, pid %d", idx, (int)pid);
    return pid;
}

static void reap_workers(int lfd)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        int idx = -1;
        for (int i = 0; i < g_cfg.workers; i++)
            if (workers[i] == pid)
                idx = i;

        if (WIFSIGNALED(status))
            log_msg(LL_WARN, "worker pid %d killed by signal %d",
                    (int)pid, WTERMSIG(status));
        else
            log_msg(LL_INFO, "worker pid %d exited with code %d",
                    (int)pid, WEXITSTATUS(status));

        if (idx < 0)
            continue;
        workers[idx] = 0;
        if (got_stop)
            continue;
        if (time(NULL) - started[idx] < RESPAWN_MIN_UPTIME) {
            log_msg(LL_WARN, "worker #%d died right after start, "
                    "restarting in %d s", idx, RESPAWN_MIN_UPTIME);
            sleep(RESPAWN_MIN_UPTIME);
        }
        workers[idx] = spawn_worker(lfd, idx);
    }
}

int main(int argc, char **argv)
{
    const char *root = DEFAULT_ROOT;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);

    g_cfg.port = DEFAULT_PORT;
    g_cfg.bind_addr = DEFAULT_BIND;
    g_cfg.workers = ncpu > 0 ? (int)ncpu : 1;
    g_cfg.log_path = DEFAULT_LOG;
    g_cfg.access_log = 1;

    int opt;
    while ((opt = getopt(argc, argv, "p:b:r:w:l:u:qh")) != -1) {
        switch (opt) {
        case 'p':
            if (parse_int(optarg, 1, 65535, &g_cfg.port) < 0) {
                fprintf(stderr, "invalid port: %s\n", optarg);
                return 2;
            }
            break;
        case 'b': g_cfg.bind_addr = optarg; break;
        case 'r': root = optarg; break;
        case 'w':
            if (parse_int(optarg, 1, MAX_WORKERS, &g_cfg.workers) < 0) {
                fprintf(stderr, "workers must be 1..%d\n", MAX_WORKERS);
                return 2;
            }
            break;
        case 'l': g_cfg.log_path = optarg; break;
        case 'u': g_cfg.user = optarg; break;
        case 'q': g_cfg.access_log = 0; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 2;
        }
    }
    if (g_cfg.workers > MAX_WORKERS)
        g_cfg.workers = MAX_WORKERS;

    signal(SIGPIPE, SIG_IGN);
    raise_fd_limit();

    if (log_open(g_cfg.log_path) < 0) {
        fprintf(stderr, "cannot open log '%s': %s\n",
                g_cfg.log_path, strerror(errno));
        return 1;
    }

    char real[PATH_MAX];
    struct stat st;
    if (!realpath(root, real) || stat(real, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "invalid document root '%s'\n", root);
        log_msg(LL_ERROR, "invalid document root '%s'", root);
        return 1;
    }
    size_t rlen = strlen(real);
    if (rlen == 1)
        rlen = 0;
    memcpy(g_cfg.root, real, rlen);
    g_cfg.root[rlen] = '\0';
    g_cfg.root_len = rlen;

    int lfd = create_listen_socket(g_cfg.bind_addr, g_cfg.port);
    if (lfd < 0) {
        fprintf(stderr, "cannot listen on %s:%d: %s\n",
                g_cfg.bind_addr, g_cfg.port, strerror(errno));
        log_msg(LL_ERROR, "cannot listen on %s:%d: %s",
                g_cfg.bind_addr, g_cfg.port, strerror(errno));
        return 1;
    }
    if (drop_privileges(g_cfg.user) < 0)
        return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    sigset_t block, waitmask;
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigprocmask(SIG_BLOCK, &block, &waitmask);

    log_msg(LL_INFO, "%s listening on %s:%d, root=%s, workers=%d",
            SERVER_NAME, g_cfg.bind_addr, g_cfg.port,
            rlen ? g_cfg.root : "/", g_cfg.workers);
    printf("%s: http://%s:%d/  root=%s  workers=%d  log=%s\n",
           SERVER_NAME, g_cfg.bind_addr, g_cfg.port,
           rlen ? g_cfg.root : "/", g_cfg.workers, g_cfg.log_path);
    fflush(stdout);

    master_pid = getpid();
    for (int i = 0; i < g_cfg.workers; i++)
        workers[i] = spawn_worker(lfd, i);

    while (!got_stop) {
        sigsuspend(&waitmask);
        if (got_child) {
            got_child = 0;
            reap_workers(lfd);
        }
    }

    log_msg(LL_INFO, "shutdown requested, stopping workers");
    for (int i = 0; i < g_cfg.workers; i++)
        if (workers[i] > 0)
            kill(workers[i], SIGTERM);

    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, 0)) > 0)
        log_msg(LL_INFO, "worker pid %d stopped", (int)pid);

    close(lfd);
    log_msg(LL_INFO, "server stopped");
    return 0;
}

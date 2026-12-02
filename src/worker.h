#ifndef WORKER_H
#define WORKER_H

void worker_run(int listen_fd, int worker_id) __attribute__((noreturn));

#endif

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *sock_path;
    int mode; /* 0=ping, 1=exec_echo, 2=deny, 3=half_open, 4=timeout */
    int iterations;
    int id;
    int failures;
    double max_sec;
} worker_arg_t;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, path);

    for (int attempt = 0; attempt < 20; attempt++) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        if (errno == EINTR || errno == EAGAIN || errno == ECONNREFUSED) {
            struct timespec sl = { .tv_sec = 0, .tv_nsec = 5000000L };
            nanosleep(&sl, NULL);
            continue;
        }
        close(fd);
        return -1;
    }
    close(fd);
    return -1;
}

static int send_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static ssize_t recv_all(int fd, char *buf, size_t cap) {
    size_t total = 0;
    while (total < cap) {
        ssize_t n = recv(fd, buf + total, cap - total, 0);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static void *worker_main(void *ptr) {
    worker_arg_t *arg = (worker_arg_t *)ptr;
    char resp[8192];

    for (int i = 0; i < arg->iterations; i++) {
        double t0 = now_sec();
        int fd = connect_unix(arg->sock_path);
        if (fd < 0) {
            arg->failures++;
            continue;
        }

        if (arg->mode == 0) {
            if (send_all(fd, "ping\n", 5) != 0) { arg->failures++; close(fd); continue; }
            ssize_t n = recv_all(fd, resp, sizeof(resp) - 1);
            if (n != 5 || memcmp(resp, "pong\n", 5) != 0) arg->failures++;
        } else if (arg->mode == 1) {
            char msg[560];
            snprintf(msg, sizeof(msg), "burst_%d_%d_", arg->id, i);
            size_t base = strlen(msg);
            memset(msg + base, 'x', 256);
            msg[base + 256] = '\0';

            char cmd[640];
            int cmd_len = snprintf(cmd, sizeof(cmd), "exec echo %s\n", msg);
            if (send_all(fd, cmd, (size_t)cmd_len) != 0) { arg->failures++; close(fd); continue; }
            ssize_t n = recv_all(fd, resp, sizeof(resp) - 1);
            if (n <= 0) { arg->failures++; close(fd); continue; }
            resp[n] = '\0';
            if (strncmp(resp, "ok 0 ", 5) != 0) arg->failures++;
            char *nl = strchr(resp, '\n');
            if (!nl || !strstr(nl + 1, msg)) arg->failures++;
        } else if (arg->mode == 2) {
            const char *bad = (i % 3 == 0) ? "exec sh -c id\n" :
                              (i % 3 == 1) ? "exec cat /etc/passwd\n" : "bogus_cmd\n";
            if (send_all(fd, bad, strlen(bad)) != 0) { arg->failures++; close(fd); continue; }
            ssize_t n = recv_all(fd, resp, sizeof(resp) - 1);
            if (n < 3 || memcmp(resp, "err", 3) != 0) arg->failures++;
        } else if (arg->mode == 3) {
            const char *part = (i % 2 == 0) ? "exec ech" : "pi";
            (void)send_all(fd, part, strlen(part));
            struct timespec sl = { .tv_sec = 0, .tv_nsec = 15000000L };
            nanosleep(&sl, NULL);
        } else if (arg->mode == 4) {
            if (send_all(fd, "exec pwd\n", 9) != 0) { arg->failures++; close(fd); continue; }
            ssize_t n = recv_all(fd, resp, sizeof(resp) - 1);
            if (n != 12 || memcmp(resp, "err timeout\n", 12) != 0) arg->failures++;
        }

        close(fd);
        double dt = now_sec() - t0;
        if (dt > arg->max_sec) arg->max_sec = dt;
    }
    return NULL;
}

static int run_pool(const char *sock_path, int mode, int threads, int iters, double *max_out) {
    pthread_t *tids = calloc((size_t)threads, sizeof(pthread_t));
    worker_arg_t *args = calloc((size_t)threads, sizeof(worker_arg_t));
    if (!tids || !args) return -1;

    for (int t = 0; t < threads; t++) {
        args[t].sock_path = sock_path;
        args[t].mode = mode;
        args[t].iterations = iters;
        args[t].id = t;
        if (pthread_create(&tids[t], NULL, worker_main, &args[t]) != 0) return -1;
    }

    int fails = 0;
    double mx = 0.0;
    for (int t = 0; t < threads; t++) {
        pthread_join(tids[t], NULL);
        fails += args[t].failures;
        if (args[t].max_sec > mx) mx = args[t].max_sec;
    }
    free(tids);
    free(args);
    if (max_out) *max_out = mx;
    return fails;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *sock = argv[1];
    const char *to_sock = argv[2];

    double t0 = now_sec(), mx_ping = 0.0, mx_exec = 0.0, mx_to = 0.0;
    int f_ping = run_pool(sock, 0, 16, 75, &mx_ping);
    int f_exec = run_pool(sock, 1, 12, 15, &mx_exec);
    int f_deny = run_pool(sock, 2, 4, 15, NULL);
    int f_half = run_pool(sock, 3, 4, 10, NULL);
    int f_post = run_pool(sock, 0, 2, 5, NULL);

    if (f_ping || f_exec || f_deny || f_half || f_post) {
        fprintf(stderr, "FAIL main: ping=%d exec=%d deny=%d half=%d post=%d\n",
                f_ping, f_exec, f_deny, f_half, f_post);
        return 1;
    }
    printf("stress_main ok: 1200 pings (max=%.2fms), 180 execs (max=%.2fms), total=%.2fs\n",
           mx_ping * 1000.0, mx_exec * 1000.0, now_sec() - t0);

    double tt0 = now_sec();
    int f_to = run_pool(to_sock, 4, 8, 1, &mx_to);
    int f_to_ping = run_pool(to_sock, 0, 1, 1, NULL);
    if (f_to || f_to_ping || mx_to >= 2.5) {
        fprintf(stderr, "FAIL timeout: f_to=%d f_ping=%d max=%.2fs\n", f_to, f_to_ping, mx_to);
        return 1;
    }
    printf("stress_timeout ok: 8 concurrent timeouts in %.2fs (max=%.2fs)\n",
           now_sec() - tt0, mx_to);
    return 0;
}

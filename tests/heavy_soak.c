#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *sock_path;
    const char *to_sock_path;
    int id;
    int mode; /* 0=ping, 1=exec_safe, 2=exec_pad, 3=bad_proto, 4=half_open, 5=timeout_wave */
    int iters;
    int ok;
    int fail;
    int err_resp;
    int conn_fail;
    int wr_fail;
    int rd_fail;
    int econnreset;
    int epipe;
    double max_ms;
    uint64_t seed;
} job_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint64_t rng_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * 2685821657736338717ULL;
}

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, path, len + 1);
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int write_full(int fd, const void *buf, size_t len, int *err_out) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err_out) *err_out = errno;
            return -1;
        }
        if (n == 0) {
            if (err_out) *err_out = EPIPE;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static ssize_t read_until_eof(int fd, char *buf, size_t cap, int *err_out) {
    size_t off = 0;
    while (off < cap) {
        ssize_t n = recv(fd, buf + off, cap - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (err_out) *err_out = errno;
            return -1;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    return (ssize_t)off;
}

static void record_err(job_t *j, int e) {
    if (e == ECONNRESET) j->econnreset++;
    if (e == EPIPE) j->epipe++;
}

static void *worker(void *arg) {
    job_t *j = (job_t *)arg;
    uint64_t seed = j->seed;
    char rbuf[8192];

    for (int i = 0; i < j->iters; i++) {
        const char *target = (j->mode == 5) ? j->to_sock_path : j->sock_path;
        int fd = connect_unix(target);
        if (fd < 0) {
            j->conn_fail++;
            record_err(j, errno);
            j->fail++;
            continue;
        }

        double t0 = mono_ms();
        int e = 0;

        if (j->mode == 0) {
            if (write_full(fd, "ping\n", 5, &e) != 0) {
                j->wr_fail++; record_err(j, e); j->fail++; close(fd); continue;
            }
            ssize_t n = read_until_eof(fd, rbuf, sizeof(rbuf) - 1, &e);
            if (n == 5 && memcmp(rbuf, "pong\n", 5) == 0) j->ok++;
            else { j->rd_fail++; record_err(j, e); j->fail++; }
        } else if (j->mode == 1 || j->mode == 2) {
            char payload[2048];
            size_t pad = (j->mode == 1)
                ? (16u + (size_t)(rng_next(&seed) % 128u))
                : (32u + (size_t)(rng_next(&seed) % 512u));
            int hdr = snprintf(payload, sizeof(payload), "exec echo h_%d_%d_", j->id, i);
            if (hdr < 0 || (size_t)hdr + pad + 2u >= sizeof(payload)) {
                j->fail++; close(fd); continue;
            }
            memset(payload + hdr, 'A', pad);
            payload[hdr + (int)pad] = '\n';
            if (write_full(fd, payload, (size_t)hdr + pad + 1u, &e) != 0) {
                j->wr_fail++; record_err(j, e); j->fail++; close(fd); continue;
            }
            ssize_t n = read_until_eof(fd, rbuf, sizeof(rbuf) - 1, &e);
            if (n > 5) {
                rbuf[n] = '\0';
                if (memcmp(rbuf, "ok 0 ", 5) == 0 && strchr(rbuf, '\n') != NULL) {
                    j->ok++;
                } else if (memcmp(rbuf, "err ", 4) == 0) {
                    j->err_resp++;
                    j->fail++;
                } else {
                    j->rd_fail++; j->fail++;
                }
            } else {
                j->rd_fail++; record_err(j, e); j->fail++;
            }
        } else if (j->mode == 3) {
            static const char *const bad[] = {
                "exec\n",
                "exec sh -c id\n",
                "exec ../etc/passwd\n",
                "unknown\n",
                "exec echo \x01\x02\n"
            };
            const char *b = bad[rng_next(&seed) % 5u];
            if (write_full(fd, b, strlen(b), &e) != 0) {
                j->wr_fail++; record_err(j, e); j->fail++; close(fd); continue;
            }
            ssize_t n = read_until_eof(fd, rbuf, sizeof(rbuf) - 1, &e);
            if (n >= 3 && memcmp(rbuf, "err", 3) == 0) j->ok++;
            else { j->rd_fail++; record_err(j, e); j->fail++; }
        } else if (j->mode == 4) {
            const char *frag = (i % 2 == 0) ? "exec ec" : "p";
            (void)send(fd, frag, strlen(frag), 0);
            if (i % 3 == 0) (void)shutdown(fd, SHUT_WR);
            j->ok++;
        } else if (j->mode == 5) {
            if (write_full(fd, "exec pwd\n", 9, &e) != 0) {
                j->wr_fail++; record_err(j, e); j->fail++; close(fd); continue;
            }
            ssize_t n = read_until_eof(fd, rbuf, sizeof(rbuf) - 1, &e);
            if (n == 12 && memcmp(rbuf, "err timeout\n", 12) == 0) j->ok++;
            else { j->rd_fail++; record_err(j, e); j->fail++; }
        }

        close(fd);
        double dt = mono_ms() - t0;
        if (dt > j->max_ms) j->max_ms = dt;
    }
    return NULL;
}

static int run_wave(const char *name, const char *sock, const char *to_sock,
                    int mode, int threads, int iters_per_thread, int allow_fail) {
    pthread_t *tids = calloc((size_t)threads, sizeof(pthread_t));
    job_t *jobs = calloc((size_t)threads, sizeof(job_t));
    if (!tids || !jobs) {
        fprintf(stderr, "alloc failed\n");
        exit(2);
    }

    double t0 = mono_ms();
    for (int i = 0; i < threads; i++) {
        jobs[i].sock_path = sock;
        jobs[i].to_sock_path = to_sock;
        jobs[i].id = i;
        jobs[i].mode = mode;
        jobs[i].iters = iters_per_thread;
        jobs[i].seed = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(i + 1) * 0xbf58476d1ce4e5b9ULL;
        if (pthread_create(&tids[i], NULL, worker, &jobs[i]) != 0) {
            fprintf(stderr, "pthread_create failed\n");
            exit(2);
        }
    }

    int ok = 0, fail = 0, err_resp = 0, conn_f = 0, wr_f = 0, rd_f = 0, rst = 0, pipe_f = 0;
    double max_ms = 0.0;
    for (int i = 0; i < threads; i++) {
        pthread_join(tids[i], NULL);
        ok += jobs[i].ok;
        fail += jobs[i].fail;
        err_resp += jobs[i].err_resp;
        conn_f += jobs[i].conn_fail;
        wr_f += jobs[i].wr_fail;
        rd_f += jobs[i].rd_fail;
        rst += jobs[i].econnreset;
        pipe_f += jobs[i].epipe;
        if (jobs[i].max_ms > max_ms) max_ms = jobs[i].max_ms;
    }

    double elapsed = (mono_ms() - t0) / 1000.0;
    printf("%-15s ok=%-7d fail=%-6d err=%-4d c=%-3d w=%-3d r=%-4d rst=%-4d pipe=%-3d max=%.2fms t=%.2fs\n",
           name, ok, fail, err_resp, conn_f, wr_f, rd_f, rst, pipe_f, max_ms, elapsed);

    free(tids);
    free(jobs);

    if (!allow_fail && fail > 0) return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <sock_path> <to_sock_path> [scale]\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    const char *sock = argv[1];
    const char *to_sock = argv[2];
    int scale = (argc >= 4) ? atoi(argv[3]) : 1;
    if (scale < 1) scale = 1;

    int rc = 0;
    rc |= run_wave("ping_heavy", sock, to_sock, 0, 24, 2000 * scale, 0);
    rc |= run_wave("exec_safe", sock, to_sock, 1, 8, 150 * scale, 0);
    (void)run_wave("exec_pad_diag", sock, to_sock, 2, 8, 150 * scale, 1);
    rc |= run_wave("bad_proto", sock, to_sock, 3, 12, 300 * scale, 0);
    rc |= run_wave("half_open", sock, to_sock, 4, 12, 300 * scale, 0);
    rc |= run_wave("post_ping", sock, to_sock, 0, 12, 500 * scale, 0);
    rc |= run_wave("timeout_wave", sock, to_sock, 5, 4, 20 * scale, 0);
    return rc;
}

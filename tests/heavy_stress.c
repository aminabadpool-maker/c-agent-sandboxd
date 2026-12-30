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
    const char *sock;
    int mode;      /* 0=ping_flood, 1=exec_burst, 2=bad_proto, 3=half_open, 4=timeout_wave */
    int iters;
    int id;
    int ok;
    int fail;
    double max_ms;
} job_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static uint32_t rng_next(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static int connect_retry(const char *path) {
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

    for (int i = 0; i < 60; i++) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) return fd;
        if (errno == EINTR || errno == EAGAIN || errno == ECONNREFUSED) {
            struct timespec sl = { 0, 3000000L };
            nanosleep(&sl, NULL);
            continue;
        }
        close(fd);
        return -1;
    }
    close(fd);
    return -1;
}

static int write_full(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static ssize_t read_until_eof(int fd, char *buf, size_t cap) {
    size_t off = 0;
    while (off < cap) {
        ssize_t n = recv(fd, buf + off, cap - off, 0);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return (ssize_t)off;
}

static void *worker(void *ptr) {
    job_t *j = (job_t *)ptr;
    uint32_t seed = 0xA5A51235u ^ (uint32_t)(j->id * 2654435761u + 17u);
    size_t rcap = 1u * 1024u * 1024u;
    char *rbuf = malloc(rcap);
    if (!rbuf) { j->fail = j->iters; return NULL; }

    for (int i = 0; i < j->iters; i++) {
        double t0 = mono_ms();
        int fd = connect_retry(j->sock);
        if (fd < 0) { j->fail++; continue; }

        if (j->mode == 0) {
            if (write_full(fd, "ping\n", 5) != 0) { j->fail++; close(fd); continue; }
            ssize_t n = read_until_eof(fd, rbuf, 64);
            if (n == 5 && memcmp(rbuf, "pong\n", 5) == 0) j->ok++; else j->fail++;
        } else if (j->mode == 1) {
            char payload[4096];
            size_t pad = (j->mode == 5) ? (1536u + (rng_next(&seed) % 1024u)) : (64u + (rng_next(&seed) % 256u));
            int hdr = snprintf(payload, sizeof(payload), "exec echo h_%d_%d_", j->id, i);
            if (hdr < 0 || (size_t)hdr + pad + 2u >= sizeof(payload)) { j->fail++; close(fd); continue; }
            memset(payload + hdr, 'Q', pad);
            payload[hdr + (int)pad] = '\n';
            if (write_full(fd, payload, (size_t)hdr + pad + 1u) != 0) { j->fail++; close(fd); continue; }
            ssize_t n = read_until_eof(fd, rbuf, rcap - 2u);
            if (n > 5) { rbuf[n] = '\0'; if (memcmp(rbuf, "ok 0 ", 5) == 0 && strchr(rbuf, '\n') != NULL) j->ok++; else j->fail++; } else { j->fail++; }
        } else if (j->mode == 2) {
            const char *bad[] = {
                "exec\n", "exec sh -c id\n", "exec ../etc/passwd\n", "unknown\n"
            };
            const char *b = bad[rng_next(&seed) % 4u];
            if (write_full(fd, b, strlen(b)) != 0) { j->fail++; close(fd); continue; }
            ssize_t n = read_until_eof(fd, rbuf, 256);
            if (n >= 3 && memcmp(rbuf, "err", 3) == 0) j->ok++; else j->fail++;
        } else if (j->mode == 3) {
            const char *frag = (i % 2 == 0) ? "exec ec" : "p";
            (void)send(fd, frag, strlen(frag), 0);
            if (i % 3 == 0) shutdown(fd, SHUT_WR);
            j->ok++;
        } else if (j->mode == 4) {
            if (write_full(fd, "exec pwd\n", 9) != 0) { j->fail++; close(fd); continue; }
            ssize_t n = read_until_eof(fd, rbuf, 256);
            if (n == 12 && memcmp(rbuf, "err timeout\n", 12) == 0) j->ok++; else j->fail++;
        }

        close(fd);
        double dt = mono_ms() - t0;
        if (dt > j->max_ms) j->max_ms = dt;
    }

    free(rbuf);
    return NULL;
}

static int run_group(const char *label, const char *sock, int mode, int threads, int iters) {
    pthread_t *tids = calloc((size_t)threads, sizeof(pthread_t));
    job_t *jobs = calloc((size_t)threads, sizeof(job_t));
    if (!tids || !jobs) return 1;

    double t0 = mono_ms();
    for (int t = 0; t < threads; t++) {
        jobs[t].sock = sock;
        jobs[t].mode = mode;
        jobs[t].iters = iters;
        jobs[t].id = t;
        pthread_create(&tids[t], NULL, worker, &jobs[t]);
    }

    int ok = 0, fail = 0;
    double max_ms = 0.0;
    for (int t = 0; t < threads; t++) {
        pthread_join(tids[t], NULL);
        ok += jobs[t].ok;
        fail += jobs[t].fail;
        if (jobs[t].max_ms > max_ms) max_ms = jobs[t].max_ms;
    }
    printf("%-14s ok=%-5d fail=%-4d max=%.2fms elapsed=%.2fs\n",
           label, ok, fail, max_ms, (mono_ms() - t0) / 1000.0);
    fflush(stdout);

    free(tids);
    free(jobs);
    return fail != 0;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    signal(SIGPIPE, SIG_IGN);
    const char *sock = argv[1];
    const char *to_sock = argv[2];

    int rc = 0;
    rc |= run_group("ping_flood", sock, 0, 32, 150);     /* 4800 pings */
    rc |= run_group("exec_burst", sock, 1, 16, 40);      /* 640 bounded execs */
    rc |= run_group("bad_proto", sock, 2, 8, 50);        /* 400 invalid cmds */
    rc |= run_group("half_open", sock, 3, 8, 40);        /* 320 truncated conns */
    rc |= run_group("post_ping", sock, 0, 4, 50);        /* 200 recovery pings */
    rc |= run_group("timeout_wave", to_sock, 4, 16, 2);  /* 32 concurrent timeouts */
    return rc;
}

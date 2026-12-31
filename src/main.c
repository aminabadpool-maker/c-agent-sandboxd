#include "c_agent_sandboxd.h"
#include <sys/syscall.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <fcntl.h>
#include <libgen.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/wait.h>
#include <ctype.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void cleanup_socket(int fd, const char *path) {
    if (fd >= 0) {
        close(fd);
    }
    if (path && path[0] != '\0') {
        if (unlink(path) != 0 && errno != ENOENT) {
            perror("unlink socket");
        }
    }
}

static int ensure_parent_dir(const char *path) {
    size_t len = strlen(path);
    if (len == 0u || len >= 4096u) {
        errno = ENAMETOOLONG;
        return -1;
    }

    char tmp[4096];
    memcpy(tmp, path, len + 1u);

    char *dir = dirname(tmp);
    if (!dir || strcmp(dir, ".") == 0 || strcmp(dir, "/") == 0) {
        return 0;
    }

    for (char *p = dir + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(dir, 0750) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(dir, 0750) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int bind_unix_socket(const char *path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;

    size_t path_len = strlen(path);
    if (path_len == 0u || path_len >= sizeof(addr.sun_path)) {
        fprintf(stderr, "socket path too long: %s\n", path);
        return -1;
    }

    if (ensure_parent_dir(path) != 0) {
        perror("mkdir socket parent");
        return -1;
    }

    if (unlink(path) != 0 && errno != ENOENT) {
        perror("unlink stale socket");
        return -1;
    }

    memcpy(addr.sun_path, path, path_len + 1u);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    socklen_t addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + path_len + 1u);
    if (bind(fd, (const struct sockaddr *)&addr, addr_len) != 0) {
        perror("bind");
        close(fd);
        return -1;
    }

    if (listen(fd, 128) != 0) {
        perror("listen");
        cleanup_socket(fd, path);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    return fd;
}

static void set_io_timeout(int fd, long sec, long usec) {
    struct timeval tv;
    tv.tv_sec = sec;
    tv.tv_usec = usec;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        off += (size_t)n;
    }
}

#ifndef C_AGENT_DEFAULT_TOOL_PREFIX
#define C_AGENT_DEFAULT_TOOL_PREFIX "/usr"
#endif

static int pick_tool_path(const char *prefix, const char *tool, char *out, size_t out_sz) {
    if (!prefix || prefix[0] == '\0') {
        return 0;
    }
    int n = snprintf(out, out_sz, "%s/bin/%s", prefix, tool);
    if (n <= 0 || (size_t)n >= out_sz) {
        return 0;
    }
    return access(out, X_OK) == 0;
}


static int sandbox_prefix_allowed(const char *resolved) {
    const char *allow = getenv("C_AGENT_ALLOWED_PREFIXES");
    const char *fallback = "/data/data/com.termux/files/usr/bin:/system/bin:/vendor/bin:/usr/bin:/bin";
    const char *list = (allow && allow[0] != '\0') ? allow : fallback;
    size_t rlen = strlen(resolved);

    const char *cur = list;
    while (*cur) {
        const char *sep = strchr(cur, ':');
        size_t plen = sep ? (size_t)(sep - cur) : strlen(cur);
        if (plen > 0 && rlen >= plen && strncmp(resolved, cur, plen) == 0) {
            if (resolved[plen] == '\0' || resolved[plen] == '/' || cur[plen - 1] == '/') {
                return 1;
            }
        }
        if (!sep) break;
        cur = sep + 1;
    }
    return 0;
}


static int sandbox_fd_in_keep(int fd, const int *keep, size_t keep_len) {
    for (size_t i = 0; i < keep_len; i++) {
        if (keep[i] == fd) {
            return 1;
        }
    }
    return 0;
}

static int sandbox_close_fds_via_proc(const int *keep, size_t keep_len) {
    int dir_fd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        return -1;
    }

#ifdef SYS_getdents64
    unsigned char buf[4096];
    for (;;) {
        long nread = syscall(SYS_getdents64, dir_fd, buf, sizeof(buf));
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(dir_fd);
            return -1;
        }
        if (nread == 0) {
            break;
        }
        long pos = 0;
        while (pos < nread) {
            struct linux_dirent64 {
                unsigned long long d_ino;
                long long d_off;
                unsigned short d_reclen;
                unsigned char d_type;
                char d_name[];
            };
            const struct linux_dirent64 *d = (const struct linux_dirent64 *)(buf + pos);
            if (d->d_name[0] != '.' ||
                (d->d_name[1] != '\0' && (d->d_name[1] != '.' || d->d_name[2] != '\0'))) {
                char *end = NULL;
                errno = 0;
                long fd_val = strtol(d->d_name, &end, 10);
                if (errno == 0 && end && *end == '\0' && fd_val >= 0 && fd_val <= INT_MAX) {
                    int fd = (int)fd_val;
                    if (fd != dir_fd && !sandbox_fd_in_keep(fd, keep, keep_len)) {
                        int rc;
                        do {
                            rc = close(fd);
                        } while (rc < 0 && errno == EINTR);
                    }
                }
            }
            pos += d->d_reclen;
        }
    }
    close(dir_fd);
    return 0;
#else
    close(dir_fd);
    return -1;
#endif
}

static void sandbox_close_inherited_fds(const int *keep, size_t keep_len) {
#if defined(SYS_close_range)
    int has_high_keep = 0;
    for (size_t i = 0; i < keep_len; i++) {
        if (keep[i] > 2) {
            has_high_keep = 1;
            break;
        }
    }
    if (!has_high_keep) {
        long r = syscall(SYS_close_range, 3u, ~0u, 0u);
        if (r == 0) {
            return;
        }
    }
#endif

    if (sandbox_close_fds_via_proc(keep, keep_len) == 0) {
        return;
    }

    struct rlimit rl;
    int max_fd = 1024;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_max != RLIM_INFINITY) {
        if (rl.rlim_max > 0 && rl.rlim_max < 65536) {
            max_fd = (int)rl.rlim_max;
        } else {
            max_fd = 4096;
        }
    }

    for (int fd = 3; fd < max_fd; fd++) {
        if (!sandbox_fd_in_keep(fd, keep, keep_len)) {
            int rc;
            do {
                rc = close(fd);
            } while (rc < 0 && errno == EINTR);
        }
    }
}

static int sandbox_verify_exec_target(const char *path) {
    char resolved[PATH_MAX];
    struct stat st;
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (realpath(path, resolved) == NULL) {
        return -1;
    }
    if (!sandbox_prefix_allowed(resolved)) {
        errno = EACCES;
        return -1;
    }
    if (stat(resolved, &st) != 0) {
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        errno = EACCES;
        return -1;
    }
    if (access(resolved, X_OK) != 0) {
        return -1;
    }
    return 0;
}

static int sandbox_set_rlimit_soft(int res, rlim_t soft_val) {
    struct rlimit cur;
    if (getrlimit(res, &cur) != 0) {
        return -1;
    }
    struct rlimit next = cur;
    if (next.rlim_max != RLIM_INFINITY && soft_val > next.rlim_max) {
        soft_val = next.rlim_max;
    }
    next.rlim_cur = soft_val;
    if (setrlimit(res, &next) != 0) {
        if (errno == EPERM) {
            return 0;
        }
        return -1;
    }
    return 0;
}

static void sandbox_apply_child_rlimits(void) {
    struct rlimit core_rl = { 0, 0 };
    if (setrlimit(RLIMIT_CORE, &core_rl) != 0 && errno != EPERM) {
        _exit(126);
    }
    if (sandbox_set_rlimit_soft(RLIMIT_CPU, 5) != 0) {
        _exit(126);
    }
    if (sandbox_set_rlimit_soft(RLIMIT_FSIZE, 64ULL * 1024ULL * 1024ULL) != 0) {
        _exit(126);
    }
    if (sandbox_set_rlimit_soft(RLIMIT_NOFILE, 256) != 0) {
        _exit(126);
    }
}

static int resolve_allowed_tool(const char *name, char *out, size_t out_cap) {
    if (!name || !out || out_cap == 0u) {
        return 0;
    }

    if (strcmp(name, "echo") != 0 &&
        strcmp(name, "pwd") != 0 &&
        strcmp(name, "uname") != 0) {
        return 0;
    }

    const char *env_prefix = getenv("C_AGENT_TOOL_PREFIX");
    if (pick_tool_path(env_prefix, name, out, out_cap)) {
        return 1;
    }

    if (pick_tool_path(C_AGENT_DEFAULT_TOOL_PREFIX, name, out, out_cap)) {
        return 1;
    }

    const char *sys_prefix = getenv("PREFIX");
    if (pick_tool_path(sys_prefix, name, out, out_cap)) {
        return 1;
    }

    if (pick_tool_path("/usr", name, out, out_cap)) {
        return 1;
    }

    if (pick_tool_path("", name, out, out_cap)) {
        return 1;
    }

    return 0;
}

static int has_unsafe_arg(const char *s) {
    if (!s || s[0] == '\0') {
        return 1;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x20u || *p == 0x7fu) {
            return 1;
        }
    }
    return 0;
}

static void handle_exec_cmd(int cfd, char *line, const c_agent_sandbox_cfg_t *cfg) {
    char *argv[10];
    int argc = 0;

    char *saveptr = NULL;
    char *tok = strtok_r(line, " \t", &saveptr);
    while (tok != NULL) {
        if (argc >= 9) {
            write_all(cfd, "err too_many_args\n", 18u);
            return;
        }
        if (has_unsafe_arg(tok)) {
            write_all(cfd, "err bad_arg\n", 12u);
            return;
        }
        argv[argc++] = tok;
        tok = strtok_r(NULL, " \t", &saveptr);
    }
    argv[argc] = NULL;

    if (argc < 2) {
        write_all(cfd, "err missing_tool\n", 17u);
        return;
    }

    char tool_path[512];
    if (!resolve_allowed_tool(argv[1], tool_path, sizeof(tool_path))) {
        write_all(cfd, "err unknown_tool\n", 17u);
        return;
    }

    int out_pipe[2];
    int err_pipe[2];
    if (pipe(out_pipe) != 0) {
        write_all(cfd, "err pipe_failed\n", 16u);
        return;
    }
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        write_all(cfd, "err pipe_failed\n", 16u);
        return;
    }

    const char *env_prefix = getenv("C_AGENT_TOOL_PREFIX");
    char prefix_buf[256];
    const char *src_prefix = (env_prefix && env_prefix[0] != '\0')
        ? env_prefix
        : C_AGENT_DEFAULT_TOOL_PREFIX;
    (void)snprintf(prefix_buf, sizeof(prefix_buf), "%s", src_prefix);

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        write_all(cfd, "err fork_failed\n", 16u);
        return;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        close(out_pipe[0]);
        close(err_pipe[0]);
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 || dup2(err_pipe[1], STDERR_FILENO) < 0) {
            _exit(127);
        }
        close(out_pipe[1]);
        close(err_pipe[1]);

        char path_env[512];
        (void)snprintf(path_env, sizeof(path_env), "PATH=%s/bin:/usr/bin:/bin", prefix_buf);

        char *const clean_envp[3] = {
            path_env,
            (char *)"LC_ALL=C",
            NULL
        };

        char *const child_argv[10] = {
            (char *)tool_path,
            (argc > 2) ? argv[2] : NULL,
            (argc > 3) ? argv[3] : NULL,
            (argc > 4) ? argv[4] : NULL,
            (argc > 5) ? argv[5] : NULL,
            (argc > 6) ? argv[6] : NULL,
            (argc > 7) ? argv[7] : NULL,
            (argc > 8) ? argv[8] : NULL,
            NULL
        };
        const int sandbox_keep_fds[3] = { 0, 1, 2 };
        sandbox_close_inherited_fds(sandbox_keep_fds, 3u);
        if (sandbox_verify_exec_target(tool_path) != 0) {
            _exit(126);
        }
        sandbox_apply_child_rlimits();
        execve(tool_path, child_argv, clean_envp);
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);

    size_t cap = cfg->max_output_bytes;
    if (cap > 65536u) {
        cap = 65536u;
    }
    char *out = (char *)malloc(cap + 1u);
    char *err_buf = (char *)malloc(cap + 1u);
    if (!out || !err_buf) {
        free(out);
        free(err_buf);
        close(out_pipe[0]);
        close(err_pipe[0]);
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, NULL, 0);
        write_all(cfd, "err oom\n", 8u);
        return;
    }

    size_t out_len = 0u;
    size_t err_len = 0u;
    int out_eof = 0;
    int err_eof = 0;
    int timed_out = 0;
    uint64_t elapsed_ms = 0u;
    struct timespec t_start = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    while (!out_eof || !err_eof) {
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int out_idx = -1;
        int err_idx = -1;

        if (!out_eof) {
            out_idx = (int)nfds;
            pfds[nfds].fd = out_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (!err_eof) {
            err_idx = (int)nfds;
            pfds[nfds].fd = err_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        struct timespec t_now = {0, 0};
        clock_gettime(CLOCK_MONOTONIC, &t_now);
        elapsed_ms = (uint64_t)(t_now.tv_sec - t_start.tv_sec) * 1000u
                   + (uint64_t)((t_now.tv_nsec - t_start.tv_nsec) / 1000000L);
        int slice_ms = 50;
        if (cfg->timeout_ms > 0u && elapsed_ms >= cfg->timeout_ms) {
            timed_out = 1;
            break;
        }
        int prc = poll(pfds, nfds, slice_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            elapsed_ms += (uint64_t)slice_ms;
            continue;
        }

        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP))) {
            char tmp[1024];
            ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
            if (n > 0) {
                size_t copy_n = (size_t)n;
                if (out_len + copy_n > cap) {
                    copy_n = (out_len < cap) ? (cap - out_len) : 0u;
                }
                if (copy_n > 0u) {
                    memcpy(out + out_len, tmp, copy_n);
                    out_len += copy_n;
                }
            } else if (n == 0) {
                out_eof = 1;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                out_eof = 1;
            }
        }

        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP))) {
            char tmp[1024];
            ssize_t n = read(err_pipe[0], tmp, sizeof(tmp));
            if (n > 0) {
                size_t copy_n = (size_t)n;
                if (err_len + copy_n > cap) {
                    copy_n = (err_len < cap) ? (cap - err_len) : 0u;
                }
                if (copy_n > 0u) {
                    memcpy(err_buf + err_len, tmp, copy_n);
                    err_len += copy_n;
                }
            } else if (n == 0) {
                err_eof = 1;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                err_eof = 1;
            }
        }
    }

    close(out_pipe[0]);
    close(err_pipe[0]);

    int status = 0;
    if (timed_out) {
        if (kill(-pid, SIGKILL) != 0) {
            (void)kill(pid, SIGKILL);
        }
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) {
                break;
            }
        }
        free(out);
        free(err_buf);
        write_all(cfd, "err timeout\n", 12u);
        return;
    }

    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            break;
        }
    }

    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    char hdr[160];
    int hlen = snprintf(hdr, sizeof(hdr), "ok %d %zu %zu\n", code, out_len, err_len);
    if (hlen > 0) {
        write_all(cfd, hdr, (size_t)hlen);
        if (out_len > 0u) {
            write_all(cfd, out, out_len);
        }
        if (err_len > 0u) {
            write_all(cfd, err_buf, err_len);
        }
    }
    free(out);
    free(err_buf);
}

static void handle_client(int cfd, const c_agent_sandbox_cfg_t *cfg) {
    set_io_timeout(cfd, 2, 0);

    char rbuf[8192];
    size_t rlen = 0u;
    size_t rpos = 0u;
    int eof = 0;

    for (;;) {
        char line[4096];
        size_t used = 0u;
        int got_nl = 0;
        int too_long = 0;
        int read_err = 0;

        for (;;) {
            if (rpos < rlen) {
                char *nl = memchr(rbuf + rpos, '\n', rlen - rpos);
                size_t chunk = (nl != NULL) ? (size_t)((nl - (rbuf + rpos)) + 1) : (rlen - rpos);

                if (!too_long) {
                    size_t cap = (sizeof(line) - 1u > used) ? (sizeof(line) - 1u - used) : 0u;
                    size_t copy_n = (chunk < cap) ? chunk : cap;
                    if (copy_n > 0u) {
                        memcpy(line + used, rbuf + rpos, copy_n);
                        used += copy_n;
                    }
                    if (nl == NULL && used + 1u >= sizeof(line)) {
                        too_long = 1;
                    }
                }

                rpos += chunk;
                if (rpos == rlen) {
                    rlen = 0u;
                    rpos = 0u;
                }

                if (nl != NULL) {
                    got_nl = 1;
                    break;
                }
                if (too_long) {
                    continue;
                }
            }

            if (eof) {
                break;
            }

            ssize_t n = recv(cfd, rbuf + rlen, sizeof(rbuf) - rlen, 0);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                read_err = 1;
                break;
            }
            if (n == 0) {
                eof = 1;
                break;
            }
            rlen += (size_t)n;
        }

        if (read_err) {
            return;
        }

        if (too_long) {
            write_all(cfd, "err line_too_long\n", 18u);
            if (!got_nl && eof) {
                return;
            }
            continue;
        }

        if (!got_nl && used == 0u) {
            return;
        }

        line[used] = '\0';
        while (used > 0u && (line[used - 1u] == '\n' || line[used - 1u] == '\r' ||
                           line[used - 1u] == ' ' || line[used - 1u] == '\t')) {
            line[--used] = '\0';
        }

        if (strcmp(line, "ping") == 0) {
            write_all(cfd, "pong\n", 5u);
        } else if (strncmp(line, "exec ", 5) == 0 || strcmp(line, "exec") == 0) {
            handle_exec_cmd(cfd, line, cfg);
        } else {
            write_all(cfd, "err\n", 4u);
        }
    }
}

static uint32_t resolve_timeout_ms(void) {
    const char *env = getenv("C_AGENT_TIMEOUT_MS");
    if (!env || env[0] == '\0') {
        return 5000u;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(env, &end, 10);
    if (errno != 0 || end == env || *end != '\0' || v == 0ul || v > 600000ul) {
        return 5000u;
    }
    return (uint32_t)v;
}

int main(void) {
    struct sigaction sa;
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    struct sigaction sa_ign;
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    sa_ign.sa_flags = 0;
    sigaction(SIGPIPE, &sa_ign, NULL);

    const char *sock_env = getenv("C_AGENT_SANDBOX_SOCK");
    c_agent_sandbox_cfg_t cfg = {
        .socket_path = (sock_env && sock_env[0] != '\0') ? sock_env : "/run/c-agent-sandboxd/sock",
        .max_output_bytes = 1024u * 1024u,
        .timeout_ms = resolve_timeout_ms(),
    };
    if (c_agent_sandboxd_validate_cfg(&cfg) != 0) {
        fprintf(stderr, "invalid config\n");
        return 1;
    }

    int sock_fd = bind_unix_socket(cfg.socket_path);
    if (sock_fd < 0) {
        fprintf(stderr, "failed to bind socket %s\n", cfg.socket_path);
        return 1;
    }

    printf("c-agent-sandboxd running (socket=%s)\n", cfg.socket_path);
    fflush(stdout);

    while (!g_stop) {
        struct pollfd pfd;
        pfd.fd = sock_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int rc = poll(&pfd, 1, 1000);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            cleanup_socket(sock_fd, cfg.socket_path);
            return 1;
        }
        if (rc == 0) {
            continue;
        }
        if (pfd.revents & POLLIN) {
            for (;;) {
                int cfd = accept(sock_fd, NULL, NULL);
                if (cfd < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    perror("accept");
                    break;
                }
                handle_client(cfd, &cfg);
                close(cfd);
            }
        }
    }

    cleanup_socket(sock_fd, cfg.socket_path);
    printf("c-agent-sandboxd stopped cleanly\n");
    return 0;
}

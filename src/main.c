#include "c_agent_sandboxd.h"
#include <errno.h>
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
#include <sys/un.h>
#include <unistd.h>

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

    if (listen(fd, 16) != 0) {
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

static void handle_client(int cfd) {
    set_io_timeout(cfd, 2, 0);

    char buf[512];
    size_t used = 0;
    while (used + 1u < sizeof(buf)) {
        ssize_t n = recv(cfd, buf + used, sizeof(buf) - 1u - used, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
        if (memchr(buf, '\n', used) != NULL) {
            break;
        }
    }
    buf[used] = '\0';

    while (used > 0u && (buf[used - 1u] == '\n' || buf[used - 1u] == '\r' ||
                       buf[used - 1u] == ' ' || buf[used - 1u] == '\t')) {
        buf[--used] = '\0';
    }

    if (strcmp(buf, "ping") == 0) {
        write_all(cfd, "pong\n", 5u);
    } else {
        write_all(cfd, "err\n", 4u);
    }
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
        .timeout_ms = 5000u,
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
                handle_client(cfd);
                close(cfd);
            }
        }
    }

    cleanup_socket(sock_fd, cfg.socket_path);
    printf("c-agent-sandboxd stopped cleanly\n");
    return 0;
}

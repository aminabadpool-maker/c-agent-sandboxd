#include "c_agent_sandboxd.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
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

int main(void) {
    struct sigaction sa;
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    c_agent_sandbox_cfg_t cfg = {
        .socket_path = "/run/c-agent-sandboxd/sock",
        .max_output_bytes = 1024u * 1024u,
        .timeout_ms = 5000u,
    };
    if (c_agent_sandboxd_validate_cfg(&cfg) != 0) {
        fprintf(stderr, "invalid config\n");
        return 1;
    }

    int sock_fd = -1;
    printf("c-agent-sandboxd running (socket=%s)\n", cfg.socket_path);
    fflush(stdout);

    while (!g_stop) {
        struct pollfd pfd;
        pfd.fd = sock_fd;
        pfd.events = 0;
        pfd.revents = 0;

        int rc = (sock_fd >= 0) ? poll(&pfd, 1, 1000) : poll(NULL, 0, 1000);
        if (rc < 0 && errno != EINTR) {
            perror("poll");
            cleanup_socket(sock_fd, cfg.socket_path);
            return 1;
        }
    }

    cleanup_socket(sock_fd, cfg.socket_path);
    printf("c-agent-sandboxd stopped cleanly\n");
    return 0;
}

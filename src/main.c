#include "c_agent_sandboxd.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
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

    printf("c-agent-sandboxd ready (stop=%d)\n", (int)g_stop);
    return 0;
}

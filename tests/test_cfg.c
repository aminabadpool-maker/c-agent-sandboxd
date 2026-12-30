#include "c_agent_sandboxd.h"
#include <assert.h>

int main(void) {
    assert(c_agent_sandboxd_validate_cfg(NULL) == -1);

    c_agent_sandbox_cfg_t bad_path = {
        .socket_path = "",
        .max_output_bytes = 1024u,
        .timeout_ms = 1000u,
    };
    assert(c_agent_sandboxd_validate_cfg(&bad_path) == -1);

    c_agent_sandbox_cfg_t good = {
        .socket_path = "/run/c-agent-sandboxd/sock",
        .max_output_bytes = 4096u,
        .timeout_ms = 2500u,
    };
    assert(c_agent_sandboxd_validate_cfg(&good) == 0);
    return 0;
}

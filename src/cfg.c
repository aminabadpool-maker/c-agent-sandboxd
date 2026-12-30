#include "c_agent_sandboxd.h"

int c_agent_sandboxd_validate_cfg(const c_agent_sandbox_cfg_t *cfg) {
    if (!cfg || !cfg->socket_path || cfg->socket_path[0] == '\0') return -1;
    if (cfg->max_output_bytes == 0u || cfg->timeout_ms == 0u) return -1;
    return 0;
}

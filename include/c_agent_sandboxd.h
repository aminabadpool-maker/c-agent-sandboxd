#ifndef C_AGENT_SANDBOXD_H
#define C_AGENT_SANDBOXD_H

#include <stddef.h>
#include <stdint.h>

typedef struct c_agent_sandbox_cfg {
    const char *socket_path;
    size_t max_output_bytes;
    uint32_t timeout_ms;
} c_agent_sandbox_cfg_t;

int c_agent_sandboxd_validate_cfg(const c_agent_sandbox_cfg_t *cfg);

#endif

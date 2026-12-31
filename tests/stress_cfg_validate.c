#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "c_agent_sandboxd.h"

static uint64_t splitmix64(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

int main(void) {
    /* تست‌های مرزی قطعی */
    c_agent_sandbox_cfg_t edge = {0};
    (void)c_agent_sandboxd_validate_cfg(NULL);
    (void)c_agent_sandboxd_validate_cfg(&edge);

    edge.socket_path = "/tmp/c-agent-sandboxd.sock";
    edge.max_output_bytes = 4096;
    edge.timeout_ms = 1000;
    (void)c_agent_sandboxd_validate_cfg(&edge);

    /* طوفان تصادفی ۵۰۰ هزار حالت */
    uint64_t seed = 0xC0FFEE2026ULL;
    const size_t iters = 500000;

    for (size_t i = 0; i < iters; i++) {
        uint64_t r = splitmix64(&seed);
        char *path = NULL;

        if ((r & 0x7u) != 0) {
            size_t len = (size_t)((r >> 8) % 4096u);
            path = malloc(len + 1u);
            assert(path != NULL);
            for (size_t j = 0; j < len; j++) {
                uint64_t c = splitmix64(&seed);
                switch (c & 0xFu) {
                    case 0:  path[j] = '/'; break;
                    case 1:  path[j] = '.'; break;
                    case 2:  path[j] = '\0'; break;
                    case 3:  path[j] = '\n'; break;
                    case 4:  path[j] = ' '; break;
                    default: path[j] = (char)('a' + (c % 26u)); break;
                }
            }
            path[len] = '\0';
        }

        size_t max_out = 0;
        switch ((r >> 16) & 0x7u) {
            case 0: max_out = 0; break;
            case 1: max_out = 1; break;
            case 2: max_out = 64; break;
            case 3: max_out = 4096; break;
            case 4: max_out = 1u << 20; break;
            case 5: max_out = SIZE_MAX - 1u; break;
            case 6: max_out = SIZE_MAX; break;
            default: max_out = (size_t)splitmix64(&seed); break;
        }

        uint32_t timeout = 0;
        switch ((r >> 24) & 0x3u) {
            case 0: timeout = 0; break;
            case 1: timeout = 1; break;
            case 2: timeout = UINT32_MAX; break;
            default: timeout = (uint32_t)splitmix64(&seed); break;
        }

        c_agent_sandbox_cfg_t cfg = {
            .socket_path = path,
            .max_output_bytes = max_out,
            .timeout_ms = timeout,
        };

        volatile int rc = c_agent_sandboxd_validate_cfg(&cfg);
        (void)rc;
        free(path);
    }

    puts("stress_cfg_validate: OK (500000 iterations)");
    return 0;
}

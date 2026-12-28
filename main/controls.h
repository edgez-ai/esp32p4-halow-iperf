// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline uint32_t status_rgb(bool error, bool online, bool ble, int64_t ms) {
    if (error) return 0x180000;
    if (online) return 0x001800;
    return ble || (ms / 400) % 2 ? 0x000018 : 0;
}

struct key_state { bool down, fired; int64_t since; };
static inline bool held(struct key_state *s, bool pressed, int64_t ms) {
    if (!pressed) *s = (struct key_state){0};
    else if (!s->down) { s->down = true; s->since = ms; }
    else if (!s->fired && ms - s->since >= 5000) {
        s->fired = true;
        return true;
    }
    return false;
}

// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include "../main/controls.h"

int main(void) {
    struct key_state key = {0};
    assert(!held(&key, true, 0));
    assert(!held(&key, true, 4999));
    assert(!held(&key, false, 5000));
    assert(!held(&key, true, 5001));
    assert(!held(&key, true, 10000));
    assert(held(&key, true, 10001));
    assert(!held(&key, true, 16000));
    assert(!held(&key, false, 16001));
    assert(!held(&key, true, 16002));
    assert(held(&key, true, 21002));
    assert(status_rgb(false, false, false, 0) == 0);
    assert(status_rgb(false, false, false, 400) == 0x18);
    assert(status_rgb(false, false, true, 0) == 0x18);
    assert(status_rgb(false, false, true, 400) == 0x18);
    assert(status_rgb(false, true, false, 0) == 0x1800);
    assert(status_rgb(false, true, true, 0) == 0x1800);
    assert(status_rgb(true, true, true, 0) == 0x180000);
}

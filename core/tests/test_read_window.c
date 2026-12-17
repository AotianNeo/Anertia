#include <assert.h>
#include <stdio.h>
#include "../../driver/read_window.h"

int main(void) {
    IC_READ_WINDOW w = {0};
    const ic_u64 k = 1024u;

    /* Require more than a full target of cold traffic. A hot working set
     * recovers even if the byte rate remains high. */
    assert(!IcReadWindowPush(&w, 0, 100 * k, 0, 100 * k));
    assert(IcReadWindowPush(&w, 1, k, 0, 100 * k));
    assert(IcReadWindowPush(&w, 2, 4 * k, 4 * k, 100 * k));
    assert(!IcReadWindowPush(&w, 3, 2 * k, 2 * k, 100 * k));
    assert(!IcReadWindowPush(&w, 2000, 10 * k, k, 100 * k));
    assert(!IcReadWindowPush(&w, 15999, k, 0, 100 * k));
    assert(w.Total == 118 * k && w.HitBytes == 7 * k);
    assert(!IcReadWindowPush(&w, 16000, k, 0, 100 * k));
    assert(w.Total == 12 * k && w.HitBytes == k);

    /* Budget and clock changes discard stale traffic. */
    assert(IcReadWindowPush(&w, 16001, 128 * k, 0, 100 * k));
    assert(!IcReadWindowPush(&w, 16002, k, 0, 50 * k));
    assert(w.Total == k);
    assert(IcReadWindowPush(&w, 16003, 128 * k, 0, 50 * k));
    assert(!IcReadWindowPush(&w, 32000, k, 0, 50 * k));
    assert(w.Total == k);
    assert(!IcReadWindowPush(&w, 0, k, k, 50 * k));
    assert(w.Total == k && w.HitBytes == k);
    assert(!IcReadWindowPush(&w, 0, 128 * k, 0, 0));

    /* Byte counts must not truncate at 4 GiB. */
    const ic_u64 cap = 4ULL * 1024 * 1024 * 1024;
    for (ic_u32 i = 0; i < 32768u; ++i)
        assert(!IcReadWindowPush(&w, 0, 128 * k, 0, cap));
    assert(w.Total == cap);
    assert(IcReadWindowPush(&w, 1, 4 * k, 0, cap));
    puts("read window tests passed");
    return 0;
}

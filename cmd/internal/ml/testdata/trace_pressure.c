/* Emit the production C trace ring in its native Windows little-endian ABI
 * for TestPressureTraceTrains. The final ring is all high-pressure data. */
#include <stdio.h>
#include "ml_cache.h"

int main(void) {
    IC_ML_STATE *ml = ic_ml_create();
    if (!ml) return 1;
    for (ic_u32 i = 0; i < 65536u; ++i) {
        ic_ml_trace_push(ml, 10000000ULL + i, 256u, IC_ML_EVT_READ | IC_ML_EVT_MISS,
                         ~0ULL, 75u, 90u);
        ic_ml_trace_push(ml, 30000000ULL + i, 32u, IC_ML_EVT_EVICT, 0u, 0u, 90u);
        ic_ml_trace_push(ml, 1000ULL + ((i * 17u) % 180u), 32u, IC_ML_EVT_READ | IC_ML_EVT_HIT,
                         360u, 15u, 90u);
    }
    IC_ML_STATS stats;
    ic_ml_get_stats(ml, &stats);
    if (fwrite(&stats.trace_dropped, sizeof(stats.trace_dropped), 1u, stdout) != 1u) return 2;
    IC_ML_TRACE_EVENT ev[31];
    for (;;) {
        ic_u32 count = ic_ml_trace_drain(ml, ev, 31u);
        if (!count) break;
        if (fwrite(ev, sizeof(ev[0]), count, stdout) != count) return 3;
    }
    ic_ml_destroy(ml);
    return 0;
}

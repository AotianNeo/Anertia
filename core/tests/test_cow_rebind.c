/* A clean-only probe must not mistake a committed out-of-range write for
 * an empty journal after an offline layout change. Use the actual ring,
 * checkpoint and media implementation from the portable engine tests. */
#define main anertia_host_tests_main
#include "test_anertia.c"
#undef main

static void rebind_case(int relocated, int checkpointed) {
    const ic_u64 mib = 1ULL << 20;
    ADV_DISK d = adv_disk_create(32 * mib);
    IC_DISK_OPS ops = adv_ops(&d);
    IC_COW_EXTENT old = {16 * mib, 8 * mib};
    IC_COW_EXTENT now = old;
    IC_RESULT err = IC_OK;
    IC_COW_LOG *log = ic_cow_open(&ops, d.size, &old, 1, IC_COW_OPEN_FORMAT_FRESH, &err);
    assert(log && err == IC_OK);
    ic_u8 bytes[4096];
    memset(bytes, 0x93, sizeof(bytes));
    /* Pending data would either be beyond the new end or overwrite the
     * journal itself at its new position. Both cases require intervention. */
    IC_COW_WRITE_SLICE s = {relocated ? 2 * mib : 28 * mib, sizeof(bytes), bytes};
    assert(ic_cow_append_batch(log, &s, 1) == IC_OK);
    assert(adv_flush(&d) == IC_OK);
    if (checkpointed) assert(ic_cow_destage(log, 1, 0) == IC_OK);
    ic_cow_close(log, 0);
    adv_power_loss(&d);
    if (relocated) {
        now.start_byte_offset = 2 * mib;
        memcpy(d.volatile_mem + now.start_byte_offset, d.stable_mem + old.start_byte_offset,
               (size_t)old.length_bytes);
    }
    const ic_u64 writes = d.write_ops, flushes = d.flush_ops;
    log = ic_cow_open(&ops, relocated ? 14 * mib : 26 * mib, &now, 1, IC_COW_OPEN_ATTACH_CLEAN, &err);
    if (checkpointed) {
        assert(log && err == IC_OK && ic_cow_pending_blocks(log) == 0);
        ic_cow_close(log, 0);
    } else {
        assert(!log && err == IC_ERR_CORRUPT);
    }
    assert(d.write_ops == writes && d.flush_ops == flushes);
    adv_disk_destroy(&d);
}

int main(void) {
    for (int moved = 0; moved < 2; ++moved) {
        rebind_case(moved, 1);
        rebind_case(moved, 0);
    }
    puts("CoW rebind: clean checkpoints accepted, pending out-of-range and relocated writes refused without I/O mutation");
    return 0;
}

ifeq ($(origin CC), default)
CC := cc
endif
CFLAGS      := -std=c11 -Wall -Wextra -Wconversion -Wsign-conversion -Werror -O2
CORE_CFLAGS := $(CFLAGS) -Wframe-larger-than=1024
SANFLAGS    := -g -fsanitize=address,undefined

CC_VERSION  := $(shell $(CC) --version 2>/dev/null)
CC_IS_CLANG := $(findstring clang,$(CC_VERSION))
UNAME_M     := $(shell uname -m)
ifeq ($(UNAME_M),arm64)
ML_NOFP_FLAGS := -mgeneral-regs-only
else ifeq ($(UNAME_M),aarch64)
ML_NOFP_FLAGS := -mgeneral-regs-only
else ifneq ($(CC_IS_CLANG),)
ML_NOFP_FLAGS := -mno-sse -mno-sse2 -mno-mmx -mno-avx -mno-implicit-float
else
ML_NOFP_FLAGS := -mno-sse -mno-sse2 -mno-mmx -mno-avx -mno-80387 -mno-fp-ret-in-387
endif

CORE_SRCS   := core/cache_core.c core/ml_cache.c core/cow_log.c core/hotpack.c
BUILD_DIR   := build

.PHONY: all test-cow-rebind test-optimized test-recovery test-budget test test-ml bench-physics bench-ml driver-mac clean

all: test test-ml bench-physics bench-ml

test-budget:
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) core/tests/test_ram_pool.c -o $(BUILD_DIR)/test_ram_pool
	./$(BUILD_DIR)/test_ram_pool

test: test-budget
	@mkdir -p $(BUILD_DIR)/test_obj
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/cache_core.c -o $(BUILD_DIR)/test_obj/cache_core.o
	$(CC) $(CORE_CFLAGS) $(ML_NOFP_FLAGS) $(SANFLAGS) -c core/ml_cache.c -o $(BUILD_DIR)/test_obj/ml_cache.o
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/cow_log.c    -o $(BUILD_DIR)/test_obj/cow_log.o
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/hotpack.c    -o $(BUILD_DIR)/test_obj/hotpack.o
	$(CC) $(CFLAGS) $(SANFLAGS) -c core/tests/test_anertia.c -o $(BUILD_DIR)/test_obj/test_anertia.o
	$(CC) $(CFLAGS) $(SANFLAGS) $(BUILD_DIR)/test_obj/cache_core.o $(BUILD_DIR)/test_obj/ml_cache.o $(BUILD_DIR)/test_obj/cow_log.o $(BUILD_DIR)/test_obj/hotpack.o $(BUILD_DIR)/test_obj/test_anertia.o -o $(BUILD_DIR)/anertia_test
	./$(BUILD_DIR)/anertia_test

test-ml:
	@mkdir -p $(BUILD_DIR)/test_obj $(BUILD_DIR)/bench_obj
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/cache_core.c -o $(BUILD_DIR)/test_obj/cache_core.o
	$(CC) $(CORE_CFLAGS) $(ML_NOFP_FLAGS) $(SANFLAGS) -c core/ml_cache.c -o $(BUILD_DIR)/test_obj/ml_cache.o
	$(CC) $(CORE_CFLAGS) $(ML_NOFP_FLAGS) -c core/ml_cache.c -o $(BUILD_DIR)/bench_obj/ml_cache.o
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/cow_log.c    -o $(BUILD_DIR)/test_obj/cow_log.o
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/hotpack.c    -o $(BUILD_DIR)/test_obj/hotpack.o
	$(CC) $(CFLAGS) $(SANFLAGS) -c core/tests/test_ml_cache.c -o $(BUILD_DIR)/test_obj/test_ml_cache.o
	$(CC) $(CFLAGS) $(SANFLAGS) $(BUILD_DIR)/test_obj/cache_core.o $(BUILD_DIR)/test_obj/ml_cache.o $(BUILD_DIR)/test_obj/cow_log.o $(BUILD_DIR)/test_obj/hotpack.o $(BUILD_DIR)/test_obj/test_ml_cache.o -o $(BUILD_DIR)/test_ml_cache
	./$(BUILD_DIR)/test_ml_cache

bench-physics:
	@mkdir -p $(BUILD_DIR)/bench_obj
	$(CC) $(CORE_CFLAGS) -c core/cache_core.c -o $(BUILD_DIR)/bench_obj/cache_core.o
	$(CC) $(CORE_CFLAGS) $(ML_NOFP_FLAGS) -c core/ml_cache.c -o $(BUILD_DIR)/bench_obj/ml_cache.o
	$(CC) $(CORE_CFLAGS) -c core/cow_log.c    -o $(BUILD_DIR)/bench_obj/cow_log.o
	$(CC) $(CORE_CFLAGS) -c core/hotpack.c    -o $(BUILD_DIR)/bench_obj/hotpack.o
	$(CC) $(CFLAGS) -c core/tests/bench_hdd_physics.c -o $(BUILD_DIR)/bench_obj/bench_hdd_physics.o
	$(CC) $(CFLAGS) $(BUILD_DIR)/bench_obj/cache_core.o $(BUILD_DIR)/bench_obj/ml_cache.o $(BUILD_DIR)/bench_obj/cow_log.o $(BUILD_DIR)/bench_obj/hotpack.o $(BUILD_DIR)/bench_obj/bench_hdd_physics.o -lm -o $(BUILD_DIR)/anertia_bench_physics
	./$(BUILD_DIR)/anertia_bench_physics

bench-ml:
	@mkdir -p $(BUILD_DIR)/bench_obj
	$(CC) $(CORE_CFLAGS) -c core/cache_core.c -o $(BUILD_DIR)/bench_obj/cache_core.o
	$(CC) $(CORE_CFLAGS) $(ML_NOFP_FLAGS) -c core/ml_cache.c -o $(BUILD_DIR)/bench_obj/ml_cache.o
	$(CC) $(CORE_CFLAGS) -c core/cow_log.c    -o $(BUILD_DIR)/bench_obj/cow_log.o
	$(CC) $(CORE_CFLAGS) -c core/hotpack.c    -o $(BUILD_DIR)/bench_obj/hotpack.o
	$(CC) $(CFLAGS) -c core/tests/bench_ml_hdd.c -o $(BUILD_DIR)/bench_obj/bench_ml_hdd.o
	$(CC) $(CFLAGS) $(BUILD_DIR)/bench_obj/cache_core.o $(BUILD_DIR)/bench_obj/ml_cache.o $(BUILD_DIR)/bench_obj/cow_log.o $(BUILD_DIR)/bench_obj/hotpack.o $(BUILD_DIR)/bench_obj/bench_ml_hdd.o -lm -o $(BUILD_DIR)/bench_ml_hdd
	./$(BUILD_DIR)/bench_ml_hdd

# Additional host tests. Recovery uses GNU ld's --wrap=malloc for a
# deterministic allocation failure, and can be run independently on Linux.
test-optimized: test-budget test-cow-rebind
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) -pthread core/tests/test_read_epoch.c $(CORE_SRCS) -o $(BUILD_DIR)/test_read_epoch
	./$(BUILD_DIR)/test_read_epoch
	$(CC) $(CFLAGS) $(SANFLAGS) core/tests/test_boot_map.c $(CORE_SRCS) -o $(BUILD_DIR)/test_boot_map
	./$(BUILD_DIR)/test_boot_map
	$(CC) $(CFLAGS) $(SANFLAGS) core/tests/test_read_window.c -o $(BUILD_DIR)/test_read_window
	./$(BUILD_DIR)/test_read_window
	CC="$(CC)" sh core/tests/test_wdm_ranges.sh
	CC="$(CC)" sh core/tests/test_activation.sh
	$(CC) $(CFLAGS) $(SANFLAGS) core/tests/test_driver_policy.c $(CORE_SRCS) -o $(BUILD_DIR)/test_driver_policy
	./$(BUILD_DIR)/test_driver_policy
ifeq ($(shell uname -s),Linux)
	$(MAKE) test-recovery
endif

test-cow-rebind:
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) core/tests/test_cow_rebind.c $(CORE_SRCS) -o $(BUILD_DIR)/test_cow_rebind
	./$(BUILD_DIR)/test_cow_rebind

test-recovery:
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $(SANFLAGS) -I. core/tests/test_recovery.c $(CORE_SRCS) -Wl,--wrap=malloc -o $(BUILD_DIR)/test_recovery
	./$(BUILD_DIR)/test_recovery

driver-mac:
	./scripts/build_mac_native.sh all

clean:
	rm -f $(BUILD_DIR)/test_cow_rebind $(BUILD_DIR)/test_driver_policy $(BUILD_DIR)/test_ram_pool $(BUILD_DIR)/test_read_epoch $(BUILD_DIR)/test_boot_map $(BUILD_DIR)/test_read_window $(BUILD_DIR)/test_recovery
	rm -rf $(BUILD_DIR)/*.dSYM $(BUILD_DIR)/mac_obj_arm64 $(BUILD_DIR)/mac_obj_x64 $(BUILD_DIR)/test_obj $(BUILD_DIR)/bench_obj $(BUILD_DIR)/anertia_test $(BUILD_DIR)/test_ml_cache $(BUILD_DIR)/anertia_bench_physics $(BUILD_DIR)/bench_ml_hdd

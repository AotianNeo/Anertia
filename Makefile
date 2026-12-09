CC          ?= clang
CFLAGS      := -std=c11 -Wall -Wextra -Wconversion -Werror -O2
CORE_CFLAGS := $(CFLAGS) -Wframe-larger-than=1024
SANFLAGS    := -g -fsanitize=address,undefined

CORE_SRCS   := core/cache_core.c core/cow_log.c core/hotpack.c
BUILD_DIR   := build

.PHONY: all test bench-physics driver-mac clean

all: test bench-physics

test:
	@mkdir -p $(BUILD_DIR)/test_obj
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/cache_core.c -o $(BUILD_DIR)/test_obj/cache_core.o
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/cow_log.c    -o $(BUILD_DIR)/test_obj/cow_log.o
	$(CC) $(CORE_CFLAGS) $(SANFLAGS) -c core/hotpack.c    -o $(BUILD_DIR)/test_obj/hotpack.o
	$(CC) $(CFLAGS) $(SANFLAGS) -c core/tests/test_anertia.c -o $(BUILD_DIR)/test_obj/test_anertia.o
	$(CC) $(CFLAGS) $(SANFLAGS) $(BUILD_DIR)/test_obj/cache_core.o $(BUILD_DIR)/test_obj/cow_log.o $(BUILD_DIR)/test_obj/hotpack.o $(BUILD_DIR)/test_obj/test_anertia.o -o $(BUILD_DIR)/anertia_test
	./$(BUILD_DIR)/anertia_test

bench-physics:
	@mkdir -p $(BUILD_DIR)/bench_obj
	$(CC) $(CORE_CFLAGS) -c core/cache_core.c -o $(BUILD_DIR)/bench_obj/cache_core.o
	$(CC) $(CORE_CFLAGS) -c core/cow_log.c    -o $(BUILD_DIR)/bench_obj/cow_log.o
	$(CC) $(CORE_CFLAGS) -c core/hotpack.c    -o $(BUILD_DIR)/bench_obj/hotpack.o
	$(CC) $(CFLAGS) -c core/tests/bench_hdd_physics.c -o $(BUILD_DIR)/bench_obj/bench_hdd_physics.o
	$(CC) $(CFLAGS) $(BUILD_DIR)/bench_obj/cache_core.o $(BUILD_DIR)/bench_obj/cow_log.o $(BUILD_DIR)/bench_obj/hotpack.o $(BUILD_DIR)/bench_obj/bench_hdd_physics.o -lm -o $(BUILD_DIR)/anertia_bench_physics
	./$(BUILD_DIR)/anertia_bench_physics

driver-mac:
	./scripts/build_mac_native.sh all

clean:
	rm -rf $(BUILD_DIR)/mac_obj_arm64 $(BUILD_DIR)/mac_obj_x64 $(BUILD_DIR)/test_obj $(BUILD_DIR)/bench_obj $(BUILD_DIR)/anertia_test $(BUILD_DIR)/anertia_bench_physics

CC       ?= clang
CFLAGS   := -std=c11 -Wall -Wextra -Wconversion -Werror -O2
SANFLAGS := -g -fsanitize=address,undefined

CORE_SRCS := core/cache_core.c core/cow_log.c core/hotpack.c

.PHONY: all test bench-physics driver-mac clean

all: test bench-physics

test:
	$(CC) $(CFLAGS) $(SANFLAGS) $(CORE_SRCS) core/tests/test_anertia.c -o /tmp/anertia_test
	/tmp/anertia_test
	rm -f /tmp/anertia_test

bench-physics:
	$(CC) $(CFLAGS) $(CORE_SRCS) core/tests/bench_hdd_physics.c -lm -o /tmp/anertia_bench_physics
	/tmp/anertia_bench_physics
	rm -f /tmp/anertia_bench_physics

driver-mac:
	./scripts/build_mac_native.sh all

clean:
	rm -rf build/mac_obj_arm64 build/mac_obj_x64 /tmp/anertia_test /tmp/anertia_bench_physics

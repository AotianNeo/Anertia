#!/bin/sh
# Run from any directory on a Linux or macOS host with a C11 compiler.
set -eu
cd "$(dirname "$0")"
out=$(mktemp "${TMPDIR:-/tmp}/anertia-wdm-ranges.XXXXXX")
trap 'rm -f "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wconversion -Wsign-conversion \
    -pthread -O2 test_wdm_ranges.c -o "$out"
"$out"

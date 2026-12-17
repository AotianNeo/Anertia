#!/bin/sh
set -eu
cd "$(dirname "$0")"
out=$(mktemp "${TMPDIR:-/tmp}/anertia-activation.XXXXXX")
trap 'rm -f "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Wconversion -Wsign-conversion \
    -pthread -O2 test_activation.c -o "$out"
"$out"

#!/bin/sh
# Host tests for the ptrace-free loader pieces (kcall.c, state.c). Runs on Linux x86-64 with gcc:
# test_kcall plants the real stub in a fake in-process "game" and drives it from a fake input thread.
set -e
here=$(cd "$(dirname "$0")" && pwd)
P="$here/../../payload"
out=${TMPDIR:-/tmp}/shvi_noptrace_tests
mkdir -p "$out"
gcc -std=gnu11 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -Werror -I"$here/fake" -I"$P" \
    "$here/test_kcall.c" "$P/kcall.c" -lpthread -o "$out/test_kcall"
gcc -std=gnu11 -g -Wall -Wextra -Werror -I"$here/fake" -I"$P" "$here/test_state.c" "$P/state.c" -o "$out/test_state"
"$out/test_kcall"
"$out/test_state"

#!/bin/sh
# Host tests for the runtime (Linux, any architecture).
#   tools/run_runtime_tests.sh
# Builds every runtime/tests/test_*.c with the host compiler and runs it; exit status 0 = pass.
# A test lists the runtime sources it links in one comment line starting with " * Sources:".
# Needs third_party/pcrecomp (tools/fetch_deps.sh). Binaries go to work/runtime-tests.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
CC=${CC:-cc}
OUT="$ROOT/work/runtime-tests"
mkdir -p "$OUT"
[ -f third_party/pcrecomp/runtime/recomp32/recomp_types.h ] || sh tools/fetch_deps.sh
# Per-thread guest state in a __thread variable, as on the Linux x86-64 host build: the
# thread-pointer slot the Android build uses (RECOMP_CPU_TLS_SLOT) is glibc's own on x86-64.
CFLAGS="-O1 -g -ffunction-sections -fdata-sections
  -DRECOMP_STRICT_ICALL -DRECOMP_X87_WINDOW -DRECOMP_TLS=__thread -DRECOMP_CPU_STRUCT
  -Iruntime/include -Iruntime/src -Ithird_party/pcrecomp/runtime/recomp32"
LIBS="-Wl,--gc-sections -lpthread -ldl -lm"

fail=0
for t in runtime/tests/test_*.c; do
  name=$(basename "$t" .c)
  srcs=$(sed -n 's/^ \* Sources: *//p' "$t")
  echo "== $name"
  # shellcheck disable=SC2086
  if ! $CC $CFLAGS $srcs "$t" -o "$OUT/$name" $LIBS; then echo "FAIL: $name does not build"; fail=1; continue; fi
  "$OUT/$name" || { echo "FAIL: $name"; fail=1; }
done
[ $fail -eq 0 ] && echo "runtime tests passed" || { echo "runtime tests FAILED"; exit 1; }

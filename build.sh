#!/usr/bin/env bash
# 用法: ./build.sh        常规构建 + 冒烟
#       ./build.sh asan   ASan+UBSan 构建 + 冒烟
set -euo pipefail
cd "$(dirname "$0")"

BUILD=build
EXTRA=()
if [[ "${1:-}" == asan ]]; then
  BUILD=build-asan
  EXTRA=(-DLUACPP_SANITIZERS=ON)
fi

cmake -S . -B "$BUILD" -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  "${EXTRA[@]}"
cmake --build "$BUILD"
echo "=== luacpp 冒烟 ==="
printf 'local t = {1, 2}\nreturn #t\n' > "$BUILD/smoke.lua"
"./$BUILD/luacpp" --lua55-compat -p "$BUILD/smoke.lua"
"./$BUILD/luacpp" --lua55-compat -l -ll "$BUILD/smoke.lua" >/dev/null
echo "=== M5 spike ==="
"./$BUILD/m5_spike"
echo "=== M1a gc_tests ==="
"./$BUILD/gc_tests"
echo "=== M2a str_tests ==="
"./$BUILD/str_tests"
echo "=== M2c num_tests ==="
"./$BUILD/num_tests"
echo "=== M3a lex_tests ==="
"./$BUILD/lex_tests"
echo "=== M3b parse_tests ==="
"./$BUILD/parse_tests"
echo "=== M4a dump_tests ==="
"./$BUILD/dump_tests"
echo "=== M4b code_tests ==="
"./$BUILD/code_tests"
echo "=== M5a vm_tests ==="
"./$BUILD/vm_tests"

#!/usr/bin/env bash
# 用法: ./build.sh        常规构建 + 冒烟
#       ./build.sh asan   ASan+UBSan 构建 + 冒烟
#
# **这里不跑测试。** 以前它内联跑单测网，于是"跑哪些测试"有了两处清单
# （这里一份、AGENTS 的表格里一份），而两处不一致时没有任何东西会响：新增一张
# 网而没人跑它，与那张网不存在，在输出上一模一样。现在清单只有一处——
# **从磁盘派生**，在 `tools/reftable/netcheck.py`。
#
#   ./test.sh check     完整性 + 资产预检（秒级）
#   ./test.sh quick     构建 + 全部单测/宿主/工具闸 + 差分网 + m8diff
#   ./test.sh full      + asan 双档 + 全门 m8diff        ← 提交门槛
#   ./test.sh negctl    共享库变异负对照                  ← push 门槛
#
# 这里只留"构建产物是不是能用"的冒烟：它属于构建，不属于测试。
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
echo
echo "构建完成（$BUILD）。测试请走唯一入口：./test.sh quick   （或 full / negctl）"

#!/usr/bin/env bash
# 加速通道 spike 的重现入口（ADR-0015 决策 9）。
# 默认构建不依赖 vcpkg；这个脚本单独建 build-entt，只在需要时跑。
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
: "${VCPKG_ROOT:?需要 VCPKG_ROOT 指向 vcpkg 根目录（例如 /path/to/vcpkg）}"
cmake -S "$ROOT" -B "$ROOT/build-entt" -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLUACPP_WITH_ENTT=ON \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build "$ROOT/build-entt" --target ecs_host -j"$(nproc)"
"$ROOT/build-entt/ecs_host"

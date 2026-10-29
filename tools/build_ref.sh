#!/usr/bin/env bash
# 构建参考 Lua 5.5.1（静态 liblua.a + 头文件）供差分 harness 链接。
# 设计：参考树只读——复制到构建目录再 make，产物路径写入 tools/.refdir。
# 用法：tools/build_ref.sh [构建目录]（默认 /tmp/opencode/lua551）
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
REF_SRC="${REF_SRC:-$ROOT/../lua-5.5.1}"
BUILD="${1:-/tmp/opencode/lua551}"
[ -d "$REF_SRC/src" ] || { echo "找不到参考树 $REF_SRC" >&2; exit 1; }
rm -rf "$BUILD"
mkdir -p "$BUILD"
cp -r "$REF_SRC/src" "$BUILD/src"
cp "$REF_SRC/Makefile" "$BUILD/Makefile"
cd "$BUILD"
make -j"$(nproc)" linux >/dev/null 2>&1 || make -j"$(nproc)" posix >/dev/null
[ -f src/liblua.a ] || { echo "liblua.a 未产出" >&2; exit 1; }
echo "$BUILD" > "$ROOT/tools/.refdir"
echo "参考构建完成：$BUILD/src/liblua.a"
"$BUILD/src/lua" -v

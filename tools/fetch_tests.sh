#!/usr/bin/env bash
# 获取官方测试套件 lua-5.5.1-tests.tar.gz（M3+ 语法/执行差分语料）。
# 设计：与 build_ref.sh 同构——产物路径写入 tools/.testsdir；参考资产只读。
# 用法：tools/fetch_tests.sh [目录]（默认 /tmp/opencode/lua-5.5.1-tests）
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${1:-/tmp/opencode/lua-5.5.1-tests}"
URL="https://www.lua.org/tests/lua-5.5.1-tests.tar.gz"
SHA256="da07b543872dc0bb2ff12aabd0c248578d78df3eb6b67efdc537a46d455c7f31"
TARBALL="/tmp/opencode/lua-5.5.1-tests.tar.gz"
if [ ! -f "$TARBALL" ] || ! echo "$SHA256  $TARBALL" | sha256sum -c --status 2>/dev/null; then
  curl -fsSL -o "$TARBALL" "$URL"
fi
echo "$SHA256  $TARBALL" | sha256sum -c - || { echo "sha256 不符" >&2; exit 1; }
rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
tar xzf "$TARBALL" -C "$(dirname "$DEST")"
[ -d "$DEST" ] || { echo "解包路径异常：$DEST" >&2; exit 1; }
echo "$DEST" > "$ROOT/tools/.testsdir"
echo "测试套件就绪：$DEST（$(find "$DEST" -name '*.lua' | wc -l) 个 .lua）"

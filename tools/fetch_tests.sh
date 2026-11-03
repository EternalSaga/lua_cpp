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
  # `--http1.1` 是实测加的（2026-11-03）：这台机器上 HTTP/2 拉这个大文件会
  # `curl: (35) TLS connect error: ... unexpected eof while reading`，而同一条
  # URL 加 --http1.1 一次就成（`https://www.lua.org/` 本身 200，不是断网）。
  curl --http1.1 -fsSL --retry 3 --retry-delay 2 -o "$TARBALL" "$URL"
fi
echo "$SHA256  $TARBALL" | sha256sum -c - || { echo "sha256 不符" >&2; exit 1; }
rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
tar xzf "$TARBALL" -C "$(dirname "$DEST")"
[ -d "$DEST" ] || { echo "解包路径异常：$DEST" >&2; exit 1; }
# 官方 `attrib.lua` / `main.lua` 会**真的 dlopen** `libs/*.so`（`package.loadlib`、
# `-l lib2-v2`）。不编的话参考侧在 `attrib.lua:272` 就中止，那一整段 C 模块
# 测试根本没被比较过——m8diff 的 GATED 也就失去了"参考能加载、本侧不能"这条
# 依据（`_probe_dlopen_gap` 会返回 False，attrib/main 立刻判红）。
# 这一步只编**参考用的测试模块**，与本工程的库无关。
REFDIR="$(cat "$ROOT/tools/.refdir" 2>/dev/null || true)"
if [ -n "$REFDIR" ] && [ -d "$REFDIR/src" ]; then
  make -C "$DEST/libs" LUA_DIR="$REFDIR/src" >/dev/null 2>&1 \
    || echo "警告：$DEST/libs 编译失败（attrib/main 的 C 模块段无法执行）" >&2
else
  echo "警告：找不到参考树（先跑 tools/build_ref.sh），测试用 C 模块不编译" >&2
fi
echo "$DEST" > "$ROOT/tools/.testsdir"
echo "测试套件就绪：$DEST（$(find "$DEST" -name '*.lua' | wc -l) 个 .lua）"

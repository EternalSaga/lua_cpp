#!/usr/bin/env bash
# 构建 luapp-lsp / luapp-dap，并把它们放进 PATH 可见的位置。
#
# 用法：
#   ./editors/install.sh [安装目录]
# 默认安装目录是 ~/.local/bin（请确认它在 PATH 里）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="${1:-$HOME/.local/bin}"
VCPKG_ROOT="${VCPKG_ROOT:-$HOME/program/vcpkg}"
BUILD="$ROOT/build-editor"

if [[ ! -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]]; then
  echo "找不到 vcpkg（VCPKG_ROOT=$VCPKG_ROOT）。" >&2
  echo "请设置 VCPKG_ROOT，或先把 vcpkg 装到 ~/program/vcpkg。" >&2
  exit 1
fi

cmake -S "$ROOT" -B "$BUILD" -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DLUACPP_WITH_EDITOR=ON \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"

ninja -C "$BUILD" luapp-lsp luapp-dap

# Zed 的 grammars 是从一个 git 仓库 clone 的；本机没有远程仓库，就在
# XDG_DATA_HOME 下生成一个本地仓库。这样离线也能装扩展，而且 parser.c 的
# 导出符号（tree_sitter_luapp）与 Zed 的 --export 名字一致。
GRAMMAR_SRC="$ROOT/editors/tree-sitter-luapp"
GRAMMAR_REPO="${XDG_DATA_HOME:-$HOME/.local/share}/luapp/tree-sitter-luapp"
if [[ "$GRAMMAR_REPO" != */tree-sitter-luapp ]]; then
  echo "内部错误：语法仓库路径异常：$GRAMMAR_REPO" >&2
  exit 1
fi
mkdir -p "$(dirname "$GRAMMAR_REPO")"
if [[ -d "$GRAMMAR_REPO/.git" ]]; then
  cp -a "$GRAMMAR_SRC/." "$GRAMMAR_REPO/"
else
  mkdir -p "$GRAMMAR_REPO"
  cp -a "$GRAMMAR_SRC/." "$GRAMMAR_REPO/"
  git -C "$GRAMMAR_REPO" init -q
  git -C "$GRAMMAR_REPO" checkout -q -B master
fi
git -C "$GRAMMAR_REPO" add -A
if ! git -C "$GRAMMAR_REPO" diff --cached --quiet; then
  git -C "$GRAMMAR_REPO" -c user.name=luapp -c user.email=luapp@localhost \
    commit -qm "grammar: luapp"
fi

# extension.toml 里的 file:// 路径按当前 HOME 改写（仓库默认写的是
# /home/robin，仅作为可读的示例）。
sed -i "s|^repository = \"file://.*tree-sitter-luapp\"|repository = \"file://$GRAMMAR_REPO\"|" \
  "$ROOT/editors/zed/extension.toml"

mkdir -p "$PREFIX"
install -m755 "$BUILD/luapp-lsp" "$PREFIX/luapp-lsp"
install -m755 "$BUILD/luapp-dap" "$PREFIX/luapp-dap"

echo "已安装：$PREFIX/luapp-lsp, $PREFIX/luapp-dap"
if ! command -v luapp-lsp >/dev/null 2>&1; then
  echo
  echo "注意：$PREFIX 不在 PATH 里。把它加进 shell 配置，或重启 Zed 前："
  echo "  export PATH=\"$PREFIX:\$PATH\""
fi

if ! rustc --print target-libdir --target wasm32-wasip2 >/dev/null 2>&1 \
   || [[ ! -d "$(rustc --print target-libdir --target wasm32-wasip2 2>/dev/null)" ]]; then
  echo
  echo "注意：当前 rustc 没有 wasm32-wasip2 标准库。"
  echo "  rustup target add wasm32-wasip2"
  echo "  并把 ~/.cargo/bin 放进启动 Zed 的那个 shell 的 PATH（或用 editors/run-zed.sh）。"
fi

echo
echo "Zed 扩展：打开 Zed → 命令面板 → 'zed: install dev extension' → 选择："
echo "  $ROOT/editors/zed"
echo
echo "从终端启动（保证 PATH 里有 ~/.cargo/bin 和 ~/.local/bin）："
echo "  $ROOT/editors/run-zed.sh $ROOT"

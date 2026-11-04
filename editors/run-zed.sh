#!/usr/bin/env bash
# 从终端启动 Zed，并保证它能看见 rustup 的 wasm 目标与 luapp 二进制。
# 用法：./editors/run-zed.sh [项目路径...]
set -euo pipefail
export PATH="$HOME/.cargo/bin:$HOME/.local/bin:$PATH"
ZED="${ZED:-/usr/libexec/zed-editor}"
if [[ ! -x "$ZED" ]]; then
  ZED="$(command -v zed-editor || command -v zed || true)"
fi
if [[ -z "$ZED" ]]; then
  echo "找不到 Zed 可执行文件；设置 ZED=/path/to/zed-editor" >&2
  exit 1
fi
exec "$ZED" "$@"

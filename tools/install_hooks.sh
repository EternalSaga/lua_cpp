#!/usr/bin/env bash
# 安装本仓库的 git 钩子。**每个 clone / worktree 各装一次**——
# 没装 = push 门只在有人记得敲的时候存在（预推送钩子是本仓唯一的自动边界）。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

HOOKS="$(git rev-parse --git-path hooks)"
case "$HOOKS" in
  /*) ;;
  *) HOOKS="$ROOT/$HOOKS" ;;
esac

mkdir -p "$HOOKS"
if [[ -e "$HOOKS/pre-push" && ! -L "$HOOKS/pre-push" ]]; then
  echo "拒绝安装：$HOOKS/pre-push 已存在且不是符号链接；先合并或移走它。" >&2
  exit 1
fi
ln -sf "$ROOT/tools/hooks/pre-push" "$HOOKS/pre-push"
echo "installed: $HOOKS/pre-push -> $ROOT/tools/hooks/pre-push"
echo "验证：cd $ROOT && git push --dry-run（没有远端时看 bash -n 与钩子路径即可）"

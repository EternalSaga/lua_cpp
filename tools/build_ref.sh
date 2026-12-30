#!/usr/bin/env bash
# 构建参考 Lua 5.5.1（静态 liblua.a + 头文件）供差分 harness 链接。
# 设计：参考源码随仓库存放在 reference/lua-5.5.1-src.tar.gz（Git LFS），
# 解压到临时构建目录再 make，产物路径写入 tools/.refdir；不再依赖外部源码树。
# 首次 clone 后若包是 LFS 指针，先 `git lfs pull`。
# 用法：tools/build_ref.sh [构建目录]（默认 /tmp/opencode/lua551）
#       REF_SRC=/path/to/lua-5.5.1 tools/build_ref.sh   # 仍可用外部参考树覆盖
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ARCHIVE="$ROOT/reference/lua-5.5.1-src.tar.gz"
SHA256="f5d684fbcbb703282b41d5e7b27db6ee6130281e65625ba054180198d92c6d25"
REF_SRC="${REF_SRC:-}"
BUILD="${1:-/tmp/opencode/lua551}"
rm -rf "$BUILD"
mkdir -p "$BUILD"
if [ -n "$REF_SRC" ] && [ -d "$REF_SRC/src" ]; then
  cp -r "$REF_SRC/src" "$BUILD/src"
  cp "$REF_SRC/Makefile" "$BUILD/Makefile"
else
  [ -f "$ARCHIVE" ] || { echo "找不到参考源码包 $ARCHIVE" >&2; exit 1; }
  if ! echo "$SHA256  $ARCHIVE" | sha256sum -c --status 2>/dev/null; then
    echo "参考源码包校验失败：$ARCHIVE（若是 Git LFS 指针，先 git lfs pull）" >&2
    exit 1
  fi
  tar xzf "$ARCHIVE" -C "$BUILD" --strip-components=1
fi
cd "$BUILD"
make -j"$(nproc)" linux >/dev/null 2>&1 || make -j"$(nproc)" posix >/dev/null
[ -f src/liblua.a ] || { echo "liblua.a 未产出" >&2; exit 1; }
# **参考 CLI 必须把 lua_* 导出到动态符号表**（`make linux` 带 `-Wl,-E`）。
# 上面的 `|| make posix` 回退分支**没有** `-Wl,-E`，也没有 `-DLUA_USE_DLOPEN`：
# 那样产出的 `src/lua` 加载不了 `libs/*.so`，于是 m8diff 里 `attrib`/`main` 的
# 免罪依据（"参考能 dlopen、本侧不能"，每次现量）会消失，两格掉回 DIFF——
# 红是对的，但报的是"例外没有依据"，看不出真正坏在参考构建的链接参数上。
# 所以在这里当场量一次并说清原因（判据锚在现量的符号表上，不锚在 make 的退出码）。
# **别写成 `nm … | grep -q`**：本脚本开了 `pipefail`，`grep -q` 命中后立刻关管道
# ⇒ nm 收到 SIGPIPE（141）⇒ 整条管道非 0 ⇒ 判据**在正确的构建上假响**
# （2026-11-03 自己踩的：警告一直打，手工跑同一条命令却是 OK）。
if command -v nm >/dev/null 2>&1; then
  dyn=$(nm -D --defined-only src/lua 2>/dev/null || true)
  if ! grep -q ' T lua_newstate' <<<"$dyn"; then
    echo "警告：$BUILD/src/lua **没有导出** lua_* 动态符号（缺 -Wl,-E，" >&2
    echo "      多半是走了 posix 回退分支）。attrib/main 的 C 模块段将无法比对。" >&2
  fi
fi
# refrun：锁死 hash 种子的参考侧 runner（见 tools/reftable/refrun.c 头部注释）。
# 官方 CLI 每进程随机化 G->seed，而 pairs 顺序与带洞表 #t 都吃这颗种子——
# 用 CLI 跑参考，ADR-0009 那两个对拍面就是空的。必须用 refrun。
cc -O2 -std=c11 -Wall -Wextra -Isrc "$ROOT/tools/reftable/refrun.c" src/liblua.a \
   -lm -lpthread -o "$BUILD/refrun"
[ -x "$BUILD/refrun" ] || { echo "refrun 未产出" >&2; exit 1; }

# refdriver：差分 harness 的参考端（difftest 需要）。.gitignore 忽略、不入库，
# 所以必须在重建参考后一并重编，否则新 clone 上 netcheck 会判红。
cc -O2 -std=c11 -Wall -Wextra -Isrc "$ROOT/tools/reftable/refdriver.c" src/liblua.a \
   -lm -lpthread -o "$ROOT/tools/reftable/refdriver"
[ -x "$ROOT/tools/reftable/refdriver" ] || { echo "refdriver 未产出" >&2; exit 1; }

# refdbg：**测试版**参考解释器（ltests.c 的 T 库 + 断言全开，见 tools/reftable/refdbg.c）。
# 官方机制是 -DLUA_USER_H='"ltests.h"'：lua.h:149 会把它 include 进每一个编译单元。
# 单独一个对象目录——$BUILD/src 里那些 .o 是**不带** ltests.h 编出来的（liblua.a
# 与 CLI 都用它们），混用会得到"一半断言一半没断言"的怪物。
TESTS_DIR="$(cat "$ROOT/tools/.testsdir" 2>/dev/null || true)"
if [ -n "$TESTS_DIR" ] && [ -f "$TESTS_DIR/ltests/ltests.c" ]; then
  mkdir -p "$BUILD/dbgobj"
  dbgcflags=(-O1 -g -std=c11 -Wall -Wextra -Isrc
             -I"$TESTS_DIR/ltests" -DLUA_USER_H='"ltests.h"')
  # lua.c / luac.c 不进：它们各自带 main，且 main 由 refdbg.c 提供
  srcs=("$ROOT/tools/reftable/refdbg.c" "$TESTS_DIR/ltests/ltests.c")
  for f in src/*.c; do
    case "$(basename "$f")" in lua.c|luac.c|onelua.c) continue ;; esac
    srcs+=("$f")
  done
  # -lm -lpthread：与 liblua.a 的常规链接一致
  # shellcheck disable=SC2086
  cc "${dbgcflags[@]}" "${srcs[@]}" -lm -lpthread -o "$BUILD/refdbg"
  [ -x "$BUILD/refdbg" ] || { echo "refdbg 未产出" >&2; exit 1; }
  # 自检：T 没装上就等于白编（ltests.c 整个文件包在 #if defined(LUA_DEBUG) 里，
  # 少了 LUA_USER_H 它会编成**空文件**而链接期才炸——所以这里必须跑一次）。
  # 只认 5.5.1 的 ltests 真有的字段：`totalbytes` 是更老版本的 T 才有的，写进
  # 自检会让**正确构建**报"T 没装上"（2026-11-01 实测：T 明明在，assert 却假）。
  "$BUILD/refdbg" -e 'assert(T and T.totalmem, "T 没装上")' \
    || { echo "refdbg 自检失败：T 不可用" >&2; exit 1; }
  echo "测试版参考解释器：$BUILD/refdbg"
else
  echo "提示：没找到 $TESTS_DIR/ltests/ltests.c，跳过 refdbg（先跑 tools/fetch_tests.sh）" >&2
fi

echo "$BUILD" > "$ROOT/tools/.refdir"
# 顺带编官方测试套件的 C 模块（先 fetch_tests.sh 再 build_ref.sh 的常见顺序里，
# fetch 时还没有参考树，这一步会漏掉；在这里补上，顺序反过来也仍然有效）。
if [ -n "$TESTS_DIR" ] && [ -f "$TESTS_DIR/libs/makefile" ]; then
  make -C "$TESTS_DIR/libs" LUA_DIR="$BUILD/src" >/dev/null 2>&1 \
    || echo "警告：$TESTS_DIR/libs 编译失败（attrib/main 的 C 模块段无法执行）" >&2
fi
echo "参考构建完成：$BUILD/src/liblua.a"
"$BUILD/src/lua" -v

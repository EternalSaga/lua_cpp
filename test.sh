#!/usr/bin/env bash
# test.sh —— 这个仓库**唯一**的测试入口。
#
# 用法：
#   ./test.sh              # = quick
#   ./test.sh check        # 只跑完整性 + 资产预检（不建不跑，秒级）
#   ./test.sh quick        # check + 常规构建 + 八网 + 全部差分网
#   ./test.sh full         # quick + asan 构建 + asan 八网 + 差分网 asan 档
#   ./test.sh negctl [--only=…]   # 负对照（插桩档 + 源码变异档）
#
# 为什么要有这个文件：此前"跑哪些测试"散在 build.sh 的内联行、AGENTS 的表格和
# 我的记忆里。三处不一致时没有任何东西会响——**新增一张网而没人跑它，与那张网
# 不存在，在输出上一模一样**。所以：
#
#   1. 网清单**从磁盘派生**（`netcheck.py --nets`），这里不手抄名单。
#   2. 跑之前先过 `netcheck`：清单闭合 + 资产预检。**空语料判红**（实测
#      lexdiff 在空 TESTSDIR 下全绿）。
#   3. 分档只按"跑哪个构建"分，不按网分——19 张网在两个构建上都该跑。给网分档
#      要新增一个 `tier` 键，而它换不来任何东西：整套差分网默认档实测 21 秒。
#      **不发明不值钱的旋钮**（ADR-0014 记着参数化那笔账）。
#
# 提交门槛（AGENTS §1.4）= `full` 全绿 + `negctl` 全绿。
set -uo pipefail
cd "$(dirname "$0")"

PY=${PYTHON:-python3}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 8)}
# **每一步的墙钟上限**（默认 10 分钟）。它的职责是**抓挂死**，不是限速：
# 今天有一次生成器在二分定位里打转 42 分钟没人发现——判据再对，跑不完就等于没有。
# 阈值必须高于合法最坏情况，否则它会把"慢"报成"坏"：
#   quick/full 单步最慢 <1 分钟 ⇒ 600s 是极安全的挂死探测
#   negctl 单步 legitimately ~8 分钟 ⇒ 那一档单独放宽（见下）
STEP_TIMEOUT=${STEP_TIMEOUT:-600}
UNIT_NETS="gc_tests str_tests num_tests lex_tests parse_tests dump_tests code_tests vm_tests"
FAILS=()
STEP_LINES=()

say() { printf '\n\033[1m%s\033[0m\n' "$*"; }
ok()  { printf '  \033[32m✓\033[0m %s\n' "$*"; }
bad() { printf '  \033[31m✗\033[0m %s\n' "$*"; }

# 跑一步并记账。**不中断**：一次跑完把所有红一起报，比逐个撞墙有用。
# 但任何一步非 0 都必须让最终退出码非 0——"跑完了"不等于"过了"。
step() {
  local name="$1"; shift
  local t0 t1 rc dt
  printf '· %s … ' "$name"
  t0=$(date +%s.%N)
  # `timeout` 只能包**可执行文件**，包 shell 函数会 rc=127（"command not found"）。
  # 实测就是这么把 build 步搞成 127 的。函数自己内部用 timeout（见 build_dir）；
  # 外部命令才在这里包。
  if declare -F "$1" >/dev/null 2>&1; then
    "$@" >/tmp/opencode/testsh.log 2>&1; rc=$?
  else
    timeout "$STEP_TIMEOUT" "$@" >/tmp/opencode/testsh.log 2>&1; rc=$?
  fi
  t1=$(date +%s.%N)
  dt=$(awk -v a="$t0" -v b="$t1" 'BEGIN{printf "%.1f", b-a}')
  if [ "$rc" = 0 ]; then
    STEP_LINES+=("$(printf '%-32s %7ss  ok' "$name" "$dt")")
    ok "$name (${dt}s)"
  else
    STEP_LINES+=("$(printf '%-32s %7ss  rc=%s' "$name" "$dt" "$rc")")
    FAILS+=("$name")
    if [ "$rc" = 124 ]; then
      # 超时和"断言红"是**两种**诊断，不能混报：一个是挂死/太慢，一个是判据不通过。
      bad "$name (${dt}s) **超时（>${STEP_TIMEOUT}s，HANG）**"
    else
      bad "$name (${dt}s, rc=$rc)"
    fi
    sed 's/^/      /' /tmp/opencode/testsh.log | tail -25
  fi
  return 0
}

summary() {
  say "汇总"
  if [ ${#STEP_LINES[@]} -gt 0 ]; then printf '%s\n' "${STEP_LINES[@]}"; fi
  echo
  if [ ${#FAILS[@]} -eq 0 ]; then
    echo "== test.sh $MODE: 全绿 =="
    return 0
  fi
  echo "== test.sh $MODE: ${#FAILS[@]} 步失败：${FAILS[*]} =="
  return 1
}

build_dir() {  # $1 = build | build-asan
  local d="$1" extra=()
  [ "$d" = build-asan ] && extra=(-DLUACPP_SANITIZERS=ON)
  timeout "$STEP_TIMEOUT" cmake -S . -B "$d" -G Ninja \
        -DCMAKE_CXX_COMPILER=clang++ \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo "${extra[@]}" >/dev/null
  timeout "$STEP_TIMEOUT" cmake --build "$d" -j"$JOBS"
}

# 网清单：从磁盘派生，**不在这里手抄**。拿不到清单就拒绝——宁可什么都不跑，
# 也不能"清单为空 ⇒ 一张网都没跑而输出看着像成功"。
NETS=$($PY tools/reftable/netcheck.py --nets 2>/dev/null)
if [ -z "$NETS" ]; then
  bad "netcheck --nets 拿不到网清单 ⇒ 无法确定要跑哪些网"
  exit 1
fi
N_NETS=$(echo "$NETS" | wc -l)

MODE=${1:-quick}
if [ $# -gt 0 ]; then shift; fi
EXTRA=("$@")

gate() {   # 资产/清单不齐就别跑：在那种树上跑网只会给出假绿
  step "netcheck" $PY tools/reftable/netcheck.py
  if [ ${#FAILS[@]} -gt 0 ]; then
    echo; echo "!! 完整性/资产预检没过 —— 先修它。在这种树上跑网会给出假绿"
    summary; exit 1
  fi
}

case "$MODE" in
  check)
    say "完整性 + 资产预检"
    gate
    ;;
  quick)
    say "完整性 + 资产预检";            gate
    say "常规构建";                     step "build (regular)" build_dir build
    say "八网（常规）"
    for t in $UNIT_NETS; do step "$t" "./build/$t"; done
    say "差分网（常规，$N_NETS 张）"
    for n in $NETS; do step "$n" $PY "tools/reftable/$n.py"; done
    ;;
  full)    say "完整性 + 资产预检";            gate
    say "双构建"
    step "build (regular)" build_dir build
    step "build (asan)"    build_dir build-asan
    say "八网 × 两个构建"
    for d in build build-asan; do
      for t in $UNIT_NETS; do step "$d/$t" "./$d/$t"; done
    done
    say "差分网 × 两个构建（$N_NETS 张 × 2）"
    for n in $NETS; do step "$n" $PY "tools/reftable/$n.py"; done
    for n in $NETS; do
      step "$n [asan]" env LUACPP_BUILD=build-asan $PY "tools/reftable/$n.py"
    done
    ;;
  negctl)
    # **10 分钟是硬上限**（用户 2026-11-02 定）：negctl 也用它，不再有 30 分钟
    # 的豁免。历史背景：源码档曾因为"每条变异都全量重建"要 43 分钟，被 600s
    # 砍成 HANG 之后这一档被放宽到 1800s；但"跳过已插桩变异 + 只建要跑的
    # 目标"落地后实测已经降到 481s / 560s（插桩档 / 源码档）。
    # 所以：**单步合法耗时再涨上去时，拆块（--only 切片）而不是抬阈值**——
    # 阈值一旦贴着合法最坏情况（560 vs 600 只剩 7%），它就不再是挂死探测器，
    # 而是随机把"慢"报成"坏"（第 27 行那条原则）。
    # 要临时调整用 `NEGCTL_STEP_TIMEOUT=… ./test.sh negctl`。
    STEP_TIMEOUT=${NEGCTL_STEP_TIMEOUT:-600}
    say "负对照：插桩档 + 源码变异档（缺一档就不是全量）"
    step "插桩生成器" $PY tools/reftable/negctl_instrument.py --all
    step "插桩构建" env CC=clang++ cmake -S . -B /tmp/opencode/bneg -G Ninja \
          -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo \
          -DLUACPP_SANITIZERS=ON -DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL
    step "插桩构建 ninja" cmake --build /tmp/opencode/bneg -j"$JOBS"
    step "negctl [插桩档]" $PY tools/reftable/negctl.py \
          --instrumented=/tmp/opencode/bneg ${EXTRA[@]+"${EXTRA[@]}"}
    # 插桩态的源码里锚点已被生成器替换 ⇒ 源码变异档必须回到干净树才跑得了。
    step "还原 src/" git checkout -- src/
    # 源码档切 3 块：单条要增量重建，整档合法耗时 ~9 分钟，贴着 600s 的挂死
    # 上限（用户定的硬规矩）。切块后每步 ~3 分钟，阈值才真的是探测器。
    step "negctl [源码档 1/3]" $PY tools/reftable/negctl.py \
          --chunk=1/3 ${EXTRA[@]+"${EXTRA[@]}"}
    step "negctl [源码档 2/3]" $PY tools/reftable/negctl.py \
          --chunk=2/3 ${EXTRA[@]+"${EXTRA[@]}"}
    step "negctl [源码档 3/3]" $PY tools/reftable/negctl.py \
          --chunk=3/3 ${EXTRA[@]+"${EXTRA[@]}"}
    # **两档都要重建**：源码变异档是拿 `build-asan/` 做增量重建的，`还原 src/`
    # 只还原源码、不还原二进制 ⇒ 收尾若不重建 asan，下一次直接跑网（或跑
    # `negctl --instrumented` 的预检）会拿到**最后一条变异的产物**。波 8 现场：
    # gc_tests 在 check_invariant 里 SEGV、vm_tests 355/356、lex_tests 27/28，
    # 看起来像"探针坏了"，其实是二进制还停在变异态。
    step "收尾全量重建（build）" cmake --build build -j"$JOBS"
    step "收尾全量重建（build-asan）" cmake --build build-asan -j"$JOBS"
    ;;
  selftest)
    # **test.sh 自己的负对照。** 一个不会变红的测试入口比没有入口更糟：它造出
    # 假的信心（AGENTS §1.3）。这里验三件事——失败被记账、有失败就退出非 0、
    # 全绿才退出 0；外加一条端到端的：资产不齐时 `check` 必须判红。
    say "test.sh 自己的负对照"
    step "故意失败（false）" false
    step "故意失败（exit 3）" env sh -c 'exit 3'
    if [ ${#FAILS[@]} -ne 2 ]; then
      bad "记账漏了：FAILS=${#FAILS[@]}，要 2 ⇒ 有失败被吞掉"; exit 1
    fi
    if [ ${#STEP_LINES[@]} -ne 2 ]; then
      bad "汇总 ${#STEP_LINES[@]} 行 != 2 ⇒ 有一步没进汇总"; exit 1
    fi
    summary >/dev/null 2>&1; rc=$?
    if [ "$rc" -eq 0 ]; then bad "有失败步却退出 0"; exit 1; fi
    ok "两步都进 FAILS，summary 退出 $rc（非 0）"
    FAILS=(); STEP_LINES=()
    # **超时判据自己的负对照**：超时必须报成 124/HANG，不能混成普通失败——
    # 两者是不同诊断（挂死 vs 判据不通过）。
    _saved="$STEP_TIMEOUT"
    STEP_TIMEOUT=1
    step "故意超时" sleep 5
    STEP_TIMEOUT="$_saved"
    if ! echo "${STEP_LINES[-1]}" | grep -q "rc=124"; then
      bad "超时没被记成 124：${STEP_LINES[-1]}"; exit 1
    fi
    ok "超时被记成 rc=124"
    FAILS=(); STEP_LINES=()
    step "故意成功" true
    summary >/dev/null 2>&1; rc=$?
    if [ "$rc" -ne 0 ]; then bad "全绿却退出 $rc"; exit 1; fi
    ok "全绿时退出 0"
    # 端到端：空语料必须让 check 判红（实测 lexdiff 在这种目录上全绿）
    EMPTY=$(mktemp -d)
    if LUACPP_TESTSDIR="$EMPTY" $PY tools/reftable/netcheck.py >/dev/null 2>&1
    then
      bad "空 testsdir 下 netcheck 仍然全绿 ⇒ 资产预检是假的"
      rmdir "$EMPTY" 2>/dev/null; exit 1
    fi
    rmdir "$EMPTY" 2>/dev/null
    ok "空 testsdir 让 netcheck 判红（端到端）"
    echo "== test.sh selftest: 全过 =="
    exit 0
    ;;
  -h|--help|help)
    sed -n '3,10p' "$0" | sed 's/^# \{0,1\}//'
    exit 0
    ;;
  *)
    echo "不认识的模式：$MODE"; echo
    sed -n '3,10p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac

summary

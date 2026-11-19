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
# 提交门槛 = `full` 全绿；push 门槛 = `negctl` 全绿（tools/hooks/pre-push）。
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
  # **变异锚点也属于"清单"**：锚点是源码里的精确文本，源码一改就失配。它此前
  # 只在 negctl 的 main 里核，而 main 在核它之前要写 40 多个探针文件、在它之后
  # 才碰昂贵的行为预检 ⇒ 实测一次失配（改 src/load 的签名，三条变异对不上）
  # 烧掉整条 negctl 流水线的 200 秒——5 棵工作树都建完了才报"锚点对不上"，
  # 而 quick/full 全程不响。挪到秒级档，0.2s。
  step "negctl-anchors" $PY tools/reftable/negctl.py --static
  if [ ${#FAILS[@]} -gt 0 ]; then
    echo; echo "!! 完整性/资产预检没过 —— 先修它。在这种树上跑网会给出假绿"
    summary; exit 1
  fi
}

# ---------------- negctl 并行分片 ----------------
# **分片不是"把测试拆开"**（那不减总墙钟，用户 2026-11-02 否过）：这里是
# **并发**——插桩档共用同一份二进制、各分片只读语料；源码档每个分片一棵
# `git worktree` + 自己的 `build-asan`（AGENTS：「要并行就给它一份独立的树」）。
# 墙钟 = 单份耗时（不是 N 份相加），代价是 N 棵树各一次 asan 构建（实测
# 一棵 43s / -j8，并行准备 ~90s）。
NEGCTL_WORKERS=${NEGCTL_WORKERS:-5}
NEGCTL_TREES=${NEGCTL_TREES:-/tmp/opencode/negctl-trees}

# ---------------------------------------------------------------- 分片看守
# 分片日志**必须无缓冲**：被信号杀掉时，块缓冲的 stdout 会整块丢掉 ⇒ 日志 0 字节，
# "停在哪一条变异上"就没了。2026-11-04 两次排查都栽在这里（上一次真因是磁盘吃满，
# 这一次只是撞了绝对上限）。`PYTHONUNBUFFERED` 让 python 逐行刷。
export PYTHONUNBUFFERED=1

# **挂死判据 = 静默多久，不是总共跑了多久**（2026-11-04）。
# `NEGCTL_STEP_TIMEOUT=600` 一直标着"挂死探测，不是限速器"，但模块集变大
# （vecmath + glm 进了 lua_core）之后源码档实测 **642.5s** ⇒ 它变成了限速器，
# 而且是**随机杀几片**、被杀的日志还 0 字节——"机器慢"与"某片挂死"在输出上
# 一模一样。真挂死的签名是**日志停止增长**，所以主判据换成静默时长：
#   · 静默 NEGCTL_STALL_S（默认 240s，远大于单条变异最坏耗时）⇒ 判挂死、
#     杀掉、并把"静默了多久 + 最后一行"写进日志；
#   · 绝对上限 3600s 只做**兜底**（防止某片慢得离谱把整档拖死），不再当限速器。
NEGCTL_STALL_S=${NEGCTL_STALL_S:-240}

negctl_watch() {  # $1=日志 $2=pid $3=分片号
  # **采样用 0.5 秒的刻度，不按 1 秒**：采样与写入如果同频（都是 1 秒），
  # 相位会锁死，于是"每拍都只多一行"和"一拍都没多"在采样点上长得一样。
  # 半秒刻度下，任何 ≤1 秒一次的写入都会在两拍之内被看见。
  # （自测第二格早先"误杀"过——但那次是**自测自己写错**：生产者没重定向到
  #  日志文件，日志恒空，看守杀得完全正确。别把自测的 bug 记成判据的 bug。）
  local log="$1" pid="$2" tag="$3" size last=-1 idle=0
  local limit=$((NEGCTL_STALL_S * 2))
  while kill -0 "$pid" 2>/dev/null; do
    size=$(stat -c%s "$log" 2>/dev/null || echo 0)
    if [ "$size" = "$last" ]; then
      idle=$((idle + 1))
      if [ "$idle" -ge "$limit" ]; then
        {
          echo ""
          echo "— 分片 $tag **静默 $((idle / 2))s**（上面最后一行就是它停住的地方）⇒ 按挂死杀掉"
          echo "  候选真因：某条变异的探针卡住 / 构建卡住 / 机器被别的活占满"
          echo "  注意：这条判据是'没进展'，不是'跑得久'——跑得久允许，没声不许。"
        } >>"$log"
        kill -TERM "$pid" 2>/dev/null
        sleep 3
        kill -KILL "$pid" 2>/dev/null
        return 1
      fi
    else
      idle=0; last=$size
    fi
    sleep 0.5
  done
  return 0
}

# 起一片 + 挂上看守。$1=label $2=分片号 $3=总片数 $4.. =命令
#
# **pid 用全局变量回传，不用 `echo`**：`pids+=("$(negctl_shard …)")` 会在
# **子 shell** 里执行函数，于是 `$!` 属于那个已经退出的子 shell，父 shell 的
# `wait` 会报 "not a child of this process" ⇒ 每一片都被记成失败（而实际可能
# 全绿）。这类"把并行改坏"的错不会在 syntax check 里露头。
NEGCTL_LAST_PID=
NEGCTL_LAST_WATCH=
negctl_shard() {
  local label="$1" i="$2" n="$3"; shift 3
  local log="/tmp/opencode/negctl.$label.$i.log"
  ( exec "$@" --chunk="$i/$n" ) >"$log" 2>&1 &
  NEGCTL_LAST_PID=$!
  negctl_watch "$log" "$NEGCTL_LAST_PID" "$i" &
  NEGCTL_LAST_WATCH=$!
}

# 并发跑 N 份 negctl，每份 `--chunk=i/N`。判据仍是**每个分片自己的退出码**：
# 任何一个非 0，整档非 0——"都跑完了"不等于"都过了"。
negctl_fan() {
  local n="$1" label="$2"; shift 2
  local i pids=() fails=() rc=0
  for i in $(seq 1 "$n"); do
    # 预检只让 1 号分片做（它和其余分片同时起跑，不串行）；其余分片跳过。
    # 5 片各跑一遍预检不是墙钟问题（它们并行），而是 m8-errors 5 份同时跑
    # 会互相拖到超时。1 片预检 + 4 片直接跑变异，是"不重复也不串行"的折中。
    local extra=()
    [ "$i" -gt 1 ] && extra=(--skip-preflight)
    negctl_shard "$label" "$i" "$n" timeout -k 5 "$STEP_TIMEOUT" "$@" \
      ${extra[@]+"${extra[@]}"}
    pids+=("$NEGCTL_LAST_PID")
  done
  for i in "${!pids[@]}"; do
    wait "${pids[$i]}" || fails+=("$((i+1))")
  done
  for i in "${fails[@]}"; do
    rc=1
    echo "— 分片 $i/$n 失败，尾部："
    tail -20 "/tmp/opencode/negctl.$label.$i.log" | sed 's/^/    /'
  done
  return $rc
}

# 源码档专用：每个分片把 ROOT 指到自己的树（NEGCTL_ROOT），构建目录跟着走。
# `--jobs=2`：N 份各开 8 路会互相踩，2 路 × 3 份才是这台机器的甜点。
negctl_fan_trees() {
  local n="$1" label="$2"; shift 2
  local i pids=() fails=() rc=0
  for i in $(seq 1 "$n"); do
    local extra=()
    [ "$i" -gt 1 ] && extra=(--skip-preflight)
    negctl_shard "$label" "$i" "$n" env NEGCTL_ROOT="$NEGCTL_TREES/w$i" \
      timeout -k 5 "$STEP_TIMEOUT" "$@" --jobs=3 \
      ${extra[@]+"${extra[@]}"}
    pids+=("$NEGCTL_LAST_PID")
  done
  for i in "${!pids[@]}"; do
    wait "${pids[$i]}" || fails+=("$((i+1))")
  done
  for i in "${fails[@]}"; do
    rc=1
    echo "— 分片 $i/$n 失败，尾部："
    tail -20 "/tmp/opencode/negctl.$label.$i.log" | sed 's/^/    /'
  done
  return $rc
}

# **并行分片的前提：工作区 == HEAD**。worktree 来自 HEAD，未提交的改动在分片里
# 根本不存在——那样跑出来的"全绿"验的不是你手上的代码。这条要在生成器**之前**
# 查（生成器会把 src 改成插桩态，之后再查必然误报）。
negctl_require_clean() {
  local d m
  d=$(git status --porcelain -- src test.sh tools/reftable/negctl.py 2>/dev/null)
  # **也要查插桩残留**：`git status` 干净不等于源码干净——插桩态的 src 被
  # `git add -A` 提交过两次（都是我在生成器之后直接提交），那时 status 是干净的，
  # 而每个分片的 worktree 都带着 MUT 标记 ⇒ 源码档整档拒绝开工。
  m=$(grep -rl "NEGCTL-INSTR" src/ 2>/dev/null | head -5)
  if [ -n "$d$m" ]; then
    [ -n "$d" ] && { echo "工作树有未提交改动 ⇒ 分片会用 HEAD 的代码，结论对不上："; echo "$d" | sed 's/^/  /'; }
    [ -n "$m" ] && { echo "源码里还有插桩标记（NEGCTL-INSTR）："; echo "$m" | sed 's/^/  /'; echo "修复：git checkout -- src/（若已提交，先 checkout 到干净版本再提交）"; }
    echo "或 NEGCTL_WORKERS=1 走单树。"
    return 3
  fi
}

# 建 N 棵树并各自 cmake configure + 并行构建。
# **脏树拒绝开工**：worktree 来自 HEAD，未提交的改动在分片里不存在——那样
# 跑出来的"全绿"验的不是你手上的代码。要本地试就跑 NEGCTL_WORKERS=1。
# **构建并发要按可用内存夹一道**（2026-11-02 OOM 的第二因；第一因是孤儿探针，
# 见 tools/reftable/procreap_selftest.py）。实测：这台 24 核 / 30G 的机器上
# `ninja -j8` 编 asan，clang++ 的**峰值合计** 11.5G ⇒ 每路约 1.4G。五棵树各开
# 两路就是 10 路并发 ≈ 14G，再和插桩档那一段重叠，机器长期贴在 OOM 边缘——
# 那时任何一点泄漏都会立刻杀掉不相干的程序（实测被杀的是微信和 clangd，
# 不是我们的进程，于是"negctl 把系统搞坏了"这件事在 dmesg 里根本看不出来）。
# 并发不写死，按**当下可用内存**算：总路数 = 可用MB / 1792（实测每路 1.4G，
# 留 25% 余量），平摊到每棵树，至少 1。健康机器上这个夹子基本不咬（可用 19G
# ⇒ 总 10 路 ⇒ 每树 2 路，与原来写死的值相同）；内存已经紧张时才生效，正是该
# 退让的时候——**宁可慢，不要把机器推到 OOM 边缘让内核去杀不相干的程序**。
mem_jobs_per_tree() {
  local workers="$1" avail_mb total ncpu per
  avail_mb=$(awk '/MemAvailable/ {print int($2/1024); exit}' /proc/meminfo)
  [ -z "$avail_mb" ] && { echo 2; return; }
  ncpu=$(nproc 2>/dev/null || echo 8)
  total=$(( avail_mb / 1792 ))
  [ "$total" -lt 1 ] && total=1
  [ "$total" -gt "$ncpu" ] && total="$ncpu"
  per=$(( total / workers ))
  [ "$per" -lt 1 ] && per=1
  echo "$per"
}

# 并行分片要 N 棵 asan 树。**磁盘不足时的失败长得很像 OOM**——2026-11-04
# 现场：`/tmp` 是 16G tmpfs，被历次留下的临时构建树吃掉只剩 3.7GB，
# negctl 连红三次，每次都是"随机几片日志 0 字节"，我先按 OOM 查了两轮
# （`/proc/vmstat` 与 cgroup 的 `oom_kill` 都是 0）、又按 killpg 查了一轮，
# 都不是。真相是 `df -h /tmp`。⇒ **先量再开工，让失败因为对的理由响。**
#
# 阈值**现量**：拿本仓 `build-asan` 的实际大小当一棵树的估计（实测 457MB），
# 乘 2 留余量。写死的常数会随着库变大而失效（AGENTS 记过三次）。
negctl_require_space() {
  local workers="${NEGCTL_WORKERS:-5}" per need base avail_mb
  per=$(du -sm build-asan 2>/dev/null | cut -f1)
  [ -z "$per" ] && per=600
  need=$(( workers * per * 2 ))
  base=$(dirname "$NEGCTL_TREES")
  avail_mb=$(df -Pm "$base" 2>/dev/null | awk 'NR==2 {print $4}')
  [ -z "$avail_mb" ] && { echo "量不到 $base 的可用空间"; return 1; }
  if [ "$avail_mb" -lt "$need" ]; then
    echo "磁盘空间不足：$NEGCTL_TREES 需要 ≥${need}MB" \
         "(${workers} 棵 × ${per}MB × 2)，实际 ${avail_mb}MB"
    echo "  **这不是 OOM**：分片日志会变成 0 字节、随机死几片，和内存问题长得一样。"
    echo "  先清临时构建树：du -sh $base/* | sort -hr | head"
    return 1
  fi
  echo "  可用 ${avail_mb}MB ≥ 需要 ${need}MB（${workers} 棵 × ${per}MB × 2）"
}

negctl_prepare_trees() {
  local n="$1" i d pids=()
  git worktree prune
  rm -rf "$NEGCTL_TREES"; mkdir -p "$NEGCTL_TREES"
  for i in $(seq 1 "$n"); do
    d="$NEGCTL_TREES/w$i"
    git worktree add --detach --force "$d" HEAD >/dev/null 2>&1 || return 1
    cmake -S "$d" -B "$d/build-asan" -G Ninja \
      -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DLUACPP_SANITIZERS=ON -DLUACPP_LTO=OFF >/dev/null 2>&1 || return 1
  done
  local j; j=$(mem_jobs_per_tree "$n")
  echo "  分片树并发：每树 -j$j（$n 棵，按可用内存夹）" >&2
  for i in $(seq 1 "$n"); do
    ( cmake --build "$NEGCTL_TREES/w$i/build-asan" -j"$j" >/dev/null 2>&1 ) &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p" || return 1; done
}

# 等后台的工作树准备（见 negctl 分支里的重叠）。失败时把它的日志尾巴打出来。
negctl_wait_prep() {
  [ -n "${NEGCTL_PREP_PID:-}" ] || { echo "没有在跑的工作树准备"; return 1; }
  wait "$NEGCTL_PREP_PID" || {
    echo "工作树准备失败，日志尾部："
    tail -20 /tmp/opencode/prep.log | sed 's/^/    /'
    return 1
  }
}

negctl_cleanup_trees() {
  local i d
  for i in $(seq 1 "${NEGCTL_WORKERS:-5}"); do
    d="$NEGCTL_TREES/w$i"
    [ -d "$d" ] && git worktree remove --force "$d" >/dev/null 2>&1
  done
  git worktree prune
  rm -rf "$NEGCTL_TREES"
}

case "$MODE" in
  check)
    say "完整性 + 资产预检"
    gate
    # 宿主侧只许碰窄接口（ADR-0015 决策 11）。纯静态扫描，不建不跑。
    step "hostsurface" $PY tools/hostsurface.py
    ;;
  quick)
    say "完整性 + 资产预检";            gate
    step "hostsurface" $PY tools/hostsurface.py
    say "常规构建";                     step "build (regular)" build_dir build
    say "八网（常规）"
    for t in $UNIT_NETS; do step "$t" "./build/$t"; done
    # FFI 宿主验收（ADR-0015）：脚本自带断言，退出码即判据。
    step "ffi_host" ./build/ffi_host
    # 选定类型 + 成员函数 + boxed Mat4（M7）：脚本里的 collectgarbage 是判据，
    # 不能只跑一次就放过——box 的 GC 标根和方法表标根都在那一轮之后才可见。
    step "object_host" ./build/object_host spikes/m7/object_host.lua
    # 宿主读取 Lua 返回 table：句柄在 collectgarbage 之后必须仍然有效。
    step "table_host" ./build/table_host
    # 同一线程两台 State：Collector::ctx；A 的错误/GC 不能串到 B。
    step "multivm_host" ./build/multivm_host
    # vecmath（vec3/vec4/mat4）现在是标准 CLI 的一部分：产品入口直接跑同一份
    # 自测。**两条装配路径都要有网**——CLI 装错（或干脆没装）时 vecmath_bench
    # 自己装的那条仍然全绿，所以只测 bench 会把"标准库里没有 vec3"放过去。
    step "vecmath_cli" ./build/luacpp tools/perf/bg/vecmath_selftest.lua
    step "vecmath_selftest" ./build/vecmath_bench tools/perf/bg/vecmath_selftest.lua
    # extern 签名的**编译期**闭合判据（含 4 格"必须编过"的负对照）。
    # **必须排在构建之后**：它读的是已构建的 .pcm，源码改了不重建 ⇒ 判据是旧的
    # （实测：把算术类型的排除整段摘掉，工具照样"全过"）。
    step "ffisigcheck" $PY tools/ffisigcheck.py
    # 契约清单 + 外部样例脚本（M7 追加项 ①②）。与 full 同一份判据，两档都跑：
    # 它只花 0.3s，而"注册表没被机器读"这种失效越早发现越便宜。
    step "ffi_host[sample]" sh -c \
      "./build/ffi_host --run tests/m7/contract_sample.lua \
        | grep -q '^contract_sample ok\$'"
    # **M7 验收项的那一半**：外部样例脚本在**白名单库档**下跑通（ADR-0008 档位节）。
    # 判据在 `tests/m7/external_acceptance.sh` 里（两个标记都要 grep：只查脚本
    # 跑通的话，一个"全开"的 VM 也能过——那正是这一档要防的）。
    step "ffi_host[external]" tests/m7/external_acceptance.sh ./build
    step "fficontract" $PY tools/fficontract.py
    # 生成出来的类型表：**编得过 + 语义对**（脚本读字段，字段名/偏移/类型 id
    # 都来自生成物）。生成器不是"打印字符串"，它必须有产品入口。
    step "generated-api" ./build/generated_api
    # 生成物与 AST/清单**逐字节**一致：改头文件不改生成物、或改注册点不改
    # stub，都在这里响。缺 sig_dump 时判红而不是跳过（跑不了的网 = 不存在的网）。
    step "apigen" $PY tools/ffi/apigen.py check
    # 交互档 REPL（M7 的 CLI 收尾）：表达式糖 / 续行 / 打印 / 非 tty 不打提示符。
    # **从管道喂**是它能被精确断言的原因（非 tty ⇒ 输入输出是纯函数）。
    step "replcheck" $PY tools/replcheck.py
    # SIGINT：死循环能中断 / 脚本档非零退出 / 空闲提示符只丢半行。
    # 依赖真实信号，所以每格都先确认"进程当时真的在跑"（见工具的注释）。
    step "sigintcheck" $PY tools/sigintcheck.py
    say "差分网（常规，$N_NETS 张）"
    for n in $NETS; do step "$n" $PY "tools/reftable/$n.py"; done
    # **M8 的验收预言机也在闸里**（实测 ~10s）。它此前**不在任何一档里跑**
    # ——test.sh 里搜不到它，因为它的退出码原语是"34 个全过才绿"，在还有
    # GATED 文件时永远红，于是没人敢进闸。而"永远红的判据"与"没有判据"输出
    # 上一模一样，更糟的是它教会人忽略红。现在退出码改成"回归 + 账本完整性"
    # （DIFF / TRANSFAIL / UNCLASSIFIED 才红），当场就能进闸，且每解决一个
    # GATED 只是把一格挪进 PASS，闸门不用改。
    step "m8diff" $PY tools/m8/m8diff.py
    # **M7 类型表对账**（宿主形状 ↔ 编译器 ↔ 期望表三方，~2s）。它测的不是引擎，
    # 是"类型表工具会不会看错宿主结构体"——所以判据面是语料 + 期望表，见
    # tools/ffi/reconcile.py 头部。缺 libclang 时它**判红而不是跳过**。
    step "shape-reconcile" $PY tools/ffi/reconcile.py
    ;;
  full)    say "完整性 + 资产预检";            gate
    step "hostsurface" $PY tools/hostsurface.py
    say "双构建"
    step "build (regular)" build_dir build
    step "build (asan)"    build_dir build-asan
    say "八网 × 两个构建"
    for d in build build-asan; do
      for t in $UNIT_NETS; do step "$d/$t" "./$d/$t"; done
      step "$d/ffi_host" "./$d/ffi_host"
      step "$d/object_host" "./$d/object_host" spikes/m7/object_host.lua
      step "$d/table_host" "./$d/table_host"
      step "$d/multivm_host" "./$d/multivm_host"
      step "$d/vecmath_cli" "./$d/luacpp" tools/perf/bg/vecmath_selftest.lua
      step "$d/vecmath_selftest" "./$d/vecmath_bench" \
        tools/perf/bg/vecmath_selftest.lua
      # **外部样例脚本要真的跑起来**。ffi_host 其余的块都是内联字符串，
      # 内联样例证明不了"仓库外的文件在窄接口（只有 embed::State）下够用"。
      # **必须 grep 那行输出**：`--run` 若退化成"打开文件但不执行"，rc 照样是 0，
      # 于是这一步会变成一条不可能失败的检查。
      step "$d/ffi_host[sample]" sh -c \
        "./$d/ffi_host --run tests/m7/contract_sample.lua \
          | grep -q '^contract_sample ok\$'"
      # 外部档（白名单库）：M7 验收项的另一半。**两个标记都要**——只 grep
      # `contract_sample ok` 的话，一个"全开"的 VM 也能过。
      step "$d/ffi_host[external]" tests/m7/external_acceptance.sh "./$d"
      step "$d/generated-api" "./$d/generated_api"
    done
    step "ffisigcheck" $PY tools/ffisigcheck.py
    # 契约清单自洽 + 脚本调用点静态校验（M7 追加项 ①②）。**两个构建都跑**：
    # 清单是宿主进程当场生成的，asan 构建下的注册路径（含 abort 分支、字符串
    # 生命周期）与常规构建不是同一条代码路径，只验一边会把另一边留在盲区。
    # **为什么这条不能省**（PLAN §4 原文）："契约破了编不过"是 C++ 才有的性质，
    # 动态派发下少传一个参数只有跑到才知道。清单从注册表现场生成，
    # AST 用我们自己的解析器（正则扫 .lua 会漏 `f{1}` / `f"..."` / 遮蔽）。
    for d in build build-asan; do
      step "fficontract[$d]" env LUACPP_BUILD=$d $PY tools/fficontract.py
      step "apigen[$d]" env LUACPP_BUILD=$d $PY tools/ffi/apigen.py check
      step "replcheck[$d]" env LUACPP_BUILD=$d $PY tools/replcheck.py
      step "sigintcheck[$d]" env LUACPP_BUILD=$d $PY tools/sigintcheck.py
    done
    say "差分网 × 两个构建（$N_NETS 张 × 2）"
    for n in $NETS; do step "$n" $PY "tools/reftable/$n.py"; done
    for n in $NETS; do
      step "$n [asan]" env LUACPP_BUILD=build-asan $PY "tools/reftable/$n.py"
    done
    # **m8diff 也在 full 里，而且两个构建都跑**：full 是提交门槛（AGENTS §1.4），
    # M8 的验收预言机不在门槛里就等于"提交可以带着 M8 回归过关"。
    #
    # 为什么必须双档（2026-11-02，付过钱的）：原先这里只跑常规档，理由写的是
    # "asan 不改变语义，双档跑是把墙钟花在重复上"。**前半句对，后半句错**——
    # asan 不改变语义，但它改变**看得见什么**。加 asan 档之后当场验过一条：
    # 把 `c_pcall` 的 CoClose 判据摘掉（就是本文件下面提到的那个 UAF），
    #   · 常规档 `coroutine` **照样 PASS**（写进已 free 内存的字节没改任何输出）；
    #   · asan 档 `coroutine` **FAIL**（降门、全门两档都响）。
    # 这就是 AGENTS §4.2"值比对型测试对 use-after-free 天生失明"的正面证据。
    #
    # asan 档此前一直没加，卡在内存帽：`RLIMIT_AS` 卡的是**地址空间预留**，
    # 而 asan 启动要预留 ~14TB 影子（实测 VmPeak 20TiB / VmRSS 17MiB），
    # 2GB 的帽会让它连启动都起不来。现在 m8diff 对**每个二进制单独探**一次
    # 能不能用 RLIMIT_AS，不能用就只剩 RSS 看门狗（帽的口径打在输出行上，
    # 且 `--negctl` 的 F/G 两格钉着"帽真的拦得住跑飞的"与"不许误杀"）。
    step "m8diff" $PY tools/m8/m8diff.py
    step "m8diff [asan]" env LUACPP_BUILD=build-asan $PY tools/m8/m8diff.py
    # **全门也要进闸**（2026-11-03）：上面两次跑的是**降门档**（官方自己的
    # "跑别人的测试快一点"），`_soft/_port` 会把 errors/files/big 的关键段整段
    # 跳过——降门"25/34"与全门"25/34"在数字上恰好同值，但覆盖的是**两批不同
    # 的段落**（降门多 attrib、全门多 big/verybig/errors/files）。只跑降门 =
    # 提交可以带着全门回归过关。全门只跑常规构建：它测的是语义，asan 改的是
    # "看得见什么"（由上面两次 + 差分网覆盖）。实测 +19s。
    step "m8diff [全门]" $PY tools/m8/m8diff.py --gate=full
    step "shape-reconcile" $PY tools/ffi/reconcile.py
    ;;
  negctl)
    # **10 分钟是硬上限**（用户 2026-11-02 定）：negctl 也用它，没有 30 分钟的
    # 豁免。历史：源码档曾因为"每条变异都全量重建"要 43 分钟，被 600s 砍成
    # HANG，那一档被放宽到 1800s；"跳过已插桩变异 + 只建要跑的目标"之后降到
    # 481s / 560s。**切片顺序跑不减总墙钟**（用户明确否过那条路），所以现在
    # 分片是**并发**的，且源码档每片一棵独立树——墙钟真的除以 N。
    # 单步阈值仍是挂死探测（600s），不是限速器；要临时调整用
    # `NEGCTL_STEP_TIMEOUT=… ./test.sh negctl`。
    # **不再是限速器**（2026-11-04 实测源码档 642.5s）：主判据换成
    # `negctl_watch` 的静默时长；这个值只是"某片慢得离谱"的兜底。
    STEP_TIMEOUT=${NEGCTL_STEP_TIMEOUT:-3600}
    say "负对照：插桩档 + 源码变异档（缺一档就不是全量）"
    if [ "${NEGCTL_WORKERS:-5}" -gt 1 ]; then
      step "工作树预检（并行分片要求工作区 == HEAD）" negctl_require_clean
      if [ ${#FAILS[@]} -gt 0 ]; then summary; exit 1; fi
      step "磁盘空间预检（\${NEGCTL_WORKERS} 棵 asan 树）" negctl_require_space
      if [ ${#FAILS[@]} -gt 0 ]; then summary; exit 1; fi
    fi
    # **先 configure，再让生成器用整树构建做裁决**：生成器默认会逐文件
    # 语法检查（~180s）；给了 `--build-dir` 就只整树构建一次，通过即跳过逐文件。
    # 这一步和下面 "插桩构建 ninja" 共享同一棵树，ninja 随后基本是 no-op。
    # **negctl 构建关 ThinLTO**：它只验行为，不验性能；CMake 自己的账说
    # 源码变异档 345s→~550s 就是每条变异一次 LTO 链接。正式 build / build-asan
    # 仍然开 LTO（test.sh full 两档）。
    step "插桩构建配置" env CC=clang++ cmake -S . -B /tmp/opencode/bneg -G Ninja \
          -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo \
          -DLUACPP_SANITIZERS=ON -DLUACPP_LTO=OFF \
          -DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL
    step "插桩生成器（整树构建裁决）" $PY \
          tools/reftable/negctl_instrument.py --all \
          --build-dir=/tmp/opencode/bneg --jobs="$JOBS"
    step "插桩构建 ninja" cmake --build /tmp/opencode/bneg -j"$JOBS"
    if [ "${NEGCTL_WORKERS:-5}" -le 1 ]; then
      step "negctl [插桩档]" $PY tools/reftable/negctl.py \
            --instrumented=/tmp/opencode/bneg ${EXTRA[@]+"${EXTRA[@]}"}
    else
      # **工作树准备与插桩档重叠**：两者互不依赖（worktree 来自 HEAD；插桩档
      # 只读 /tmp/opencode/bneg）。串行时这一步白等 ~90s。
      negctl_prepare_trees "${NEGCTL_WORKERS}" >/tmp/opencode/prep.log 2>&1 &
      NEGCTL_PREP_PID=$!
      step "negctl [插桩档 ${NEGCTL_WORKERS} 路]" negctl_fan "${NEGCTL_WORKERS}" instr \
            $PY tools/reftable/negctl.py --instrumented=/tmp/opencode/bneg \
            ${EXTRA[@]+"${EXTRA[@]}"}
    fi
    # 插桩态的源码里锚点已被生成器替换 ⇒ 源码变异档必须回到干净树才跑得了。
    step "还原 src/" git checkout -- src/
    if [ "${NEGCTL_WORKERS:-5}" -le 1 ]; then
      step "negctl [源码档]" $PY tools/reftable/negctl.py ${EXTRA[@]+"${EXTRA[@]}"}
    else
      step "源码档工作树（${NEGCTL_WORKERS} 棵 + asan 构建，与上一步重叠）" \
            negctl_wait_prep
      step "negctl [源码档 ${NEGCTL_WORKERS} 路]" negctl_fan_trees \
            "${NEGCTL_WORKERS}" src $PY tools/reftable/negctl.py \
            ${EXTRA[@]+"${EXTRA[@]}"}
      step "清理工作树" negctl_cleanup_trees
    fi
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
    # 判据的判据：gate 里那条 negctl-anchors 必须真的会响。它自己带四格
    # （两格故意坏必须红、一格原样必须绿），全在内存里改，不碰工作树。
    step "negctl 静态预检的负对照" $PY tools/reftable/negctl.py --static-negctl
    if [ ${#FAILS[@]} -ne 0 ]; then
      bad "静态预检的负对照没过 ⇒ gate 里那条 anchors 检查可能是假的"; exit 1
    fi
    FAILS=(); STEP_LINES=()   # 下面两格按"恰好 2 步"记账，先清零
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
    # **超时回收的负对照**（2026-11-02：每跑一次 negctl 泄漏几条 vmdriver，
    # 攒了 12GB 把 swap 填满，OOM killer 开始杀微信）。机制是"超时杀整个进程组"，
    # 判据与它自己的负对照都在这个脚本里，四格：修复版不留孤儿 / 旧写法确实留
    # （证明检测不是空的）/ 清扫器杀孤儿 / 清扫器不杀本次运行的后代。
    # **网自己的负对照**。这两条都是"判据的判据"：一条网如果两侧输出都被
    # 归一化成同一个空串，它永远绿，而它什么都没测。clidiff 的 A 格专门验
    # "行号映射真的承重"，netcheck 的那套验"清单闭合/资产预检真的会响"。
    # 它们此前**没有任何人跑**（netcheck --negctl 写完了放在那儿）——正是
    # AGENTS 第二节那条老话："新增一张网而没人跑它，与那张网不存在一模一样"。
    if ! $PY tools/reftable/netcheck.py --negctl; then
      bad "netcheck 的负对照没过 ⇒ 完整性判据可能是假的"; exit 1
    fi
    ok "netcheck 负对照（清单闭合/资产预检都会响）"
    if ! $PY tools/m8/m8diff.py --negctl; then
      bad "m8diff 的负对照没过 ⇒ MODULE 可能是条免罪通道、内存帽可能是装饰"; exit 1
    fi
    ok "m8diff 负对照（MODULE 的边真的会被检查 / 内存帽拦得住跑飞的且不误杀）"
    # asan 档再跑一遍：F/G 两格在两条帽下必须**都**成立（常规构建走
    # RLIMIT_AS+看门狗，asan 构建只剩看门狗——失效模式完全不同，不能只验一条）。
    # 缺 asan 构建时**点名跳过**并给出怎么建：selftest 是开发者工具、不是提交门槛，
    # 但"跳过"必须是打得出来的字，不能是"这一条今天没跑"。
    if [ -x build-asan/vmdriver ]; then
      if ! env LUACPP_BUILD=build-asan $PY tools/m8/m8diff.py --negctl; then
        bad "m8diff 的负对照在 asan 档没过 ⇒ 只剩看门狗时帽可能是装饰"; exit 1
      fi
      ok "m8diff 负对照 [asan]（无 RLIMIT_AS 时看门狗仍然拦得住）"
    else
      say "SKIP: m8diff 负对照 [asan] —— 缺 build-asan/vmdriver（跑 ./build.sh asan）"
    fi
    # 类型表对账器的负对照：七格里六格是"摘掉某条判据必须变红"，一格是基线必须绿。
    # 它专门钉两件实测出来的坑——AST JSON 看不见基类、别名游标的 size 恒 0 且不带
    # 错误码（见 tools/ffi/shape_dump.cpp 头部）。
    if ! $PY tools/ffi/reconcile.py --negctl; then
      bad "shape-reconcile 的负对照没过 ⇒ 字段清单/偏移/基类摊平可能是装饰"; exit 1
    fi
    ok "shape-reconcile 负对照（摘掉名字/偏移/位域/基类/空清单/别名重叠任一条都必须红）"
    if ! $PY tools/reftable/clidiff.py --negctl; then
      bad "clidiff 的负对照没过 ⇒ 那张网可能在比两坨空输出"; exit 1
    fi
    ok "clidiff 负对照（行号映射承重 + 语料含栈回溯）"
    # 契约校验器的负对照。它比别家多两格**反失明**判据：N7"解析器加了节点类型
    # 而这里没跟上要响"、N8"那份真实样例脚本确实在被检查（不是 35 个名字一个
    # 都没匹配上）"。一条静态校验器最坏的失效方式就是"悄悄什么都不查"。
    if ! $PY tools/fficontract.py --negctl; then
      bad "fficontract 的负对照没过 ⇒ 调用点校验可能只是看起来在跑"; exit 1
    fi
    ok "fficontract 负对照（遮蔽不误报 + 未知节点会响 + 真实语料确实在扫）"
    if ! $PY tools/replcheck.py --negctl; then
      bad "replcheck 的负对照没过 ⇒ REPL 的判据可能没在比"; exit 1
    fi
    ok "replcheck 负对照（期望值不符会红 + 多打一行会红 + 空语料判红）"
    if ! $PY tools/sigintcheck.py --negctl; then
      bad "sigintcheck 的负对照没过 ⇒ 那几个 ✓ 可能只是'今天没红'"; exit 1
    fi
    ok "sigintcheck 负对照（check() 真记录问题 + 空语料判红）"
    if ! $PY tools/reftable/procreap_selftest.py; then
      bad "进程回收自测失败 ⇒ 超时或清扫有漏，跑 negctl 会继续泄漏内存"
      exit 1
    fi
    ok "超时杀整组 + 孤儿清扫（含各自负对照）"
    # **分片看守的双向自检**（2026-11-04）：静默 ⇒ 必须杀；持续有输出 ⇒ 不许杀。
    # 这条判据的用处是把「机器慢」与「某片挂死」分开——两个方向都得验，
    # 否则「永远杀」与「永远不杀」在输出上都像通过。
    negctl_watch_selftest() {
      local d pid rc=0
      d=$(mktemp -d /tmp/opencode/wsel.XXXXXX) || return 1
      local NEGCTL_STALL_S=3      # 动态作用域：negctl_watch 读的就是它
      : >"$d/silent.log"
      sleep 30 & pid=$!
      negctl_watch "$d/silent.log" "$pid" 1 >/dev/null 2>&1
      local r1=$?
      kill -KILL "$pid" 2>/dev/null
      if [ "$r1" -ne 1 ] || ! grep -q "静默" "$d/silent.log"; then
        echo "   ✗ 静默分片没被判成挂死（rc=$r1，末行：$(tail -1 "$d/silent.log")）"
        rc=1
      else
        echo "   ✓ 静默 ⇒ 判挂死，且日志里留下「静默 Ns」"
      fi
      : >"$d/chatty.log"
      ( for i in $(seq 1 8); do echo "进展 $i"; sleep 1; done ) >"$d/chatty.log" & pid=$!
      negctl_watch "$d/chatty.log" "$pid" 2 >/dev/null 2>&1
      local r2=$?
      wait "$pid" 2>/dev/null
      if [ "$r2" -ne 0 ] || grep -q "静默" "$d/chatty.log"; then
        echo "   ✗ 有进展的分片被误杀（rc=$r2）"
        rc=1
      else
        echo "   ✓ 持续有进展 ⇒ 不误杀（跑 8s > 静默阈值 3s）"
      fi
      rm -rf "$d"
      return $rc
    }
    if ! negctl_watch_selftest; then
      bad "分片看守自测失败 ⇒ 静默分片不再被判挂死，或跑得久的分片被误杀"; exit 1
    fi
    ok "分片看守（静默判挂死 / 有进展不误杀）"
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

# tools/perf — 性能测量装置

**这些不是判据，不进 `./test.sh`**（与 `spikes/m7/ffi_bench.cpp` 同一档：会漂的
数字进闸，只会教会人忽略红）。这里只回答两个问题：**慢多少**、**慢在哪**。

## 慢多少

```bash
python3 tools/perf/gen_bench.py            # 生成语料（两侧各一份，只差基常量 B）
python3 tools/perf/run_bench.py --rounds=5 # 交替跑，每格取 min，报 ours/ref 比值
python3 tools/perf/run_bench.py --only=loop,call --bin=build/luacpp
```

三条不许破的方法学（都是 git:AGENTS.md §4 / git:PLAN.md 切片 15 付过学费的）：

1. **两侧同一份源码，只差一个基常量**（`B=0` 本侧 / `B=1` 参考）。
   **不用 `dialect_trans.py`**：那是 M8 的验收预言机，带人工分支表，拿它当基准
   工具会把"VM 慢"和"转换器歪"混成一个数（实测 sort.lua 当场转换失败被丢掉）。
2. **输出逐字节相同才算一格**。不同就是"比的不是同一件事"，单独列在"无效格子"，
   不进汇总。已用计数钩子验过：同一形状两侧**指令条数逐条相同**。
3. **A/B 交替 + 取 min**。单跑的数字不能判性能（刚跑完构建的机器噪声能把 0%
   的改动读成"慢了 12%"，git:PLAN.md 切片 15 现场）。

比值的目标线以 PLAN §0.1 为准（原"不慢于参考 20% ⇒ ≤ 1.2"已降为拉伸目标）：
**主判据是 `ours/CPython ≤ 2.0`**；真实程序回到参考 Lua **2.5x 以内**是拉伸目标。

### `instr_audit.py`：验"两侧做的是同一份工作"

它数的是**Lua 字节码条数**（不是机器指令），是这一夜唯一抓到真语义偏差的判据
（`OP_NEWTABLE` 不恒消费 `EXTRAARG` ⇒ 计数钩子多数一条）。

**一条踩过的坑：计数钩子的步长必须是 1。** 步长 1000 时，"循环里调用 Lua 函数"
这种形状**每次调用只触发一次**：`for i=1,1000 do s = f(s) end` 真值 7,010 条，
按 1000 数出来 1,001,000（虚高 143 倍），而纯 FORLOOP 只虚高 2 倍 ——
**虚高倍数随形状变**。两侧同形时比值仍对（所以 EXTRAARG 那条抓到了），但绝对值
无意义，"每格差几条"会被淹没。步长 1 数得准，代价是每条指令一次钩子，
所以审计用的语料要缩小：`PERF_AUDIT=1 PERF_GEN=… python3 tools/perf/gen_bench.py`。
判据也相应收紧成**逐格精确相等**（不再是 ±2%）。

### 格子太短就不能进结论

ref 侧短于 ~20ms 的格子，**噪声能到 30%**：实测同一对二进制、`array` 格在 5 轮
下读成"2.77x 退到 3.72x"，跑到 11 轮是"2.93x 改到 2.72x"——**根本没退**。
所以短格子的涨跌不许写进结论：要么把 `SCALE` 抬上去，要么复测到 11 轮以上。
`startup` 量的是进程启动，单独看绝对值，不混进几何均值。

## 找"某一个操作特别慢"

`run_bench` 量的是混合负载：一个 20x 的操作摊进整段程序只剩 1.2x，看不见。
`micro_ops.py` 每格只做一个操作 N 次，报 **ns/op**：

```bash
python3 tools/perf/micro_ops.py [本侧二进制]      # MICRO_N 改迭代数
```

`coroutine.create`（曾 20x）与 `coroutine.resume`/`yield`（39x）都是这张表抓的，
它们在混合负载里从来没露过头。它的输出是**路线图**，不是判据。

## 慢在哪：优先用 `perf`

**2026-11-04 起这台机器有 `perf` 了**（`dev-util/perf`，6.19.12 跑在 7.2.13 内核上，
版本不匹配但用户态计数正常）。`kernel.perf_event_paranoid = 2` 就够 —— 它禁的是
内核态测量，我们要的正是用户态，**不需要 sudo、不需要改 sysctl**。

### 先标定，再用（计数器不可信时它会给"自信的错数"）

```bash
# 一条每轮恰好 1 个周期的寄存器依赖链：期望 instructions≈3e8、cycles≈1e8
clang -O1 calib2.c -o calib2 && perf stat -e cycles,instructions,branches ./calib2
```

实测 300,127,144 / 100,808,575 / 100,027,666 —— **三项都精确到个位**，所以这里的
数可以信。顺带纠正一个直觉：Zen 5 上 `add reg,[mem]` 这种内存读-改-写能跑到
~1 轮/周期，`loop.lua` 的 IPC 5.4 是真的，不是计数器坏了。

### 最该看的一个数：**每条字节码的机器指令数**

这是 `perf` 相对采样剖析器的决定性优势 —— 它把"慢"拆成两个独立的乘法因子：

```
耗时 = 字节码条数 × 每条字节码的机器指令数 ÷ (频率 × IPC)
        └─ instr_audit.py ─┘  └──────── perf stat -e instructions,cycles ────────┘
```

```bash
perf stat -e instructions,cycles build/luacpp /tmp/opencode/perf/gen/ours/loop.lua
perf stat -e instructions,cycles $REF_LUA     /tmp/opencode/perf/gen/ref/loop.lua
# 记得减掉进程启动的常数：再测一次 startup.lua
```

2026-11-04 实测（`loop` 格，12,049,000 条字节码，已减启动常数）：

| | 机器指令/字节码 | IPC |
|---|---|---|
| 参考 | 36.4 | 5.96 |
| 本侧 | **148.7** | 5.38 |

⇒ **IPC 基本持平，差距几乎全在"每条字节码干了多少机器活"**。这一条把整晚的诊断
翻了面：之前一直按"分发被真调用/异常开销拖慢"（那是 IPC 低的样子）来找，实际是
指令数多 4.1 倍。找方向应该用 `perf annotate` 看热块里到底哪几十条指令在跑，
而不是继续猜调用开销。

### `perf record -g`：自带调用链

下面那个自写的采样剖析器**只有叶子地址，没有调用栈**，所以"谁调用了它"这类问题
全靠读代码回答。`perf record -g` + `perf report` 直接给。共享库符号它也认得 ——
自写剖析器里 `nm -D` 按"不超过它的最大导出符号"猜出来的名字是**假的**
（`authdes_getucred`、`__floatbitintsf`、`_IO_proc_open` 全是编的，只有模块名可信）。

## 自写的采样剖析器（`perf` 之前的替代品，仍留着）

`ITIMER_PROF` 以 1kHz 抓 RIP，离线 `addr2line` 符号化。留着是因为它不依赖 perf
（换机器还能用），且 `--filter` 按源行聚合有时更直接。

```bash
ninja -C build prof
build/prof --samples=/tmp/s.txt loop.lua >/dev/null
python3 tools/perf/symbolize.py /tmp/s.txt build/prof [--lines=40] [--filter=子串]
```

两个坑，都在这套东西自己身上踩过：

* `prof` 必须 **-no-pie**：否则运行期地址要减掉加载基址才能喂 addr2line。
* `itimerval.it_value.tv_usec` **必须 < 1e6**，写 `1000000` 想表达 1 秒会被
  `setitimer` 直接 `EINVAL` 拒掉——而旧代码不看返回值，症状是"静默 0 个样本"，
  看起来像"程序太快采不到"。现在 `setitimer`/`sigaction` 的失败都会 `perror`。

`symbolize.py` 里"按函数"取的是内联链的**最外层**：取最内层的话热点全被记到
`std::vector::operator[]` 这类 STL 头上，看不见真正该改的调用方。

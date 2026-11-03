# tools/perf — 性能测量装置

**这些不是判据，不进 `./test.sh`**（与 `spikes/m7/ffi_bench.cpp` 同一档：会漂的
数字进闸，只会教会人忽略红）。这里只回答两个问题：**慢多少**、**慢在哪**。

## 慢多少

```bash
python3 tools/perf/gen_bench.py            # 生成语料（两侧各一份，只差基常量 B）
python3 tools/perf/run_bench.py --rounds=5 # 交替跑，每格取 min，报 ours/ref 比值
python3 tools/perf/run_bench.py --only=loop,call --bin=build/luacpp
```

三条不许破的方法学（都是 AGENTS §4 / PLAN 切片 15 付过学费的）：

1. **两侧同一份源码，只差一个基常量**（`B=0` 本侧 / `B=1` 参考）。
   **不用 `dialect_trans.py`**：那是 M8 的验收预言机，带人工分支表，拿它当基准
   工具会把"VM 慢"和"转换器歪"混成一个数（实测 sort.lua 当场转换失败被丢掉）。
2. **输出逐字节相同才算一格**。不同就是"比的不是同一件事"，单独列在"无效格子"，
   不进汇总。已用计数钩子验过：同一形状两侧**指令条数逐条相同**。
3. **A/B 交替 + 取 min**。单跑的数字不能判性能（刚跑完构建的机器噪声能把 0%
   的改动读成"慢了 12%"，PLAN 切片 15 现场）。

比值的目标线来自 PLAN §0：**不慢于参考 20%** ⇒ 比值 ≤ 1.2。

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

## 慢在哪

这台机器没有 `perf` 二进制，所以自带一个采样剖析器：`ITIMER_PROF` 以 1kHz 抓
RIP，离线 `addr2line` 符号化。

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

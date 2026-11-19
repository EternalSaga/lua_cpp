# lua_cpp — 用 C++23 重写 Lua 5.5.1，彻底的 0-based 方言

> 纯实验项目。目标不是"又一个 Lua 移植"，而是回答三个问题：
> ① 一个从零开始就 0-based 的动态语言长什么样；
> ② 现代 C++（modules / coroutines / ranges / concepts / expected / 严格 RAII）
>    用在一个带 tracing GC 的虚拟机上，边界应该画在哪里；
> ③ 如果第一天就为 JIT 留好接缝，架构要付出什么。

参考实现：`../lua-5.5.1`（C 源码，32k 行）。官方测试套件从 lua/lua GitHub 仓库
5.5 tag 拉取，放入 `vendor/lua-tests/`（tarball 不含 tests/）。

---

## 0. 非目标（明确不做）

- ❌ 与官方 Lua 的 C ABI / 字节码 / 源码兼容（这是方言，不是移植）
- ❌ 并发 GC、多线程 lua_State（ZGC 的并发机制明确排除，理由见 ADR-0003）
- ❌ 第一阶段做 JIT（JIT 是 M9 独立项目，今天只留接缝）
- ❌ 性能对齐 LuaJIT

## 0.1 性能目标（2026-11-04 重定：以 **CPython 为外部锚**）

原来写的是"解释器不慢于官方 Lua 20%"（1.2x）。**实测下来这个数字既达不到了、
也不是一个好判据**：

- 微基准（`tools/perf/gen_bench.py` 的 19 格）现在是 **1.89x**（2026-11-19 复测，
  `run_bench.py --rounds=11`，墙钟取 min；短格 <20ms 的读数噪声大）；
- 而 Benchmarks Game 那三道**真程序**是 **1.69–2.15x**（同日 `run_bg.py --rounds=3`）。
  ⇒ 微基准和真程序**会分叉**（这一轮 real 是 1.69–2.15x，micro 是 1.89x），
  所以两个都要看，不能拿一个替代另一个。

2026-11-19 复测机器：AMD Ryzen AI MAX+ 392（24 线程）/ clang 22.1.8 /
RelWithDebInfo + ThinLTO；参考侧 = `/tmp/opencode/lua551`（`build_ref.sh` 的
`make linux`，-O2）。**微基准的弱项**：`pcall` 4.92x、`meta` 4.22x、`coroutine`
3.43x（调用/异常/元表路径仍未瘦身）。标量循环 1.0–1.3x 的读数是 §0.2f 的
**cycles 口径**，与这里的墙钟 19 格不是同一张表，别混着引用。

所以改成两条，各管一件事。

### 底线：**算不算能用**（当前三题全过）

判据面 = `tools/perf/bg/`（spectral / nbody / trees，**不进 `./test.sh`**，
与 `ffi_bench`/`run_bench` 同一档：数字会漂，进闸只会教会人忽略红）。

| 题 | 本侧/参考 Lua | 本侧/CPython | 参考Lua/CPython | 判定 |
|---|---|---|---|---|
| spectral（纯 float） | 1.96x | **0.43x（比 Python 快）** | 0.22x | ✓ |
| nbody（float+数组） | 1.69x | **0.64x（比 Python 快）** | 0.38x | ✓ |
| trees（分配+GC） | 2.15x | **1.79x** | 0.83x | ✓（放宽线） |

- 主判据：`本侧 / CPython ≤ 2.0x`
- 归一：若 `参考Lua / CPython ≥ 0.8`（这题上 Lua 没有实质优势），放宽到 **3.0x**。
  阈值取 0.8 而不是 1.0：`trees` 实测 0.89（Lua 只快 12%），卡在 1.0 会让这一格
  跨机器随机翻面 —— **随机翻面的判据比没有判据更糟**。
- 依据（用户定的）："可以比标准 lua 慢，但不能比标准 python 慢太多，
  除非标准 lua 也慢很多。"

**排除的题**（明确打不过，别拿来当欠账）：`pidigits`（Python 原生大整数）、
`regex-redux`（正则）、任何**用 numpy 的 Python**（等 glm/标准库）；
以及字符串/IO 很重的题（标准库是薄壳，会把"库薄"混进"VM 慢"）。

### 拉伸目标：真实程序回到 **2.5x 以内**（相对参考 Lua）

`1.2x` 保留为"最终想要的数字"，但**它不再是验收线** —— 拿它当验收线只会让每次
都红，而永远红的判据与没有判据在输出上一模一样。

**为什么不能只看微基准**：`trees` 在微基准里的近亲是 `newtable`（1.89x），
而真实分配负载是 **2.34x vs Python**。差的这截正是"分配 + GC + 调用"混在一起
才露出来的。⇒ 微基准告诉你"刚才那一刀改了什么"，外部锚告诉你"到底算不算能用"。


## 0.2 ADR-0008 的收益侧：第一次量到数（`lua.vecmath`，2026-11-04）

ADR-0008 挂着的**收益侧**一直是定性承诺（"Vec3 往返零分配"），从没量过。
现在有了 `src/math/lua.vecmath.cppm`（glm 的 vec3，**显式函数、不重载运算符**），
可以做四路对照。语料：20000 粒子 × 200 步，`vel += dv; pos += vel*DT`，
**六侧校验和逐位相同**（`1161810000.0000`）—— 语料用 float32 能精确表示的
值（`DT=0.5`、整数初值），否则 float32 舍入会让"同输出"这条纪律失效。

| 写法 | 秒 | 相对本侧 |
|---|---|---|
| **本侧 vecmath（4 次调用/更新）** | 0.390 | 1.00x |
| **本侧 vecmath + `madd`（2 次调用/更新）** | **0.310** | 0.79x |
| 参考 Lua：**不可变**表向量（值语义，每次建新表） | **1.770** | **4.5x 慢于我们** |
| 参考 Lua：表向量，原地改（引用语义） | 0.160 | 0.41x（我们慢 2.4x） |
| 参考 Lua：三组裸标量 | 0.110 | 0.28x |
| CPython：list of list / 三组标量 / tuple | 1.28 / 1.28 / 1.24 | 3.2–3.3x 慢于我们 |

### 三条结论

**① ADR-0008 的前提成立 —— 但必须选对基线。**
表向量有两种写法：**原地改**（引用语义，0.160s）与**每次建新表**（值语义，1.770s）。
我们的 vec3 **按值进出**，语义上等价的是后者。对后者我们 **快 4.5–5.7 倍**。
对前者慢 2.4 倍不构成反驳：那是"函数调用 API vs 手写内联"，任何语言都输
（C++ 的 `v3add(a,b)` 也打不过 `a.x+b.x` 内联）。

**② 对 CPython 快 3.2–3.3 倍，三种写法全赢**（list、tuple、裸标量）。
这条满足用户定的底线（PLAN §0.1），而且是在**纯 Python、没有 numpy** 的前提下。

**③ 粒度比宽度更值钱。**
一次 FFI 调用实测 **≈24ns**，而一次内联字段操作 ≈3ns ⇒ **一次跨界 ≈ 8 次字段操作**。
所以 `madd(a,b,k)`（`a+b*k`）把每次更新从 4 次调用降到 2 次，省 20%。
剩下的固定成本 ≈57ns/更新，那是**我们的 VM 本身比参考 Lua 慢**的那部分（2.5x）。
⇒ **数学标准库的 API 设计原则：按"一次动作"切，不按"一个运算符"切。**

### 这一步**没有**证明的事

- `mat4`（64B）进不了 16B payload。它后来（M7 波 25，§0.2b）走的是 **boxed 值**
  （`ffi::Boxed` + `VEXTERN_BOX`：VM 持有一个拷贝、GC 管生命周期、不可变、
  `a = b` 共享同一个 box），不是这里当初设想的 `Borrowed<T>`。
- `lua.vecmath` 曾经是 opt-in、`luacpp` CLI 默认不装；**2026-11-08 起它进了
  标准 CLI**（`run_state` 里 `vecmath::open(vm)`，在严格档收免声明名单之前）。
  判据是 `tools/perf/bg/vecmath_selftest.lua`，两条装配路径各跑一遍
  （`luacpp` + `vecmath_bench`），`./test.sh quick/full` 都在闸里；negctl 的
  `vecmath-add-becomes-sub` 钉语义、`cli-skips-vecmath` 钉装配。
- **编辑器档还没对齐**：`luapp-lsp`/`luapp-dap` 走 `embed::State`，它不装
  vecmath ⇒ 同一份脚本在编辑器里报 `not declared`、在 CLI 里能跑。要不要把
  数学库并进 `embed::State`（以及 `Lib::External` 白名单档）还没定。

## 0.2b M7 波 25：选定类型 + 成员函数 + 三档所有权（2026-11-08）

用户定调："不以支持任意 C++ 类为目的；选定类型 + 成员函数能行就可以，允许
在 C++ 引入公共 Lua Base 基类来管理生命周期。"

落地三件事：

1. **boxed 值**（`VEXTERN_BOX` + `ffi::Boxed<T>`）：>16B 平凡值（`glm::mat4`）
   由 VM 持有一个 UData 拷贝。`m1*m2` 的结果是宿主临时值，返回 `Borrowed<T>`
   是当场悬垂；宿主 arena 只是换了个主人。box 不可变（Lua 的 `=` 不能深拷贝），
   `equals` 比内容、`==` 比身份、表键拒绝。负对照：摘掉 collectable 位 ⇒
   `collectgarbage` 后 asan heap-use-after-free。
2. **成员函数**（`ffi::Method<&T::f>` + 每类型方法表）：成员函数就是显式 self
   的自由函数；`__index` 字段查不到时返回未绑定 C 函数，`w:inc()` = `w.inc(w)`。
   方法表必须进 `mark_roots_vm`。负对照：摘掉 `c.mark(et.methods)` ⇒ 方法被回收。
3. **VM 拥有的对象**（`VEXTERN_OWNED` + `ffi::OwnedType<T>` / `Owned<T>` /
   `Close<T>` + 可选 `lua::Object` 基类）：控制块 `{p, destroy<T>, closed}` 放在
   UData；`close` 幂等、`__gc` 兜底；`Arg<Borrowed<T>>` 同时接受 borrow/owned。
   负对照：摘掉 `__gc` ⇒ 不 close 的对象泄漏；摘掉 closed 检查 ⇒ close 后
   `o:get()` UAF。

验收：`spikes/m7/object_host.{cpp,lua}` 已进 `./test.sh quick/full`，`negctl`
有 `object-host` 探针和 4 条对应变异。`./test.sh quick/full/negctl` 全绿。

**shared 档已补**：`SharedType<T>` / `Shared<T>` / `SharedRef<T>`；控制块里放
`shared_ptr`，close/`__gc` 只释放 Lua 那份，C++ 还持有则对象继续活；推荐
`lua::SharedObject<T>` 防控制块重复。**已知缺口（暂不做，2026-11-08 定）**：

1. **C++ 对象内部持有 Lua 引用**：shared/owned 只 trace 控制块，任意 C++ 成员里
   的 `lua::Value`/函数 GC 看不见；规范是把 Lua 值放 UData uservalue 或
   registry，真要支持任意成员得加宿主 trace 钩子。
2. **`lua::SharedObject<T>` 不强制**：`SharedType<T>` 不 static_assert 继承；
   忘继承导致的"裸指针再造 shared_ptr"double free 靠 C++ 审查/工具。
3. **别名共享一个 box**：`a = w` 后 `a:close()` 会关掉 `w`；`close` 是"关这个
   Lua 句柄"，不是"只关一个变量"（Lua 赋值不可拦截）。

另：Owned 对象有虚基类时不是 standard-layout，`.Field` 不可用，用成员函数。
方法/`close` **已进** `contract_json`（`"methods"`）并由 `fficontract` 按接收者
类型校验；类型推不出来时（接收者经表/局部间接传递）保守跳过——与全局函数同一
类盲区。

> `shape-reconcile` 的 `glm::vec3` 那一格：libclang 22 对模板实例化的
> `clang_Type_getSizeOf` 返回 -2（四种入口实测全一样），来源 A 不可用。
> 这一格退成**编译器单源**（B ↔ 期望表），不再静默跳过；负对照手工验过
> （改期望的 size/offset 当场红）。

## 0.2c 宿主读取 Lua 返回 table（2026-11-08）

`State::run` 一直只回 `Outcome`，返回值被丢掉；宿主没有安全的 table 通道。
新增：

- `State::run_values` → `RunResult{outcome, values}`；
- `embed::LuaValue` / `LuaTable`：句柄持有 `shared_ptr<Root>`，根槽在
  `VM::host_roots`（`mark_roots_vm` 标根），所以活过 `collectgarbage`；
- `get`/`set`/`length`/`array`/`entries`：**原始访问**，不做
  `__index`/`__newindex`，不提供 table↔struct 反射（ADR-0008 §5）；
- `as_int/as_number/as_bool/as_string/as_table` 全部返回 `optional`；类型错误
  是 `nullopt`，不抛异常；
- `State` 析构后仍活着的句柄自动 nil/no-op（`weak_ptr<Liveness>`）。

判据：`spikes/m7/table_host.cpp` + `./test.sh quick/full`；negctl 变异
`host-roots-not-marked`（摘掉根标记 ⇒ GC 后读表 UAF）。文档见
`docs/host-table.md`。

**边界**：0-based 索引；字符串用 `as_string()` 复制（不暴露 `string_view`）；
不做元方法；一个线程一台 VM。

## 0.2d 16B Value 实验与向量收工（2026-11-09）

### 16B 实验（分支 `exp/16b-value`，未合入主线）

用户提出的问题：32B 栈每个值都多一倍流量，能不能回到 16B？实验做了两版：

1. **8B payload（标准 Lua 形状）**：vec3/vec4 都装不下，只能 boxed。结果
   nbody vec3 **+36%**、粒子 **+39%**——否决。
2. **12B packed payload**（`union __attribute__((packed))`，tt + 24 位 type_id，
   Borrowed = ptr + 32 位 epoch）：vec3 继续内联，vec4 只能 boxed/删。结果：

| 场景 | 16B/12B | 32B | 变化 |
|---|---|---|---|
| trees | 0.674s | 0.748s | **‑9.9%** |
| nbody vec3 | 2.261s | 2.456s | **‑7.9%** |
| 粒子 vec3 | 0.396s | 0.467s | **‑15.2%** |
| vec4 积分器（boxed） | 0.778s | 0.432s | +80% |
| 重度 vec4（boxed） | 1.123s | 0.798s | +41% |
| mat4*vec4（boxed） | 0.265s | 0.174s | +52% |

语义：`vmdiff` 1200/1200、`m8diff` 25/34（与主线同）、order/tablediff/strdiff/
clidiff/difftest/mathdiff、ffi_host/object_host/table_host/multivm_host 全过。
唯一 `str_tests` T6 失败是测试自己依赖分配器地址复用（断根后表和串确实回收了，
但新 intern 复用了同一地址，`s2 != s` 不成立），不是语义回归。

**结论**：16B/12B 对 vec3/通用代码是 8–15% 的赢，但 vec4 要付 41–80%；
本项目保留 vec4，所以**主线继续 32B**。16B 分支只作为实验留着；如果哪天
主力负载变成"vec3 + 通用脚本、vec4 只做少量"，再把它捡起来。

### 向量主线收工（32B）

- `vecmath` 已进 CLI（`run_state` 里 `vecmath::open`），vec3/vec4/mat4 可用；
- 融合动词：`madd`、`normalize_add`、`length_sq`、`normalize_or_zero`、
  `reflect`、`mat4.transform_point/transform_dir`、`vec4.lerp`。**不是惰性
  求值**，是固定序列的普通函数；一次跨界做 2–3 次 glm 操作。
- 实测：vec4 积分器 3→2 次跨界 **‑21%**；重度 vec4 5→2 次跨界 **‑57%**
  （从慢 3.1x 到慢 1.33x）；mat4*vec4 与参考标量 Lua 打平（0.174 vs 0.165s）。
- 判据：`vecmath_selftest.lua` 两条装配路径 + negctl 的 5 条 vecmath 变异
  （add、transform_point、normalize_or_zero、reflect、cli 装配）。

### 剩下的优化面（都不是 Value 宽度）

1. **批量档**：宿主缓冲 + 内层循环进 C++，nbody kernel 实测 0.07s，比参考快
   十几倍；这是唯一能改"细粒度数值循环"数量级的东西。
2. **VM 指令/调用速度**：细粒度 vec4 仍慢 ~3x，主因是 VM 的标量差距（我们
   自己的标量也慢 3.3x），不是 FFI。perf 显示 `moveresults` 单值返回搬运在
   32B 下占 45%，16B 实验把它砍到 22%——但 vec4 的代价更大。
3. **更多粗粒度动词**：按"一次动作"切，不按运算符切；每加一个都要先量
   （mat4*vec4 打平就是证据）。

## 0.2e VM 指令分发：为什么慢、修了什么（2026-11-09）

### 症状与量法

同一台机器、同一份脚本、交替取 3 次最小值。标量基准（`/tmp/opencode/vmbench`）：

| 脚本 | 参考 Lua | 本侧（修前） | 倍数 |
|---|---|---|---|
| `loop_int`（30M 次 `x=x+i`） | 0.071s | 0.216s | 3.07x |
| `loop_flt` | 0.062s | 0.209s | 3.40x |
| `call`（20M 次函数调用） | 0.194s | 0.670s | 3.45x |
| `table_get` | 0.072s | 0.229s | 3.16x |
| `table_field` | 0.083s | 0.314s | 3.80x |
| `mixed` | 0.114s | 0.348s | 3.05x |

`perf stat` 把问题钉死到**指令条数**，不是 IPC：`loop_int` 每条字节码本侧
retire **91 条**机器指令，参考 **31 条**；IPC 两侧都约 5.5（本侧甚至略高）。
所以"慢"是解释器**每条指令干了三倍的事**，不是流水线效率差。

### 根因：每条字节码都重跑一遍外层状态机

旧 `execute` 是"一条指令一次 `for(;;)` 迭代"，循环头依次做：

1. `vm.cis().size() > entry`（取帧表、比较）；
2. `vm.gc_.urgent()`（GC 压力/不变式自检的派生位）；
3. `vm.pending().has_value()`（错误展开状态）；
4. `vm.cis().back()`、`ci.is_c`（C 帧分支）；
5. `ci.close_level >= 0 || ci.yield_pc >= 0`（yield/close 重入）；
6. `ci.pc` 读 → `ci.trap` 检查 → 取指 → `ci.pc = k+1` 写。

这些检查**每一条指令**都付一遍，实测循环头约 **60 条机器指令**（参考的
`vmfetch` 只有 `if (trap) ...; i = *(pc++)` 两条）。更糟的是 `ci.pc` 的
store→load 转发在**循环携带链**上：`pc` 写内存 → 下一条指令从同一地址读
→ 取指 → 间接跳转，每指令约 5 周期，正好对上实测的 ~16.7 周期/指令。

### 修法：帧内分发循环（参考 `luaV_execute` 的形状）

一个 Lua 帧连续跑，只有**帧切换**（`CALL`/`TAILCALL`/`RETURN*`）才回外层
状态机。帧内缓存三个**帧常量**：`code`、`k`、`pc`（`pc` 是局部变量，取指
不再读 `ci.pc`）；`ci.pc` 只在"会报错/会被外部读"的时刻写回（参考 savepc）。
帧切换用哨兵 `kFrameChanged` 返回外层重新取帧——**不能在 pop 之后碰 `ci`**。

关键点：`ci.pc` 的写回点不是每指令，而是每类慢路径：
算术 `*_rt` 之前（k+2，跳过 MMBIN）、`new_table`/`table_resize`/`adjustvarargs`
之前、回边（JMP/FORLOOP/TFORLOOP）的 `check_interrupt` 之前、`precall`/
`poscall`/`close_tbc` 之前。这些点都有对应的错误位置语义，逐条在代码里注释。

### 实测（`perf stat cycles:u`，交替取 3 次最小值；墙钟受机器负载影响大）

| 脚本 | 参考 | 修前 | 修后 | 修前倍数 | 修后倍数 |
|---|---|---|---|---|---|
| `loop_int` | 331M | 1005M | **678M** | 3.03x | **2.05x** |
| `loop_flt` | 292M | 1000M | **691M** | 3.43x | **2.37x** |
| `call` | 1019M | 3002M | **2528M** | 2.95x | **2.48x** |
| `table_get` | 333M | 1091M | **690M** | 3.28x | **2.07x** |
| `table_field` | 386M | 1450M | **1094M** | 3.75x | **2.83x** |
| `mixed` | 551M | 1677M | **1133M** | 3.04x | **2.05x** |

同一份语料里，`add20`（20 个连续 ADD）**‑42.8%**、`move2`（2 个 MOVE）**‑37.2%**
—— 说明砍掉的是**每指令固定开销**，不是某个 opcode 的特例。

游戏/向量基准（`tools/perf/bg` 与 `/tmp/opencode/vecbench`）：

- nbody：参考/本侧 **3.7x → 2.3x**（5.0s → 3.0s）；
- trees：**2.6x → 2.3x**；spectral：**2.9x → 2.1x**；
- vec4 积分器 0.411s → 0.356s；重度 vec4 0.819s → 0.702s；
- mat4*vec4 **0.152s vs 参考标量 0.165s（反超）**。

语义：`vmdiff` 1200/1200、`m8diff` 25/34（降门与全门）、order/tablediff/
strdiff/clidiff/difftest/mathdiff/floatdiff/lexdiff/parsediff/dumpdiff/
codediff/matchdiff/namediff/basediff/weakdiff/iodiff/osdiff/packdiff/utf8diff/
dbgdiff 全过；八网、`ffi_host`/`object_host`/`table_host`/`multivm_host`、
`vecmath_selftest` 全过。

### 还没修的部分（下一刀在哪）

修后仍是 2–2.8x，剩下的差距是**长尾的解释器工程**，不是单个 bug：

1. **`pc` 仍会落栈**：`step` 太大、活跃值太多，clang 把 `pc` 溢出到
   `0x18(%rsp)`，循环携带链又变成一次 store→load 转发。试过"传值返回"
   （代码膨胀到 116 指令/字节码，更差）和"去掉 `interrupted`"（1% 量级）。
   真要解决得走参考的**计算 goto + 冷路径 outline**：把慢路径拆成不内联的
   函数，让热循环的活跃值降下来，`pc` 才能留在 callee-saved 寄存器。
2. **字段提取**：`op/a/b/c/bx/sbx` 六件套在跳转表之前无条件算，约 10 条指令。
   改成每个 case 现算能省一点（实测只降 4% 指令、时间不变——因为瓶颈在
   循环携带链，不在吞吐）。
3. **`vm.s(i)` 两次依赖加载**：`cur->thread.stack[i]` 是"load cur → load
   stack.data → 索引"。参考的 `base` 是寄存器指针。要改就得引入"栈数据指针
   缓存 + 代际检查"，并在所有可能扩栈的调用后刷新（参考的 updatebase）；
   风险比这次高，收益约 10–15%。
4. **32B Value 的拷贝**：MOVE/LOADK/moveresults 比参考多搬一倍字节。这是
   16B 实验测过的固有代价（§0.2d），不再重复。

### 顺带修掉的判据 bug

`tools/hostsurface.py` 的 `scan()` 里 `for dirpath, _dirs, files in os.walk(...)`
**把累加器 `files` 覆盖了**，于是只返回最后一个目录的文件清单。主树一直绿
是因为目录项顺序恰好以 `spikes/m7` 结尾；worktree 的新 inode 顺序以
`spikes/m5` 结尾，负对照③当场判红（"只扫到 2 个宿主侧文件"）。这正是
"一个什么都没扫的检查器是满分选手"的现场。改成 `fnames` 后稳定扫到 7 个。

## 0.2f 计算 goto 原型：热分发把标量循环拉到 1.0–1.3x（2026-11-09）

§0.2e 的帧内循环把标量循环从 2.0–2.8x 拉到 2.0–2.8x（修前 3.0–3.8x），
但反汇编显示 `pc` 仍被寄存器分配器溢出到栈上：`step` 太大、活跃值太多。
这一刀按参考 `luaV_execute` 的形状做 **computed goto**（GCC/Clang 的
labels-as-values），把热 opcode 放进一个小函数 `run_hot`：

- 热 opcode（MOVE/LOADI/LOADF/LOADK/LOADFALSE/LOADTRUE/LOADNIL/GETTABLE/
  GETI/GETFIELD/ADD/SUB/MUL/ADDI/ADDK/SUBK/MULK/JMP/FORLOOP/CALL/RETURN0/
  RETURN1）在 `run_hot` 里用 `goto *tab[op]` 分发；
- 冷 opcode 返回 `Cold`，由 `execute` 的 `do_step` 交给 `step`；
- **`step` 只有一个调用点**（`do_step`）。这是关键：多一个调用点，clang
  就把 `step` 里的 lambda（op_arith/docondjump/op_order…）全部 outline，
  nbody/trees 实测慢 15–50%。单调用点 + 内联后，`run_hot` 的 pc/st/base
  才留在寄存器里。
- `goto *` 是 GCC/Clang 扩展；MSVC 走 `#if LUA_HAS_COMPUTED_GOTO` 的回退
  （只有 `do_step`，语义不变，少热分发这截）。

### 实测（`perf stat cycles:u`，交替取 5 次最小值）

| 脚本 | 修前/参考 | 计算 goto/参考 | 变化 |
|---|---|---|---|
| `loop_int` | 2.06x | **1.08x** | ‑47% |
| `loop_flt` | 2.37x | **1.34x** | ‑44% |
| `table_get` | 2.09x | **1.23x** | ‑41% |
| `mixed` | 2.08x | **1.22x** | ‑41% |
| `add20` | 1.68x | **1.00x** | ‑41% |
| `move2` | 1.86x | **1.29x** | ‑31% |
| `call` | 2.48x | **2.30x** | ‑7% |
| `table_field` | 2.95x | **2.12x** | ‑28% |
| nbody | 2.21x | **2.11x** | ‑4.7% |
| spectral | 2.36x | **2.11x** | ‑10.9% |
| trees | 2.39x | 2.48x | **+3.8%** |

`add20` 已经与参考打平；标量循环/表读/混合负载都在 1.0–1.35x。剩下三个
outlier 各有明确原因：`call` 是 CallInfo 136B + deque + moveresults 的
调用路径；`table_field` 是 t_get/mainposition/equalkey 的表查找；`trees`
是分配/GC 密集，热分发帮不上，且冷 opcode 多（SETFIELD/SETI/EQK 还是
step），有 ~4% 的回退。

### 原型期踩的两个坑（都写进注释了）

1. **`Cold` 必须返回"指令下标"而不是 `pc`**：execute 的 `do_step` 用这个
   下标重新取指。第一版返回 `pc`（= 下标 + 1），于是慢路径指令被跳过、
   下一条被执行——`itemCheck(tree.right)` 把函数当参数传，树递归无限深。
2. **`step` 必须只有一个调用点**：见上，多一个调用点就 outline lambda。

### 判据

- `hot-add-becomes-sub`（negctl）：把热 ADD 改成 SUB。`vm_tests` 抓到；
  `corpus-plain`（vmdiff 小样本）没抓到，登记为"部分漏"（不是盲区）。
- vmdiff 1200/1200、m8diff 25/34、全部差分网、八网、FFI 宿主、压力档
  （`--gc-stress --inv-check=8`）全过。

### 还没做

- 把 SETFIELD/SETI/SETTABUP/GETTABUP/EQ/LT/LE/FORPREP 也放进热表，
  把 trees 的 ~4% 回退抹平；
- 调用路径瘦身（CallInfo 尺寸/deque/结果搬运）；
- 表查找（t_get/mainposition/equalkey）的内联/瘦身。

## 0.2g 调用路径：先修 CallStack 的块分配（2026-11-09）

计算 goto 之后 `call` 是最慢的（2.3x）。perf 把大头钉在 `std::deque`：
`pop_back` 占 31%、`_M_push_back_aux` 占 5.7%。libstdc++ 的 deque 节点
= `512 / sizeof(CallInfo)` = **3 帧**，而 call 基准的调用深度只有 2 ⇒
每次调用都在 new/delete 一个 408B 节点。

改成 **32 帧一块的固定块**（块地址永不移动，`CallInfo&` 的稳定性与 deque
相同），push/pop 只移动下标；空块回收时留一块 spare 给 call/return 循环
复用。实测：

| 基准 | 修前/参考 | 修后/参考 |
|---|---|---|
| `call` | 2.29x | **1.92x** |
| `call_empty` | 3.29x | **2.79x** |
| `call_ret1` | 2.53x | **2.16x** |
| `call_c`（C 函数） | 2.55x | **2.14x** |
| `call_void` | 2.95x | **2.52x** |

其余基准（loop_int/table_get/mixed）不变（±2%）。

**剩下的 call 开销**（`call_empty` 的 profile）：`precall` ~35%
（ensure + CallInfo 构造 + 字段写 + trace_call）、`run_hot` 的帧切换
~27%、`execute` 外层循环 ~10%。参考的 `call_empty` 是 29.6 周期/调用，
本侧 ~83。下一刀是把 **Lua→Lua 的帧切换做成 `run_hot` 内部的帧循环**
（参考 `startfunc`/`returning`），省掉每帧一次 `run_hot` 调用 + 外层
状态机检查；估计再拿 15–25%。

## 0.2h 表查找：短串键的指针比较快路径（2026-11-09）

`table_field`（`s = s + t.x`）在计算 goto 之后仍 2.1x。profile：
`mainposition` 37% + `t_get` 12%——热 GETFIELD 的键几乎都是**短串常量**，
却走了 `t_get → getgeneric → mainposition → equalkey` 四层调用。参考有
`luaH_Hgetshortstr` 专用路径：短串是 intern 的，节点键与查询键可以按
**指针**比。

落地：

- `Collector::t_getstr`：短串专用查找（`key->hash & (nsize-1)` + 指针
  比较链走）；注意 Value 的 tt 带 collectable 位，判断要用
  `tt::novariant(key.tt) == tt::VSHRSTR`（第一版直接比 `VSHRSTR`，快路径
  从来没进过，table_field 一点没快——这是最容易静默失效的一格）。
- `getfield_hot`：**noinline** 的小 helper（短串走 t_getstr，其余 t_get）。
  为什么 noinline：把快路径 inline 进 `run_hot` 时 table_field 能到 427M
  （‑45%），但 spectral **+7%**——它不用 GETFIELD，纯粹是 `run_hot` 的
  布局/icache 被撑大了。noinline 之后 table_field 485M（‑39%）、
  spectral 回到 +0.2%，是更好的交易。
- `GETTABUP` 也进热表（全局访问是最高频的表查找形状）；`GETTABUP`/
  `GETFIELD` 的标签挪到 `L_return1` 之后，改善热布局。

实测（perf cycles，5 次交替取最小）：

| 基准 | 修前 | 修后 | 变化 |
|---|---|---|---|
| `table_field` | 795M | **485M** | **‑39%** |
| trees | 3.20B | **2.82B** | **‑11.9%** |
| nbody | 14.16B | **13.55B** | **‑4.3%** |
| spectral | 2.56B | 2.57B | +0.2% |

判据：vmdiff 1200/1200、m8diff 25/34、全部差分网、八网、FFI 宿主、压力档
全过。

## 0.2i 热 GETUPVAL：上值读取（2026-11-09）

nbody 的 profile 里 `OP_GETUPVAL`（冷路径）占 6.47%，`uv_ref` 再占 3.85%。
`bodies`/`math` 这类上值在真实代码里很热，而 GETUPVAL 只是
`closure->upvals[b]` + 开态解析到 owner 栈，本身没有副作用。把它放进
`run_hot` 之后：

| 基准 | 修前 | 修后 | 变化 |
|---|---|---|---|
| nbody | 13.57B | **10.94B** | **‑19.4%** |
| trees | 2.77B | **2.61B** | **‑5.7%** |
| spectral | 2.57B | **2.40B** | **‑6.5%** |
| `table_field` | 484M | 484M | 0% |

判据：vmdiff 1200/1200、m8diff 25/34、全部差分网、八网、FFI 宿主、压力档
全过；negctl 新增 `hot-getupval-wrong-index`（读 A 域而不是 B 域），
`vm_tests` 和 `corpus-plain` 双双抓到。

## 0.2j 宿主回调句柄 + extern 上下文（2026-11-17）

RGL 的物理脚本 system（`physics_script`，真实消费者）撞到两个**宿主侧**缺口：
每帧只能 `run("on_frame()")`（重新走 lexer/parser/AST/Proto、实参只能写全局表），
以及 extern 是裸函数指针、拿不到宿主对象（只能放文件静态 `g_context`，被 RGL 的
ECS 全局护栏点名）。补上之后 FFI 从"脚本调宿主"变成双向：

```cpp
st.Extern("spawn_box", world, &spawn_box);      // 脚本看到 spawn_box(x,y,z,...)
auto onFrame = *st.run_values(src).values[0].as_function();
st.call(onFrame, std::int64_t(frame), 1.0 / 60.0);
```

实现落点：`State::run_impl` 的"push → try_call → 收结果 → 生根 → 收栈"抽成
`call_pushed`，`run` 与 `call` **共用同一条错误/恢复路径**（两份迟早会不一样）；
上下文走闭包的一个额外 upvalue（只在有上下文时多一格，既有 extern 的 upvalue
布局与 `debug.getupvalue` 可观测面一个字节都不变）；契约清单加 `has_context`，
`arity`/`params` 仍只描述脚本可见面。

**两条边界是实测定的，不是推的**：

- **成员函数指针不在 v1**。Itanium ABI 上 pmf 是 16B（实测；普通函数指针 8B），
  而函数指针存在 8B 的 lightuserdata 里；虚函数里 pmf 还是 vtable 偏移，
  磨成 `void*` 就丢了 `this` 调整。自由函数 `R(*)(C&, A...)` 与无捕获 lambda
  （`+[](C& c, ...)`，`+` 承重：模板推导不看用户定义转换）覆盖同一需求。
- **签名判定拒绝普通引用**。否则"带上下文的函数按无上下文注册"会被 `decay`
  成按值聚合体而编过，运行期按值拷贝——注册能过、语义全错。
  `tools/ffisigcheck.py` 用"必须编不过"格钉着它。

负对照 7 条（全部实测响应）：`host-roots-not-marked` 扩到 `ffi-host`
（句柄与 `LuaValue` 同根，`collectgarbage` 后调用必须活）、
`lua-fn-liveness-message`（只影响诊断：摘掉后消息退化成 "different State"）、
**`handle-liveness-not-checked`**（安全性真网，摘掉是 heap-use-after-free，
手工施加变异实测 asan 报在 `lua_value_of`）、`call-reentrant-allowed`、
`extern-context-dropped`、`extern-contract-counts-context`（离线校验器抓签名面
泄漏）、`extern-has-context-not-recorded`。

**还没做的**：Lua stub 生成器（从契约清单 + libclang 的参数名生成
`---@param` 注解与 `---@return`，闸里用"重新生成 + 字节比对"防漂移）——
用户明确要，但排在 FFI 两件之后；libclang 类型表生成器仍是 M7 的剩余项。

## 0.2k 类型表与 Lua stub 的生成器（2026-11-17）

用户："看见硬字符串就头痛。" 于是把两类手抄消掉：`Aggregate<T>("T").Field<&T::x>()`
的字段表，和 Lua 侧的 `---@param`。两个生成物、一个入口
`tools/ffi/apigen.py`（`fields` / `stub` / `check`），AST 倒出在
`tools/ffi/sig_dump.cpp`（libclang 游标）。

**两个来源的职责是本题最容易做错的地方**：语义（脚本名/arity/返回值/可失败/
所有权/`has_context`）全部来自**运行时契约清单**（注册表是唯一真相源）；AST
只提供**参数名**——C++ 的函数指针类型里没有参数名，`__PRETTY_FUNCTION__` 也只有
类型。两边一对账，"清单 arity ≠ 头文件参数个数（`has_context` 时扣掉第一个）"
就在跑脚本之前红。

**所有权档由尺寸推**：≤16B → `Aggregate`（内联进 `Value`），>16B → `Boxed`
（VM 持有 UData 拷贝）。这条能从类型性质推出来，所以不是策略；非平凡类型会在
生成物的 `static_assert` 上编不过，那才是需要人写 `Borrowable/Owned/Shared` 的
地方。策略只剩两个注解：`/// @lua <name>`、`/// @ffi skip`。

**四条实测**（都写进了代码注释）：

- **`clang_isPODType` 太严**：`Vec3 { float x = 0; }` 有默认成员初始化器 ⇒ 默认
  构造非平凡 ⇒ POD=false，但它**trivially copyable**，`Aggregate` 完全合法。
  第一版拿它当"能否按值进出"的判据，把语料里的 Vec3 直接拒了。改成只看
  `sizeof`（所有权档），类型性质交给生成物上的 `static_assert`——**能由编译器
  判的不要自己判**。
- **注解必须按行解析**：语料里"钉住 `@lua` 映射"这句散文让子串匹配把名字读成
  了反引号。现在只认行首的 `@lua <name>` / `@ffi skip`。
- **两套标签词汇表**：契约清单的**参数**标签来自 `ffi::Label`（`int64/double/
  bool/string`），**字段**标签来自 `FieldInfo::kind`（`integer/number/float/
  boolean/extern`）。照 Lua 类型名去猜会把 `float` 当成未知类型（第一版就这么
  错了），而 `---@field pos extern` 又漏了真名在 `type` 里。
- **生成物不带 include/import**：它用 `lua::embed::State`，但把 import 写进去
  会让每个使用它的 TU 重复装配。约定是调用点先 `import lua.embed;` 再 include
  （clang 允许 import 之后 include 普通头）。
- **变异锚点要避开字符串字面量里的花括号**（2026-11-17 第二现场）：插桩模板要
  把片段搬进 `if (MUT) { … } else { … }`，而整文件的花括号配平检查会数到
  `"{\"name\":"` 里那个 `{`。整段锚点让 state 文件净花括号 +1，生成器拒绝落盘
  ⇒ 插桩档 0.1s 就红，而报错看起来像"模板写坏了"。只框 `arity` 那半句就好了。
  **一般规则：锚点尽量落在"一个表达式/一个子句"上，不要整段带字符串字面量的
  行。**
**判据**：`generated_api`（新 spike）只用生成的类型表注册，脚本读
`v.x/v.y/b.pos.x`，并走 `@lua` 改名与上下文 extern；`apigen check` 两份生成物
逐字节比对；`apigen --negctl` 七格（空语料、不支持的字段、被 skip 的依赖、
`@lua` 映射、arity 漂移、**真实 AST+清单**）。negctl 两条变异：
`contract-arity-off-by-one`（清单多算一个；`apigen` / `fficontract` /
`apigen-negctl` 三条探针同时响）与 `field-name-always-x`（名字不来自成员指针，
`generated-api` 在脚本第 4 行断言失败——手工实测确认不是编译错）。

**一条工具链事实**：`tool` 类探针永远跑**主仓库**那份 Python（分片树只放被编译
的 src），所以工具自身不能被源码变异打中；`apigen-negctl` 因此必须挂一条它**能
检测**的 src 变异（N7 用真实清单，`contract-arity-off-by-one` 会让它红），否则
它永远不会被 negctl 跑到。

## 0.2l embedding 的严格全局：一个量出来的洞（2026-11-17）

用户问"游戏脚本还该加什么语法"，我先量到一个洞：**strict 只在 CLI 里**。
`Parser::Options::default_strict` 默认 false，`luacpp` 的 main 打开它并用
`collect_global_names` 喂免声明名单；`embed::State::run` 两样都没做。实测
`foo = 1` 在 CLI 报 not declared、在 `ffi_host --run` 静默通过，而
`external_acceptance.sh` 打的那行"四件隔离——… + 严格全局"只是文案。

**修法不是加语法，是把已经存在的策略接到宿主 API**：

- `State` 的 `strict_` 默认 **true**（与 CLI 同一档）；`set_strict(false)` 退参考
  语义，作为"先跑起来再逐文件收紧"的迁移路径；
- 每个 strict chunk 解析前用 `collect_global_names` **现量推导**免声明名单
  （宿主先注册 extern、后加载脚本 ⇒ 脚本里直接叫它；不落第二份手写名单）；
- 首行 `--!strict` / `--!compat`：**只能收紧**（宿主严格时 compat 无效），
  第一行之外不认（不做全文扫描——"注释在哪儿生效"一旦成规则就是第二套作用域），
  且不移动错误行号。

三条副作用都是"这次本来就该发生"的：

- 测试里的跨 chunk 全局必须显式 `global`（`saved`、`g_store/g_borrow/g_code`）——
  这正是 strict 想让人看见的东西；
- **"探测全局不存在"的写法变了**：`io == nil` 现在是 parse error，必须写
  `rawget(_G, "io")`。外部档的白名单检查就是这么改的，也是 ADR-0011 的直接推论
  （名字不在名单里通常是笔误，而不是"故意探测它不在"）；
- `load()` 出来的 chunk 仍按参考语义解析。strict 是宿主入口的**编译期策略**，
  **不是沙箱边界**；这条写进 README 的已知限制。

判据：`ffi_host` 新增 10 格（默认档 / 未声明读 / 未声明写 / 宿主面免声明 /
`global` / 名单现量 / pragma 收紧 / 不能放宽 / 行号 / 兼容档）；negctl 4 条新变异
（默认档、开关没喂给解析器、名单没喂给解析器、pragma 不生效）+ 既有
`strict-predeclared-derivation-empty` 扩到 `ffi-host`，全部实测响应。
`external_acceptance.sh` 里那句"严格全局"现在有机器断言（`st.strict()`）兜着，
不再是文案。

RGL 侧要跟着改：`function on_start()` 是未声明全局的写 ⇒ 要么
`global on_start, on_frame`，要么按需求文档 §2 的目标形状
`local function on_frame` + `return` 出来再用 `LuaFunction` 持住。后者本来就要做。

## 0.2m 外部字段访问的内联缓存（2026-11-18）

用户选了 B1：不改 `ffi_val.member` 的写法，先把字段访问从"每次一次
`__index` C 调用 + 字段名查找"降到"类型 id 对上就按固定偏移读"。

**实现形状**：`RProto` 每条指令一格缓存（惰性分配，24B/格），存
`type_id / offset / kind / nbytes / field_type_id / extern_revision`。
四条带常量键的 opcode 接快路径：`GETFIELD`、`GETTABUP`、`SETFIELD`、
`SETTABUP`；`GETTABLE/SETTABLE` 的键是运行期值，暂不接（还要多存键身份）。

命中条件是三件事同时成立：类型 id 相同、注册表代数没变、`__index`/
`__newindex` 仍是 FFI 建的那两个内建 C 函数。**任何一条不成立就返回
false 交回通用路径**：借用过期/空、owned/shared 已 close、>16B 的 boxed
字段、值类型不匹配、未知字段/方法，全部不在快路径里复制错误文案——
`skip=` 的位置语义只由 `__index`/`__newindex` 的 C 帧负责。

**第一版只接了 GETFIELD/SETFIELD，闭包里的 `b.hp` 完全没变快**：它编译成
`GETTABUP`，不是 `GETFIELD`（实测 89ns 原样不动）。补上 GETTABUP/SETTABUP
之后才拿到下面的数。这是"按 opcode 接入"最容易漏的一格。

**实测**（同一台机器、A/B 交替、3 次取 min；基线 = 改动前 HEAD，
1–2×10⁶ 次循环；数字会漂，只作量级）：

| 形状 | 改前 | 改后 |
|---|---:|---:|
| `b.hp` 读（顶层 local） | 89.7ns | **10.9ns** |
| `b.hp` 读（闭包捕获，循环在闭包内） | 101.3ns | **18.1ns** |
| `b.hp` 写（顶层 local） | 86.9ns | **10.7ns** |
| `b.pos.x` 读（嵌套，两次字段访问） | 194.0ns | **37.7ns** |
| 同形状 Lua 表字段读（对照） | ~11–16ns | ~11–16ns |

⇒ 命中后的外部字段读已经和 Lua 表字段同量级；`t.pos.x` 仍付两次访问，
但每次都是快路径。

**负对照 3 条**（`ffi-host` 全部响应）：`extern-ic-ignores-index-meta`、
`extern-ic-ignores-newindex-meta`、`extern-ic-ignores-borrow-epoch`。
它们都先让缓存命中，再改环境/跨宿主边界——只访问一次字段是抓不到的。

**关于 ADR-0015 决策 8 的第三档（类型导向编译，~2ns）**：现在字段访问的
常数已经从 100ns 量级降到 10–20ns，第三档的边际收益只剩十几纳秒；而它要求
类型注解/全程序推断、布局变化重编脚本、冻结或守卫外部元表，与热重载冲突。
⇒ **先不纳入规划**，等出现"每帧逐字段、且字段访问仍占 profile 大头"的真实
消费者再谈。第二档的内联缓存已经把这笔账结了。

## 0.3 收尾：`trees` 追到底了，没有可修的地方（2026-11-04）

我原以为 `trees`（分配 + GC 密集）是三道外部锚里**唯一有独立机会**的一格。
追完之后结论相反 —— **它没有任何局部可修项**，差距全部来自解释器的每指令成本。

### 三条证据（缺一条都不算结论）

**① 两侧执行的 VM 指令条数完全相同。**
给同一份 `trees.lua`（N=8）套步长 1 的计数钩子：

```
参考:  trees 24240   VM指令 199395
本侧:  trees 24240   VM指令 199395
```

同样是 24240、同样是 199395。**不是"我们多做了功"**，是每一条都更贵。
（这个方法之前抓到过 `OP_NEWTABLE` 恒消费 `EXTRAARG` 的真偏差，所以它是有效的尺子，
不是走个过场。）

**② 剖析形状与参考几乎一致**（cycles 口径）：

| | 我们 | 参考 |
|---|---|---|
| 解释器主循环 | 63.1% | 56.9% |
| 哈希查找一族 | 21.1% | ~21.3% |
| 函数调用 setup | 8.7% | 8.8% |

连短字符串键的快路径我们也有（`equalkey` 先比指针、`mainposition` 用
`is_shr() ? hash : hash_long`），与参考的 `luaH_getshortstr` 同构。

**③ 分配与 GC 基本不占时间**：`malloc` 0.7%、`reallocate` 0.5%，
GC 的 `step`/`traverse` 在前 8 名里没出现。⇒ **`trees` 不是 GC 题**。

### 结论

`trees` 的 2.34x vs CPython **就是那个均匀的 ~2.6 倍解释器差距**，
只是被"CPython 自己也慢"稀释了（`参考/Python` = 0.89，参考 Lua 只快 12%）。
按 §0.1 的判据它**本来就过**（`参考/Python ≥ 0.8` ⇒ 放宽到 3.0x）。

⇒ **"贴线"不等于"有独立机会"。** 下一次想找局部优化时，先做 ① 和 ② 这两步，
不要从"哪个格子最差"倒推"那里一定有东西可修"。

## 0.4 这一夜买到的两条元教训（都比代码值钱）

**① 省指令 ≠ 省时间。** 同一台机器、同一个骨架：

| 改动 | 指令/字节码 | 墙钟 |
|---|---|---|
| 合并 `close_level`/`yield_pc` 两个分支 + `[[unlikely]]` | 132 → 92 | **−21%** |
| GC 三标志折成一个派生位 | 92 → 88 | **0** |
| 合并 GC+pending 两个相邻分支 | 88 → 87 | **0** |

同一件事从另一头看：把 `Value` 撑到 64B（流量翻倍）**指令数一条不差**，墙钟 +11%。
⇒ **判据要问"省掉的是不是分支/有没有解锁寄存器分配"，不是"省了几条指令"。**

**② "看起来像 OOM"必须先查计数。** 磁盘不足的症状（随机几片日志 0 字节、
其余全绿）与 OOM 一模一样。`/proc/vmstat` 与 cgroup `memory.events` 的
`oom_kill` 都是 0 时，下一条该查的是 **`df -h`**，不是继续猜信号源。
现在 `negctl` 开工前先量空间（`test.sh` 的 `negctl_require_space`），
失败会当场说"这不是 OOM"。

## 0.5 收尾状态（2026-11-04）

- 闸：`./test.sh full` 全绿、`./test.sh negctl` 全绿（`8cfae8c`）
- 性能：微基准几何均值 **2.55x**；外部锚 spectral **3.00x** / nbody **3.56x** /
  trees **2.64x**（相对参考 Lua）；相对 CPython 是 **0.72x / 1.37x / 2.34x**
  ⇒ §0.1 的三题判据**全过**
- `ADR-0008` 的收益侧**第一次有数**（§0.2）：值语义向量运算比 Lua 表向量快
  **4.5x**、比 CPython 快 **3.2–3.3x**
- 下一步唯一能同时动这三题的杠杆是**主循环重构**（把 `ci` 指针与 `pc`/`code`/`k`
  提到寄存器、帧切换显式化）。它**不是**"提一个变量"：`ci` 是每轮重新取的
  （`vm.cis().back()`），局部化必须连帧切换一起改。**有真实可能更慢**
  （实测：把 `urgent` 提成循环内赋值的局部变量，指令数 89 → 144）。
  要做就先在 `/tmp` 里当实验做，赢了才落。

## 1. 宪法（所有代码评审按此执行，无豁免）

1. **0-based 一切索引，无例外**：表、字符串、C 栈槽、错误消息里的数据位置、
   源码行号/列号（Q1 定稿：列即字符串位置必须 0-based，行随列；终端点击跳转
   是 CLI 格式化器展示层选项，不碰语义。见 DIALECT.md §3.1）。
2. **GC 对象没有所有权**。RAII 永不拥有 GC 对象；RAII 只拥有
   ①根句柄（析构 = 注销根，与对象存活无关）②非 GC 资源（内存池、文件、
   lua_State、parser 中间结构）。`__gc`/`__close` 走 GC 终结队列，不用析构器实现。
3. **协程帧纪律**：跨挂起点（`co_await`/`co_yield`）的局部变量不得持有 GC 指针；
   协程根注册在 **promise 成员**里——理由（M5 spike 实证修正）：`destroy()`
   挂起帧时挂起点在作用域的局部析构**会**运行（标准："控制视为离开函数"），
   但 GC 无法枚举散落帧堆的局部变量是否存活，promise 是唯一固定可发现的根集；
   每次恢复后重新 load 栈指针（M5 spike 实证：栈搬移后旧指针悬垂）。
4. **错误双通道，一个转换点**。
   - **Raise 通道（构造函数后门）**：构造函数与深层分配点允许抛 `lua::Raise`——
     全项目唯一允许的异常类型，语义 = `luaD_throw`（ldo.c:125）。抛出前错误值
     必须已压栈（`seterrorobj` 模式；OOM 复用预分配 `memerrmsg`）；`Raise` 载荷
     只有槽索引 + `DeoptReason`，永不携带 GC 指针。**只在保护边界 catch**
     （pcall/resume/API 边界/`lua_close`），VM 中途 catch 非法。
   - **expected 通道**：保护边界之间一切显式失败 API 返回 `std::expected`。
   - 保护边界是唯一 Raise→expected 转换点（对应 `luaD_rawrunprotected`）。
     理由：分配失败可发生在任意深处（Lua 用 longjmp 正是为此），expected 穿
     签名是有色函数地狱；C++ 异常严格优于 longjmp——展开跑析构器。
   - **健全性前提**：GC 对象先入 allgc 链再完成构造，构造函数抛 = 对象由 GC
     回收（不 double-free 不泄漏）。此后门仅在 GC 所有权语义下成立。析构器
     一律 `noexcept`（终结器仍走 GC 队列）。挂起帧永不"展开"，只会被显式
     销毁或恢复（宪法 3 不受影响）。
5. **C 函数永不 yield**。穿透 C 边界的 yield（`lua_yieldk` 机制）整个删除。
   yield 只发生在解释器循环（它本身是 C++ 协程）里。
6. **GC 逐行照抄 `lgc.c`**：三色增量 + 分代 + ephemeron 弱表，非移动。
   算法不动，只升级表达（位域颜色 → 强类型枚举，手工 gclist → RAII intrusive list）。
7. **FFI 类型化 + 属性化 + 零拷贝**（`pure`/`nothrow`/`leaf`/`reentrant`），
   禁止翻栈，禁止隐式拷贝与 table 跨界，见 §6 与 ADR-0008。
8. **解释器是参考实现**。未来任何 native 代码必须能在任意 safepoint deopt
   回解释器状态并得到相同结果。

## 2. 核心技术决策（论证过程见 docs/adr/）

| 决策 | 选择 | 被否掉的替代 | ADR |
|---|---|---|---|
| 索引基 | 0-based 方言，测试套件机械转换 | 保留 1-based | 0001 |
| 协程 | 每个 Lua 协程 = 一个 C++ 协程；VM 循环是协程体；CallInfo 链手动管理 | 每次 Lua 调用一个协程帧（调用开销 ×3~10） | 0002 |
| GC | 照抄 lgc.c，非移动，handle 架构（V8/JNI 式） | ZGC 式并发/relocation（load barrier 杀热循环，测试套件失效） | 0003 |
| RAII 边界 | 管根和资源，不管对象 | `unique_ptr<Table>` 式所有权（类别错误） | 0004 |
| 错误 | 双通道：Raise（构造函数后门，= luaD_throw 语义）+ expected，保护边界唯一转换点；`__close` 可恢复展开状态机（CIST_CLSRET 等价物） | 全 expected（有色函数地狱）；全异常（挂起帧析构不运行，语义不成立） | 0005 |
| 热循环 | 特权豁免区：裸 `Value` 栈槽直接操作（栈槽即根集） | 全 handle 化（热路径间接层不可接受） | 0004 |
| FFI | 类型化 extern 声明 + 属性，slot 0 起；**零拷贝硬指标**（见 ADR-0008） | 保留 lua_CFunction 栈协议 | 0006 |
| 值模型 | `Value`=32B，≤16B 数学类型/句柄非装箱 | 16B Value + 结构体装箱（LuaJIT 式 GC 压力） | 0008 |

## 3. 模块架构（C++23 named modules，粒度宁粗勿细）

```
lua.core   Value/Type/GCObject 头/Color/ArrayIndex/SlotIndex/limits
lua.err    Error/Expected/DeoptReason/可恢复展开状态机
lua.obj    TString/UTable(0-based 混合哈希)/mtag（Closure/UpVal 随 M5a 移入 state）
lua.num    数字 I/O（int_tostr/float_tostr/l_str2int/l_str2d）
lua.str    字符串机器（interning/长串/compare）
lua.gc     Heap/Root<>/根链表/写屏障/增量+分代状态机/error_fn 钩子
lua.lex    词法（ranges 友好，零拷贝 view）
lua.ast    AST 节点 + Arena（RAII 展示区）
lua.proto  字节码格式：32 位指令六格式 + opcode + Proto 结构（M4a）
lua.parse  语法 → AST + codegen 织入（lparser.c 镜像）
lua.code   codegen → Proto（lcode.c 移植）+ dumper
lua.state  VM/Thread/Coroutine/CallInfo/UpVal/Closure/RProto/error+pos_prefix/闭包工厂（M5a/M5c）
lua.ltm    元方法分发/rawarith/varinfo 命名回溯/字符串元表（M5a）
lua.vm     execute 单循环/全指令 step/precall-poscall/try_call（M5a）
lua.load   Proto→RProto→主闭包加载 + C 函数注册（M5a）
lua.api    新 FFI：类型化 extern + 属性系统 + 注册表（M5d+）
lua.libs   标准库（base/string/utf8/table/math/io/os/debug/coroutine）
lua.cli    解释器主程序
```

依赖方向严格单向：`core ← err ← obj ← {num,str} ← gc ← {lex,ast,proto} ← {parse,code} ← state ← ltm ← vm ← load ← {api,libs} ← cli`。
`lex/parse/code` 不依赖 `gc`（AST 是 RAII 世界，编译完成才生成 Proto 进 GC 堆）。
模块环 `state→vm→ltm→state`（CFn 需 VM 类型）用 call_fn/tryfunc_fn 函数指针在装配期（`vm::setup`）接通。

## 4. 里程碑

| # | 内容 | 退出标准 | 预估 |
|---|---|---|---|
| **M0** | 骨架：工具链验证、模块骨架、宪法/ADR 落地 | `./build.sh` 绿 + 冒烟（modules/coroutine/expected/ranges/concepts 全过） | 本次 ✅ |
| **M1** | 对象模型 + 分配器 + **GC 照抄**（增量+分代+ephemeron）+ 根句柄架构 | GC 单测：step/pause/原子阶段/弱表收敛；分配失败注入（ltests 移植） | 3 周 ✅ |
| **M2** | **差分 fuzz harness 先行**（第一周，链接参考 liblua 对拍，双方固定 seed）+ TString（interning/短串/长串，**hash 逐位照抄**——pairs/#t 可观测，ADR-0009 判据修正）+ 浮点 I/O（**算法移植 ✅**，引擎暂 snprintf/strtod，dragon4+fast_float 延 M7 且须过同一 floatdiff）+ UTable（0-based 混合哈希，rehash 边界规则重推；lstrlib 位置站点按 ADR-0009 纪律改造） | 差分 fuzz：同语义 1-based 脚本 vs 0-based 脚本结果一致；浮点 I/O 位相同 fuzz 通过 ✅；**pairs 顺序对拍（固定 seed）+ string 位置专项 fuzz 绿**（均 ✅，匹配器站点随 M6 复用同一对换算器） | 2 周 ✅ |
| **M3** | 词法 + 语法 → AST（RAII 展示区，`std::expected` 报错）——**M3a 词法 ✅ + M3b 解析器 ✅**（lexdiff 16024 例 + parsediff 16882 例零白名单；lex_tests 27/27、parse_tests 45/45；ADR-0010 定案） | 官方全部语法用例 parse 通过（`luac -p` 差分）✅ **达成**（34 官方文件 + 全部错误用例逐字节一致） | 2 周 ✅ |
| **M4** | codegen + 字节码格式 + loader/dumper——**M4a 字节码格式层 ✅**（ADR-0007；dump_tests 31/31 + dumpdiff 36/36 互斥）+ **M4b codegen 织入解析器 ✅**（lua.code 移植 lcode.c + codediff 1174 例零差异 + luacpp CLI 默认严格） | `luacpp -l` 输出可读 ✅；自举编译 M6 所需脚本（M4c loader 端到端待做） | 2 周 |
| **M5** | **VM：协程解释器 + 保护调用 + pcall + `__close` 可恢复展开**（全项目最高风险，先做 spike）——**M5a VM 底座 ✅**（lua.state/ltm/vm/load 四模块：execute 单循环 + Lua→Lua 压 CI 续循环 + C 函数 run_c 再入 + 可恢复展开状态机 + ltm 元方法/字符串元表 + varinfo 命名回溯 + 端到端 vm_tests 93/93）；**M5b-1 同步 `__close`/TBC ✅**（tbclist + 展开边界关变量，vm_tests 99/99）；**M5c-1 协程壳 ✅**（Thread/Coroutine，resume/yield 切 `cur` 指针；create/resume/yield/status/wrap/running/isyieldable，vm_tests 115/115）；**M5c-2 Stage 1-2 ✅**（yield 可穿 pcall：续延挂 CallInfo + 错误展开 findpcall；`coroutine.close` 全语义含"关自己不返回"/"关错死协程返原错误"，vm_tests 136/136）；**M5c-2 Stage 3 ✅**（可恢复 `__close`：关闭循环改为**数据驱动**——tbclist 本身即待关清单，`CallInfo` 记 `close_level` + 被推迟的 return，重入本帧续关后补做 poscall，等价参考的 CIST_CLSRET + u2.nres；vm_tests 145/145）**M5b-2a GC 接线 ✅**（Closure/UpVal/Coroutine/RProto 纳入 allgc + 根钩子 + 遍历钩子 + `collectgarbage` + vmdriver `--gc-stress`；4000 例语料压力下零差异；vm_tests 162/162）；**M5b-2b 写屏障与安全点收口 ✅**（① 屏障静态审计 + ② 加载期锚点与安全点 + ③ `collectgarbage("param")` 量化编码 + ④ `--max-mem`/memcap + ⑤ 三色自检扩到闭包/上值/线程/proto + ⑥ negctl 固化；当场修掉 8 个真 bug，含 `StepResult` 哨兵从 M1a 起就与工作量计数撞号）；**M5b-3 `__gc` 终结器 ✅**（GCTM 真调 Lua 闭包：0 结果 / 不许 yield / 报错只警告 / 可复活；顺手修掉分代模式从 M5b-2a 起"线程被涂黑 → 主栈不是根"的真 bug，并补 `--gc-gen` 差分档；vm_tests 173/173） | 递归/尾调用 O(1)/yield 跨多层 Lua 帧 ✅（尾调用 O(1) 10 万层；协程嵌套/`<close>` 跨 yield/yield 穿 pcall/coroutine.close/`__close` 中 yield ✅）；**M5 收官** | 4 周 ✅ |
| **M6** | 标准库：base/string/utf8/table/math → io/os → debug/coroutine。**顺序由 triage.py 的缺口排名定**：print/assert/string/math → 加载与模块系统（load/require/package/loadfile/dofile，是一整块）→ table/pairs/next/coroutine → setmetatable/getmetatable/collectgarbage → io/os/debug。**定位（已定）**：标准库是**面向差分测试的薄壳**，生产路径走 FFI，所以"够用即可"是默认档，不追求性能与完备性——但**语义规格不许将就**（见下方两条红线）。**M6 追加（2026-10-30，RGL 用户层改判，见 ADR-0008 档位节）**：① `open()` 必须**逐库可裁剪**（外部脚本档不给 io/os/debug/package；别只留一个 `openall`——档位差异只能体现在"开了哪些库"，不能是两台 VM）；② debug 库的**计数钩子**要做，它是每帧指令预算的底座，但**超限策略不在 M6**（在 M7） | 各库单测 + triage 覆盖率上升 + **只开白名单库能跑通一份外部样例脚本** | 3 周 |
| **M7** | 新 FFI + CLI（REPL、参数处理）+ **零拷贝验收基准进 CI**（ADR-0008：FFI 调用 ≤5ns+callee、Vec3 往返零分配、string_view 零拷贝）。**开工前先定 ADR-0008 的"开放提案"：可存储原生对象引用的三档生命周期（`borrowed`/`value`/`close`）**——含 `borrowed` 是否用世代句柄、`value` 门槛是否改 `trivially_copyable && trivially_destructible`、`close` 可否包引用计数（决定 `shared` 是否需第四档）。**M7 追加（2026-10-30 用户层改判，ADR-0008 档位节）**：① 宿主注册表 dump 出**机器可读清单**（注册表是契约唯一真相源，清单喂文档与校验器）；② **离线校验器最小版**——扫脚本调用点验名字存在 / 实参个数 / 参数形状。**为什么这条不能省**："契约破了编不过"是 C++ 脚本才有的性质，VM 动态派发下少传一个参数只有跑到才知道，没有这道离线检查那条优势在 Lua 层就是静默丢失；③ **每帧指令预算的策略层**（计数钩子的底座在 M6）：超限 Raise 落在哪、`<close>` 变量谁关、预算按帧如何 replenish | 嵌入示例：宿主注册 typed extern 并被脚本调用；microbench 达标；**外部样例脚本在四件隔离（白名单库 / 严格全局 / 内存上限 / 指令预算）下跑通且调用点被校验器验过** | 3 周（原 2 周，追加 ①②③）。**进度（2026-11-03）：追加项 ①②③ 全部完成**（①② = `VM::contract_json` + `tools/fficontract.py`；③ = 每帧指令预算，见切片 15）。**四件硬隔离全部到齐**：严格全局 ✅、指令预算 ✅（切片 15）、白名单库 ✅（切片 16：`Lib` 位掩码 + `Lib::External`）、堆上限 ✅（切片 17：`State::set_memory_limit`）。**M7 验收项"外部样例脚本在四件隔离下跑通"已达成**——`tests/m7/external_acceptance.sh`：白名单库 + 严格全局 + 帽 83872B（实测用量 41936B）+ 预算 458 条指令（实测 229 条），quick/full 两档 × 两个构建都跑。剩余：契约 B 静态检查、零拷贝基准进 CI（CLI 的 REPL 与 SIGINT 都已完成，见 §4 切片 18/19）。**类型表生成器（2026-11-17）：字段表与 Lua stub 已由 `tools/ffi/apigen.py` 从 C++ AST 生成（见 §0.2k）；`Extern` 注册行的 Lua 名字仍是策略，手写。**；另有已修限制——**同线程多台 State**（2026-11-08：Collector::ctx 取代 current_vm；同一台 VM 仍不可跨线程并发，见 AGENTS §7）。 |
| **M8** | 测试套件转换（`tools/dialect_trans.py`，用官方 lua 跑转换脚本）+ 全量绿。**风险已前置**：`triage.py` 实测参考侧 29/34 文件加 3 行前缀即可独立跑（可逐文件差分，不必先建 all.lua harness）；官方套件本身跑在 5.5 `global` 严格模式，与本方言 ADR-0011 同向 | 官方套件（转换后）100% 通过；`api/` 部分按新 FFI 重写 | 3 周 |
| **M9** | （独立项目）baseline copy-and-patch JIT，x86-64 先行 | deopt 一致性 fuzz：随机在 safepoint 强降，结果不变 | 另立项 |

总计约 5 个月全职。M5 是唯一可能推翻架构的里程碑——**开工顺序上先给 M5 做
一周 spike**（协程体 + 挂起帧销毁 + `__close` 展开的最小闭环），验证宪法 3/4/5
条能共存，再回头做 M1。

> **M5 spike：✅ 已完成（`spikes/m5/`，12/12 通过，asan/ubsan 干净）。**
> 宪法 3/4/5 判定共存。三个实证修正/确认进了文档：
> ① `destroy()` 挂起帧**会**运行挂起点在作用域的局部析构（此前"只跑 promise
> 析构"的说法是错的，已修 PLAN 宪法 3 / ADR-0002 / ADR-0004）；根进 promise 的
> 理由改为"GC 唯一可枚举的固定根集"。
> ② try 块内 `co_yield` 现行标准已合法（C++20 禁令被移除，clang 22/GCC 15
> 实测接受），但设计仍不用它——理由改为语义雷区与可审计性（ADR-0005 附录）。
> ③ 栈跨挂起搬移、裸指针悬垂、`__close` 中 yield 后继续展开（CIST_CLSRET
> 等价物）、挂起期 GC 根保活——全部实证。
> **结论：可以开工 M1（GC 照抄）。**

> **M1 进度：M1a ✅ + M1b ✅ + M1c ✅（gc_tests 50/50，asan 干净）——M1 金身大成。**
> M1a 三色增量核心：对象模型（`lua.obj`，tt 位布局忠实 `lobject.h`）、
> 分配记账 + debt、restart/propagate/atomic/sweep 状态机、前向+后向屏障
> （含无屏障 bug 复现对照组）、三色不变式校验模式、OOM→Raise 构造函数后门
> （半成品入链可安全回收，照 `luaH_new` 字段初始化顺序）。
> M1b 弱表/ephemeron：`traverseweakvalue`/`traverseephemeron`（hasww/hasclears
> 分流 + 交替方向）、`convergeephemerons` 定点循环（T14b 计数器证明被真实需要）、
> `clearbykeys`/`clearbyvalues`、死键留槽不断链、"串是值永不清除"语义。
> M1c 分代 + 终结队列（按用户妥协方案闭环，仅"调 Lua `__gc` 闭包"桩为 mock
> native callback）：7 个 age 迁移（NEW/SURVIVAL/OLD0/OLD1/OLD/TOUCHED1/TOUCHED2）
> 与跨代写屏障（前向→OLD0、后向→TOUCHED1）、`youngcollection`/`sweepgen`/
> `markold`/`correctgraylist`/`genlink`、`atomic2gen`/`minor2inc`/`entergen`/
> `fullgen`、`checkminormajor`/`checkmajorminor` 双向切换、finobj/tobefnz 链
> （`separatetobefnz`/`markbeingfnz`/`finalize_one`）、两阶段清理（不可达扫描→
> 转移复活→下轮扫荡）、复活对象 age 约束、`free_all` 关闭路径跑完全部终结器、
> OOM 紧急 GC 重试（`reallocate` 失败→紧急全量→重试一次）、ltests 风格内存
> 校验器（`tests/unit/mem_validator.h`：全局块链表全表校验 + 0x5A 投毒 +
> realloc 全有或全无 + osize 提示核对）压测 240 轮混合模式零泄漏。
> **asan 战果 ×3**：① 分配路径自动步进 GC 会在"新对象未挂根"窗口把它收掉
> （main.cpp 演示实测 UAF）——修正为 C 的契约：`luaC_newobj` 不触发步进，
> `condGC` 只在锚定点调用。此契约进 M5 VM 设计要点。② 紧急 GC 重试若发生在
> "表头已入链、子块再分配"的窗口，会收走构造者仍持有的半成品（UAF）——修正为
> 构造对 GC 原子化：子块先分配（失败自清）、表头最后分配入链、入链后无可失败
> 操作（C 靠 luaH_new 入链后不分配等价达成）。③ 测试回调捕获的局部量必须比
> Collector 活得久（`~Collector → free_all` 会跑完全部待终结器）——T18–T21/T28
> 把 `runs` 声明到 `Fixture` 之前。
> **M1 剩余（非阻塞，留待后续里程碑）**：`luaO_codeparam` 非线性 GC 参数（现用
> 线性近似，已注释）、ltests 完整移植（SIGALRM 注入等，M8 随官方测试套件）。

> **M2 进度：M2a ✅（TString 核心，str_tests 10/10，asan 干净）。**
> `obj::TString` 重写为 5.5.1 忠实布局（`shrlen` 有符号字节长/`LSTRREG` 标记、
> 短串数据内联于 `&contents`、长串 `contents` 指头后内联、falloc/ud 参与布局
> 待 M6 外部串）；`luaS_hash` **逐位照抄**（金标准向量由 lstring.c 函数体
> sed 原文提取 + gcc 编译生成，非转写）；interning 串表（MINSTRTABSIZE=128、
> 桶链 `u.hnext`、负载满倍增、`checkSizes` 稀疏减半、free 摘链、**死串复活**
> `isdead→changewhite`）；长串惰性哈希（extra 0→1，起点 seed）；`seed` 经
> Collector 构造入参（差分 harness 双方喂同一固定值，ADR-0009 判据修正的
> 验收机制）。STRCACHE 不移植（纯性能件，不可观测）。
> **M2 剩余**：差分 fuzz harness（链接参考 liblua）、浮点 I/O
> （dragon4+fast_float）、UTable 0-based 混合哈希 + rehash 规则重推、
> lstrlib 位置站点改造（ADR-0009 纪律清单）。

> **M2b-1：差分 harness 阶段 A ✅（tools/build_ref.sh + reftable/）。**
> 参考树只读复制到 /tmp/opencode/lua551 构建 liblua.a；refdriver 以固定
> seed 直连 `lua_newstate(f,ud,seed)` 执行操作 DSL（new/s/g/pairs/len，
> 键域 i/s/b/f——指针键因地址依赖排除），输出逐字节可拍观测。
> **阶段 A 验证（24 语料全绿）**：同 seed 双跑逐字节一致（固定 seed 确定性
> 成立，差分策略地基坐实）；异 seed 下成员/取值稳定、pairs 序与 `#t` 漂移
> 符合设计。**harness 首轮即抓到一条真实语义陷阱**：`#t` 有洞表是"任一合法
> border"且 `hash_search` 消费 seed——mixed 模式跨侧 `#t` 合法地不可比
> （整数键平移改变哈希部分探测序列），对拍矩阵据此定型：order 模式全量
> 逐字节；mixed 模式只拍成员/取值（k→k-1 映射）。语料固化于
> tests/diff/data/（M2b UTable 的 ourdriver 接入即用）。
>
> **M2b-2：UTable 0-based 混合哈希 ✅ + 差分对拍阶段 B ✅（96 语料全绿，
> asan 驱动同绿）。** ltable.c 机器全套移植：mainposition（hashint 的
> `% (size-1|1)` 非 2 幂混合、hashfloat=frexp、hashstr=hashpow2、
> hashboolean）、equalkey（短串指针即内容/长串内容比/死键残影）、getgeneric
> 链走、**insertkey Brent 变体**（占位者搬家/挂链接线——物理落位逐位对齐是
> pairs 顺序对拍的前提）、getfreepos（≥8 节点 lastfree 反向游标）、
> rehash 计数族（**0-based 重推**：countint/numusearray 按"所需容量 key+1"
> 入 ceillog2 切片；computesizes/arrayXhash(na≤3nh)/deleted+¼ 原样）、
> luaH_resize 次序严格一致（收缩重放消失切片→realloc→清新增切片→物理序
> 重放哈希→释放旧哈希）、luaH_next/findindex（**+1 泄漏点移除**：数组键 k
> ↔ 遍历索引 k+1）、luaH_getn 全家（lenhint 邻域试探/二分/hash_search 的
> seed 随机探测逐位照抄，count 语义轴 + 键换算 j↔j-1）。
> 方言平移定型：数组持键 0..asize-1；border=#t 元素个数（平移不变量）；
> 浮点整值键归一、仅 NaN 报错（inf 合法）。ourdriver + difftest 阶段 B：
> order 模式全量逐字节（含 pairs 序与 #t）、mixed 模式成员/取值（k→k-1
> 映射）——96 语料（48+48）一次转绿。
> **本阶段 bug 两枚**（均 harness 秒抓）：normkey 把非整浮点误判 NaN 报错
> （raise 放错分支）；T7d 硬编码对象尺寸预算随 Node 布局演进失效（改动态
> 测量）。
> **M2 剩余**：浮点 I/O（dragon4+fast_float）、lstrlib 位置站点改造
> （ADR-0009 纪律清单）+ string 位置专项 fuzz、`__len`/`__index` 等元表
> 接线随 M6。

> **M2c 进度：数字 I/O ✅（算法移植逐位对齐，floatdiff 3307×3 seed 全绿）。**
> `lua.num` 模块：`tostringbuffFloat`（**`%.15g`**→strtod 读回→`%.17g`、
> 整数外观补 ".0"）+ `luaO_str2num` 全机器（`l_str2int` 手写解析：十六进制
> 回绕不检查、十进制溢出落浮点；`l_str2d`：`strpbrk(".xXnN")` 模式检测、
> **5.5 显式拒 inf/nan**；C locale 钉死 ⇒ locale 回退分支恒等不移植）。
> **引擎薄层**（gfmt/pstrtod）：默认后端 snprintf/strtod——与参考字节相同
> 是本分（参考就跑在同一 glibc 上）；dragon4+fast_float 属 M7 性能冲刺，
> 验收 = `floatdiff.py` 原样重跑（算法层零改动即安全，本 fuzz 就是引擎
> 替换的安全网）。差分面：特殊位型（±0/inf/NaN 族/次正规/DBL_MAX）、
> 15g 读回成败带、指数扫描、随机位型、解析全谱（空白/符号/hex/溢出/
> 尾随垃圾/内嵌 NUL/非 ASCII）。`num_tests` 20 例钉住语义（无参考回归）。
> **本轮教训两枚**：① `LUA_NUMBER_FMT` 读串分支——luaconf 419 行 `%.7g`
> 是**单精度**分支，默认 double 是 452 行 `%.15g`（floatdiff 秒抓，
> ADR/DIALECT 同步修正——此前文档被我带偏）；② 驱动 unhex 循环 `i += 2`
> 配 `s[2*i]` 跳对丢字节——**harness 自身也要 fuzz**（本例症状"结果错位
> 漂移"极像被测方 bug，先验证工具再怀疑被测）。
> **M2 剩余**：lstrlib 位置站点改造 + string 位置专项 fuzz；
> dragon4/fast_float 引擎（M7）；元表接线随 M6。

> **M2d 进度：lstrlib 位置站点（非匹配器面）✅ + strdiff 7200 例全绿 ⇒
> M2 收官。** `lua.str` 模块：`posrelat0`/`getendpos0` 两个入口换算器
> （ADR-0009 站点 #1/#2——**posrelatI 的 pos==0 特例消失**、`len+pos+1`
> 变 `len+pos`、end 空区间哨兵 0→-1）+ sub/byte/find-plain（796/797 出口，
> 半开区间 `[s,e)` 按 DIALECT §2）。strdiff：6 seed × 1200 例（含内嵌
> NUL、省略位、全负索引）+ asan 驱动绿。匹配器依赖站点（718/814/815/
> gmatch/gsub/unpack/utf8lib）随 M6 接入——复用同一对换算器，核心零改动。
> **fuzz 抓到三枚真分歧**（全部定案入 DIALECT §2"quirk 消除"清单）：
> ① 参考 `byte(s,0)`（i=0+j 省略）返回空——j 默认取**原始** i 的 1-based
> 修正 hack 副产品，方言两端一致化后自然消失；② 参考 `sub/byte` 的
> `j=0` 表空区间 vs 方言"只取首字符"——**M8 转换工具对 end 位 j==0
> 须特判**（已记 ADR-0009）；③ `string.sub` 的 i 必填（byte 可省）——
> 生成器约束写反导致参考端 panic，秒抓秒修。
> **M2 总结**：TString（hash 逐位照抄+interning）✅、差分 harness
> （A 自洽/B 对拍/浮点/字符串位置四张网）✅、UTable 0-based 重推 ✅、
> 数字 I/O 算法移植 ✅、位置站点非匹配器面 ✅。遗留（不阻塞）：
> dragon4/fast_float 引擎（M7，验收=同一 floatdiff）、匹配器站点（M6）。

> **M3a 进度：词法器 ✅（第五张网 lexdiff 建成）。** `lua.lex` 模块：
> llex.c 忠实移植（长括号层级/CRLF 归一/全转义族含 \x \u \z \ddd/数字
> 扫描接 lua::num），方言定案 D1 行号 0-based（含 "starting at line N"
> 内嵌行号）、D2 `global` 非保留字（默认 compat 模式净效果）。错误
> 消息逐字节对齐 `luaG_addinfo`+`lexerror`（chunkid 三形态+60 字节截断
> 照抄 `luaO_chunkid`；near 文本 NUL 截断语义照抄）。lexdiff 参考端
> **直接驱动 liblua 内部 luaX_next**（f_parser 同款 anchor 表初始化），
> token 种类/seminfo（含 double 位模式）/行号/错误体全入拍；语料 =
> 边界清单+随机汤+官方测试套件 34 文件（`tools/fetch_tests.sh`，
> lua.org tarball sha256 钉死）——16024 例零差异，负对照三突变秒抓。
> 前端架构定案入 ADR-0010（arena+平凡析构节点、AST 零字节码概念、
> goto 验证 pass 的错误时序对齐、Span+行表、标准合规 TRY 宏）。
> **M3b 进度：解析器 ✅ + parsediff 16882 例全绿零白名单 ⇒ M3 收官。**
> `lua.ast`（分块 bump arena + 平凡析构节点 + arena Vec + sexp Printer）与
> `lua.parse`（lparser.c 全产生式 + 解析期语义全套：const/close 属性与
> 只读检查、goto/label 块级解析（closegoto/solvegotos/undefgoto/
> jumpscopeerror 逐点照抄）、checkrepeated、global 严格模式三态扫描
> （preambular/-1/-2）、"_ENV is global"、命名 vararg、MAXVARS、C 栈
> 深度）。**M3 退出标准达成**：官方 34 文件双侧 parse 一致通过 + 全部
> 错误用例消息逐字节一致（行 0-based 映射）。
> 移植中钉死的可观测细节：① **luaK_semerror 双通道**（lcode.c:43）——
> 语义错误**无 near 且行号回退 lastline**，与语法错误分通道；② label 块尾
> `last`-optimization（`::l::` 是块内最后语句时局部视为已出 scope——
> `do goto l local y=1 ::l:: end` 合法而补一句 `x=2` 就报跳进 scope）；
> ③ leaveblock 内部次序（逻辑收缩→brkn 标号→solvegotos（读"已移除但
> 物理仍在"的 actvar 条目）→undefgoto→物理收缩）；④ `goto break` 写不
> 出来（break 保留字；brkn 机制纯内部）；⑤ C 栈边界双侧同点（198 过
> 199 挂，ccalls_base_=0 恰好吻合，边界扫描语料钉死）。
> 自抓 bug 三枚：Arena::alloc grow 后未重算 base（堆腐蚀，asan 秒抓）；
> str_checkname 返回被 advance 覆写的 token 视图（悬垂）；类内声明+定义
> 双份（两编译器均拒——ill-formed，记忆修正）。
> 负对照三突变（last-optimization 关闭/严格模式失效/C 栈基线偏移）全部
> 秒抓。parse_tests 45/45（sexp 快照 + 全部语义错误消息钉死）。
>
> **M4a 进度：字节码格式层 ✅。** `lua.proto`（32 位指令六格式 + 85 opcode
> 机械提取 gen_opcodes.py + Proto RAII + get_func_line/abslineinfo 照抄）
> 与 `lua.dump`（ldump/lundump/luac-printer 三移植：MSB varint/zigzag/
> 字符串去重/对齐/探针自检照抄；方言三点=版本 0xD5 双向互斥、linedefined
> zigzag（主 chunk -1）、行号 0-based；错误消息族逐条照抄）。反汇编器 =
> luac -l 逐字符同格式方言化五点（pc 0-based/行哨兵 >=0/main 判据 -1/
> locals 去 +1/跳转注释 -1）。ADR-0007 定稿；DIALECT §5 同步（"新魔数/
> RK 重推"草记作废）。`dump_tests` 31/31（往返/strip/去重/14 种错误消息/
> get_line 机制/反汇编 golden/互斥正向）+ `dumpdiff.py` 36/36（官方 34
> 文件参考产物→本侧必拒 + fixture 自洽 + 参考拒本侧）。
> 教训固化：**往返测试测不出对称编码错误**（create_sj 漏 excess-K 偏置
> 全绿，golden 抓的；UBSan 抓 extraargc 溢出）——机制测试必须配绝对值
> 锚点。

> **M4b 进度：codegen 织入解析器 + 第七张网 codediff + luacpp CLI ✅。**
> 架构裁决：codegen **不是**独立 AST pass——参考 lparser.c 的发射顺序
> （FuncState 栈/expdesc/patchlist/lastline 快照/goto 补丁时序）就是解析器
> 状态，故 `lua.code`（lcode.c 全移植：kcache 去重语义、折叠、MMBIN 伴生、
> lineinfo/abslineinfo、CLOSE 交换、ERRNNIL、luaK_finish）由 `lua.parse`
> 在参考同款调用点驱动，AST 并行构建供工具用。错误三通道：syntax_error
> （带 near）/sem_error（无 near，行=lastline）/cg_run（growaux 溢出裸
> 消息 → ERRRAW 对端）；codegen 内部错误 = CodegenError 异常（参考
> longjmp 等价物），parse_chunk 边界捕获转 expected（ADR-0005 注记）。
> codegen **常开**（无开关）：parsediff 的 CODEGEN_LIMITS 白名单变真实
> 对拍（0 触发）。luacpp CLI：-p/-l/-ll/-o/**默认严格**（ADR-0011 翻转
> 落地）+ --lua55-compat；loadfile 语义照抄（BOM + shebang 补行）。
> 第七张网 `codediff.py`：参考 `luac -l -l -p` vs `luacpp --lua55-compat
> -l -ll`，机械映射=参考值 -1（pc/行/跳转目标/locals/头部），指针剥除；
> 另含 dump 往返自洽 + 严格变体（同行 `global *; ` 前置零漂移）。语料
> `codegencorpus.py` = 28 模板（折叠边界/kcache ±0/abslineinfo/iwthabs/
> TBC-CLOSE/ERRNNIL/GETI 键类/tailcall/多返回值/vararg/goto）+ 随机合法
> 程序。**首跑即抓出 4 个真 bug**：TFORCALL 打印 A C（参考 luac.c:630，
> M4a 打印器漏特例）、restassign 逗号分支漏 storevartop（`f, X = nil`
> 丢 MOVE）、`intop` 无符号移位（`-1 >> 1` 折叠错成 -1）、映射器单复数。
> 1174/1174 例零差异（含官方 34 文件全指令流逐字节一致）。
> 教训再固化：**打印器/编码器必须被外部绝对值锚点测**——dumpdiff 的
> 自洽测不出 TFORCALL 格式错（双侧同错），codediff 对参考才抓得住。

> **M5a 进度：VM 底座 ✅（lua.state + lua.ltm + lua.vm + lua.load 四模块，vm_tests 93/93 端到端，asan 干净）。**
> 架构落地（承 M5 spike S4/S5 形态）：`execute` 单循环；Lua→Lua 调用压 CI
> 继续循环（原生栈 O(1)，尾递归 10 万层实证）；C 函数经 `run_c` 同步执行、
> 其再入 `VM::call` 用 C++ 递归（c_calls≤200 → "C stack overflow"）；`Raise`
> 只在循环边界转 pending 值，展开状态机到本循环入口帧重抛给 C 调用方
> （pcall = C 函数 try/catch）。协程壳延后 M5c。模块环 state→vm→ltm→state
> 用 call_fn/tryfunc_fn 函数指针在装配期接通；RProto（常量 intern 成 Value）
> 在 lua.state，loader 在 lua.load。**UpVal 持栈槽索引**（非指针）免疫栈
> vector 搬移（宪法 3）；闭包/上值 M5a 不走 GC（VM deque 持有、只泄漏不悬垂），
> 闭环回收随 M5b。
> **首跑抓出的真 bug（差分纪律的胜利，每条都有 vm_tests 锚点）**：① lvm.c
> 本地宏 `KB(i)=k+GETARG_B`（**非 Bx**，遮蔽 lopcodes）——SETFIELD/SETTABUP/
> EQK/MMBINK 用 k[b]、arithK/bitwiseK 用 k[c]，首稿误用 k[bx]；② 元方法调用
> 前未 `savestate`（参考 `Protect→L->top=ci->top`，lvm.c:1157）——call_tmres
> 在 vm.top（=base）push 踩了 R[0]，字符串算术全废；③ RETURN0/RETURN1 把
> kMultRet 当 0 结果——`return f()`（f 返 1 值）丢结果，正解是 nres=-1 让补位
> 循环自然不跑；④ SETFIELD/SETI/SETTABLE/SETTABUP 快路径漏检 `__newindex`
> （参考 pset 仅覆盖已存在键，新键走 finishset）；⑤ concat 空串检查未先判
> `is_string` 就 `gc_value` 解引用——`1 .. 2` 崩；⑥ typeerror op 串 "call a"
> 多带 " a" → "call a a nil value"；⑦ l_strcmp 段前缀比较（"ab"<"abc"）。
> 方言运行时差异钉死：GETVARG（`...r[k]`）**0-based**、命名 vararg 表数组段
> 0-based 而 `t.n` 不变、错误位置行号 0-based（哨兵 -1）、C 库函数报错取
> **level-1 帧**位置（`luaL_where(L,1)`：该帧是 C 帧则不加前缀）、非串错误值原样透传。
> 教训再固化：**参考宏名会遮蔽 lopcodes 同名宏**（KB/KC/RKC 在 lvm.c 本地
> 重定义）——移植 VM 操作数必须逐条对 lvm.c 的本地宏，不能信 lopcodes.h。
>
> **第八张网 vmdiff（VM 运行时差分）✅**：M5a 落地后建，喂参考 lua 与本 VM
> 同一份基无关 + 无 stdlib 程序逐字节对拍返回值/错误（错误行号映射 -1）。
> 又抓出 7 个真 bug（concaterror 操作数选择、finishget/finishset/GETI 传局部
> 拷贝致 varinfo 丢后缀、float mod 误报 n%0、call_tm 栈重分配悬垂、
> to_integer_ns 越界 cast UB、字符串元表缺 __index 占位）。战役 6000+ 例
> （含 9 类元方法）regular + asan 零差异。**教训：3000 行 VM 仅 93 手测远不够，
> 差分网才是命根子——M5a 的 14 个 bug 里 7 个是 vmdiff 抓的。**
>
> **M5b-1 / M5c-1 进度：同步 `__close` + 协程壳 ✅（vm_tests 115/115）。**
> M5b-1：`OP_TBC`/`OP_CLOSE`/`OP_RETURN` 的 k 标志/`OP_TFORPREP` + ltm 的
> call_close/close_tbc + state 的 tbclist 与 `closeprotected` 展开边界钩子
> （可恢复版 `__close` 中 yield 随 M5c-2）。
> M5c-1 架构：**per-协程状态抽成 `struct Thread`（stack/cis/top/pending/
> openupvals/tbclist），VM 持 `Coroutine* cur`**；共享态（gc_/globals/元表/
> 对象存储/c_calls/钩子）留 VM 直接成员，切换不动。resume/yield **只切 cur
> 指针**——main 的数据在协程运行期完全不动（swap 式靠"deque swap 保元素地址"
> 侥幸有效但脆，且 GC 接线需要"多个稳定 Thread 对象"的形状）。协程不是 OS
> 线程：单 OS 线程 cooperative，C 函数仍走 C++ 递归（参考自身模型）。
> yield 建模为"延迟返回的 C 调用"：抛 `Raise{Yield}`，yield 调用留在 cis 上、
> 实参留在栈上，resume 捕获后切回 cur；下次 resume 把实参写回落点并 poscall
> 收尾再 `execute(entry)` 续跑。`execute` 的两处 catch 对 Yield **原样上抛**
> （保留整条 Lua 调用链），`try_call` 把 Yield 转成 "attempt to yield across
> a C-call boundary"（M5c-1 限制：yield 不跨 pcall，CPS 续延随 M5c-2）。
> **两个索引世界专属的坑（各配负对照，缺席必挂）**：① 开态 `UpVal` 只存槽
> 索引不够，必须存 **owner 线程**——切线程后 `vm.s(p_slot)` 读的是当前线程的
> 栈，协程闭包读写外层局部全错位（8 个协程测试同时挂）；② `return yield(x)`
> 编成 **TAILCALL**，而尾调用对 C 函数**不推 CI**，所以挂起点不能从
> `cis.back().func+1` 反推，须由 yield 记在协程上（否则取到被替换帧的首参）。
> 另修：C 库函数错误位置是 **level-1 帧**（`luaL_where(L,1)`），不是"最近的
> Lua 帧"——`pcall(resume, "x")` 时 level-1 是 C 帧，参考不加前缀。
> 已知偏差（M6 前不修）：① 参数类型错误里的函数名，参考走 debug 库
> `pushglobalfuncname` 全局面搜索，本侧用调用点字面名。**M6 已局部止血**：
> coroutine 库的 6 个函数改成写死限定名（`'coroutine.status'` 等，实测与参考
> 逐字节同），但通用机制（任意 `f = coroutine.status; f(0)` 时参考仍报
> `'coroutine.status'`，本侧报 `'status'`）要等 debug 库；② "C stack overflow"
> 的**触发深度**两侧恒定偏移 3（参考 197/本侧 200，pcall 与嵌套 resume 两种
> 形状都是 +3，非累积），因每级 C++ 帧数不同；消息与级联形状逐字节同形，
> 官方 `errors.lua` 只卡 170<n<300 的窗口，不受影响——故此用例**不入** vmdiff
> 语料（会因深度不同而伪差异）。
> **另修一处崩溃**：`resume_into` 的续跑路径直接 `execute()` 不加 C 调用计数
> （yield 抛出时 `call()` 的 RAII 守卫已解退），"嵌套 resume 链"（官方
> `cstack.lua` 的 *nesting of resuming yielded coroutines* 形状）就此逃逸限深、
> **原生栈溢出 core dump**。参考在 `lua_resume` 里显式 `nCcalls++`；本侧补
> `CCallGuard`（V55 防复发，负对照=摘守卫直接 SIGSEGV）。
>
> **M8 风险前置：官方套件分诊 `tools/reftable/triage.py` ✅**（把"到时候才知道"
> 变成现在的已知清单；不要求通过）。三件事：① 静态符号缺口（"我有什么"由
> `vmdriver --check-globals` 从二进制导出，不手维护清单）→ M6 施工顺序；
> ② 每文件"离能跑多近"（需/缺/覆盖率）；③ M5c-2/M5b 形状清单（官方压在哪）。
> **建工具当天就回本**：查出 `main.lua`/`all.lua` 编译失败不是语言缺口，而是
> **驱动缺口**——shebang/BOM 跳过（`luaL_loadfilex` 的 `skipcomment`）只在
> luacpp CLI 里有、`vmdriver` 没走。已把 `loadfile_semantics` 提到 `lua.parse`
> 共享（P10a-g 钉住"跳 shebang 但保留换行以维持行号"）。
> **分诊结论**：
> - 参考侧 **30/34 个官方文件加 3 行前缀即可独立跑**——M8 不必先建全 all.lua
>   harness，可以逐文件差分。剩下 4 个**没有一个**是参考实现的问题，逐个查过：
>   `bitwise`/`cstack`/`locals` 要 `require` C 测试模块（`bwcoercion`/`tracegc`），
>   `all.lua` 是总控 harness 本身、不该加前缀（加了反而 "global 'Message'
>   already defined"）。triage 现把这两类分别标 `NEEDC`/`HARNESS`，并单列
>   "**真失败**"一行——现在为空。
> - **资产缺口（M8 的硬前置）**：官方 release 测试 tarball 的 `ltests/` 只有
>   `ltests.c` + `ltests.h`，而 `ltests.c` 是**测试版解释器**（无 `luaopen`），
>   不是可 require 的模块。`tracegc.c`/`bwcoercion.c`/`cstack.c`/`exception.c`
>   只在 lua git 的 `ltests/` 里。不取回来，`bitwise`/`cstack`/`locals`/`all`
>   这 4 个文件在任何实现上都跑不了。
>   **教训**：报告里的"N/M"必须先问清每个失败的真实原因再报数——我第一版把
>   这 4 个笼统写成"参考侧也 FAIL"，读起来像参考实现有 bug，实际是我们自己的
>   前缀和资产缺口。triage 取错误消息用的是输出**最后一行**，恰好是最没信息的
>   `[C]: in ?`，掩盖了真因；已改为 NEEDC 时直接标注缺哪个模块。
> - 官方套件**本身就跑在 5.5 的 `global` 严格模式里**（`global <const> *` 通配
>   预声明 + 逐个 `global` 放行），且本侧解析器已支持该语法 → ADR-0011 默认
>   严格与官方套件方向一致，M8 无需反向改造。注意 `global` 是**逐 chunk** 生效
>   （实测：主 chunk 声明不影响被 dofile 的 chunk）。
> - M6 顺序（需要它的文件数）：print 33 / assert 32 / string 32 / math 26 /
>   **require 25 + load 23 + package 4 + loadfile 4 + dofile 3（模块与加载系统
>   是一整块，比"函数库"重）** / table 22 / debug 19 / setmetatable 19 /
>   collectgarbage 18 / _G 18 / pairs 16 / coroutine 16 / getmetatable 13。
> - M5c-2/M5b 验收形状（出现次数 → 状态）：`<close>` 108（locals 78、
>   coroutine 15）→ 同步版已有；`__gc` 27（gc 23）→ 待做（M5b-3）；
>   `coroutine.close` 15 → **已实现**（M5c-2 Stage 2，V65-V74 + 语料
>   coclose 模板）；协程内 error 12 → 已有；recoverable error 后 resume 10 →
>   已有（Stage 1 的 findpcall 收口）；**yield 在 `__close` 内 5** → **已实现**
>   （Stage 3，V75-V83 + 语料 closeyield 模板）；yield 跨 pcall 3 →
>   **已实现**（Stage 1）。据此定的 M5c-2 实现顺序：CPS 续延机制 →
>   `coroutine.close` → 可恢复 `__close` → yield 跨 pcall（后者官方仅 3 处，
>   排最后，与直觉相反）。**M5c-2 四步全部完成。**
> - **Stage 3 的关键设计**：关闭循环**不能是 C++ 循环**——`__close` 里 yield
>   展开时循环状态一起销毁，剩下的 tbc 变量永不关闭。改成数据驱动：tbclist
>   本身就是待关清单（逐条弹出，天然可重入），`CallInfo` 只记"本帧卡在关闭
>   中"（`close_level`）和被推迟的 return（`ret_ra/ret_n/ret_np1`），重入本帧
>   先续关再补做 poscall。等价参考的 CIST_CLSRET + `ci->u2.nres`。
>   顺带修掉两个真 bug：① `closeprotected` 无差别 catch 把 `Raise{Yield}` 当
>   "新错误"继续关 = **吞掉 yield**；② 收口关闭（错误展开到 pcall 边界后才关）
>   被打断时，错误值**必须搬离栈**——它住在 top 之上才不被 `__close` 踩掉，
>   而那个位置恢复后随便一次 push 就冲掉，故存 `CallInfo::cont_errval`。
>   **这条对 M5b-2 有直接含义**：凡是"藏在 C++ 调用栈里的活状态"都是将来的
>   GC 根遗漏，Stage 3 顺手消掉一处。
> - 另：M5b-2 的 `UData` 布局需预留 **per-type 归属位**（外部拥有：不标记、
>   不回收），否则 ADR-0008 开放提案的 `borrowed` 可存储句柄会被 tracer
>   误当可回收对象。现在加零成本，事后补是 GC 触骨改动。

> **M5c-2 Stage 3：可恢复 `__close` ✅**（vm_tests 145/145，V75-V83；语料
> closeyield 模板 5 变体；vmdiff regular + asan 零差异）。11 个 y 探针全部与
> 参考逐值一致，含最刁的 y11（错误展开到 pcall 边界 → 边界上关 `<close>` →
> `__close` 里 yield）。
>
> 教训固化：**探针只能用参考侧和本侧都有的原语**——y05/y07 最初"失败"是因为
> 我在 `__close` 里写了 `("2"):upper()`，而 string 库是 M6 还没做，跟关闭机制
> 毫无关系。当时据此得出的"根因"和"还剩两个失败"都是假的，差点照着假根因去
> 改代码。判据：探针失败先问"这条表达式在**别的位置**跑通吗"，再谈机制。
>
> 教训再固化：**每个正向断言配负对照，也顺带抓自己的死代码**——我给 c_pcall
> 加了 `cont_err = (close_level >= 0)` 并写了段自信的错误注释（"否则 pcall 假
> 报成功"），负对照 D 把它改回 `false` 后 V82 **照样通过**：真正承重的是
> `close_at_boundary` 末尾的 `cont_err = true`，我那行从未生效。已删。
> 没有负对照，这段"看起来修了 bug"的代码会一直活在里面误导下一个人。

> **M5b-2a：GC 接线（收集器终于看得见 VM）✅**（vm_tests 165/165，V84-V96；
> **差分语料 4000 例在 GC 压力模式下零差异，regular 与 asan 双构建各两轮全绿、
> asan 零报告**）；Closure/UpVal/Coroutine/RProto
> 从"VM 的 deque、只泄漏不悬垂"改成 Collector 分配 + 挂 allgc；`collectgarbage`
> 落地（stop/restart/collect/count/step/isrunning/generational/incremental）；
> vmdriver 加 `--gc-stress`（`VMFLAGS=--gc-stress` 喂 vmdiff 就是全套件的 GC
> 压力网）。
>
> 结构落点（依赖方向 core←obj←gc←state，gc 认得 tt 常量但认不得 state 的
> struct）：**结构性决策全留在 gc**（谁该是灰的、线程要回 grayagain、开态上值
> 不定黑——都只依赖 tt），只有"读我不认识的 struct 的字段"注入成 5 个裸函数
> 指针（`Collector::Ext`）+ 一个根枚举钩子。参考的 `getgclist`（lgc.c:163）
> 本来就是个按 tt 的 switch，所以这不是妥协，是同构。
>
> 照抄参考时挖出来的事实，每一条都是踩过的坑：
> 1. **轻 C 函数值不带 collectable 位**（lobject.h:668 `setfvalue` 用裸
>    `LUA_VLCF`，对比 `setthvalue` 的 `ctb(LUA_VTHREADED)`）。M5a 误加了 ctb，
>    在"没人按位判断"的年代无害，接上标记路径立刻变成"拿宿主函数指针当
>    GCObject 标"——直接段错误。**GC 接线上来的第一个真 bug。**
> 2. **压力模式必须挂在安全点，不能挂在分配上。** 我第一版把 step 挂在
>    `reallocate` 上"每次分配扫一步"，看着最激进，实际是**自己制造悬垂**：
>    参考的不变式正是"新建对象在挂上根之前不会遇到 GC"（`luaC_newobj` 不触发
>    GC，只有 `luaC_checkGC` 触发）。改挂 execute 循环头之后才有意义。
> 3. **`checkGC(L, ra + 1)` 里那个 `ra + 1` 是承重的**：宏在推进 GC **之前**做
>    `L->top = (c)`。OP_CLOSURE 建出来的闭包此刻只存在于 ra 槽、而 ra 可能在
>    top 之上（活区外），不抬 top 就是"标一个还没人引用的对象"→ 当场扫掉
>    （实测 V35 的 `__close` 闭包凭空消失）。
> 4. **`traversethread` 清"top 以上死切片"的前提，是 top 覆盖全部活局部变量。**
>    参考靠编译器把局部排在槽位低端、临时值排在高端而天然满足；压力模式在任意
>    指令边界扫，前提就塌了（`local x = 0 for i=1,5 do x = x+1 end` 全程没有
>    一次调用，x 被清成 nil）。参考遇到同样问题（hook 能在指令中间进来）的解法
>    是 ldo.c:455 的 `L->top.p = ci->top.p; /* protect entire activation
>    register */`——照抄，扫完还原。
> 5. **`main_co` 不能是 VM 的值成员**：成员没有"被清扫翻白"那一步，
>    `mark_object` 见它恒黑就直接跳过，整条主栈永远不会被标记。参考的
>    mainthread 本来就在 allgc 里。
> 6. **`remarkupvals` 在本侧没有对应物**（不是漏做）：开态上值的槽必在线程栈
>    `[0,top)` 内，而线程每轮原子阶段都被重扫（VTHREAD 回 grayagain），值已经
>    被标；参考补的那一格是"线程已死、上值还活着"，而线程一死栈就不再变。
>    线程释放时先 `do_close_upvals`（= `luaE_freethread` 的 `luaF_closeupval`）
>    才是那条路的正解，V87 钉住。
> 7. `luaC_newobj` 在 C++ 必须拆成 `alloc_object` + `link_object`：placement new
>    会覆盖刚写好的 tt/marked，而基类的 `next` 是无初值成员。
>
> 参考行为实测钉住（写下来免得以后靠猜）：**`lua.c:753-754` 独立解释器启动即
> `lua_gc(LUA_GCRESTART)` + `lua_gc(LUA_GCGEN)`**——库默认增量、CLI 默认分代。
> M8 的 `luacpp` 要对齐 CLI（现在没切，所以 `collectgarbage("generational")`
> 的首次返回值两侧不同，已记为待办）。另外 `collectgarbage(nil)` 走默认值
> "collect"（`luaL_optstring` 把 nil 当缺席），而 `collectgarbage(1)` 是
> `invalid option '1'` 而不是类型错误（`luaL_checkstring` 会转数字）。
> **`count` 的绝对值不可对拍**：参考统计它自己那套分配器的总字节，本侧只统计
> 走 Collector 的对象，所以只断言类型与正负，不逐字节比。
>
> **负对照挖出的盲区（这条比"全绿"有价值，因为它推翻了一种想法）**：把刚接上的
> 机制逐个拆掉跑 vm_tests，第一轮 10 个变异里 5 个"没挂"；补了 V94-V96 专门针对
> 它们再跑，**还是全过**。原因不是用例写得不够刁，而是**这类机制失效的后果是
> "读已释放的内存"，而值比对型测试对它天生失明**：`std::vector` 释放后那块内存
> 通常还留着旧值，短串 free 后读回来也还是那串字节，断言照样成立。
> 结论写死在这里：**"free 之后还要读"的根遗漏，判据是 asan，不是 CHECK**。
> 值比对抓得到的只有"对象被回收后又被重新分配并写入新值"那一格。
> 所以负对照脚本必须跑 asan 构建（并跑语料），只跑 `build/` 的 vm_tests 会给出
> **假的"机制已覆盖"**——这正是我差点得出的错误结论。
>
> 已知缺口（M5b-2b 的正题，不是遗漏）：① 写屏障只覆盖 `t_set`/`set_array`/
> `set_metatable`，VM 里其他"往黑对象里写白指针"的点还没系统扫；② 加载期没有
> GC 安全点（参考在 llex.c:146 / lparser.c:850），所以加载期"对象已分配但还没
> 挂上根"的窗口目前靠"那里不会触发 GC"保命，接线时要一起补 `luaD_anchorobj`
> 的等价锚点；③ `collectgarbage("param")` 未做；④ 分配失败→紧急 fullgc 的
> 重试路径有实现但未在 VM 层压过；⑤ `check_invariant` 只查 `VTABLE` 的黑指白，
> 现在闭包/线程/上值都在 allgc 上了，它对新类型是瞎的——补上才能把"屏障漏了"
> 从"偶发崩溃"变成"每步自检"；⑥ 负对照脚本要固化成跑 asan 构建 + 语料
> （`/tmp` 侧的 negctl_asan.py 是雏形），只跑 `build/` 的 vm_tests 会给出假的
> "机制已覆盖"。
> **①③④⑤⑥ 已完成（见下）。② 也已完成**——它不是"接线时顺手补"，而是被 ④
> 坐实成有复现路径的真 bug；做的过程中发现 ① 的静态审计漏了一整类：
> **"往黑对象里写白指针"之外，还有一类是"新对象写进 top 之上的槽 / 只活在
> C++ 局部里，而任意一次分配都可能把紧急回收请进来"**。屏障管前者，
> 抬根 + 锚点管后者，分界见下面 ② 那一节。

> **⑤ 完成（2026-10-30）：`check_invariant` 扩到闭包/上值/线程/proto。**
> 按上面的设计做完了——表走抽出来的纯枚举 `visit_table_entries`，其余走
> `ext_.traverse`，**标记与自检共用同一条子对象枚举**（`mark_object`/
> `mark_value`/`mark_key` 在检查态从"标黑"变成"记一笔违规"）。
> `genlink`/`link_list` 留在调用方，没进枚举。豁免三类照设计（弱表 /
> 非黑对象自动挡开态上值 / 线程只扫 `[0,top)`）。
>
> 做的过程中撞出**三条否定结论**，都比实现本身重要：
>  1. **`assert` 版等于没有网**。两个构建都是 `RelWithDebInfo`，命令行里带
>     `-DNDEBUG`，旧 `fail_inv` 的 assert 被整个编掉——`check_invariant` 从
>     M1 起**从未真的检查过任何东西**。现在判定走返回值（单测断言计数），
>     只有 `vmdriver --inv-check` 收到非 0 才 `abort()`。
 2. ~~**自检必须挂在 `step()` 之前**~~ —— **这条已作废，是我事后归因归错了**。
    当时观察到"顺序放反则负对照不响"，但用的探针是 `bar.lua`（元表挂在**当前帧
    的槽**里），那个形状在两种顺序下**都不响**。对照实测（摘掉元表屏障后）：
    `bar.lua` 自检在 step 前/后都是 0，`bar3.lua` 前/后都是 SIGABRT——
    **顺序完全不承重**，承重的是白对象的**可达形状**。改成"放前面"只是因为
    那样观测的确实是 mutator 刚写完的那一刻，别再给它编因果。
    教训：**一次观察到的失败要先问"换个形状还成立吗"**，我跳过了这一步。
>  3. **`--gc-stress` 会掩盖漏屏障，它不是屏障探测器**。压力块为了照 ldo.c:455
>     把 top 抬到 `ci->top`（protect entire activation register），于是**当前帧
>     的临时槽全成了根**——刚 new 出来还躺在参数槽里的元表，下一次 step 就标了。
>     要暴露漏屏障，白对象必须只活在没被扫的槽里：把它放进**被调函数的帧**，
>     返回后就只剩 `t->metatable` 这一条引用（`/tmp/opencode/ho/bar3.lua` 是
>     这个形状）。推论：语料在 `--gc-stress --inv-check` 下零违规，**不等于**
>     屏障没漏——只能说"活帧槽之外"的漏网被抓得到。① 的系统扫因此不能只靠它。
>
> 验收：`gc_tests` 55/55，新增 T31a-e，其中 **T31c/T31e 是负对照**（绕过屏障
> 裸写 array 槽 / 裸写 metatable，自检必须数到违规）——网能响这件事从此固化在
> 单测里，不再依赖手工实验。元表单独一条是因为它不是 Value 字段、没有
> `is_collectable` 可问，走 `barrier_gc(GCObject*,GCObject*)` 另一条代码路。
>
> **⑥ 完成（2026-10-30）：负对照固化成 `tools/reftable/negctl.py`。**
> 逐个摘掉机制（源码级变异）→ 增量重建 **asan** → 跑一组探针 → **每个都必须失败**；
> 没人抓到的就是盲区。探针脚本由工具自己生成，不依赖 /tmp 历史产物。
> 首轮结果：`metatable-barrier` / `upval-unlink` / `stress-topraise` 都有网响应
> （`upval-unlink` 即 M5b-2a 那个真 bug，现在 corpus-stress + corpus-plain 双探针
> 都抓得到，永久有guard）。
>
> **它当场推翻了我上一轮写进 PLAN 的一条结论。** 我写"自检必须挂在 `step()`
> 之前，否则 GC 会把违规擦掉"，依据是"换顺序后负对照不响"。但那个探针用的是
> `bar.lua`（白元表挂在**当前帧的槽**里），而 `--gc-stress` 会把 top 抬到
> `ci->top`，当前帧槽位全是根——**那个形状在两种顺序下都不响**。对照实测：
> 摘掉元表屏障后 `bar.lua` 前/后都是 0、`bar3.lua` 前/后都是 SIGABRT。
> **顺序不承重，承重的是白对象的可达形状。** 教训写死：
> **观察到一次失败，先问"换个形状还成立吗"**，我跳过了这步，还把无关变量写成了
> 因果，并且已经污染了代码注释——三处一起改了。
>
> 另一条副产品（进 ①）：**语料扫不了数组屏障，而且不是语料的错**。
> `set_array` 的两个调用点是表构造器 SETLIST 与 OP_SETLIST，被写进去的对象此刻
> 全躺在栈槽里，栈是根，下一次 step 就标了——屏障省不省观测不出差别。
> 推论：语料要真能扫屏障，得专门造"黑对象接收一个**不在任何根上**的新对象"
> 的形状，现在的生成器产不出来。这是 ① 的正经缺口，不是 ⑥ 的问题。
>
> **① 完成（2026-10-30）：写屏障系统扫 = 静态审计 + 四条屏障全部有 negctl guard。**
> 先纠正一个方法论错误：**屏障只在"值除了这次写入之外无处可达"时才必要**——值还
> 躺在栈槽里就先被本轮标掉，省掉屏障观测不出差别，而这不是覆盖漏洞，是真安全。
> 推论很硬：**`--gc-stress` 每个指令边界都 step，它系统性掩盖的正是屏障要防的那
> 一类，按构造就不是屏障探测器。** 所以 ① 不能靠"语料 + 自检"扫，只能
> ⑴静态按字段枚举写入点 + ⑵为每类屏障造 bar3 形状的定点探针（值只经这次写入
> 可达：放进被调函数的帧，返回后只剩那条字段引用）。
>
> 静态审计结论（按字段族，每族给"为什么不需要屏障"的依据，不是"没找到"）：
>  * **表**（array / hash value / hash key / metatable）——四条全有屏障，且
>    **四条全进了 negctl**（`array-barrier` 只有单测抓得住，理由见 ⑥ 那条：
>    SETLIST 的值此刻全在栈槽上）。
>    > **这条"四条全进了 negctl"当时是虚的，2026-11-01 才补实。** 现场：给 negctl
>    > 加插桩档跑 A/B 时，`hash-value-barrier` / `hash-key-barrier` 两相都报
>    > **无人抓到**——它们唯一的探针是 `bar4-inv` / `bar5-inv`，而这两条在变异下
>    > 退出 0。回头查 `bar3-inv`，对 `metatable-barrier` **也不响**。三条同一个根。
>    >
>    > **最该记的是：反例一直在台账里。** 上面第 599 行就写着"`array-barrier`
>    > 只有单测抓得住"，可它被当成了 array 一族的特例，没人把它推广成
>    > "**屏障类变异一律要 C++ 单测当网，Lua 语料 + `--gc-stress` 按构造抓不到**"。
>    > 而 ⑵ 开的药方（"bar3 形状：值放进被调函数的帧，返回后只剩字段引用"）
>    > **其实不成立**：对象在"创建"与"入表"之间，必然至少占一个被扫的指令边界
>    > （`--gc-stress` 每步都扫当前帧 `[0, ci->top)`，而实参槽就在那里面），
>    > 于是当场被标，缺屏障无从观测。**"三条探针不响"是测出来的，"为什么"是推的。**
>    >
>    > 修法：`gc_tests` 补 T31f（哈希值，走 `t_set` 新键路径）与 T31g（哈希键，走
>    > `newkey`），各带"裸写绕过屏障 ⇒ 自检必须响"的负对照；键与值是两条不同代码路
>    > （`lua.gc.cppm:459` vs `:1316`），摘一条另一条照旧，所以必须各钉一格。
>    > 三条 bar*-inv 不删，改成 `miss_why` **报名**——它们仍会跑、仍会打印"如期漏
>    > （已报名）"，因为悄悄少一条判据与悄悄多一条一样糟（AGENTS §1.3）。
>    > **待查**：`bar3.lua` 历史上确实 SIGABRT 过（本文件 ⑥ 那条），现在不响。
>    > 是 GC 参数变了、还是自检时机变了，没查；引用它之前先量。
>  * **线程族**（`Coroutine::err`/`body`、`Thread::openupvals`、
>    `CallInfo::cont_errval`/`p`）——**靠"线程从不留在黑色"这条不变式覆盖**：
>    `propagate_one` 里 VTHREAD 每轮都回 `grayagain_`，参考 `traversethread`
>    同理，所以参考不给它们设屏障是有依据的，我们继承同一依据。
>  * **闭包 / proto**（`Closure::upvals`/`upvalues`、`RProto::k`/`p`）——写入
>    全部发生在对象刚分配、还不可达的时刻（`new_lua_closure` 之后立刻填
>    `upvals[i]`；C 闭包在 `gc_new` 里填完），**白对象不需要屏障**。
>  * **加载期**（`load.cppm:63` 写 `upvals[0] = env_uv` 这类）——目前安全**仅仅
>    因为加载期没有 GC 安全点**，这正是缺口 ②，不在这里糊过去。
>
> negctl 现在 6 条变异：metatable / array / hash-value / hash-key 四条屏障 +

> **② 的设计（加载期 GC 安全点 + 锚点）——必须一次做完，不许拆增量。**
> 参考的机制（5.5.1 实测读码）：
>  * 锚点原语 `luaD_anchorobj(L, anchor, obj)`（ldo.c:1164）：把 obj 临时压栈 →
>    `luaH_set(anchor, obj, obj)` → 弹。**锚点表就是"对象映到自己"**，表本身有根
>    （`ls->h`，由 `luaD_protectedparser` 的 SParser 带进来），所以里面的东西
>    死不了。解锚没有专门函数，就是把那个键置 nil（lparser.c:847-848 对
>    `fs->kcache` 就这么干）。注释还点明：**新键插入时 `luaH_set` 已经上了屏障，
>    这里不用再上一次**——我们走 `t_set` 同样自带 `barrier_back`。
>  * 被锚的东西：正在构造的 LClosure（lparser.c:2178 / lundump.c:412）、每个
>    `fs->kcache`（lparser.c:824）、`source` 串；intern 过程中的串是**压栈**锚的
>    （llex.c:143 `s2v(L->top.p++)`）。
>  * 安全点只有两处：`llex.c:146`（intern 出新短串之后）与 `lparser.c:850`
>    （`closefunc` 末尾 shrink 完 vector 之后）。
>
> 本侧要做四件事，**顺序不能换**：
>  1. `Collector` 加一张常驻锚点表（与 registry 同级有根）+ `anchor_obj` /
>     `unanchor_obj`，写入走 `t_set` 以便屏障自动生效。
>  2. 把加载期所有"只活在 C++ 局部变量里"的对象锚上：正在构造的 RProto
>     （它的 `k`/`p` 两个 vector 是**对象字段**，proto 本身没锚就整块白写）、
>     主闭包、词法器的当前串。
>  3. 再加那两处安全点。
>  4. 负对照：加 `--load-gc-stress`，在每个加载期安全点强制 step；同一个程序
>     开/关必须同结果，而**故意摘掉任一处 anchor 必须炸**。没有第 4 步，前三步
>     等于没做。
>
> **为什么不能拆增量做**：安全点一开，加载期凡是"只被 C++ 局部持有"的对象立刻
> 变成可回收。先开安全点再补锚 = 中间每个提交都带 UAF；先补锚再开安全点是唯一
> 安全顺序，而第 2 步的完整性只能靠第 4 步的负对照证明。这件事要在上下文充裕时
> 一口气做完。
>
> **④ 完成（2026-10-30）：`--max-mem` + `tools/reftable/memcap.py`，当场挖出两个真 bug。**
> 判据先说清：**不跟参考比**（两侧内存记账口径不同，参考统计所有块、本侧只统计
> 走 Collector 的），而是**同一侧加帽前后必须同结果**——内存上限只该改 GC 节奏，
> 不该改程序结果。跑通用例的输出必须等于无帽输出；OOM 的用例跳过（帽低于真实
> 需求不是 bug）。
>
> **Bug 1（已修）：报 OOM 的路径自己 OOM → 无限递归 → 栈溢出。**
> `reallocate` 失败 → `raise_oom` → `raise_error` → `error_plain` → **intern 错误
> 消息串** → `new_object` → `reallocate` 又失败 → 又 `raise_oom` → …（asan 报
> stack-overflow）。参考的解法是 `luaS_init` 预 intern `G->memerrmsg`，抛 OOM 时
> 零分配；本侧照做：`Collector::init_memerrmsg()` 在 VM 装配期把消息做成常驻
> interned 串并自挂根（短串没根会被回收），`error_fn` 的 OOM 分支推它。
> 修前 `--max-mem=4000` 直接 core dump，修后全部干净 `not enough memory`。
>
> **Bug 2（= 缺口 ②，已坐实 → 已修，见下）**：极端帽下 `load.cppm:63`
> （`cl->upvals[0] = env_uv`）**heap-use-after-free**，另有一例 double free。
> 链条：加载期某次分配失败 → `reallocate` 里的紧急 full_gc → sweep 释放了加载器
> **还握在 C++ 局部里的对象** → 随后读它。asan 栈直接指到 `ext_destroy` ←
> `sweep_list` ← `sweeptolive`。
> **这把 ② 从"潜在隐患"升级成"有复现路径的真 bug"**，上面 ② 的设计照做即可，
> 而且第 4 步的负对照现在有了现成的靶：`--max-mem=200` 跑 mc.lua 那类程序。
> 分布也自洽：帽 ≥4000 全过，失败只出现在加载期被压死的极紧区间。
>
> **② 完成（2026-10-30）：加载期 GC 安全点 + 锚点，一次做完。当场挖出 5 个 bug，
> 其中两个是"网本身是坏的"。**
> 四步照设计走完：`Collector` 常驻锚点表（与 registry 同级有根）+ `anchor_obj` /
> `unanchor_obj`；加载期半成品上锚；两处安全点（llex.c:146 / lparser.c:850 同位，
> 本侧就是 `load_proto` 里"intern 完一个常量"与"收口一个 proto"）；
> `--load-gc-stress` 负对照。**Bug 2 的复现（`--max-mem=200` 跑七行 chunk）从此
> 干净报 `not enough memory`。**
>
> 五处偏离原设计的地方，每条都是实测逼出来的，不是随手改的：
>
> 1. **`--load-gc-stress` 做"完整一轮收集"，不是"推进一步"。** 一步式做不出
>    可判定的负对照：摘掉主闭包那条锚，一步式在 mc1 上响、在对象数变了之后
>    就不响——一步走多远随 `work2do` 与当时活对象数变。**探针要的是"没挂根的
>    对象一定死"，那就直接跑完整轮。**
> 2. **`StepResult` 的哨兵必须是负数**（lgc.c:1612-1614 的 -3/-2/-1）。本侧从
>    M1a 起写成从 0 顺排的 enum，于是 `Step2Pause=1`、`Step2Minor=3`，而
>    `singlestep` 的正常返回值就是"做了几个工作单元"——**1 是最常见的值**。
>    后果：`inc_step` 在"刚跨一个状态"时提前收工（一步只干一个单元），
>    以及 `if (r == Step2Minor) return` 在"刚推完一个 3 槽对象"（nsize=1 的表、
>    top=2 的线程）时**假装自己切回了分代 minor**。这条不是被测试发现的，是
>    被"摘掉锚点居然不炸"发现的——**把机制摘掉应该炸而没炸，先怀疑网。**
> 3. **强表遍历要对空槽 `clearkey`**（照抄 `traversestrongtable` 的
>    `if (isempty(gval(n))) clearkey(n)`）。此前无条件 `mark_key`，两个后果：
>    ① 解锚等于没解（`t[obj]=nil` 只清 value，键还钉着），锚点表变只进不出的
>    池子；② **这本身就是与参考的行为偏差**——`t[k]=1; t[k]=nil; k=nil;
>    collectgarbage()` 之后参考会收掉 k（实测 `__gc` 会跑），本侧收不掉。
>    弱表那两条遍历一直有这一支，强表漏了。
> 4. **上锚那一步自己要先挂临时根**。参考 `luaD_anchorobj` 第一行就是把对象
>    压栈，原话 "as luaH_set may call an emergency GC"——`t_set` 插新键会
>    rehash → 再分配 → 紧急回收，那一刻对象还没进锚点表。少了临时根：asan 在
>    `mark_roots` 里 SEGV（已释放的对象当键被标）。
> 5. **紧急回收要抬根**（`Emergency_roots`，判据同 ldo.c:455）。参考有条不成文
>    的约定"分配本身不触发 GC"，所以 `pushclosure`（lvm.c:840）那种"先把新闭包
>    写进栈槽 ra、再去 `luaF_findupval` 分配上值、最后才 `checkGC(L, ra+1)`"
>    在参考里安全。**但紧急回收不受这条约定保护**：它就在分配失败那一刻跑，
>    此刻新闭包还躺在 `top` **之上**的槽里（ra=6 / top=5），于是被 sweep 掉，
>    回头 `ncl->upvals[i] = ...` 就是 UAF。钩子只在**当前帧是 Lua 帧**时生效：
>    C 帧的 `CallInfo::top` 没人赋值，抬它等于把 top 归零。
>    **两套机制的分界就画在"有没有一个 Lua 帧顶可抬"**：有 → 抬根；没有
>    （加载器、库 open、`coroutine.wrap`）→ 锚点。
>
> 顺着第 5 条把**所有**"工厂返回裸指针 + 中间还有可失败分配"的点扫了一遍，
> 又抓到两处同形 bug 并修掉：`coroutine.wrap`（协程只活在局部里，
> `new_c_closure` 一失败就没了——参考靠 `lua_newthread` 返回值压栈锚住）、
> `adjustvarargs` 与 `ltm::init`（建表/建闭包之后才 intern 键）。
> 修法有两种：能换顺序的就换顺序（**先把串 intern 完，再建要锚的东西**），
> 换不了的就上锚。
>
> **`memcap.py` 的判据补了一条，这条差点让我去改一个不存在的产品 bug。**
> 紧帽区（≤3.4K）跑出 8 例"结果被改变"，其中一例是 `p_g.lua` 从 `0102030`
> 变成 `010NN`——看着像"活对象被回收"。查到底发现是**一次被 `resume` 吞掉的
> OOM**：参考同形（`luaB_coresume` 把 `LUA_ERRMEM` 变成 `(false, msg)`），
> 错误串压根到不了输出。所以 OOM 的判据不能只看 stdout。现在
> `Collector::oom_count()` 数的是**含被吞掉的**那些，vmdriver 在 stderr 上打
> `OOM\tN`，memcap 认这个标记 → 8 例里 7 例是误报。剩下那 1 例是真的（第 5 条）。
> 另：`--tight` / `--load-stress` 两个模式，紧帽区现在 regular + asan 各 960 例
> **零差异零 asan 报告**（此前 memcap 的帽最紧只到 64K，整个紧帽区没人扫过）。
>
> **负对照**：negctl 新增 8 条变异（4 条加载期/装配期锚点 + wrap 锚点 +
> 紧急回收抬根 + 上锚临时根 + 强表清死键），全部有网响应。
> 顺手给 negctl 加了一条它自己早该有的东西：**预检——干净构建上每个窄探针
> 都必须安静**。少了它，一条"无论如何都失败"的探针会让挂在它上面的每个变异
> 都看起来被抓到，而这正是本工具立身要防的错误。加完当天它就抓到我这边一次
> 假"抓到"（asan 构建没重编，跑的是上一轮变异后的二进制）。

> 方法论记一笔：**④ 是"给 GC 加个内存帽"这种看起来最不像测试的测试，却抓到了
> 两个单测和语料都抓不到的 bug。** 语料从不制造分配失败，单测只在 Collector 层
> 造（T7d），只有 VM 层加帽才会把"报错路径分配""加载期紧急回收"这两条平时
> 走不到的路走到。
> `upval-unlink` + `stress-topraise`，全部有网响应。新增的 bar4/bar5 探针脚本
> 由 negctl 自己生成。

> **M6 开工前的定位与两处"不许将就"（定于 M5b-2a 收口）**：标准库是**为了过差分
> 测试而写的薄壳**——实际部署里这些能力来自宿主 FFI。所以默认档是"够用即可"，
> 不追性能与完备。但下面两处不是质量问题，是**规格**，将就了会直接咬差分网：
> 1. **`lstrlib` 保持字节语义，不引任何 Unicode 库。** Lua 的 `#s`/`string.sub`/
>    `string.byte`/`find` 全部**按字节**，`string.upper/lower` 是 **ASCII-only**
>    （逐字节 `toupper/tolower`）。换成 Unicode 感知会改 `#s`/`sub` 的结果，而
>    M2a 的 strdiff 网正是逐字节比这些。"要真 Unicode 的 upper/lower"是一条
>    **新的方言决策**（故意偏离参考），得单独 ADR，不能顺手在 M6 里做。
> 2. **UTF-8 内核只属于 `utf8lib`，ADR-0009 已定 simdutf**（校验/解码/`offset`
>    反向搜索是它的活）。`utf8proc` 提供的是另一类东西——归一化、大小写折叠、
>    字符类别表——Lua 的 utf8 库不需要那些表，而 lstrlib 恰恰**不能**用它们。
>    两者不是同类替代品，要换得先换 ADR。
>
> 另有一条容易踩的：`print`/`tostring` 的数字格式化必须复用 M2c 钉过的
> `num::int_tostr`/`float_tostr`，另写一套会让 vmdiff 逐字节比假失败。

> **M6 节奏与"网要能复用"（2026-10-30 定）**：两件事定死了。
> ① **一批一库、一批一张网**——不为了省时间把几个库捆一批做（捆一批的代价是
> 出问题时分不清是哪一库引入的，而差分网的定位能力正是按库切的）。
> ② **验收门槛不降**（双构建 + 相关差分网 + 负对照，少一项不提交），但**网要
> 建成可复用的骨架**：matchdiff 已经长成"生成器（matchgen）+ 自带驱动的模板 +
> 每库的映射表"三截，下一张网（math / tonumber / table 这类纯函数）从它派生，
> 只写"用例侧 + 映射规则"，直接继承四件已经付过学费的事：驱动每个调用点包
> pcall（两侧同时死在一处不是"一致"）、binary + latin-1 逐字节读、两侧各自的
> 坐标系平移、语料要够大才覆盖得到加载期。**抽象等第二个用户出现再抽**——
> 现在抽一个 libdiff 框架就是又一次压缩两轮的空转。
> 流程教训一条：**每批做完立刻提交**。第五批 14 个文件挂在工作区跨了两轮上下文
> 压缩，每次都得重新捡"改到哪了、哪些网跑过"，纯亏。
>
> **并发纪律（两条，都是这一轮现场踩的）**：① **不许同时跑两个 negctl**——它们
> 改同一批源文件做变异，A 的预检会看到 B 正在生效的变异，A 结束时还会把 B 的
> 变异当成"原始文件"存下来，最后可能把被摘掉的机制永久留在树里。② **网在跑的
> 时候不许改它依赖的文件**（`tools/reftable/*.py`、`src/`）：第六批边跑 mathdiff
> 边改 `mathgen.py`，改到一半的签名让后面四次跑直接崩掉——崩掉还是好的，
> 要是崩在"生成器少产了一半用例"那种地方就是静默变瞎。
>
> **网的两条语料纪律（第五批后补，下一批起生效）**：
> ① **官方套件当语料种子**。`pm.lua`/`strings.lua`/`math.lua` 里的真实调用机械
> 抽出来喂进对拍驱动（位置按映射表两侧各自换算），替掉手写那张"经典模式"表。
> 官方用例比手写的像样得多：内嵌 NUL 的主语、UTF-8 字节串（`'ülo ülo'`，正好压
> 红线一）、gsub 的函数/表替换与 `maxn`、6 条 `checkerror` 加一段畸形模式循环。
> ② **官方文件要挂到压力档与 asan 下跑**（`--gc-gen`、`--gc-stress --inv-check=8`、
> `--max-mem`）。它们是"真实大小的程序"，而第五批那个加载期屏障 bug 缺的正是
> 这种语料粒度——手搓的大程序只是凑出来的替身。
> **注意官方套件不能替代网**：它的断言是绝对值（`assert(string.find('','')==1)`），
> 在方言下第 23 行就挂，翻译它 = ADR-0009 站点表的活（M8 验收），机械 ±1 会造出
> 永远绿的假断言；它一挂就停，一次只给一个数据点；它是值比对，看不见"释放后仍
> 被读"。网负责的是对抗面（畸形模式、`0x80`、迭代中途报错）+ 逐例差异 + 压力档。

> **M6 第三批 + ADR-0009 排查（2026-10-30）**
>
> `coroutine.isyieldable(f)`（5.5 新增的可选协程参数）补上，coroutine 库 6 个
> 函数的参数错误改成限定名。官方 `coroutine.lua` 卡点链推进到：
> `5 require → 9 coroutine 表 → 31 _G → 49 isyieldable(f) → 59 string 库`。
> **下一堵墙是 string 库**（`string.find`），也正是 34 个官方文件里 32 个的共同
> 依赖——M6 的主战场到此没有别的选择。
> `isyieldable` 的判据不是"我在不在协程里"：参考是 `yieldable(co)` =
> `nCcalls` 高 16 位为 0（lstate.h:104），只有 `luaD_callnoyield` 置位，而主
> chunk 经 `lua_pcall` 进来 → main 全程背着不可 yield 帧。实测 13 点全落在
> "main→false，任何协程→true"，本侧照此实现并记下"换宿主形态结论会变"。
>
> **ADR-0009 排查结论：实现没有偏差，洞在 harness 与措辞。** 三条：
> ① 参考侧一直用官方 CLI 跑，CLI 走 `luaL_newstate → luai_makeseed` **每进程
> 随机化 `G->seed`**，而 ADR 宣布可对拍的 pairs 顺序与带洞表 `#t` 都以它为上游
> ——那个面对参考侧不可复现，`Collector` 里"harness 双方喂同一 seed"的注释是
> 假的（difftest 当年是**放弃**顺序对拍来容忍漂移，而不是锁种子）。新增
> `tools/reftable/refrun.c`（`lua_newstate` 第三参锁 `0x55aa1234`），
> `build_ref.sh` 产出、`vmdiff.py` 改用。锁后实测逐字节一致：短串 54/54、
> 长串 4/4、整数键同键集 36/36、带洞 `#t` 156/156；负对照换种子 66/250 行必须
> 不同。② **整数键 pairs 顺序跨方言不可比**（`hashpow2 = k&(size-1)`，平移
> 键集会改碰撞；0-based 又让数组部分边界本身移动），"参考 k ↔ 本侧 k-1"只保
> `#t` 不保顺序——这是 ADR 原文没区分键型留下的漏洞。③ `hash_search` 的随机
> 探测**极难触发**：插桩实测 600 张随机洞表 + 300 个刻意模式 `calls=0`，必须
> "大量稀疏大键压小数组部分 + hash 留余量 + 续连续键 + 洞 + 远端键"才调得到。
> 回归网 `tools/reftable/orderdiff.py`（含 `--negctl`）。
> **可做的增量**：种子锁住后，vmgen 里"禁 pairs"这条禁令对**串键**已无必要，
> 解禁能白捡一片差分面。

> **M5b-3 完成（2026-10-30）：`__gc` 真的调 Lua 闭包。顺手挖出分代模式从
> M5b-2a 起就是坏的，以及一张网在查一件不成立的事。**
>
> **`__gc` 本体**（参考 GCTM，lgc.c:968）。三条注入把 gc 与 VM 解开
> （依赖方向 core←obj←gc←state，gc 认不得 VM，也认不得元方法名表）：
> `set_callgc_fn`（调 `__gc`）、`set_checkfinalizer_fn`（判"新元表带不带 `__gc`"）、
> 以及从 `set_finalizer` 里抽出来的 `check_finalizer`（纯链表手术）。
> M1c 那套 mock（队列流转全真、调用桩成 native callback）保留给单测。
> 四条规格逐条对过参考，全部有实测锚点：
>   * **0 结果**（`dothecall` 是 `luaD_callnoyield(L, top-2, 0)`）——返回值丢弃；
>   * **不许 yield**：新增 `Thread::n_noyield`（参考 nCcalls 高 16 位那套）。
>     两条错误消息**不一样**：main 里 yield 报 "outside a coroutine"，
>     协程里的 `__gc` 里 yield 报 **"across a C-call boundary"**；
>   * **`coroutine.isyieldable()` 在协程的 `__gc` 内返回 false**——这条把
>     M6 第一批记下的"isyieldable = 我在不在协程里"那个误读彻底钉死。
>     判据是 `yieldable(co)` = "不是 main" **且** "当前没有不可 yield 帧"；
>   * **报错只发警告**（"error in __gc (<msg>)"）然后继续回收。默认
>     `warnf == NULL` 就是**静默丢弃**——库不打印，打印是 CLI 的事，
>     差分两侧默认都不出声，别自己加戏。
> 复活（`__gc` 里把对象存回全局）与"摘掉元表仍算已注册终结器、重复设不重复终结"
> 两条行为逐一对齐参考（V98/V100）。
>
> **分代模式从 M5b-2a 起就是坏的，八张网一张都没响。** `sweep2old` 与
> `correct_graylist` 各漏了参考的一条分支：**线程不能涂黑**
> （lgc.c:1147 `linkgclist(th, grayagain)` / lgc.c:1238 `goto remain`）。
> 线程一黑，`traversethread` 从此不再跑，**主栈就不是根了**——
> `collectgarbage("generational")` 之后循环里 `local keep = {}` 往里塞东西，
> 下一次 minor 把 keep 整个收掉（asan 指到读已释放的 Table）。
> 我这边 `sweep2old` 的注释还写着"无串/线程/开upval，全黑"——**那是 M1c
> 只有表和串时的老实话**，协程与上值挂上 allgc 之后它就成了假话，而注释没改。
> 漏检的原因很朴素：**vmdiff 从来不切 GC 模式**，vm_tests 只验过
> `collectgarbage("generational")` 的返回值是 "incremental"。
> 现在 vmdriver 有 `--gc-gen`，`VMFLAGS="--gc-gen"` 就是分代档的差分网，
> negctl 也补了两条变异盯着这两行。
>
> **一条"网在查一件不成立的事"，值得单独记。** 开了 `--gc-gen --gc-stress
> --inv-check` 之后自检报 26 例"黑指白"，父对象 tt=VPROTO，长得跟漏屏障
> 一模一样。查了一圈才想明白：**三色不变式在分代 minor 下压根不成立**。
> minor 一轮收尾的正常布局就是"老对象全黑、新对象全白"（`sweepgen` 把幸存者
> 着回 `white|G_SURVIVAL`，老对象保持黑色），而 `keepinvariant(state_)` 在
> minor 常驻的 Propagate 下为真，于是守卫放行、检查把正常态全报成违规。
> 分代下真正的不变式**按年龄不按颜色**："非 touched 的老对象不得指年轻对象"。
> 那条值得单独一张网，但还没写；现在 `check_invariant` 在 GenMinor 下返回 0，
> 并且注释和这里都写明**这不等于"分代下自检通过"**。
> 教训：**自检网也有适用域**。把一张网的"零违规"当成 GC 正确的证据之前，
> 先问它在当前模式下查的到底是不是一个成立的命题。
>
> 另修一条：`finishgencycle` 漏了参考的 `checkSizes`（串表稀疏则减半）。
>
> 验收：vm_tests 173/173（新增 V97-V104）、gc_tests 69/69、
> vmdiff 增量 / stress / 分代 / 分代+stress+自检 四档全零差异（regular + asan），
> memcap 紧帽区 regular + asan 各 640 例零差异。
> negctl 现在 19 条变异，本轮新增 5 条（2 条分代线程 + callgc 钩子 +
> noyield 守卫 + checkfinalizer 钩子），全部有网响应。
>
> **M5 到此收官**（M5a / M5b-1 / M5b-2a / M5b-2b ①-⑥ / M5c-1 / M5c-2 / M5b-3）。

> **M6 第四批（2026-10-30）：string 库不依赖匹配器的那八个 + 把 M5 收官。**
>
> `string.len/reverse/upper/lower/rep/byte/sub/char` 落地，注册成 **string 表**，
> 并把字符串元表的 `__index` 从 `ltm::init` 的空占位换成这张表——不换的话
> `"abc":upper()` 静默返回 nil（M5a 留的那条 TODO 到此还掉）。库表建好到挂进
> globals 之间照缺口 ② 的纪律上锚，每个 `reg()` 后挂一个 `stress_only_point`。
> 两条规格是照抄时钉住的：`rep` 的 **n<=0 直接返回空串**（差别在 sep：n==0 时
> 连分隔符都不出现）；`upper/lower` 是 **ASCII-only 逐字节**（红线一，换成
> `std::toupper` 会吃 locale，换成 Unicode 会改 `#s`）。
> 与参考逐字节对过（11 行 print，含 `char(256)` 的报错、`rep("x",-1)`、
> `byte` 的空区间、`sub` 的闭区间负索引）。
> **一处凭记忆写错被差分当场抓住**：`string.char(256)` 我写成 "value expected"，
> 参考是 **"value out of range"**（`luaL_argcheck(L, (uchar)c == c, ...)`）。
> 又一次印证：**报错文案也是规格，猜不得。**
>
> **没做的（明确记着，不留隐蔽缺口）**：`string.format` 与模式匹配器
> （`find`/`match`/`gmatch`/`gsub`）。前者要拼 C 格式串再 snprintf（两侧同一个
> glibc，拼出来相同就逐字节相同）；后者是一台带回溯的状态机，且它的**位置捕获**
> （`get_onecapture` 的 `init - src_init + 1` → 方言去 +1）与
> `find` 的半开区间出口正是 ADR-0009 清单里剩下的那几个站点，必须配一张
> 专门的差分网才敢下手——`strdiff` 现在只覆盖非匹配器面。
> `string.pack/packsize/unpack` 同理（官方只有 `strings.lua` 用）。
>
> **M5 已收官**（M5a / M5b-1 / M5b-2a / M5b-2b ①-⑥ / M5c-1 / M5c-2 / M5b-3）。
> M6 剩余按 triage 排名：匹配器（32 文件的共同依赖）→ math 26 → require/load
> 25+23 → table 22 → debug 19 → tonumber 11 → io/os 11 → utf8 2 → bit32 1。

> **M6 第五批（2026-10-30）：模式匹配器落地 + 第十张网 matchdiff + 挖掉一条
> M5b-2b 就存在的加载期屏障缺口。**
>
> **做了什么**：`lua.str` 里照抄 lstrlib.c:350-830 的匹配器本体（`match` 的
> `init:` 尾递归 goto、`max_expand`/`min_expand`/`classend`/`matchbracketclass`/
> `%b`/`%f`/`%1` 反向引用全部原样），ADR-0009 剩下的两个出口站点随之落地
> （**#718** 位置捕获去 +1、**#814/815** find 模式路径起点去 +1、尾端点原样）；
> `lua.libs` 加 `string.find/match/gmatch/gsub` 四个胶水；新建**第十张网
> `matchdiff`**（自带 Lua 驱动的 DSL 对拍，位置按机械映射换算，覆盖九条
> `luaL_error` 与 gmatch/gsub 的 add_value 三条支路）。
>
> **三条照抄时钉住的事实**（每条都有实测锚点，别再靠记忆）：
> 1. **`luaL_checkinteger` 不是"截断浮点 + 拒收数字串"**。参考那条路是
>    `lua_tointegerx` → `tointeger`（lvm.h:62，**含串强转**）→
>    `LUA_FLOORN2I = F2Ieq`：`string.rep("x","3")` 得 "xxx"，而
>    `string.sub("hello", 2.7)` 报 **"number has no integer representation"**
>    （`interror`，lauxlib.c）。本侧第四批写的 `check_int` 两条**都是反的**。
> 2. **串→数强转的判据是"整串吃完"**（`luaO_str2num(s,&v) == stlen + 1`），
>    不是"停在 NUL"。`*e == '\0'` 会把 `"3\0"` 收下来——实测本侧
>    `"3\0" + 1` 得 4，参考报 "attempt to add a 'string' with a 'number'"。
>    三处（`str_to_num`/`to_number_coerce`/ltm 的 `to_num_coerce`）一起改。
> 3. **`gmatch` 不剥 `^`**（lstrlib.c:868 直接把原模式塞进 prepstate），所以
>    gmatch 的模式里 `^` 是普通字符；`find`/`gsub` 剥。这不是 bug，是形状。
>    另外 `find("abc", ")")` **不报错**——`)` 不在 SPECIALS 里，走普通子串路径。
>
> **挖出来的真 bug（M5b-2b 缺口 ② 的另一半）：加载期只有锚点，没有屏障。**
> `load_proto` 把常量 `push_back` 进 `RProto::k`、把子 proto 挂进 `RProto::p`
> 时**不上任何写屏障**，而参考每个写入点都有一道 `luaC_objbarrier`
> （lundump.c:160-176/256、lparser.c:780/2180）。缺口 ② 当时只管了"对象别死"
> （锚点），没管"老对象指着新对象"（屏障）——**锚点保活命，屏障保可达，
> 两件事不是一回事**。触发条件也巧：`load_safety_point` 让分代 minor 能落在
> "父 proto 已经变老、子 proto 还没出生"的窗口里，于是子 proto 被 minor 收掉，
> 运行期 `OP_CLOSURE` 读已释放的 RProto。
> **为什么八张网加 vmdiff 分代档都没响**：vmdiff 的语料是**一个个小程序**，
> 加载期分配太少，跨不过 minor 的触发阈值；matchdiff 的驱动是**一个大程序**
> （几千个常量 + 若干嵌套函数），加载期就踩进去了。**教训：语料的"粒度"本身
> 是一个测试维度**——只测小程序，等于没测加载期。
> 归因过程记一下（方法值钱）：常规构建 SIGSEGV、**asan 同语料小体积不报**
> （要 n≥120 才报），gdb 看到 `TString::is_shr(this=0x5555555fa)` 这种
> 畸形 this，顺着"常量池里怎么会有 tcache 混淆指针"查到"k 的 vector 缓冲区
> 被释放过"，最后在 `ext_traverse` 加一行"SCAN proto %p n_p=%zu"——**父 proto
> 被扫到三次，三次 `n_p=0`，而 `n_k` 从 68 涨到 170**：一眼看出"它在被一边
> 标记一边构造"。
>
> **负对照**：negctl 新增 4 条变异（`load-k-barrier` / `load-p-barrier` /
> `cap-position-plus1` / `find-start-plus1`），前两条挂 `match-gen` 探针
> （matchdiff + `--gc-gen --gc-stress`），后两条挂 `match-plain`。
>
> **网自己的三个坑（都是假差异的来源，写下来免得再犯）**：
> ① **`\ddd` 在 5.5 是十进制**（`readdecesc`，llex.c:391），不是八进制——
> 生成器按八进制写，两侧一致所以不报差异，但**语料悄悄变成另一批字符串**，
> 症状是"错误面零覆盖"（2000 例里九条模式错误一条没走到）。
> ② **两侧程序里的位置实参必须各自平移**（第一版两侧都发平移后的值 ⇒ 比的
> 是两个不同输入）。
> ③ **驱动自己不许死**：gmatch 迭代中途也会报错（unfinished capture），
> 不包 pcall 就两侧同时死在同一处，看起来"一致"，其实网是空的。
>
> **没做的（明确记着）**：`string.format`（要拼 C 格式串再 snprintf）、
> `string.pack/packsize/unpack`（含 ADR-0009 站点 #1849）。
> **已知偏差（新增一条）**：方法调用形态的参数报错，参考走 `luaL_argerror`
> 的 `namewhat == "method"` 分支——**参数号减一**（self 不算）且函数名取调用点
> 字段名（`bad argument #2 to 'gsub'`），本侧统一按注册名报
> `#3 to 'string.gsub'`。点号调用形态两侧逐字节一致，只有冒号形态差。
> 根因还是 AGENTS §7 那条：通用机制等 debug 库的 `pushglobalfuncname`。
>
> 验收：双构建全绿（vm_tests 173→**201**：V105-V116 钉匹配器，V117 钉内嵌 NUL
> 的强转判据）；matchdiff 常规 8 seed × 600 例、
> `--gc-stress --inv-check=8`、`--gc-gen`、`--gc-gen --gc-stress --inv-check=8`、
> asan 常规 + asan 分代压力 **全零差异**；vmdiff 常规/压力/分代/asan 分代
> 共 9000+ 例零差异；其余八张网（strdiff/orderdiff/difftest/codediff/lexdiff/
> parsediff/dumpdiff/floatdiff）全绿。

> **M6 第六批（2026-10-30）：math 库 + 第十一张网 mathdiff（+ 换掉随机数引擎，
> 这是本项目的**第一条主动行为偏差**）。**
>
> **做了什么**：`lua.libs` 的 `mathlib` 照抄 lmathlib.c——25 个可调用项 + 4 个
> 常量（`pow`/`log10`/`atan2` 那几个在 5.5 是 `LUA_COMPAT_MATHLIB` 才有的，
> 实测 `math.pow` 报 "attempt to call a nil value"，**不做**）。新建**第十一张网
> `mathdiff`**（从 matchdiff 骨架派生，去掉位置映射）。随机数按用户决策换成本侧
> 引擎（AGENTS §7 记后果：官方 `math.lua` 853-877 行永远过不去，M8 转换时整段删）。
>
> **四条实测才钉得住的规格**（每条都有锚点，别再靠记忆）：
> 1. **`math.fmod` 先查第 2 参再查第 1 参**。参考源文件把两个 `luaL_checknumber`
>    写在**同一个表达式**里（lmathlib.c:141），C++ 不规定求值顺序，而参考那个
>    构建从右往左——于是 `math.fmod()` 报的是 **#2**（实测 `fmod()`/`fmod({})`/
>    `fmod("x","y")` 全报 #2，而 `fmod({},2)` 报 #1）。**参考的未定义行为被编成
>    了二进制事实**，我们比的是二进制不是标准文本。同族 `ult`/`ldexp`/`atan`/`log`
>    是分开两条语句，左到右，**别把这个特例推广**。
> 2. **`checkinteger` 的文案分界判 `lua_isnumber`（含数字串）**，不是存储类型：
>    参考 `interror`（lauxlib.c）先 `if (lua_isnumber(L,arg))`。所以 `"3.5"` 报
>    "number has no integer representation"、`"x"` 才报 "number expected, got
>    string"。**第五批那条 check_int 只修了一半**（数字串一律落到后者），
>    `string.rep`/`string.sub` 一起中招——是 mathdiff 抓回来的，不是 math 自己的问题。
> 3. **`math.log` 的底数特例是可观察的，但要挑对输入**：`log(8,2)` 走 log2 与
>    换底**都给 3.0**（我第一版拿它当锚点，白钉）；`log(1000,10)`=3.0 而换底是
>    2.9999999999999996，`log(100,2)`=6.6438561897747244 而换底是 ...7253。
> 4. **结果类型是规格**：`fmod(7,3)` 是整数、`abs("-3")` 是浮点、`max(3,3.0)`
>    返回**先出现**的整数 3、`min({})` 单参不比较也不报错、`modf(3)` 的第二值是
>    **浮点** 0.0、`abs(mininteger)` 还是 mininteger（无符号取负）。
>
> **顺手挖出来的第二条旧账（M5 起就潜伏，属 VM 不属 math）：数字序比较把整数转成
> double 再比。** 本侧 `lessthan`/`lessequal` 原来是 `to_number_coerce` 两边转
> double 再比。后果分两级：
>   * **整数 vs 整数**：`-9223372036854775808` 与 `-9223372036854775807` 转成
>     double 是同一个数 ⇒ `math.max(minint, minint + 1)` 返回**较小**那个。
>     为什么八张网加 vmdiff 六千例都没响：`OP_LT` 有自己的"两整数走整数比较"快路，
>     所以**源码里写 `<` 是对的**，只有直接调 `lessthan()` 的人（本批的
>     `math.max`，以及下一批要做的 `table.sort`）才踩到。
>   * **整数 vs 浮点**：这条**连 `OP_LT` 都错**（快路只覆盖两整数，其余落到
>     `lessthan`）。实测 `maxint < 2^63` 该 true 本侧 false、`maxint >= 2^63`
>     该 false 本侧 true、`maxint < maxint + 0.0` 该 true 本侧 false。
> 参考 `LTnum`/`LEnum`（lvm.c:499/519）是四条分路：两整数按整数比；整数装不进
> double（`l_intfitsf`，|i| ≤ 2^53）时把**浮点**取整成整数比（`<` 用 ceil、
> `<=` 用 floor，方向不同），取整失败（浮点超出所有整数）才按符号给答案。
> 本侧照抄这四条（V124 钉住 40 条边界，两侧逐字节同）。
> **等值不受影响**（实测两侧 18 条等值全同）——`luaV_equalobj` 走的是另一条
> 精确判等的路。**`op_orderI`（浮点寄存器 vs 整数立即数）两侧都是转 double 比，
> 但 sB 只装得下 ±127，转 double 是精确的，所以那里不是 bug，别顺手"修"。**
> 教训一条：**快路会掩盖慢路的错**——`OP_LT` 的整数快路让同一个错误在六千例
> VM 语料里一次都不响，直到来了第一个直接调用者。
>
> **网自己的三个坑（都是假绿来源）**：
> ① 驱动里 `{f="math.sqrt"}` 存的是**字符串**，`pcall(c.f)` 就变成"调用一个串"——
> 531 行里 466 行是 `attempt to call a string value`，而"全过"照样全绿。**看结果
> 分布，别只看退出码**（matchdiff 那次 `\ddd` 进制错也是同一个症状）。改成存函数值
> 后分布变成 315 R / 182 X / 31 Q，错误消息铺开在十几条上。
> ② 探针用 `return` 交结果只有本侧 vmdriver 会打印，**独立 lua 解释器不打印顶层
> 返回值**——害我以为参考侧"没输出"。跨侧探针一律显式 `print`。
> ③ 0-based 方言里表构造器把值放在 0、1 两格：`iv[1]/iv[2]` 与 `sub(1,4)` 两侧
> 读到的不是同一格。跨侧共用的探针要么用命名字段，要么按侧别生成。
>
> **流程**（与用户定，见本节开头那条"M6 节奏"）：一批一库一张网、门槛不降、
> 网要可复用；本批落地"官方套件当语料种子"——`mathgen.py` 从 `math.lua` 机械抽
> `math.<fn>(<字面量>)` 表达式重放（只抽实参全字面量的，带变量的两侧含义都可能不对）。
> **官方语料的实际产量与两处必须设的闸**：`math.lua` 里 128 处 `math.*` 调用，
> 直接筛只剩 58 条——被拒的几乎都引用 `maxint`/`minint`/`floatbits` 这类**文件顶部
> 用字面量定义的局部量**，于是生成器把它们搬进驱动当前置声明（要认
> `local<const> minint, maxint = math.mininteger, math.maxinteger` 这种"`local` 与
> `<const>` 之间没空格 + 多变量赋值"的形状），产量升到 **89 条**，且解锁的正是
> `math.modf(minint)`/`math.ult(maxint, minint)` 这类边界用例。两个闸：① **被重新
> 赋值过的名字不许搬**（官方有 `a,b = math.modf(minint)` 会改写早先的 `local a, b`，
> 静态搬初值 = 拿错输入重放，两侧错得一样所以不会假差异，但那一条测的已经不是
> 它测过的东西）；② 值是**函数引用**的（`local random = math.random`）不搬。
> 每个搬来的定义还顺手当用例跑一遍——否则定义本身两侧不一致会让驱动在构造期
> 双双死掉，网从"有差异"退化成"没输出"。
>
> **negctl 给自己加了两道闸（第六批），并当场抓到一件事**：① 变异里 `probes`/
> `blind` 写了不存在的探针名 ⇒ `wanted` 匹配不到任何探针 ⇒ **零条探针跑完还报
> "全部探针响应 ✓"**（这是三天里第三类"零工作量也算通过"，前两类是 `--only`
> 筛空、参考资产被清）；② 反向提示"**没有任何变异挂的探针**"——一跑就抓到
> `math-gen` 是空挂的（我给 mathdiff 注册了分代压力档，7 条新变异却全挂在常规档
> 上，那档从没被证明能抓任何东西）。**结论绕了一圈才转正，过程值得记**：第一次
> 把它挂到 `load-k-barrier` 上跑，报"抓到了"，我据此写下"探针留下"——**那是假的**。
> 当时 negctl 的还原链已经断掉（见下面那条），树里还残留着 `log-base-special`，
> 而那条变异单独就能让 mathdiff 报错，于是 `math-gen` 响的是**别人的错**。用修好
> 之后的工具重跑：**`math-gen` 抓不到 `load-k-barrier`**（mathdiff 的语料规模不够
> 大，加载期分配跨不过分代 minor 的阈值），探针删除。分代/压力档仍然跑，但跑在
> **每批验收门槛**里（那是覆盖率，不是"机制缺席必挂"的验证）。
> 空挂的探针比没有探针更贵；而**被污染的验证比没有验证更危险**——它会让你带着
> 一个假结论继续走。
>
> **第四类"零工作量也算通过"（本轮最险，差点带着它提交）**：negctl 某条变异跑完
> **没还原**，下一条把"带着上一条变异"的内容当成**原始文件**拍快照，还原链一路
> 传染；最后工具打"每个被摘掉的机制都有网响应"、退出码 0，而树里留着一条被摘掉
> 的机制（`log-base-special`）。我是拿它去重建 asan 想复跑时才发现的（V121 当场
> 挂、mathdiff 4 处差异）。三个修法，缺一不可：
>   1. **还原只认开工前拍的权威快照**——逐条变异自己记的"原始内容"正是污染源；
>   2. **开工前先查文件里有没有 `NEGCTL` 残留**（上一轮的脏），有就拒绝开跑；
>   3. **收尾逐字节比对**，不干净就强制复原并 `return 3`——工具自己失守不能算通过。
> 顺带一条通用判据：**任何"跑完要还原什么"的工具，都必须能验证自己还原干净了**；
> 只写 `finally` 不够，`finally` 里写的可能是脏快照。
>
> **官方进度实测（本批前后，triage 口径）**：`math` 从缺口排名里**整个消失**
> （原先挡 26 个文件）。排名变成 require 25 / load 23 / table 22 / debug 19 /
> io 11 / os 11 / tonumber 11 / loadfile 4 / package 4 / dofile 3 / warn 2 /
> utf8 2 / bit32 1；参考侧单文件独立可跑 30/34，**真失败 0**。
> 两个值得记住的具体位置：
>   * `strings.lua` 从"第 9 行缺 math"推进到**第 39 行**，而 39 行是
>     `assert(string.sub("123456789",2,4) == "234")` —— 这是**方言位置断言**，
>     不是缺口；`pm.lua` 同理停在第 22 行的 `find('','') == 1`。
>     ⇒ triage 的"过/不过"分不清这两类，**该盯"跑到第几行"而不是"是否通过"**
>     （也正是最该上棘轮基线的量）。
>   * `math.lua` 第 5 行是 `local math = require "math"` —— 刚做完的 math 库，
>     **它自己的官方测试文件一行都跑不到**，卡在 `require` 上。
>
> **M6 第七批（2026-10-30）：报错消息里的函数名改成"从调用点推导" + 第十二张网
> namediff（顺带挖掉四类参数检查偏差）**
>
> 起因是一条实测：参考 `bad argument #N to 'X'` 里的 **X 从来不是注册名**，而是
> 从调用点推出来的——`string.rep(...)` → `'rep'`；`pcall(string.rep, ...)` →
> `'string.rep'`；`local q = string.rep; q(...)` → `'q'`（局部变量名！）；
> `t[k](...)` → `'?'`；`("x"):rep("3x")` → **参数号减一**。本侧此前一律打注册名。
>
> **先记一条被推翻的说法**：AGENTS §7 原来写"方法调用那一格不对"，我上一批还说
> "点号调用形态两侧逐字节一致"——**两句都错**。后者是拿
> `pcall(string.rep, ...)` 量的，而那恰好是唯一能对上注册名的写法（点号路径 +
> 全局搜索恰好拼出同一个串）。**教训：一条"两侧一致"的结论如果只有一种调用形状
> 的证据，它就是没测过。** 另外我开工前断言"sort.lua 十几处 checkerror 会大面积
> 冒出来"，实测也不成立：那些 `checkerror(msg, f, ...)` 只断言**子串**（"out of
> range" 这种），而且 f 是被 pcall 调的，名字落到形参名上——**官方套件对"函数名"
> 的压力远小于我的想象**。这条批还是做了，但理由换成：我们的**网**逐字节比消息，
> 而 table 一批要新增约 30 个报错点，先修机制再抄库，比先抄库再归一化便宜。
>
> 机制照 `lauxlib.c` + `ldebug.c` 抄全，五块：
>
> 1. `funcname_fromcode`（ldebug.c:617）：看**调用者帧正在执行的那条指令**。
>    CALL/TAILCALL → `getobjname` 回溯 A 寄存器；TFORCALL → `"for iterator"`；
>    SELF/GET*/SET*/MMBIN*/UNM/BNOT/LEN/CONCAT/EQ/LT*/LE*/CLOSE/RETURN →
>    **元方法名去掉 `__`**（参考是 `tmname[tm] + 2`）。两条容易抄错的：
>    **OP_GETVARG 不在参考这张表里**（getobjname 有它、funcnamefromcode 没有）；
>    OP_EQI/OP_EQK 不触发元方法，参考明确没有它们的 case。
> 2. `getfuncname`：取 `cis()[size-2]`（调用者），CALL 的下标 = `caller.pc - 1`
>    （本侧 pc 与参考 savedpc 同为"下一条"）。参考那条 `CIST_TAIL` 判据对 C 帧
>    恒真（尾调用只复用 Lua 帧），所以不加标志位，注释里写明为什么。
> 3. `pushglobalfuncname` + **loaded 表**：调用者是 C 帧时字节码回溯拿不到名字，
>    改到 loaded 表里搜函数对象、拼点号名、剥 `"_G."` 前缀。本侧原来**没有
>    registry**（globals 直接挂 VM 上），所以新建一张 `vm.loaded` 当根，
>    `open_string`/`open_math`/`register_coroutine_lib`/base 的 `_G` 各登记一条
>    ——这正是参考 `luaL_requiref` 干的事，也是 M6 package 那批 `package.loaded`
>    的落点，不是为这张网造的临时结构。
> 4. `CallInfo::nccmt`：穿过几个 `__call` 就记几个（参考 callstatus 的 CIST_CCMT
>    字段）。`arg <= extraargs` ⇒ 文案是 `bad extra argument #N`，否则先减掉它。
>    顺带修 **MAX_CCMT 上限：参考是 15 不是 20**（`0xfu << CIST_CCMT` 只有 4 位）。
>    两侧实测同点：14 层可调用、15 层报 `'__call' chain too long`。
> 5. `call_error`（luaG_callerror）：调用不可调用值时**先按"怎么调的"找名字**，
>    找不到才 varinfo。缺了前半段，`for k in nil do end` 连整段括号都没有。
>
> **`argerr` 的名字参数删掉了**（125 处调用点跟着改）：参考的
> `luaL_checkinteger(L, narg)` 之类根本没有名字参数——名字既然是推的，传进来就是
> 死重，而"传了却不生效"的参数是留给下一个人的陷阱。`argerr` 连同 `arg_at` /
> `got_text` 一起**搬到 lua.vm**：base 库（pcall/error）住在那儿，够不到 libs，
> 而参考的 luaL_argerror 本来就在所有库之下。
>
> **顺带挖掉的四类偏差**（全是 namediff 逼出来的，不是先想到的）：
>
> * **缺席实参的文案**。本侧到处写 `if (narg < k) err_expected(k)`，于是
>   `string.find("abc")` 报 "value expected"，参考报
>   `#2 (string expected, got no value)`；而 `string.find({})` 更是**连参数号都错**
>   （参考先查第 1 参的类型，本侧先要求第 2 参存在）。规则抄正：参考会报
>   "value expected" 的一共 17 处——14 处 `luaL_checkany`（lbaselib 12 + lmathlib 2，
>   含还没做的 tonumber）加 `type`/`max`/`min` 三处显式 `luaL_argcheck`；其余类型
>   检查自己就会对缺席说 "got no value"。⇒ 新增 `arg_at`/`str_at`/`*_at` 一族。
> * **读 `base + narg` 之上的槽**。那是上一个调用留下的垃圾：实测 `rawset()`
>   报的是 "table expected, got **string**"。这类"缺席当值读"是悬垂指针的温床，
>   `arg_at` 把它一次性堵住（缺席给静态 nil，且检查 present 之前绝不解引）。
> * **`ipairs` 不走 lua_geti**。参考的 ipairsaux 就是 `lua_geti`，所以
>   `ipairs(3)` **报错**（attempt to index a number value）而不是零次循环，而且
>   `__index` 是要走的。本侧第一批留的那条"将就"（C 函数够不到 VM 的 GETI 路径）
>   作废——`ltm::finishget` 本来就 export，是没人去接。
> * **`error()` 的 nil 错误对象**。参考 luaG_errormsg 把 nil 换成
>   `"<no error object>"`（实测 `error()`、`error(nil)`、msgh 返回 nil 三种都是）；
>   本侧原来直接抛 nil，而 `c_error` 还**读了一个不存在的槽**（把垃圾串当错误对象
>   抛出去，冲掉了后面的输出）。
>
> **已知残留（记进 AGENTS §7）**：① 参考是"先跑 msgh 再判 nil"，本侧 msgh 在
> catch 侧，所以 `xpcall(f, msgh)` 里 msgh 看到的是**换过之后**的串而不是 nil
> （msgh 返回 nil 那一支已补一次兜底，对齐了消息）；② 别名（同一函数挂两个名字）
> 的搜索结果取决于 loaded 的哈希遍历序，两侧建表历史不同，**不保证同序**，网里
> 刻意不放别名用例；③ 参考 funcnamefromcall 认 `CIST_HOOKED`（"hook"）与
> `CIST_FIN`（"__gc"）两格，本侧没有对应标志（debug 库那批补），不假造。
>
> **第十二张网 namediff**：形状是"**调用形式 × 触发器**"矩阵，每个格子都写成
> **字面量 Lua**——统一塞进一个 helper 的话名字全变成 helper 的形参名，网等于没
> 测（官方 checkerror 正是那个形状，所以它们只敢断言 "bad argument" 前缀）。两侧
> 跑**同一份程序**（这里没有位置参数要平移），只剥 `chunk:line: ` 前缀与地址。
> 每个种子 208 行、跑 4 个种子。它一上线就抓出上面四类偏差里的三类（缺席文案、
> ipairs、`error(nil)`；"读 narg 之外的槽"是跟着缺席文案一起暴露的）。
>
> **negctl 当场把我的语料设计打回两次（5 处盲区，值得记的是"为什么漏"）**：
>
> * `ccmt-limit-20` 两条探针都不响——因为**网和单测清一色写成 `return o()`**，
>   那是尾调用，走的是 OP_TAILCALL 里那一处计数检查；被改的是 precall 里的
>   **另一处**。两处独立代码必须各有形状（补上非尾调用版 `local r = o() return r`
>   立刻响）。
> * `got-text-ignores-absent` 同样两边都不响——我的触发器表只有"第一个参数就坏"
>   和"整串都不给"两种形状，**恰好都绕过了 `present == false` 那条路**。要撞它
>   必须是"前面的实参都好、后面那个必需的没给"（`string.find("abc")`）。
>   ⇒ 我写的"缺席档"其实只测了"缺席被当成 nil"，没测"缺席要说 no value"。
> * `no-error-object` 挂了 vm_tests 却没有对应单测——**挂探针不是装饰，挂了就得
>   能响**，否则它只是在汇总里占一行 ✓。
>
> 三条共同点：**我以为覆盖了，实际覆盖的是相邻的另一条路径。** 判据：新增机制时
> 先问"这段代码在哪些调用形状下才会走到"，每个形状都要有一个格子；一条机制只挂
> 一种形状，就等于宣布"这条路径我不测"。
>
> 顺带两条（都是核对参考时顺手实测到的）：`coroutine.yield` 在 main 里报错，参考
> **不带位置前缀**（luaG_runerror 只在 `isLua(ci)` 时加前缀，而此刻 ci 是那个 C
> 帧），本侧 skip 写成了 1；`to_str` 已无调用者且数字分支 `return std::string(...)`
> 返回悬垂视图（编译器一直在报 -Wreturn-stack-address），删除——留着一条"能编译
> 的错路"比没有这条路更贵。
>
> **新语料格踩出一条 M6 第一批就埋下的 use-after-free（第七批最值钱的副产品）**：
> 加"msgh 返回 nil"那格之后，namediff 在 `--gc-stress --inv-check=8` 档下**段错误**
> （常规档与 asan 非压力档都是绿的——两个维度都不够）。asan + 压力档定位到：
> `c_xpcall` 为了凑 `vm.call` 要的连续布局，把实参整体下移**盖掉了 msgh 原来所在
> 的槽**，此后那个函数只活在 C++ 局部 `msgh` 里；被保护函数一分配就推进 GC ⇒
> handler 被收掉 ⇒ 错误路径上 `call1(msgh, e)` 读已释放内存。修法是一句
> `ScopedAnchor keep_msgh(vm.gc_, msgh)`（本仓为"只活在 C++ 局部里"造的那把锚）。
> **判据是 asan，不是值比对**：摘掉锚之后 msgh 照常被调用、消息照原样返回，
> 只有内存是死的——AGENTS §4.2 那条"值比对型测试对 use-after-free 天生失明"
> 第三次在现场应验。已按规矩补上负对照：变异 `xpcall-msgh-anchor` + 探针
> `xpcall-msgh-inv`（asan + `--gc-stress --inv-check`）。
>
> 一条方法论：**新增语料格的价值不只是"测新代码"**——它把旧库在压力档下的路径
> 也走了一遍。这批的 use-after-free、上一批的 `check_int` 数字串分界，都是这样
> 从"已经验收过"的库里翻出来的。
>
> **negctl 的第五类假绿（这次是"锚点烂在原地没人知道"）**：本批改 `argerr` 签名
> 时一次动了 125 处，**3 条已有变异的锚点当场失配**（其中 `metatable-barrier`
> 早在某次重排时就对不上了——它会在 apply 时抛 RuntimeError，**响是响，但要等
> 前面每条变异重建一遍才轮到**）。修法：negctl 开工前**逐条核锚点在文件里恰好
> 一次**，几秒内把失配的全列出来。同时新增 14 条变异挂 `name-plain`，
> 覆盖上面每一条机制（含 `ipairs-no-geti`、`no-error-object`、`ccmt-limit-20`
> 这三条"顺带挖掉"的）。**首轮 5 处盲区 → 补形状后复跑全绿**：盲区不是网太弱，
> 是我给的形状压根没走到那条代码——见上面那三条。

> **M6 第八批（2026-10-30）：table 库 + 第十三张网 tablediff + ADR-0012**
>
> 八个函数照抄 ltablib.c（`concat create insert pack unpack remove move sort`，
> 5.5 比 5.4 多了 `table.create`）。**规格落在 ADR-0012**：DIALECT.md §1 当时只有
> 三条笼统规则，而 ltablib.c 里有 23 处把"下标"与"计数"混用——`#t` 在 1-based 下
> **同时是元素个数和末元素下标**，这两个身份在 0-based 下分开了（个数不变、末下标
> −1），5 个消费者（insert/remove/concat/unpack/sort）逐个都要决定它用的是哪个身份。
> 抄错一处不会崩，只会让某个边界值差 1，正是差分网最该抓、单测最容易漏的那类错。
>
> **挖出两条从 M1 就在的既有偏差**（都不是本批代码写错，是**旧代码**错，网换了
> 覆盖面才照得见）：
>
> 1. **`new_table` 漏设 `lenhint = asize/2`**。参考的 hint 由 `luaH_resize`
>    （ltable.c:742）设，而本侧 `new_table` 是"new+resize 一步走"，只照了
>    `luaH_new`（hint=0）没照 `luaH_resize`。后果可观察：
>    `#{1,nil,nil,4,5,6,7,8}` 参考 **8**、本侧 **1**。**border 不是最大键，是搜索
>    算法的输出**——hint 决定搜索从哪一格起步，起步点不同就会撞到不同的合法
>    border。orderdiff 有 120 行带洞表用例却一直没照到，因为它没覆盖"洞在上半区"
>    的形状（洞在下半区时两种起点撞同一个 border）。**"我查过这块了"要问的是
>    查了几个入口**：`t_len` 的搜索、`resize` 的 hint 我都在，缺的是第三个入口。
> 2. **`t_set_existing` 把"数组范围内的空槽"当成"键存在"**。参考
>    `luaH_fastseti`（ltable.h:61）的条件是
>    `checknoTM(mt, TM_NEWINDEX) || !tagisempty(tag)`——**空槽算缺席**，写回要走
>    `__newindex`；哈希侧 `finishnodeset` 判 `!ttisnil(slot)`，而
>    `LUA_VEMPTY = makevariant(LUA_TNIL, 1)` 是 nil 的变体 ⇒ **已删除的键也算缺席**。
>    本侧两条都写成"位置在就算存在"，于是"把元素置 nil 再写回来"绕过 `__newindex`。
>    影响面是**每一条 `t[k] = v`**（OP_SETTABLE/SETI/SETFIELD/SETUPVAL 全走它），
>    不只是表库。改完 vmdiff 4000 例 + orderdiff + strdiff + matchdiff + mathdiff +
>    namediff 全部无回归，说明此前没有任何一张网测过"带 `__newindex` 的表 + 写回
>    空槽"这个组合。
>
> **四条被实测推翻的预判**（详见 ADR-0012 §2，每条都是一种典型错法）：`{1,nil,3}`
> 的 `#t` 是 1 不是 3（拿布局推结果）；`checktab` 对表无条件通过（拿函数名推语义）；
> `move` 的 `__eq` 恰好调一次而方向不可由结果观察（拿结果表推判据）；
> **`luaL_len` 的 `lua_tointegerx` 做串强转**（拿宏名推语义——lvm.h:61 的注释原话是
> "including string coercion"，那个 `ns` 后缀才是"不转"的那支；实测 `__len` 返回
> `"0x10"` 参考给 16）。第四条的教训单独记：**成对命名的两个函数，抄之前先问
> "另一个存在的理由是什么"**。
>
> **第十三张网 tablediff 的形状与前两张都不同**：matchdiff 是"同一份程序 + 生成期
> 映射位置实参"，mathdiff 是"同一份程序"，tablediff 是"同一份程序 + **全体整数键
> −1**"（表键没有"从尾算"这回事，所以映射对 `k <= 0` 同样成立，不能照抄 matchgen
> 的 `p>0` 条件式），外加一处**输出期**映射：`at index N` 与元方法日志里的键是库
> 运行时算出来的，靠驱动里的常量 `SH`（参考 0 / 方言 1）加回参考系。sort 的判据是
> **比较序列**（值对，天然与坐标系无关）+ 排序结果 + `__eq`/`__index`/`__newindex`
> 调用计数；数组上限 40（参考的随机主元要 n > 128 才可能被启用，而它每进程随机，
> 连参考自己都不复现）。
>
> **驱动自己被方言咬了两口，都是"不报错、只是安静地错"**：`local CASES = {…}` 在
> 方言侧首元素是 `[0]`，所以 `for i = 1, #CASES` 会**整体错开一行**（两侧都是 40
> 行，diff 看不出行数异常，只有内容逐条错位）；`log[#log+1] = v` 这个追加惯用法在
> 方言侧恒写 `[1]`（`#log` 永远是 0），日志只剩一条。⇒ **网自己的驱动也是被转换的
> 一方**，M8 写 `dialect_trans.py` 时这两类惯用法（表构造器下标、`t[#t+1]`）是必到
> 项。另外 `ok and nil or r` 恒等于 `r`（`and nil` 永远假）是我自己写驱动的手滑，
> 与方言无关但同样被逐字节比对逮住。
>
> **必到的格子要点名生成，不能靠随机撒**（matchgen 那条教训第二次应验）：第一版
> 400 例里 `object length is not an integer`、`table overflow`、`array too big`、
> `too many results to unpack` 一次都没走到——"随手撒的形状常常只是不报错，而不是
> 报错"。补了 131 条点名用例（`__len` 的 5 个消费者 × 12 种返回值、create 的容量
> 闸门逐个边界、checktab 的 6 个函数 × 6 种非表、partition 两条自检 × 6 种长度、
> move 的溢出与 `__eq` 计数…），错误行从 95/400 提到 149/331。
>
> **两条内存口径差异，记进 AGENTS §7 而不是硬凑**：`table.create(2^31-1)` 参考撑得
> 住（它的数组把 tag 与值分开存，清空新切片只写 1B/槽，实测 9s / ~25GB），本侧
> `Value[]` 是 16B/槽且逐槽初始化，同一台 30GB 机器 OOM。⇒ 网里保留**所有报错路径**
> （`out of range` / `table overflow` 的闸门都在分配之前，两侧都做得动），只把
> "合法但巨大"的容量夹到 2^20。同理 `minI` 键在方言侧无法表示（`minI-1` 下溢），
> 官方 sort.lua 有 `[minI]=1` 这类键，M8 转换到那几行走人工分支。
>
> **negctl**：新增 23 条变异（站点表逐行 + 两条既有偏差各一条回归），探针两条
> （`table-plain` 语料档、`table-scratch-inv` 压力档——摘掉 `Scratch` 的抬 top 之后
> **值全对**，只有 asan + 每指令推 GC 才看得见）。同时**退役** `ipairs-no-geti`：
> 它锚的那段手抄 geti 在本批收口成 `vm::geti`（第七批"手抄两份"的债），覆盖面
> 连同它的 `name-plain` 探针一起转给 `table-geti-no-metamethod`。**改结构时同步改
> 负对照的锚点**，否则锚点会像第七批那样烂在原地。
>
> **顺手还掉两笔债**：① `libs::open()` 拆成 `open_base/open_table/open_string/
> open_math` 逐库入口（ADR-0008 的可裁剪要求，只有 4 个库时拆最便宜）——拆完
> `libsurface.py` 的 base 扫描域指错变成 3/24，跟着修；② `opt_int(vm, &vm.s(base
> + k - 1), k <= narg, …)` 这一族调用在实参缺席时**先把越界引用算出来**（第七批
> "绝不读 base+narg 之上的槽"那条规矩的同一族，只是踩在指针而不是踩在值上），
> 新增 `opt_int_at`/`opt_str_at` 一次性堵住。
>
> **顺带实测出一条跨库的既有偏差（不在本批修，代价太大）**：库函数回调 Lua 时
> 参考**不许 yield 穿过**，本侧**许**。实测五种形状（`table.sort` 的比较器、
> `table.concat`/`table.unpack` 的 `__index`、`table.insert` 的 `__newindex`，
> 以及 `string.gsub` 的替换函数）参考一律报
> `attempt to yield across a C-call boundary`，本侧全部**安静地挂起**（resume 返回
> `true` 加元方法/比较器的返回值，库调用停在半路）。根因是参考的 `lua_call` 与
> `lua_callk`/`lua_pcallk` **是两种边界**：前者把 `nCcalls` 高 16 位置位
> （`yieldable(co)` 从此为假），后者带续延所以可让出。本侧 `VM::call` 就是
> `lua_call` 的对应物，但它只加 `CCallGuard`（计数限深），**没有同时进不可 yield
> 区**——而 `Thread::n_noyield` 这套机制 M5b-3 就给 `__gc` 建好了，接上即可。
>
> 为什么不在本批修：判据要挂在 `VM::call` 上，而 `VM::call` 是**所有**库回调的
> 入口（gsub / tostring 的 `__tostring` / pairs 的 `__pairs` / sort 的比较器 /
> resume 的初始调用……），改一处要同时证明 `pcall`/`xpcall`/`coroutine.resume`
> 那三条**该让出**的路径没被误伤（M5c-2 刚做完"yield 可跨 pcall"）。这是一批
> 自己的活：一张"让出 × 边界"矩阵（每个库 × 让出点 × 是否该报错），不是补两行。
> 已排进 M6 的待办，排在 package 之后（package 的 `require` 会大量走 C 回调，
> 那时这条矩阵的格子最多、最划算）。
>
> 本批的处置：tablediff 的语料**不含让出点**（比较器与元方法都是纯函数），所以
> 网是绿的；这条偏差靠上面那五个实测形状记录，修它的那一批要把它们做成
> vm_tests 的断言 + 一条负对照变异。

> **负对照跑完的复盘（23 条：12 条首响、11 处盲区 → 逐条查，两类是工具本身是假的）**：
>
> - **一条等价变异**：`table-checktab-checks-tables` 把 `if (tp == TTABLE) return;`
>   改成 `if (false) return;`，两个探针全绿——因为表会落到最后一行的
>   `check_type(v, TTABLE)`，而 **v 本来就是表**，检查照样通过，行为一个字节都没变。
>   "没人抓到"有两种含义：网有洞，或者变异是假的；**分不清就先怀疑后者**。
>   现在两处一起改（带元表的表不再提前返回 + 把 like_table 为假时的目标类型换成
>   撞不上的 TTHREAD），语义才真的是"给表也查元方法"。
> - **一条压不到的机制**：`table-scratch-no-top`（Scratch 抬 top）。`--gc-stress`
>   与四档内存帽**都压不进那个窗口**，查到的因果链是：本侧 GC 不挂分配点
>   （gc.cppm:289 明写），而 C 函数体内没有 VM 指令边界 ⇒ 库函数执行期间唯一能
>   让 GC 动的是"分配失败后的紧急回收"，而它要么没落在那次 rehash 上、要么紧到
>   整个程序直接 OOM。机制**保留**（它保证局部不变式，紧急回收那条路确实存在），
>   但按"不可能失败的检查比没有检查更糟"的同一把尺子，**不许把它写成已验证**：
>   negctl 里新增 `uncatchable` 登记（打印成"整条变异已登记为压不到 + 原因"，
>   不再混进盲区计数），缺的工具（"第 N 次分配必失败"的确定性探针）记债-6b。
> - 其余盲区是覆盖面运气：补 3 条点名用例（已删除的哈希键写回、`table.create`
>   之后问 `#t` 的 lenhint 入口、2^20 合法容量）+ 3 条单测（V126q insert 移位读
>   `__index` 补洞、V126r ipairs 同一个 geti 的第二种形状、V126s 追加走
>   `__newindex`），复跑 8 条变异全绿。另给 negctl 加了 `miss_why`：报名"这张探针
>   本来就抓不到"要写原因，**它响的时候照样打印**——悄悄少一条判据与悄悄多一条一样糟。
>
> **一条方法论**（第三次应验，这次是在自己的工具上）：探针失败要问"是机制没了还是
> 探针进不去"。`--gc-stress` 已经骗过我们三次（屏障、自检顺序、抬 top），
> 它的共性是**把当前帧的槽全变成根**，所以凡"值只活在临时槽里"的机制都必须换
> 一件工具（内存帽 / 终结器 / 显式分配失败）。
>
> **下一批之前先做一件事（用户 2026-10-30 指定）**：把差分网的骨架抽成
> `tools/reftable/libdiff.py`。十三张网里已经重复了五遍的东西不该再抄第四遍：
> 种子区间解析、`LUACPP_BUILD`/`VMFLAGS` 环境、refrun 定位与锁种子、latin-1 读取、
> `chunk:line:` 归一化、逐行比对与 FAIL 打印、`--keep` 语料目录、两侧生成器的
> 调用约定。table 之后是 utf8（6）→ io（17）→ os（11）→ debug（18）→ package（9），
> 每张网都该是"写一个 gen + 一个判据表"而不是再写一遍壳。


> **M6 波 1.5（2026-10-30）：弱表（`__mode`）从来没生效过 + 第十四张网 weakdiff**
>
> 起因是长程计划里那条"慢=可疑"：`triage.py` 报 `closure.lua` 在本侧 **TIMEOUT**。
> 顺着查到的不是死循环的 bug，而是一个 M1 就在的功能洞：**弱表从来没生效过**。
> `while x[1] do 造垃圾 end` 在参考侧若干次迭代后退出，本侧两百万次不收。
>
> **根因只有一行**：`Collector::set_mode` 从写下那天起**没有任何调用者**，
> `t->mode` 恒 0，`traverse_table` 永远走"强表"分支，三条弱名单
> （`weak_`/`allweak_`/`ephemeron_`）永远空 ⇒ `clear_by_keys`/`clear_by_values`
> 一个条目也清不到。而 `gc.cppm:294` 的注释写着"`'__mode'` 元表解析随 ltm 落地"
> ——**这是一条登记过的 TODO，但没有任何网会因为它没做而响**。
>
> **更难堪的一半**：`gc_tests` 的 T11-T17 是弱表测试，而且**一直全绿**。它们直接
> `set_mode(t, WEAK_VALUE)` 喂字段。于是"谁去写字段"这件事从来没被测过。
> 这是 AGENTS §1.3 的一个标准样本：**机器件被测过 ≠ 接线存在**；
> 一条从产品入口打不进去的断言，绿得再稳也只是在给半成品拍照。
> 现在 T11-T17 改成造真元表（`make_weak`），弱性只能从 `__mode` 来。
>
> **按 5.5 的设计抄，不按我们旧想法抄**：5.5.1 的 `Table` **没有 mode 字段**，
> `traversetable`（lgc.c:608）每轮现场 `getmode`（lgc.c:595）重读元表。所以本批
> **删掉字段**而不是补一次赋值。差别是可观察的：
>   `local mt = {__mode = "kv"}; local t = setmetatable({}, mt); mt.__mode = "strong"`
> 在参考里**下一轮 GC 就不弱了**（缓存进字段的第一版会一直弱下去）。
> `getmode` 还有两条容易丢的：`__mode` **不是串就当没有**（`__mode = 3` 照常强），
> 以及判据用 `strchr` ⇒ **遇 NUL 就停**（`"k\0v"` 只弱键）。位序照抄
> `(weakkey<<1)|weakvalue`（bit0 弱值、bit1 弱键），写反了 `'k'` 会变成 `'v'`。
>
> **顺带挖出第七处同类判据错误**（这才是 weakdiff 真正值回票价的地方）：数组槽的
> "缺席"必须用 `tagisempty`（VNIL 与 VEMPTY 都算空），而本侧六处 `t_get`/`t_next`/
> `t_len`/`numusearray`/`resize` 全写成 `is_nil`，第七处在 VM 的 GETTABLE 快路径上。
> **为什么 M1 到 M6 都没炸**：在此之前数组部分**永远不会**出现 VEMPTY（只有哈希清除
> 写它）——弱表一真跑起来，`clear_by_values` 开始往数组槽写 VEMPTY（照抄
> lgc.c:818），六处判据当场"条目收掉了还读得到"。只改 gc.cppm 六处还不够，
> 漏掉第七处的话 `t[3]` 读得到、`#t` 却算它不存在。**同一条判据抄两份就要错两次**
> （第八批把 geti/seti 收口成 `vm::geti`/`vm::seti` 是同一件事的还债）。
>
> **第十四张网 weakdiff（sides=1）与它的三条纪律**：弱表没有位置参数 ⇒ 两侧同一份
> 程序，但因此有三条必须写进生成器 docstring 的纪律，每条都是实测踩出来的：
> ① **只许 `collectgarbage("collect")`**，`step` 的步进量两侧记账口径不同；
> ② **弱键必须是表**，短串进了字符串表就是常驻对象，测出来的是字符串表收缩时机；
> ③ **要活下来的对象必须从创建那一刻起就有强引用**——`for i=1,6 do t[i]={} end
> local keep = t[3]` 这种写法常规档全绿、`--gc-stress` 档随机失败（GC 可能先跑一轮），
> `t[{}]={} setmetatable(t,nil)` 同形（`unhook;n=1`）。**压力档不是"更严格的测试"，
> 它改变了 GC 发生的时机，而弱表语义本来就依赖时机** ⇒ 语料必须对时机免疫，
> 否则比的是"谁的 GC 跑在哪一步"。这条与 AGENTS §4.1（gc-stress 系统性掩盖屏障 bug）
> 同源，是它的**镜像**：那边是压力档会掩盖 bug，这边是压力档会**造出**假 bug。
>
> 另外把 `check_invariant` 的串分支补上（gc.cppm）：自检遍历到串时交给 `ext_` 钩子，
> 而独立使用的 Collector 没装钩子 ⇒ 空指针调用 SEGV。判据是**自检的对象类型知识
> 必须与 `really_mark` 同源**，否则它比标记多知道或少知道一些类型。
>
> 验收：weakdiff 常规 / `--gc-stress --inv-check=8` / `--gc-gen` / asan 四档全绿；
> vm_tests 269 → **274**（V127a-e，期望值全部取自已对拍通过的语料，不靠推理）；
> gc_tests 69/69（T11-T17 改走真元表）；负对照新增 6 条变异（含两条"数组槽判据"
> 各管一处，专门盯"抄两份"的坑）。**closure.lua 从 TIMEOUT 变成跑到第 89 行的
> 1-based 断言失败**——那是 M8 转换器的活，不再是 GC 的洞。

> **M6 波 1-A（2026-10-30）：`tonumber` + `warn` + 第十五张网 basediff**
>
> 立项依据是 triage 的排名：`require` 26 个文件、`string.format` 25、`load` 25、
> `tonumber` 12。波 1 拆两半，这一半是"纯函数、无宿主依赖"的那两口。
>
> **`tonumber` 的四条反直觉面**（每条都是"合理实现"会给错的地方）：
> ① 失败返回 **nil 且只有一个值**（`luaL_pushfail(L); return 1;`），不是返回 0 个值
>    ——`select('#', tonumber(nil)) == 1`，写成 `return 0` 会改变 `f(tonumber(x))` 的展开；
> ② 带 base 那一档用 **`checktype(STRING)`** ⇒ **数字不当串用**（`tonumber(1, 2)` 报
>    `string expected, got number`），而 `warn` 用 `checklstring` ⇒ 数字可以。两把尺子
>    正好相反，我第一版给 `warn` 用错了（basediff 三格当场翻脸）；
> ③ `b_str2int` 是 `lua_Unsigned n = n*base + digit` ⇒ **回绕不报错**
>    （`tonumber("99999999999999999999", 10)` = 7766279631452241919、
>    `tonumber("9223372036854775808", 10)` = minint）。"检测溢出就失败"更合理，
>    也正是因此它是偏差；
> ④ 检查顺序 `checkinteger(2) → checktype(1,STRING) → 范围`，**两个实参都坏时**
>    报的是 #1 的类型（`tonumber(1, 37)` → `string expected, got number`）。
> 另有标准档的"整串吃完"判据（`"3\0"` 不是数字）与 `nan`/`inf` 在 5.4 之后不再是字面量。
>
> **`warn` 的机制与一条我写错的规格**：`luaB_warn` 先对 1..n 全部 `checklstring`
> 再逐段发 `lua_warning`（参考注释写着理由：边查边发会留下**半条警告**）。
> **5.5 没有 `__warn` 这个东西**——长程计划里我原先写"warn + `__warn` 钩子"是从别的
> Lua 变体记串了（实测 `grep -rn __warn` 在 5.5.1 的 src 与官方 34 个测试文件里都是
> 零命中，已当场改掉）。真正的机制在宿主侧：`luaL_newstate` 装 `warnfon`
> （往 stderr 打 `"Lua warning: "`），`warn("@off"/"@on")` 是控制消息
> （`checkcontrol`：只在 `tocont==0` 且首字符是 `@` 时生效），CLI 启动还发一条 `@off`。
> 我们的 `refrun` 走 `lua_newstate`（**不装 sink**）⇒ 两侧默认都静默，
> **合成协议在差分里不可观察**，那条变异刻意不做（negctl 里记着原因，
> 长程计划 §7 债-6c 记着"要测它得给两个驱动各装一份 warnfon"）。
>
> **第十五张网 basediff（sides=1）**：`basegen.py` 91 格，`tonumber` 全形状 +
> `warn` 的报错面。写两侧共用语料又踩出两条通用坑（都写进 docstring）：
> Python 的 `"\t"`/`"\0"` 会写出**裸字节**（要 `chr(92)` 拼出 Lua 转义本身）；
> 用例**不许用整数下标取参数**（第一版拿 `c[1]` 取"第一个元素"，方言侧它是第二个，
> 整份语料直接炸在拼接上）。
>
> **负对照 6 条变异，首跑 1 处盲区**：`tonumber-base-check-order`（把范围检查提到
> checktype 之前）双探针全漏——因为语料里"base 越界"的格子第一参都是串、
> "第一参不是串"的格子 base 都合法，**两种顺序给出同一条消息**。补 4 格
> "两个实参都坏"的形状（`tonumber(1, 37)` 等）+ 3 格单测后复跑全响。
> 这是"会报错的形状必须点名生成"的**第三种形态**：前两种是"随机撒不出错误"，
> 这一种是"撒出了错误、但撒不出那一条错误"。
>
> 验收：双构建 + 八网 + basediff 四档（常规/压力/分代/asan+压力）全绿，
> 六张既有网 + vmdiff 两档无回归；vm_tests 274 → **279**（V128a-e）。
> 注册面：base 库补上 `tonumber`/`warn`。

> **M6 波 1-B（2026-10-30）：`require` + `package`（loadlib.c 照抄）+ 口子台账诞生**
>
> triage 的头号缺口：16 个官方文件第一行有效代码就是 `require"debug"`。本批把
> `require`/`package` 接通（注册面 85 → 88/148，package 9/9），并顺手把
> `load`/`loadfile` 要用的**文件加载器**先做出来（`load::load_file_chunk`，
> 经 `VM::load_file_fn` 钩子注入——解析与代码生成在 lua.parse/lua.code，
> lua.load 之下没有它们，与 `Collector::Ext` 同一个断环办法）。
>
> **dlopen 不进本仓**（用户明确"require/package 不许夹带 dlopen"）：
> `package.loadlib` 与 searcher_C/Croot 只做到"找到文件"为止。**没找到文件时的
> `no file …` 清单与参考逐字节同形**——那才是 require 报错文案的判据面
> （官方 attrib.lua:53-67 钉的就是整段 `module 'XXX' not found:` 全文）。
> 空壳也守形状：`loadlib` 失败仍返回 `(nil, 消息, "open")` 三个值。
>
> **九条实测才拿得到的规格**（每条都是"照直觉写就错"）：
> ① `lua_isstring` 是 `ttisstring(o) || cvt2str(o)`（lapi.c:314）⇒ searcher 返回
>    **数字**也算错误消息，会被拼进 not found 的文案；返回表则两个返回值都不算。
> ② `ll_require` 交回的是 **`lua_getfield` 读回来的那个值**，不是 loader 的返回值
>    ——loader 自己写 `loaded[name]` 再返回 nil 的形状，交回的是写进去的值（实测 "setinit"）。
> ③ findloader 的前缀簿记是**两处配对**：进循环前加一条 `\n\t`、每条消息后再加一条、
>    循环末 `luaL_buffsub(&msg, 2)` 撤掉最后一条。只改一处会 abort（`msg.erase(0-2)`
>    下溢抛 `out_of_range`）——那也算"探针红了"，但把 C++ 异常当判据是在骗自己。
> ④ `searchpath` 的**切分与消息是两套规则**：搜索时结尾 `;` 不产生条目
>    （getnextfilename），而消息是对**整条替换后的路径**做 addgsub ⇒ 空条目照样出现
>    （`'a.;'` 搜一个条目、消息两条）。我自己先写成了"逐条目拼消息"。
> ⑤ loadlib 通篇是 **C 串语义**（luaS_new/strchr/fopen/`%s` 都在第一个 NUL 停）⇒
>    `require("a\0b")` 查 `loaded["a"]`、`package.path = "??\0?"` 在参考里是 "??"
>    （官方 attrib.lua:230 就写了带 NUL 的 path）。
> ⑥ `package.loaded` **就是** registry 里的 LOADED 表（同一个对象），另建一张会让
>    `package.loaded.x = v` 喂不进 require 的缓存。
> ⑦ `package.searchers` 的 `lua_rawgeti` 循环是**方言站点**（参考从 1 起、本侧从 0）。
> ⑧ `searchpath` 的**实参检查顺序是 4 → 3 → 2 → 1**：参考把四个取值写在一次调用里，
>    C++ 不规定求值顺序，参考那套构建实测从右往左（`package.searchpath()` 报 #2 而不是
>    #1）。这是"抄观测而不是抄合理"的标本——已把"它是编译器产物"写进代码注释。
> ⑨ `readable()` 对**目录**返回真（glibc 的 fopen 对目录成功），于是目录会一路走到
>    加载那一步，撞出 ⑩。
>
> **⑩ 一条把本侧进程打崩的实测**：`load_file_chunk` 第一版用 `std::ifstream` 读文件，
> 读到目录时 `underflow` 抛 `std::__ios_failure` → 无人接 → **terminate（core dump）**，
> 而参考只是干净地报 `cannot read <p>`。改用 `fopen`/`fread` 之后还捡到一条规格：
> 参考那条消息**永远不带 strerror**，因为 lauxlib.c:855 在查 `ferror` 之前把 errno
> 清成了 0（原注释 "no useful error number until here"）。
> **教训**：库函数里"读一个用户给的路径"这种代码，异常路径就是行为差异——
> 参考是 C，它压根没有异常。
>
> **CFn 没有上值**：参考把 `package` 表塞进每个 searcher 的上值，本侧改挂
> `VM::package`/`VM::preload`，并在 roots 里**显式 mark**——否则
> `package = nil` 之后一次 GC 就让 `vm.package` 悬垂（参考靠上值被标记活着）。
>
> **第十五张网 basediff 扩到 247 格 + 一档环境档**。require/package 的语料有两个
> 新要求（都写进 basegen 的 docstring）：模块文件由**生成器**写在语料旁边
> （不许用 io 造文件，那会把"两侧同一份程序"变成"两侧各自造一遍"）；消息里
> 引用的**模块源码行号**是位置参数，映射写在网里（`norm_our` 把
> `<路径>.lua:<行>: ` 加回参考系），不写在语料里。
> 判据自己也翻过一次车：剥位置前缀的正写成 `[^:]*?cases\.lua:\d+: `
> 会把语料的 `ERR|` 标记一起吞掉，于是"本侧多一个 ERR|"被报成差异——
> **判据造出的假差异**，改成要求以 `/` 开头且不含 `|`。
>
> **口子台账落地**（`gaps.json` + `gapcheck.py`，长程计划 §1 要求的机器判据）：
> 四类 `PLANNED/HOST/ASSET/DIALECT` × 三种判据 `absent/stub/none`，
> **两个方向都做过负对照**——故意登记一个已实现的符号 ⇒ 报"过期登记"；
> 故意删掉 io 那一行 ⇒ 报 17 条"未登记缺口"。`check: none` 必须写
> `why-not-checkable`，且脚本会把这类**数出来**（"没判据"允许，"悄悄没判据"不允许）。
> 顺手修了记分板本身：`libsurface.py` 只认 `set_field`/`set_const` 时 package 显示
> 6/9，把已实现的 path/cpath/require 算成缺的——**记分板少算和不算一样是撒谎**。
>
> **工具的两处自身缺陷**（都是这一批暴露的）：① `negctl.run()` 用 `text=True`
> 解码，一条让消息里出现残缺 UTF-8 序列的变异把**整个 negctl 运行**掀了
> （跑到第 3 条崩）⇒ 改 binary + latin-1，与差分网同一条纪律；② 一条变异第一版
> 只改初值，进程 abort 而"看起来抓到了"⇒ 换成两处一起改的真实反命题。
>
> 验收：basediff 常规 / 压力 / 分代 / asan+压力 / **环境档** 五档全绿；
> vm_tests 279 → **291**（V129a-l，期望值全部取自参考实测的
> `/tmp/opencode/v129probe.lua` 输出，不靠推理）；负对照新增 15 条变异。
> 注册面：`package` 9/9、`require` 落地；合计 88/148。

> **M6 波 4（2026-10-30 深夜）：`string.format`（lstrlib.c 的 STRING FORMAT 段）**
>
> triage 的第二大缺口（25 个文件用它拼错误消息），也是 `math.lua` 当时的首卡点。
> 纯函数、无位置参数（`%5d` 的 5 是宽度=计数）⇒ 直接挂进 basediff（sides=1），
> 语料从 247 格扩到 **338 格**。注册面 88 → 89/148（string 14/18）。
>
> **头号发现：`%a`/`%A` 在参考就是 libc。** luaconf.h:600 的
> `#if !defined(LUA_USE_C89)` 把 `lua_number2strx` 定义成 `l_sprintf(b,sz,f,n)`，
> 而 lstrlib.c:1013 那套手写十六进制（`num2straux`/`adddigit`/`L_NBFD`）**只在 C89
> 档编译进去**——我们的参考不是 C89。照"参考自己的实现"抄就会丢掉 flags/宽度/精度
> （手写版一律不生效），inf/NaN 也会从 `inf`/`-nan` 变成 `%.15g` 的出码。
> 参考实测：`%+a` → `+0x1p+0`、`%15a` 右对齐、`%.3a` → `0x1.555p-2`、
> `%a` 配 NaN → `-nan`（那个负号是 glibc 的）。
> **方法论**：读源码找到"参考的实现"≠ 找到"参考实际跑的实现"；条件编译的
> 另一支可能是死代码。这一格我第一版就是照着死代码抄的，是参考实测把它救回来的。
>
> **第二条：结果缓冲必须按 snprintf 的返回值长**（luaL_Buffer 的语义）。
> `%.99f` 配 1e308 要 **409 字节**（309 位整数部分 + '.' + 99），既超过 MAX_ITEM=120
> 也贴近 MAX_ITEMF=418。两个方向都错过：① 把收拢夹在腾出的空间上 ⇒ 409 被砍成 184；
> ② 收拢时按"写了 n 个"收缩而不是按"腾了 room、留 n 个"收缩 ⇒ 每个规格后面拖一串
> 未初始化的 0（`[%s]` 出来是 `abc\0\0…`）。第二种在只截前 40 字节的探针里**看不见**，
> 是"语料要测长度、不能只测前缀"的现场证据。参考末尾那句 `lua_assert(nb < maxitem)`
> 在 -DNDEBUG 下不存在，它靠的是"缓冲够大"而不是断言。
>
> **`%s` 有两道逃生门**（都为了"整条原样、不经过 sprintf"）：无修饰符 ⇒ 全长拼接
> （**内嵌 NUL 也算内容**，实测 `#string.format("%s","a\0b") == 3`）；有修饰符但
> 无精度且长度 ≥100 ⇒ 同样原样。少任何一道只错一半形状，所以两条变异分开摘。
>
> **`%q` 的四条契约**：mininteger 走 0x（十进制那个形状读不回来）；inf/-inf/NaN 写成
> `1e9999`/`-1e9999`/`(0/0)`（**同一个 inf 在 `%a` 下要 `inf`、在 `%q` 下要 `1e9999`**，
> 两条语料各自钉住）；控制字符只在**下一个字符是数字**时补零到三位；带任何修饰符直接
> 报错（判据 `form[2] != '\0'`，"忽略不认识的修饰符"是这类函数最常见的错法）。
>
> **规格合法性的两条隐式契约**：① 宽度与精度**各只吃两位**（`get2digits`），而
> `getformat` 的 strspn 吃任意多位 ⇒ `%1000d` 不是"宽度 1000"而是整条作废；
> ② `'0'` 是合法 flag ⇒ `%099d` 合法（补零到 99），而 `%s` 的 flag 集只有 `'-'`
> ⇒ 同一个 `%099s` 作废。这两件事挨在一起，极易被写成同一条规则。
>
> **"点名生成会报错的形状"的第四种形态**：precision 闸门（`checkformat` 第 4 参）
> 用 `%.5c` 分不出来——"跳过 . 与数字"和"只跳一个字符"两种实现都报错；必须
> **带宽度**的 `%5.3c` 才只让正确实现报错。前三种形态分别是"随机撒不出错误"
> （tablediff）、"撒出了错误但撒不出那一条"（波 1-A 的 tonumber）、
> "摘掉后压根等价"（波 1-B 的 searchpath）。
>
> **`argerr` 与 `error` 的位置前缀是相反的**（参考实测，值得单独记）：
> `luaL_argerror` **不加**位置，`luaL_error` 先 `luaL_where(1)` **加**位置。
> 而且函数名也随调用形状变：`pcall(string.format, ...)` 的 level-1 帧是 pcall 那个
> C 帧 ⇒ 退回搜 loaded ⇒ 限定名 `'string.format'`；`string.format(...)` 写在 Lua
> 函数里 ⇒ level-1 是 Lua 帧 ⇒ 有前缀，且名字从字节码的 GETFIELD 推出，只有短名
> `'format'`。单测里两种形状都要有，且**不写死 chunk 名**（驱动是 `vm`、夹具是
> `vmtest`，写死等于把测试绑到某个驱动上）。
>
> **`%p` 的两条**：`lua_topointer` 判的是 `iscollectable` ⇒ **串也算**（实测给地址，
> 不是 `(null)`）；给不了指针时参考把转换字符换成 `'s'` 再喂 `"(null)"` ⇒ 宽度/左对齐
> 作用在**字符串**上（`%10p` 配 nil 得 `[    (null)]`）。指针本身非确定性 ⇒ 不进网。
>
> **工具/表达层踩的坑**（不是语义，但花了时间，记下来）：C++ 字面量里
> "反斜杠 001"是**八进制转义**（吃掉三个数字）、"反斜杠 n"是**换行**，所以
> `%q` 的期望串（全是反斜杠）手写必错——连错三轮，最后改成**用字符码拼期望串**
> （`kDQ + "a" + kBS + "0012b" + kDQ`）才不再靠数反斜杠。同一个坑的另一面：
> 生成脚本里的注释若含反斜杠 n，会被展开成**真换行**打断注释行（编译错误）。
>
> **负对照 13 条变异，首跑 3 处盲区；三条查下来没有一条是"网漏了"**：
>
> - `format-add-clamps-to-room` 是**我自己造的等价变异**。登记的理由是"snprintf 的
>   返回值可能大于缓冲，所以要夹一道"，但合法规格的最坏输出（`%.99f` 配 1e308 =
>   409 字节）压根不超过腾出的空间 ⇒ 那道 min 永远不触发。手工验了一遍
>   （把余量改成 0，342 格一格都不翻脸）之后，**结论是删掉那截多余的余量**，
>   并把变异换成真实反命题 `format-add-shrinks-by-n`（收拢方向写反 → 每个规格
>   后面拖一串 0，实测翻 10 格）。**"没有判据的机制不留"**在这里第一次反过来用：
>   不是删测试，是删实现。
> - `format-s-long-hatch`：语料只测了**长度**。串长 5000 远超缓冲时，摘掉逃生门之后
>   snprintf 写满缓冲、返回值仍是 5000 ⇒ 长度对、尾巴是补出来的 0。补了
>   "整条相等"的格子（`fm-str-hatch-content`）才抓得到。
> - `format-check-no-width0-rule`：`%099s` **分不出**这条规则——摘掉之后 get2digits
>   吃掉 "09"、停在 '9' 上，两种实现都报 invalid。要**两位**的 `%09s`（停在 's' 上
>   才放行）。这是"点名生成会报错的形状"的第四种形态：**不是缺错误，是缺
>   "错误恰好由这条规则产生"的那个边界**。
>
> 三条的共同点：都在"看起来已经测到了"的地方。首跑绿了 10 条，剩下 3 条里
> 有 1 条的错在我的**变异本身**，不在网。
>
> **顺带挖出：memcap 这张网早就悄悄不咬人了。** 查一个"加帽后 OOM"的用例时发现的：
> `--max-mem` 的 `live` 从 0 起算，而钩子装在 `libs::open` **之后** ⇒ 装配期分配的
> 对象从没被加过账，GC 释放它们时 `live -= osize` 下溢成 ~2^64 ⇒ 此后每次分配都
> "超帽"。修好之后又发现第二层：写死的帽梯子（64K…4M）**全部高于峰值用量**——
> 装配期现在占 ~25K，语料本身只再要几 K，于是没有一个帽能触发失败路径；把紧急
> 重试整个摘掉，2400 例照样全过。第三层：就算压到了也**看不出来**，因为
> `oom_count_` 只数真报出去的 OOM，"失败→紧急回收→重试成功"一点痕迹不留。
> 三处一起修：起点取 `collector.total_bytes()`（下溢时打 `MEMACCT` 吵出来）、
> 帽改成**相对基线**二分+排梯、新增 `Collector::retry_count_` 并由驱动打
> `RETRY\tN`。现在 memcap 报"压到重试路径的用例 312 个"，而 `--negctl`
> 摘掉机制后塌到 **0** —— 这条判据自己也有负对照了。
> **教训**：库越长越大，写死的资源帽会静默变松；**判据要锚在当前实现的量上，
> 并且要能证明"机制摘掉它会响"**，否则它只是在打印一个绿色的数字。
>
> 验收：双构建 + 八网（vm_tests 292 → **305**，V130a-i）+ basediff 五档
> （常规/压力/分代/asan+压力/环境档，338 格）+ 既有网无回归；负对照新增 13 条变异。
> 另：`num::sfmt` 成为本仓**唯一**的 libc 出码入口（模块接口里直接用 libc 格式化函数
> 会触发 `-WTU-local-entity-exposure`），并注明 M7 换引擎时**这条不许换成 dragon4**
> ——`string.format` 的判据是 libc 行为，不是"最短可回读"。

> **M6 波 2a（2026-10-31 凌晨）：`debug` 的内省面 13 个函数 + 第十六张网 dbgdiff**
>
> 波 1-B 之后 triage 的头号闸门（11 个文件卡在 `module 'debug' not found`）。
> 范围是参考 16 个里**不需要往 VM 加新机制的 13 个**；`sethook`/`gethook` 要
> CALL/LINE/RET/RETURN 事件与 `CIST_HOOKED`（排波 2c），`debug`（REPL）是 HOST 口子。
> 注册面 89 → **101/144**（debug 13/16），单测 305 → **316**（V131a-k），
> triage 的缺口排名里 **`debug` 整个消失**，`db.lua` 走到 94% 且闸门正是
> `debug.gethook`。**长程计划 波 2 那行写错了**：它列了 `info`/`locals`/`arg`
> 三个字段——5.5 的 `dblib` 压根没有（实测注册面 16 个，见 `libsurface.py`）。
>
> **`luaL_pushfail` 交回的是 nil，不是 false**（lauxlib.h 的宏就是 `lua_pushnil`）。
> 三处靠它：`getinfo` 层级越界、`getuservalue` 非 userdata、`upvalueid` 无效索引。
> 而 `getupvalue`/`setupvalue` 索引无效时是**零个返回值**（参考 `if (name == NULL)
> return 0;`）——`select('#', ...) == 0` 是判据，往槽里写个 nil 是错的（那会把 #
> 从 0 变成 1）。"失败"与"没有这个东西"在参考里是两种返回形状。
>
> **`debug.getinfo` 的字段有一批是"看起来合理但参考不是这么写的"**（全部实测钉住）：
> 轻 C 函数**不是 closure** ⇒ `nups=0`、`isvararg=true`、`source="=[C]"`、
> `short_src="[C]"`、且**没有 `activelines` 字段**（参考压 nil，`setfield(nil)`
> 等于不建键）；C 闭包的上值名恒为**空串**（不是 nil），Lua 闭包剥了名字才是
> `"(no name)"`；`'>'` 是 `lua_getinfo` 的**内部记号**——它自己 `what++` 跳过，
> 所以 `auxgetinfo` 的 default 分支必须认不出它，而 `db_getinfo` 另有
> `options[0] != '>'` 的 argcheck，两处合起来才给出实测的两条不同文案
> （`'>f'` → `invalid option '>'`，`'Q'` → `invalid option`）；**空串选项合法**
> （返回一张空表）。
>
> **局部变量名有四档**（`luaG_findlocal`）：真名 / `"(vararg)"` / `"(temporary)"` /
> `"(C temporary)"`。第 3、4 档不是装饰——它们让 `debug.getlocal` 能读出**没有名字的
> 槽**的值（`debug.getlocal(0, 0)` 在 C 帧交回 `(C temporary)` 与那个槽的值，官方
> `locals.lua` 专测）。而 `findvararg` 失败时**直接返回**，不再试第 3 档（参考那句
> `return` 在 if 里面）。数字 for 的循环变量叫 `"(for state)"`，那是**编译器写进
> locvars 的真名字**，不是 getlocal 造的。
>
> **`CIST_TAIL` 的两条可观察后果**（本批给 `CallInfo` 新加 `tail` 位，只在
> `OP_TAILCALL` 的 Lua 分支置位，参考 ldo.c:695 全参考只有这一处）：① `istailcall`；
> ② `getfuncname` 对尾调用帧**找不到名字**（推名字要用调用者的字节码，而尾调用已经把
> 那一帧跨过去了）。`debug.traceback` 还在此时追加 `\n\t(...tail calls...)`。
>
> **`lastlevel` 与 `traceback` 的循环形状各错一次，都是"照抄语义没照抄算术"**：
> 参考的 `lastlevel` 返回**最高的合法 level**（合法区间 `0..size-1`），我写成
> `size()` ⇒ 折叠点与尾部各偏一帧；参考的 `while (lua_getstack(L1, level++, &ar))`
> 把自增放在**循环条件**里，所以折叠分支算 `n` 时 level 已是"下一层"，我按 for 尾部
> 自增改写 ⇒ `n` 少 1、尾部少显示一帧（实测参考 `(skipping 21 levels)` + 23 行，
> 变异版 22 + 22）。两条分开成两条变异，**少一条能被另一条掩盖**。
>
> **跨线程（`debug.getinfo(co, ...)`）本侧直接读目标线程的槽**，不实现参考的
> `lua_xmove`：逐字节同形，但少一次跨线程压栈 ⇒ 不用为挂起的协程动它的 top，也不用
> 给 foreign 栈做根窗口纪律。**代价是当场踩了一个真 bug**：`ci.func` 是**那个线程**的
> 槽号，我用 `vm.s()`（当前线程的栈）去索引，读到同序号的另一个对象（实测 `what`
> 报成 `"main"`、traceback 里 `[C]` 那行变成 `vm:`）。协程那格对拍把它抓出来的。
>
> **`luaO_chunkid` 在本仓有两份实现且互相不同意**：`lex::chunk_id`（逐字节照抄）与
> `VM::chunkid`（5.1 形状的 `(string)xxx` 且**完全不截断**）。错误消息里没人发现，
> 因为两个驱动的 chunk 名都短（`vm`/`vmtest`），走的是不截断那一支。`short_src` 把它
> 变成直接可观察的面（官方 14 处）⇒ 合并成一份，搬到 `lua.err` 的 `namespace lua`
> （**不开 `lua::err` 子 namespace**：它与调用方的同名符号打架，实测 `vm_test` 的
> helper `err(r)` 立刻 "reference to 'err' is ambiguous"）。
>
> **合并时挖出"实现与断言一起错"的标本**：`lex_tests` 的 L8d 断言 `chunk_id` 保留
> **46** 个字符，而参考保留 **45** 个（`bufflen -= LL(PRE RETS POS) + 1` = 60-14-1，
> `LL` 是 sizeof-1）。断言是照着实现写的，不是照着参考写的 ⇒ 两边一起错、网永远绿。
> 现在期望值来自**直接链 `liblua.a` 调 `luaO_chunkid`** 的实测（`/tmp/opencode/cid.c`），
> 并补了 L8e 钉 45/44 的分界。**推论：断言的正确来源是参考的行为，不是自己的实现**
> ——同一条断言换个来源就活了。（AGENTS §5 新增一条。）
>
> **registry 成为真表**：`_LOADED`/`_PRELOAD`/`_CLIBS` 从它取，
> `debug.getregistry()._LOADED == package.loaded` **必须为真**（实测参考为真）。
> 波 1-B 那条"loaded 必须是同一张表"的洞换了个入口就会复发，所以这条进了网。
>
> **记分板自己也在撒谎（另一半）**：`libsurface.py` 全文扫 `lua_setfield(L, -2, "x")`
> 当"注册了库函数 x"，于是 debug 多算了两个**函数体内部的表字段**（`db_getinfo` 里的
> `source`、hooktable 的 `__mode`），io/string 各多一个 `__index` ⇒ 分母 148 → **144**，
> 而 debug 永远到不了满分、gapcheck 还会去要两条根本不存在的口子。**多算与少算一样是
> 撒谎**；现在只认 `luaopen_*` 体内的 setfield，且参考侧一个注册数组都没抓到时**大声报**
> （0/0 不等于做完了——第一版猜错数组名踩过）。同类：`set_lib_global` helper 的存在理由
> 是把"给库表起全局名"与"注册同名函数"在形状上分开，否则 `debug.debug` 这个 HOST 口子
> 会被报成"已存在"，gapcheck 反过来判台账腐烂。
>
> **debug 破例做合成网（原划 B 档）**：B 档的理由是"io/os 需要真文件、真进程"，
> 那条对 debug 不成立——它的输出面是纯文本。`dbgdiff`（sides=2，索引基按侧填 `IDX`，
> 这一处 sed 就是 M8 转换器要做的机械平移的样本）+ 一份静态语料（**114 格输出**），映射规则**只有三条且
> 全部来自 DIALECT**：`CHUNK:` 一律 +1；`linedefined=`/`lastlinedefined=` +1 且
> **-1 也跟**（本侧主 chunk 哨兵 -1 ↔ 参考 0）；`currentline=` +1 但 **-1 不动**
> （那是"没有行号"，参考同样用 -1）。**两个 -1 语义不同，一条规则盖不住**——第一版
> 合成一条，主 chunk 那格就永远对不上；而 C 函数的 `linedefined=-1` 与主 chunk 的
> `-1` 在本方言里**合成同一个值**，映射必须借 `what` 消歧，所以语料保证"凡出现
> `linedefined=` 的行都带 `what=`"，缺了**当场炸网**而不是悄悄少映射。
>
> **本网的一处盲区（写进 docstring）**：`luaO_chunkid` 的三条**截断**分支在这张网里
> 跑不到（两侧 chunk 名都短）。实测把 45 改成 46，dbgdiff 一格都不翻脸 ⇒ 它的判据
> 只能是 `lex_tests`，negctl 的 `chunk-id-string-keeps-46` 探针因此挂 `lex_tests`。
>
> **负对照的帽梯子在这里第二次复发**（波 4 写下"这条会反复复发"，一晚上就应验）：
> negctl 自己抄了一份写死的 `LOAD_CAPS=[700…3400]`，而库变长（debug 13 个函数 +
> registry 三张子表）之后**装配基线涨过 3400** ⇒ 每条帽都在启动期 OOM、语料一行没跑
> ⇒ 探针空转。预检把它逼出来了（三条探针"干净构建上就响"），但**响的理由是假的**：
> 启动期 OOM ⇒ VM 没关 ⇒ LeakSanitizer 打 `SUMMARY: AddressSanitizer: N byte(s)
> leaked`，而 `run_caps` 用子串 `"AddressSanitizer" in out` 判命中 ⇒ 泄漏冒充 UAF。
> 三处一起修：① 帽改成**按语料自己的需求现量**（二分出"能跑完的最小帽"再按 1.25×
> 铺梯，比原来更密，因为窄窗口变异只在个别帽上响）；② 跑 asan 驱动一律
> `detect_leaks=0` 且**精确匹配报告头**；③ 收尾要求至少压到一次分配失败
> （`RETRY\tN` 或 `OOM\tN`），一次都没压到就**判红**——探针空转不是"机制没问题"。
> 另修一条判据口径：memcap 的"跑通 = 输出以 OK 开头"只适用于 `return 值` 形状的语料，
> 探针语料是 `print(...)` 形状，会被一路误判成跑不通 ⇒ 换成与输出格式无关的判据。
>
> **negctl 又长出两种"假负对照"，这次是它自己在"变异根本没跑起来"上撒谎**：
> ① 变异**编不过**（我写的 `*state::uv_ref(...)` 解引用一个 `Value&`）⇒ 旧版存
> `{"build": "FAIL"}`，而汇总里 `missed = [k for k, v in r.items() if not v]` 见值为真
> ⇒ 打印"**全部探针响应 ✓**"。一条没产出可运行程序的变异任何探针都不可能响，
> 它被记成了正对照——**比记成盲区更糟**，因为没人会去查一个 ✓。
> ② 汇总 `blind += len(missed)` 数的是"某条探针漏了"，打印的却是"这些机制被摘掉后
> **没有网**会响"：本次 6 条"盲区"里 5 条其实被另一张网抓到了。**措辞就是一个数**，
> 而数就是判据。现在分三档：假对照（判红）/ 无人抓到（判红）/ 部分漏（不判红但单列）。
>
> **②的副产品是免费的单测体检**——三条"部分漏"里两条当场指出弱检查（第三条
> `chunk-id-string-keeps-46` 的 vm_tests 漏是**设计如此**：那条判据属于前端，
> `lex_tests` 才是它的家，网与单测不必重复钉）：V131i 只匹配
> `(skipping N levels)` 的**形状**不钉数（两条折叠算术变异全绿）；V131k 用
> `what == "Lua"` 当跨线程判据（拿错线程的栈去索引，**撞见另一个 Lua 闭包完全可能**）。
> 都换成精确判据：折叠改成不变式 `skip == 实测总层数 - 22 - from` **且** 显示帧数 == 21
> （总层数由同一程序里数 `debug.getinfo(level)` 得到 ⇒ 不依赖夹具帧数，两侧实测同值）；
> 跨线程改成比**对象身份** `debug.getinfo(co, 1, 'f').func == body`。复验：两条变异
> 现在 vm_tests 也抓到了。**判据要能指出"错在哪"，不是"长得对不对"。**
>
> **还有一条是"假反命题"**（与等价变异同族，但更隐蔽）：我登记的
> `debug-getinfo-accepts-gt-option` 往 `aux_get_info` 加一个 `case '>'`，首跑两条探针
> 全绿——那不是盲区，是**加进去的代码压根不可达**（库层的 `options[0] != '>'`
> argcheck 先拦了）。真实反命题是**摘掉库层那道 argcheck**（会让两条不同文案退化成
> 同一条）。登记前先问："摘掉之后程序行为真的变了吗"——这次答案是"连编译产物都没变"。
>
> **本批最大的一条：dbgdiff 的 asan 档带出一个核心 use-after-free（HEAD 上同样崩，
> 波 7 埋的洞，与 debug 库无关）**。`xpcall(f, tostring)`——**msgh 是轻 C 函数**——
> 在 `--gc-stress` + asan 下 SEGV。根因：`ScopedAnchor(c, v)` 无条件
> `o_(gc_value(&v))`，而轻 C 函数（`VLCF`）的 payload 是**宿主代码指针**（
> `set_cfunction` 刻意不给它的 tt 加 collectable 位），于是 `anchor_obj` 把一个
> 代码地址当 `GCObject*` 交给 `set_gc`，而 `set_gc` 要读它的对象头来算值 tag ⇒
> 读到函数序言的字节（`0x41`）⇒ 锚点表里钉进一个 `tt=0x41` 的假对象 ⇒ 下一次
> 遍历锚点表在 `link_list` 往空 gclist 域写 ⇒ SEGV。
> **为什么现在才发现**：C 闭包当 msgh 是真对象（不响），而此前所有语料的 msgh 都是
> **Lua 函数**；`xpcall-msgh-inv` 那条探针恰好也是 Lua handler。**两侧输出逐字节
> 相同** ⇒ 值比对天生看不见（AGENTS §4.2 的第四次现场），判据只能是 asan。
> 定位手法记一下：① 按段/按行 ddmin 缩到 1 行；② 发现"任何 C 函数当 msgh 都响、
> Lua handler 都不响"就排除了 debug 库；③ `git stash` 回退 `src/`+`tests/` 重建
> asan，确认 HEAD 同样崩（**归因先于修复**）；④ 给 `set_gc` 加"对象头 tag 合法吗"
> 的临时校验 + `ASAN_OPTIONS=handle_abort=1` 拿栈 ⇒ 三帧之内指到 `ScopedAnchor`。
> 修法放在 `ScopedAnchor` 自己身上（只在 `is_collectable()` 时锚），四个调用点一起
> 受益；负对照 `anchor-ignores-collectable-bit` + 探针 `msgh-lightc`（**只挂 asan
> 探针，不挂 vm_tests**——根集合的洞值全对，挂单测只会长期产出一条假的"弱探针"）。
>
> **还顺手抓到 memcap `--tight` 档的同一处腐化**（写死的 `[3200…400]` 已全低于装配
> 基线 28K ⇒ 只压"启动即 OOM"，压不到它立身的加载期窗口，实测压到重试路径 **0** 例）：
> 改成 `tight_caps_from(基线)` 之后 **388** 例。这是"写死的资源帽"第三次复发（见
> AGENTS §4），三处现在全部改成现量。
>
> 验收：双构建 + 八网（lex 28、vm **317**）+ dbgdiff 四档（常规/压力/分代/asan+压力）+
> basediff 五档（常规/压力/分代/asan+压力/环境档，342 格）+ 前端七网与
> orderdiff/matchdiff/mathdiff/namediff/tablediff/weakdiff + vmdiff 两档无回归 +
> memcap 四档（常规 239 / asan 228 / tight 388 / tight+asan 363 例压到重试路径）+
> gapcheck（台账 16 行，`debug-lib` 一行拆成 `debug-hook`/`debug-repl`/
> `udata-uservalue` 三行）。
> 负对照新增 **13 条变异**（12 条 debug + 1 条锚点位判据）与 `dbg-plain`/
> `dbg-stress`/`lex_tests`/`msgh-lightc` 四个探针；14 条 debug 族变异**全部有网响应**
> （唯一剩下的"部分漏"是 `chunk-id-string-keeps-46` 之于 vm_tests——设计如此，
> 那条判据的家在 `lex_tests`）。

> **M6 波 2c（2026-10-31 早晨）：`debug.sethook`/`gethook` 与 VM 的五类执行事件**
>
> debug 库剩下的那一半，也是 M6 里**唯一长在 VM 上**的一块：CALL/RET/LINE/COUNT/
> TAILCALL 五个事件 + `transferinfo`（`ftransfer`/`ntransfer`）+ `CIST_HOOKED` +
> `_HOOKKEY` 弱键表。注册面 101 → **103/144**（debug **15/16**，只剩 `debug.debug`
> 那个 REPL 是 HOST 口子），dbgdiff 语料 114 → **158 格**，负对照新增 **27 条变异**。
>
> **两条"参考有、本侧没有对应程序"的分支，实测之后不假造**：① `db_gethook` 的
> `hook != hookf` → 交回 `"external hook"`——本侧没有宿主 C 钩子 API，那条不可达；
> ② `CIST_HOOKYIELD`（钩子里 yield 后 resume 要回退一条指令）——**钩子里 yield 根本
> 不成立**：参考的 `hookf` 用 `lua_call`（= `luaD_callnoyield`）调钩子函数，实测
> `coroutine.yield` 在钩子里报 **"attempt to yield across a C-call boundary"**，
> `coroutine.isyieldable()` 在钩子里是 **false**。本侧用现成的 `NoYieldGuard` 对齐
> 同一机制，于是那套 yield 簿记在本侧没有对应程序（AGENTS §5"没有判据的机制不留"
> 管的是自己造的机制；照抄参考的分支不可达时只登记，不删）。
>
> **结构差一处（省一层，不省存储）**：参考的钩子处理器是宿主 C 函数指针 `L->hook`，
> Lua 侧 `debug.sethook` 注册的是固定桩 `hookf`，真函数存在 `registry._HOOKKEY[线程]`。
> 本侧没有宿主 API ⇒ `L->hook` 这一层直接省掉（`hookmask != 0` 与参考的 `hook != NULL`
> 等价，因为 `lua_sethook` 把两者一起清零），**但 `_HOOKKEY` 仍是唯一存储**：
> 弱键 ⇒ "钩子函数被谁引用"这个 GC 事实两侧一致（线程活着强引用，线程死了整项消失），
> 而每次事件查表也和 `hookf` 同形（表被 `debug.setmetatable` 改掉是可观察的）。
>
> **本批由语料抓出的真 bug 三条**（都是"合理实现"与参考实现分家）：
> ① **变参函数的第 0 条指令不经过 `luaG_traceexec`**。参考有两个 trap：帧上的
> `ci->u.l.trap` 与 `luaV_execute` 的**局部** `trap`；`luaG_tracecall` 对变参函数
> `return 0` 只清局部（CALL 钩子改由 OP_VARARGPREP 补发）。本侧只有一份标志，
> 于是行钩子抢在 CALL 钩子前面多发一次——实测参考是 `line 42, call, line 40`，
> 本侧第一版是 `line 42, line 40, call`。**把两个标志合成一个之前，先问它们有没有
> 分开过的时刻**。
> ② `debug.sethook(f, "l")`（不写 count）报 "number expected, got no value"——
> 参考是 `luaL_optinteger(L, arg+3, 0)`，**缺席取 0** 而不是报错。最常见的写法第一下就挂。
> ③ 钩子里 yield 的文案多了一段位置前缀。`luaG_runerror` 只在 `isLua(L->ci)` 时加前缀，
> 而报这句时 ci 是 `coroutine.yield` 自己的 **C 帧**。**同一条判据在"outside a
> coroutine"那支修过一次，这次是姊妹分支漏改**——一条规则的两个出口要一起改。
>
> **`ftransfer` 是"局部变量索引"那一族，方言要减 1**（DIALECT §3 已把
> `debug.getlocal` 的索引列为 0-based，而 `ftransfer` 就是这套编号里的一个索引：
> 参考写死 1 = 第一个实参，本侧写死 0）。**顺带暴露一处实现布局泄漏到可观测面**：
> 参考的 C 函数把结果**压**在实参之上（`precallC` 不抬 `L->top`），而本侧的 CFn 契约是
> "结果写回 base"（base 同时是第一个实参槽）⇒ 同一个 `ftransfer` 指向的槽里两侧放的
> 东西不同，钩子里 `debug.getlocal(2, ftransfer + k)` 就读不出那串结果。修法是在
> **钩子边界**上按参考的落点把结果重摆一遍（`run_c` 里，只在装了 return 钩子时跑，
> 常规路径零改动），于是 `ftransfer` 与参考**恰好差 -1**、读出的值逐字节同形。
> **反面选择是"数值对齐但读出的值是垃圾"**——那会把 API 变成谎话，而官方 db.lua 的
> `eqseq(inp, {3})` 那类断言读的就是值。
>
> **三条"顺序"判据**（都不是排版细节）：① RET 钩子在 `__close` **之后**发（参考
> `moveresults` 的 `CIST_TBC` 分支注释 "call hook after '__close's"），本侧对应
> `finish_return` 关完才调 `poscall`；② `OP_RETURN0/1` 是零分配快路，自己弹帧、
> 不走 `poscall` ⇒ `hookmask` 非 0 时必须改走慢路（参考源码里那句 "no hurry..."），
> 否则 `function () end()` 这类返回少一格 return；③ `rethook` 给调用者设 `oldpc`
> 那半句**与 return 钩子开关无关**（参考把它放在 `if (hookmask & MASKRET)` 之外），
> 漏了它，函数返回后的第一条指令会被行钩子当成换行。
>
> **`allowhook` 的还原点在保护边界，不在钩子里**：钩子报错时参考靠 longjmp 天然跳过
> `luaD_hook` 尾部的 `allowhook = 1`，真正把还原做掉的是 `luaD_pcall`（ldo.c:1093）。
> 本侧对应 `VM::try_call` 存/还一次。少了它，**一次钩子报错之后本线程再也收不到任何
> 钩子事件**——语料 `he-caught` 之后紧跟 `he-alive` 就是盯这一格的（官方 db.lua 的
> "钩子里报错"几段紧接着还要继续用钩子，靠的也是它）。
>
> **补掉 AGENTS §7 挂了两批的 namediff 欠账 ③ 第一格**：`funcnamefromcall` 认
> `CIST_HOOKED` → `("?")`/`"hook"`。判据形状不是"钩子里报错"，而是**钩子函数本身是
> C 函数且它报参数错**——此时它的调用者帧就是那个被钩住的帧。语料用
> `debug.sethook(math.sin, "l")`：带分支得到 `bad argument #1 to '?'`，摘掉分支会从
> 被钩住那帧的字节码推出 `'pcall'`。另一格 `CIST_FIN`（"__gc"）仍然不做：本侧 `__gc`
> 的报错是静默丢弃的，无对应程序。
>
> **dbgdiff 长出第四条方言映射**：`ftransfer=` 跟 +1，同一行的 `ntransfer=` **不跟**
> （它是计数不是索引）。语料把两者并排摊出来，就是为了"少平移一个"不能静默通过。
>
> **一处系统性欠账（记债-10，本批只对齐 debug 库）**：各库表的字段插入顺序与
> `luaL_Reg` 声明顺序不同（`open_string` 是 len/reverse/upper…，参考 strlib 是
> byte/char/dump/find…），`new_table` 的容量也与 `luaL_newlib` 的不一致 ⇒
> `pairs(库)` 的顺序两侧不同。debug 库本批已改成照 `dblib` 顺序；**判据（一张跨库的
> `pairs(库)` 顺序网）还没有**，所以这条不是"改完就完"，是要连网一起补。
>
> 验收：双构建 + 八网（vm 317 → **330**，新增 V133a-m 十三格）+ dbgdiff 四档
> （**162 格**）+ basediff 五档（342 格）+ 前端七网与 orderdiff/matchdiff/mathdiff/
> namediff（**220 格/种子**，钩子族 9 格）/tablediff/weakdiff + vmdiff 两档（4000 例）+
> memcap 四档（常规 **262** / asan **248** / tight **425** / tight+asan **404** 例压到
> 重试路径）+ gapcheck（台账 16 行：`debug-hook` 销账、`debug-gethook-external` 新登记）
> + libsurface **103/144**。负对照新增 27 条钩子变异（26 条有网响应；
> `hook-call-no-frame-top-protect` 手工复现过常规与 asan 两档确实压不到，登记
> uncatchable，理由见 claim）。
>
> **两条流程教训（都花了时间，记进 AGENTS §5）**：① **跑 negctl 期间不许碰工作树**——
> 它的还原是整文件覆盖启动快照，我中途改的 `call_hook` 顺序被静默抹掉；我另起
> `ninja -C build-asan` 与它抢同一棵树，导致"上一条变异的产物出现在下一条的结果里"
> （`hook-call-no-frame-top-protect` 看起来"反向断言失败"就是这个）。② **登记盲区之前
> 先手工跑一次变异**：别拿工具的红色当结论，也别拿工具的绿色当结论——那条变异我是
> 常规 + asan 各跑一遍才确认"确实压不到"。③ 顺带一条同族的：V133c 的期望值我按
> "钩子只在 `h` 上响"推成 101，实测 201（收尾的 `debug.sethook()` 自己也是一次 C 调用）
> ——**单测的期望值必须量，不能推**。
>
> **negctl 提速（波 2c 收尾的工具项）：钱不在模块链上，在扇出上。** 先量后改——
> 改 `src/vm/lua.vm.cppm` 之后 asan 全量重建 20.9s，分布是：模块本体 1.0s、它的两个
> 下游模块（`lua.libs` / `lua.load`，ninja 已并行）1.4s、15 个链接合计 0.2s，而
> `tools/reftable/vmdriver.cpp` **7.0s** + `tests/unit/vm_test.cpp` **8.9s** = 全程的 76%。
>
> **一条否掉的方案（记下来免得再试一遍）**：把 modules 依赖图从"连环珠"压平、每层
> 多放几个模块。实测 17 个模块、最长链 7 层，但**整条链只值 2.3s**，而且第 3、4 层
> 本来就是 2 宽、ninja 已经在并行它们 ⇒ 压平省不出东西。真正花钱的是**扇出**：普通
> `.cpp` TU 间接 import 被改的模块，BMI 一变就重编。要治它得做接口/实现分离
> （module partition，让"改函数体"不动 BMI）。**已做（ADR-0013，2026-10-31）**：
> `lua.libs` 的 252 个函数体搬进 `src/lib/lua.libs.impl.cpp`（模块实现单元），
> 接口只剩 `open` / `alias_flat`。实测改一个函数体的 asan 增量重建
> `vmdriver + vm_tests` **16.49s → 3.55s**（三次 3.541/3.550/3.585s），消费者 TU
> 重编 **2 → 0**。**没到计划里的 ≤3s 门槛**（波 5 后实现 5124 行，单 TU 的
> `-O2 -g` 编译约 3.5s），原因与"再拆要付什么"记在 ADR-0013 的"后果"。
> **`lua.vm` 仍会扇出**（38 条变异），同一种病在上一层，未做——将来要治先量它
> 的跨模块使用面，别照抄 `lua.libs` 的"只用两个名字"。
>
> **做的是两件便宜事**：① negctl 只建这批探针真正要跑的可执行文件（`targets_for`：
> 语料类网与内存帽档都只要 `vmdriver`，实测 9.0s）；**认不出探针就回落全量**——宁可
> 慢不可漏建，漏建等于让探针跑上一轮变异留下的旧二进制，那会把"没抓到"写成结论。
> ② 收尾不再每条变异补一次全量（原来是"建变异 21s + 还原后再建 21s"），改成整轮
> 结束补一次，且走 `finally`（中断也补）；实测按需跑完之后 `ninja -C build-asan`
> 报 `no work to do`。另加一条预检：`PROBE_TARGETS` 里有不存在的目标就当场拦下
> （负对照验过：塞一个假名字 ⇒ 非 0 退出并说清三种可能原因）。
>
> **判据是两条路径结论逐字一致**，不是"变快了"。`--full-build` 既是逃生阀也是 A/B
> 开关。`targets_for` 的输出空间是**可穷举的**：148 条变异只产生 5 种目标子集
> （`vmdriver` / `vm_tests` / `vm_tests vmdriver` / `gc_tests` / `gc_tests vmdriver` /
> `lex_tests vm_tests`，外加 3 条 `uncatchable` 走"不建不跑"）——**每一种都做过
> 按需 vs 全量两跑**，剥掉"只建：…"那行后 diff 为空；3 条 skip 路径单独跑过，
> 汇总仍打"整条已登记压不到（不跑）+ 原因"、退出码 0。10 条钩子变异：124.8s vs
> 244.8s（**1.96×**）。
>
> **一条流程教训（花了 12 分钟）**：整轮 negctl 我试图放后台跑，12 分钟只推进了
> 十几条（多数变异挂的是语料网，探针本身比构建贵），于是决定停掉——**但 SIGINT
> 对它无效**：非交互 bash 给 `&` 起的后台命令把 SIGINT/SIGQUIT 设成 SIG_IGN，
> Python 继承了这个"忽略"。只能 SIGTERM，而 SIGTERM 不走 `finally` ⇒ 树里留着一条
> 变异，得 `git checkout -- src` 再手工全量重建（先确认那条 diff 里有 `NEGCTL` 标记
> 才敢丢）。**结论：negctl 要停就前台跑，别后台**；顺带一条同族的坑——
> `pkill -f "ninja -C $PWD/build-asan"` 会匹配到发起它的 shell 自己的命令行，
> 把自己杀掉。

> **M6 波 3（2026-10-31 上午）：`load` / `loadfile` / `dofile` / `string.dump`**
>
> 落点：`load::load_chunk`（参考 f_parser 的那一段）+ 三个入口（文件 / stdin /
> 内存串）+ `load::dump_chunk`；库层 `baselib::c_load`/`c_loadfile`/`c_dofile` 与
> `strlib::c_dump`。跨模块仍走 VM 上的**函数指针接缝**（`load_file_fn` 加了 mode
> 参数，新增 `load_stdin_fn`/`load_text_fn`/`dump_fn`），理由与 `Collector::Ext`
> 同：不把解析与 dumper 整条编译链拖进 `lua.libs`。
>
> **这一批的偏差几乎全是"5.5 改了 API 语义"型的**，逐条跑参考实测（不是推）：
> ① **`lua_isstring` 在 5.5 把数字也算串**（lapi.c:314 `ttisstring(o) || cvt2str(o)`，
> 5.4 是只判 LUA_TSTRING 的宏）⇒ reader 返回 42 **不报错**，内容拼成 "4242…"；
> ② reader 返回**空串等于 EOF**（`luaZ_fill` 判 `size == 0`）；③ reader 自己报错
> （含在里面 `coroutine.yield`）**不是抛出**，被 `lua_load` 的保护调用转成 load 的
> 失败消息，错误值**原样**交回（`error({code=1})` → 第二个返回值就是那个表）；
> ④ `load` 失败返回 **nil** 不是 false（5.5 的 `luaL_pushfail` 在未定义
> `LUA_FAILISFALSE` 时就是 pushnil，lauxlib.h:171）；⑤ env 实参**按在场判、不按
> 非 nil 判**（`!lua_isnone`）——`loadfile(f,'t',nil)` 把 `_ENV` 装成 nil，官方
> files.lua:617 就断言 `f() == nil`；⑥ **chunkname 走 C 串 API**（`luaS_new` /
> `"%s"`）⇒ 名字里的 NUL 截断，而**源文本不截**（`luaS_newlstr` 带长度）；
> ⑦ BOM/shebang 只在 `luaL_loadfilex` 跳，`load` 不跳；⑧ 二进制判定**只看首字节**
> 0x1b（本侧此前判四字节签名，两字节输入会被误当文本 —— 实测改掉的偏差）；
> ⑨ shebang 之后紧跟二进制签名时，参考把"补行号那个换行"**撤掉**（lauxlib.c:841
> 的 `lf.n = 0`），否则走不到 undump（官方 files.lua 有这一格）。
>
> **顺带修的一条老偏差**：`OP_GETTABUP` 把上值**拷成局部变量**再交给
> `finishget`，于是报错时的 `varinfo`（按**身份**比对上值）认不出来 ——
> `load(f,"c","bt",nil)` 之后取全局，参考报 `attempt to index a nil value
> (upvalue '_ENV')`，本侧整段括号是缺的。改成传上值槽的引用（`upval_ref`，
> 与旁边 `&vm.s(rb)` 同一类指针，用完不扩栈）。
>
> **网与判据**：basediff **342 → 432 格**（+90：mode 判据/检查顺序/chunkname 渲染
> 与三条截断/reader 五种终止与报错/env 三种在场/文件面 13 格/dofile/string.dump
> 含 strip 与"dump 有损"）；dbgdiff **162 → 183 格**（+21 条 `cs-*`，把
> `luaO_chunkid` 三条截断分支与 45/46、59/60、56/57 三个边界**从盲区变成网内**，
> `lex_tests` L8 的独立判据保留）；vm_tests **330 → 343**（V134a-n，钉的是
> **行号**——basediff 刻意把消息里的 `:行号: ` 剥成 `:L:`，两侧都不许在那儿丢
> 判据，所以行号必须由字面量钉）；negctl **148 → 169 条变异**（21 条新机制，
> 全部有网响应，其中一条按 `miss_why` 报名"basediff 结构上看不见位置前缀"）。
> libsurface **103 → 107/144**；gaps.json 删掉两行 PLANNED（16 → 14）。
>
> **triage 的效果最直观**：库缺口排名从"load 家族 + io/os/utf8"缩到只剩
> **io(11) / os(11) / utf8(2) / bit32(1)**，14 个官方文件到 100% 覆盖，
> 剩下的卡点是 C 测试模块（`T`/`_soft`/`_port`/`tracegc`，债-7 = 波 7 第一步）
> 与 harness 全局（`arg`/`undef`/`fact`，M8 转换器的活）。
>
> **三条流程教训（都花了时间）**：
> ① **别把手工试的变异用 `git checkout --` 还原**：我在试 `load-stdin-chunkname-plain`
> 的编译错误时 `git checkout -- src/load/lua.load.cppm`，把该文件**未提交**的整段
> 波 3 实现一起抹了（重写花了十分钟）。要手工试变异就先 `cp` 一份到 /tmp，从副本
> 还原；这条与 §5"跑 negctl 期间不许碰工作树"是同族——**还原手段必须比"我以为的
> 原始内容"更可靠**。
> ② **变异锚点必须是整行**：`load-stdin-chunkname-plain` 第一版锚了半行，替换文本
> 末尾的 `// NEGCTL` 把行尾剩下的实参一起注释掉 ⇒ 编不过 ⇒ 被记成**假对照**。
> negctl 现在会把这种"编不过"判红，但预检阶段就能拦下更好（锚点唯一性已核，
> "锚点是不是整行"目前没有机器判据）。
> ③ **语料写错形状会让负对照集体沉默**：`rd-basic`/`rd-nil-eof`/`rd-empty-eof`/
> `rd-num-ok` 四格第一版写成 `callres(<reader>)` 而不是 `callres(load(<reader>))`
> ——**根本没经过 load**，于是"摘掉 EOF 判据"这类变异一条都不响（`reader-empty-not-eof`
> 当场被判"无人抓到"）。这就是 §5"机制有测试不等于功能能用"的第三种形态：
> 探针看着在测 load，其实测的是被加载代码之外的东西。
> 另有一条同族的**网自身**缺陷：`libdiff.run_side` 不重定向 stdin，而波 3 之后
> 语料能写 `loadfile()`（读 stdin）⇒ 在终端下会**阻塞到超时**。现在统一
> `stdin=DEVNULL`，两侧同形。

> **M6/M8 波 7（2026-10-31 中午）：转换器地基 + 测试版参考解释器 —— 一条被实测推翻的排序**
>
> 建的东西（都在 `tools/m8/`）：`astdump`（AST + **精确到字节**的 span，含
> `--check-spans` 自证）、`spanselftest.py`、`dialect_trans.py`（转换器）、
> `m8diff.py`（预言机：原始文件跑参考、转换后文件跑本侧，逐字节比）、
> `mempeak.py`；`refdbg`（ltests.c 的测试版参考解释器，债-7）；`vmdriver` 加
> `-e <前置 chunk>` 与 `--m8`（不打印 chunk 返回值）。
>
> **实测结论先说，因为它推翻了一条排序判断**：长程计划 §8 写"波 7 现在比波 6
> 更值钱：23 个文件卡在转换器与债-7，不是卡在库"。装上转换器之后跑全量差分，
> **0 个文件通过**，而卡点排名是：缺 `io`（attrib/cstack/locals/files）、缺
> `string.pack`/`packsize`（bitwise/tpack/sort）、报错消息里的行号（errors/goto/
> db 的 `string.find(msg, ":14:")` 模式）、以及若干未诊断断言（coroutine:126、
> constructs:10、calls:164、math:807、nextvar、gc）。⇒ **波 5/波 6 是波 7 的
> 前置，不是它的备选**。转换器这边继续做只能拿到"更多规则"，拿不到"通过"。
>
> **M8 卡点排名重测（2026-11-02 凌晨，M6 波 5/6/7 之后）**：`m8diff --report`
> 全量 **0/34**，但**卡点已经换了一批**，上面那条"第一卡点是缺 io"**过期了**：
>
> | 卡点 | 文件数 | 文件 |
> |---|---|---|
> | 缺 `io` | 4 | attrib / files / cstack / locals |
> | `string.format("%a %A")` | 1 | strings |
> | `string.pack` 的格式校验 | 2 | tpack / sort |
> | `math.random`（§7 已知引擎偏差） | 1 | math |
> | **`nextvar` 的种子两侧不同** | 1 | nextvar |
> | 零散断言（各要单独查） | 13 | bitwise calls constructs coroutine db errors genc goto gc pm … |
>
> 两条结论：
> ① **io 只挡 4 个文件，库的行为差异挡 10+ 个**。"波 5/波 6 是前置"仍然成立，
>   但下一步不该先做 io——先修 `%a` 与 `string.pack` 的格式校验（各挡 1–2 个文件，
>   且是纯函数、网现成）。
> ② **`nextvar` 那条是网的口径问题，不是库缺陷**：它把随机种子打进了输出
>   （参考 `0X9880811d:83…` / 本侧 `0Xfe33a8ca640…`）。§7 早就定了"随机数不比值"，
>   这里漏了归一化——**先修网，别去改库**。同一类还有 12 个 VACUOUS（参考侧输出
>   <32 字节，`T`/`_soft` 门后两侧一起跳过），它们不是"通过"，要单独记。

> **波 8 订正（2026-11-01 凌晨）：上面那条排名里的前两项是错的，实测推翻了。**
>
> | 原登记 | 实测 |
> |---|---|
> | `string.format("%a %A")` 是 M6 缺口 | **不是**。`fmt.lua` 的 175 格（13 种格式 × 13 个值 + `%q` 的浮点）**逐字节一致**，`basediff` 的 `fm-hex-*` 早就钉着 |
> | `string.pack` 的格式校验是 M6 缺口 | **不是**。`packdiff` 3449/3449、手写 76 格 pack/unpack/packsize **逐字节一致**（含 `integral size (-858993460)` 这种参考自己的 `%d` 截断） |
> | `strings` / `tpack` / `sort` 失败 | **是转换器的**：① 位置实参把**负数也 −1**（`sub(s,-4)` → `sub(s,-5)`，DIALECT 明写 `p<=0` 原样）；② `sub(s,0,0)` 映射成 `sub(s,-1,-1)`（方言的 quirk 消除项，要人工分支）；③ 把格式串里的**变量**当数组下标（`pack("<i" .. i)` → `.. (i + 1)`） |
>
> **教训与 §8 同族**："轮不到"="跑一遍才知道"。`%a` 与 pack 都是**纯函数**，
> 各跑一遍 0.1 秒就能证伪，但台账里那条排名从 10-31 一直传到 11-01。
> 记法：**卡点写进台账时必须附"怎么验的"**（网名 + 行数），否则下一轮会被
> 当成事实继续引用。
>
> **这一轮真正抓到的是两个 abort**（网里一格都没有）：
> * `string.rep('a', maxinteger, ',')` 的旧上界判据 `n > (SIZE_MAX - l)/(l+sl)`
>   把"恰好等号"放行 ⇒ `std::length_error` 穿出 C 边界 ⇒ `std::terminate`；
> * `string.pack("c" .. maxinteger, "")` 的 `std::bad_alloc` 同样穿出 ⇒ abort。
>   统一收口在 **`run_c` 边界**（bad_alloc/length_error → `memerrmsg`）。
> * **ASan 档的坑**：ASan 对 >1 TiB 的请求直接 abort，`allocator_may_return_null`
>   在 clang 22 实测不管用 ⇒ 两档判据不同。收口放在**驱动**（`vmdriver` 换全局
>   `operator new`，上限 `min(RLIMIT_AS, 1 TiB)`），产品代码不加魔数。
> * 新增 4 条负对照，其中 `str-rep-no-wrap-guard` 只有 `l+sl == 3` 的回绕形状
>   抓得住（`l+sl == 2` 时第二道判据照样报 too large ⇒ **等价变异**）。

> **转换器修了第一条，并把这轮的诊断手段固化成工具**：
> * `dialect_trans.py` 的字符串位置以前对**所有整数**无条件 −1。DIALECT §2 是
>   `p > 0 → p−1；p <= 0 原样`（两侧对 `p<=0` 落到同一个字符）。更要命的是负数
>   在 AST 里是 **`un(-, int)`** 不是 `int(-4)`，只改 `k=="int"` 分支不管用——
>   第一版改完 re-run 发现**一行没变**，查 AST 才看到。修完 `strings.lua` 的
>   断言失败 **19 → 13**（用 `failscan` 数），34 个文件**没有一个变差**（逐文件
>   比"第一处差异的行号"）。
> * 剩下的三类都**不是机械平移**：`string.find` 的**返回值**（0-based 半开）
>   要与右侧字面量一起改；`mini`/`maxi` 这种**变量**静态分不出符号（`mini−1`
>   还会溢出）；`sub(s,0,0)` / `byte(s,0)` 是 DIALECT 的 quirk 消除项。
> * 新工具 **`tools/m8/failscan.py`**：`-e` 前置一个不抛错的 `assert`，一次列出
>   全部失败行（含"转换后 vs 原始"两行源码）。它**不是判据**，只回答"下一处该
>   看哪"——官方套件第一个 assert 就中断整个 chunk，一次只见一条。
> * 顺带确认 `%a` 与 `string.pack` 的库实现**逐字节一致**（见上表）。

> **M8 波 9（2026-11-01 上午）：剩下三类非机械平移一次性收口**
>
> 这三条以前只登记成"不是机械平移"，这一轮全部做了，判据仍是 `failscan` 的
> 断言失败数 + `m8diff` 逐文件"第一处差异行号"**没有一个变差**：
>
> | 文件 | 断言失败（波 8） | 波 9 | 剩下的卡点 |
> |---|---|---|---|
> | `strings.lua` | 13 | **1** | 只差 `io.stdin`（下一批） |
> | `pm.lua` | 46 | **3** | 全是**捕获位置**当数据（`()`, gsub `%1`），不是 find |
> | `sort.lua` | 74 | 70 | 其余是别的机制 |
>
> 1. **`string.find` 的返回值**（DIALECT §2）：参考 `(s, e)` 是 1-based 闭区间，
>    方言是 0-based **半开** `[s, e)` ⇒ 首值 `s0 = s−1`，**次值数值不变**
>    （参考的闭端 e 恰好等于方言的半开端 e）。所以从赋值处认变量：
>    `local a,b = string.find(...)` 与 `a,b = ...` 两条路径都分类；
>    首值出现在位置上下文里**不再 −1**，比较里的字面量要 −1（`find(...) == 3`
>    → `== 2`），次值当闭区间末端用时 −1。
>    **空匹配在串首**是个陷阱：`e == 0` 时 `e−1 = −1`，而方言的 −1 是"最后一个
>    字符"（实测 `f('aaa','b*')` 返回整个串）⇒ 次值当 end 用时生成
>    `e−1 − ((e==0) and #s or 0)`，即空区间落到 `−1−#s`。
> 2. **`mini`/`maxi`**：`math.mininteger` 走 `p<=0` 那条（**原样**，`mini−1`
>    会溢出成 maxinteger）；`maxinteger` 正常 −1。变量从初始化处认；顺带把
>    "mininteger 当表键"报旗（ADR-0012 §1 推论 2：方言没有对应值），不再静默溢出。
> 3. **`sub/byte` 的 end 位 `j == 0`**（DIALECT §2 quirk ③）：参考是空区间，
>    方言是"首字符"。只在 end 位（新规则 `string-pos-end`）命中，生成
>    `j = −1 − #s`——归一化后恒为 −1，小于任何归一化后的 i（i 夹到 `>=0`），
>    所以对任意 i 都成立。官方套件里只有两条（strings.lua:44 与 :99）。
> 4. **顺带抓到一条既有转换缺陷**：`mark()` 里的"下标表达式只平移键、不平移
>    取出来的值"只拦住了**直接是 `t[k]`** 的形状；`resolve_pos` 把 `t[k] - 1`
>    的锚点解析到里面的 `t[k]`，于是值被多减一次（pm.lua:117 的 `t[#t] - 1`
>    实测变成 `(t[#t] - 1) - 1`）。修好后 pm 的 `f1` 一族同时变绿。
>
> 剩下 pm 的 3 条同属**捕获位置当数据**：`string.match` 的 `()` 捕获、gsub
> 替换串里的 `%1`（`gsub('alo alo','()[al]','%1')` 的期望值 `'12o 56o'` 要
> 变成 `'01o 45o'`）、gmatch 里手工维护的位置计数。静态分不出"这个数据值是
> 不是位置"，**不猜**——它们要的是按模式工作的人工分支，登记为 M8 后续。

> **M6 第八批（2026-11-01）：io 库 + 全 userdata 合流 + 第十九张网 `iodiff`**
>
> `libsurface` **138/139**（io 11/11、文件句柄元表 10/10），八网 + 20 张差分网
> 双构建全绿。`m8diff`：**`attrib` 与 `strings` 逐字节通过（2/34）**，`files`
> 只剩一条**转换器**的"行号当数据"（helper 的第二个实参），io 本身没有失败。
>
> **udata 是带着产品入口进的 master**：WIP 分支 fc6fe41 当初押在"没有产品入口
> 就没有负对照"上，io.open 就是那个入口。合流时补了三处只有真入口才暴露的东西：
> ① `debug.setmetatable(udata, mt)` 原来落到 `vm.mt[TUSERDATA]`（按类型共享）
> ——那是字符串/数字的机制，后果是给**所有** userdata 换表、句柄自己的
> `__index`/`__gc` 一起消失；② `debug.getuservalue/setuservalue` 从"恒 nil"的
> 占位接上真身（索引 0-based，越界给 nil，与参考的 `luaL_pushfail` 同形）；
> ③ `dofile` 补了 `lua_callk` 的续延（`dofilecont`）——官方 files.lua 的
> `coroutine.wrap(dofile)` 那一格要求 yield 能穿过 C 函数，本侧按 `arm_cont`
> 的既有协议挂续延，结果从 base+1 挪回 base。
>
> **io 库照 liolib.c 逐函数**，边角都是规格：`LStream{ FILE*, closef }` 用
> `closef==nullptr` 表示已关闭；标准文件 `io_noclose` 必须把 closef 留在原地；
> `read_number` 的**200 字节前缀窗口**（官方用 1001 位数钉"读失败且只吃掉前
> 200 字节"）；`g_read` 的"前面成功的保留、失败那个变 nil、ferror 整体换成
> fileresult"；`g_write` 失败时第四个返回值是**已写字节数**；`io.write` 成功
> 返回默认输出句柄；`io.input/output` 的 registry 槽 `_IO_input/_IO_output`
> 与"数字文件名"（`lua_tostring` 的强转）。
>
> **`iodiff`（第十九张网，57 格）**：两侧只差 `SEL0` 一个字节（临时文件名不进
> 输出、地址掩 ADDR），在 `--gc-stress --inv-check=8` 与 asan 下同样全绿。
> 它是 udata 的**产品入口判据**：`f:read`（对象自带元表）、`<close>`、`__gc`
> （`debug.setmetatable` 换自定义表后 collectgarbage 必须调到）、`tostring`。
> 六条新负对照全部有网响应：`udata-metatable-by-type`、`udata-no-checkfinalizer`、
> `udata-mark-metatable-skip`、`udata-newfile-no-metatable`、
> `io-noclose-marks-closed`、`io-read-number-window`。两条老变异因为这次改源码
> 锚点漂了（`debug-pushfail-is-false` 指到新的 getuservalue、`dofile-results-not-moved`
> 指到新的续延），已重锚并逐个实测抓到——**改源码时先跑 `negctl --only`，别等全量**。
>
> **`libsurface` 的两处口径订正**（以前 io 恒 0/16）：参考的 liolib.c 里方法数组
> 叫 `meth` / `metameth`，自动发现规则只认 `method|metafunc|metatable` ⇒ 七个
> 文件方法被算成"库表缺口"；本侧 `open_io` 又只扫函数体、扫不到 `create_meta`
> 里注册的方法。两处一起修之后 io 才显示 11/11 + 元表 10/10。
>
> **转换器顺带修的四条**（都是被 io 解开后露出来的，判据仍是 failscan + m8diff
> 逐文件第一处差异行号）：
> ① **表构造器的显式键** `{[k]=v}` 以前整批没平移（AST 里它不在 IndexE，而在
> `table.r` 的二元组里）——`strings.lua` 的 `{[maxi]="alo"}` 与 `concat(maxi−1,…)`
> 对不上就是这么露的；
> ② `table.concat` 的第 3/4 参是表位置，补进位置表；
> ③ 比较/`not` 的结果是**布尔键**，不许 −1（`a[1<2]` 平移会造出
> "arithmetic on a boolean value"，attrib.lua:424）；顺手让"没有局部声明的裸名"
> 与函数/表/nil 布尔一起按"非整数键"处理（`a[print]`、`a[f]`）；
> ④ `currentline/linedefined` 与正字面量的比较要 −1（行号 0-based）——但
> **经 helper 传进去的行号期望值**（files.lua:571 的 `testloadfile(..., 2)`）
> 静态不可见，`files` 就卡在这一条；这是"位置当数据"的同一族，登记 M8 后续。

> **M8 波 10（2026-11-01 下午）：转换器第二轮 + 度量口径三处订正**
>
> `m8diff` **2/34 → 4/34**：`attrib`、`strings` 之外，`bitwise` 与 `verybig`
> 也逐字节通过。更值钱的是**此前的"2/34"本身是假低**：VACUOUS 判据按
> "参考侧输出 < 32 字节"一刀切，把 `verybig`（真实跑完 152 行、只打印
> "testing RK"）、`utf8`、`closure` 等短输出测试全藏了，其中 5 个其实有差异。
> 现在 VACUOUS 只认三种真跳过形状：零输出（`_soft` 提前 return / 模块文件）
> 与 ltests 的 "testC not active"/"skipping"。改完 `all.lua` 显式标成
> **HARNESS**（总控脚本，不作为单文件语料），`main.lua` 在 `_port` 下变
> VACUOUS（参考和本侧都不跑 CLI 部分）。
>
> **转换器这轮修的（每条都有"修前/修后"实测）**：
> * **`pairs`/`next` 的键 ≠ 整数下标**：`ipairs` 的 i 是方言下标（位置不再减、
>   数据 +1、循环界平移）；`pairs` 的 k 是表里存的键（键位置不减，数据位置按
>   `math.type(k)=="integer"` 条件 +1——整数键要补回参考值，字符串/表键原样）。
>   `next` 的第一个返回值与赋值给局部变量的键走同一族。gc.lua:230 的
>   "arithmetic on a table value" 与 vararg.lua:106 的 `t[k]` 偏一都因此消失。
> * **`table.insert` 的两参 vs 三参**：两参是值、三参第 2 个才是位置；
>   `pcall(table.insert, t, pos, v)` 这种函数引用在实参里的形状也补了
>   （nextvar.lua:555 用非法位置 0 测错误：方言里 0 合法，必须变成 −1）。
> * **`for` 的界是 `x.n` 这类下标表达式**：方言要 `x.n-1`；以前 mark() 对
>   index 一律"只平移键"，循环多走一格（vararg.lua:10）。
> * **数值键表达式的浮点规范化**：`t[2^i]` 的 2^62 是浮点，直接 `2^62-1`
>   会被舍入回 2^62；改成 `math.tointeger(v) and v-1 or v`（非整浮点键本来
>   就不平移，ADR-0012）。nextvar.lua:355 通过。
> * **键变量出现在 `2^i` 这类非加减表达式里**要先 +1 再整体 −1；加减链仍走
>   锚点（`t[i+1]` → `(i-1)+1`）。nextvar.lua:353 通过。
> * **`__index`/`__newindex` 的键形参**：它是方言键，键位置不减；数据位置
>   条件 +1。events.lua:44 的 `p[i]` 与 nextvar.lua:641 的 `rawset(t,k,v)`
>   不再被写坏。
> * **`local unpack = table.unpack` 别名**按声明位置解析（重名函数取最近的
>   前一个定义）；sort.lua 的 unpack 位置实参因此开始正确平移。
> * **`next(a,nil)` 的 nil 键**、表构造器显式键、布尔键等非整数键一律原样。
> * **测试目录里的模块也转换**：`require "bwcoercion"`/`"tracegc"` 以前加载
>   未转换的 1-based 源码（`string.sub(mtname,3)` 在方言里切出 `'and'`），
>   bitwise.lua 因此永远失败。m8diff/failscan 现在把整个测试目录转换到
>   `mods/` 并让本侧 `LUA_PATH` 优先它；参考侧仍用原目录。
> * **refrun 改用 `luaL_loadfile`**：它之前用 `loadbuffer`，不跳首行 `#`
>   特殊注释 ⇒ 参考侧对 all/main 直接报 "unexpected symbol near '#'"。
>
> **度量口径的三处订正之外，还有一个真实事故**：`failscan.py` 是手写循环，
> **没有 RLIMIT_AS**（AGENTS §4 早写着"手工跑官方套件必须带"）。这轮转换器
> 修好之后 gc.lua 第一次走到 `GC1()` 的 `repeat u = {} until finish`——它依赖
> "分配触发的 GC 要跑 `__gc`"，而本侧分配路径不跑终结器 ⇒ 无限分配，实测
> 一个 vmdriver 吃到 **27GB** 被内核 OOM kill。现已给 failscan 补 2GB 帽
> （与 m8diff 同值）。这条同时是 VM/GC 的待办：**终结器必须在分配驱动的 GC
> 步里跑**，否则不是测试问题，是产品缺陷（gc.lua 现在报 TIMEOUT）。
>
> 本轮结束时剩余结构：`utf8` 的失败位置返回值当数据、`pm` 的捕获位置、
> `errors/db/literals` 的行号期望、`tpack` 的格式串变量、`sort` 的 minI 溢出
> 与 `__pairs` 自定义迭代器（nextvar.lua:917）——最后两类要人工分支；
> `events:187` 的 "assert 变数字" 疑似 VM 栈/元方法问题，留给 VM 阶段。

> **M8 波 11（2026-11-01 晚）：转换器第三轮 —— 「位置值当数据」的系统化**
>
> `m8diff` **4/34 → 11/34**：新增 `constructs`、`files`、`math`、`pm`、`sort`、
> `tpack`、`utf8`。这一轮的核心不是加特判，而是把"位置"从一个**上下文标记**
> 升级成**值类型**（`pos`/`int` 二元 + 一组来源分类），再让比较、算术、helper
> 传参三处共用它。
>
> **位置值的来源与传播**（`classify_bindings` / `propagate_pos_vars`）：
> `string.find` 首值、`utf8.offset` 两个返回值、`utf8.len` 的失败位置、
> `string.unpack` 的"下一位置"（按格式串数出这是第几个返回值；`Xop` 对齐不
> 产生值）、`debug.getinfo` 的行号字段、`string.match`/`gmatch` 的 `()`
> 捕获、`debug.sethook` 钩子的第二个形参（行号）、`string.gsub` 替换函数的
> `()` 形参、加载"带 currentline 的源码"得到的返回值。赋值链传到位，声明处
> 的正整数字面量初值 −1（`local expected = 1` → 0）。
>
> **比较 `pos` vs 计数**：位置值比参考小 1；参考程序拿它当计数用时（`pos-1`
> 就是"已消费字节数"、`#x` 是长度），方言侧要 `+1` 回到参考值；正整数字面量
> 仍走"另一侧 −1"（输出更短，且与旧规则一致）。这条钉住了 tpack 的
> `(pos-1)%4 == 0`、`pos == #x` 与 utf8 的 `expected-1 == #s+1`。
>
> **helper 的期望值**（`position_param_analysis`）：函数体里"形参与位置值比较"
> 或"填进含 `:%d:`/`line %d` 的 format" ⇒ 该形参是**参考坐标期望值**，调用点
> 整体 −1。这把 `checklen(s, p)`、`lexstring(x,y,n)`、`checksyntax(..., line)`
> 一次覆盖；表形状的期望（db 的行号列表 `{2,3,…}`、`{2+i,…}`）按键平移。
> 负值/0 是哨兵，不动。
>
> **`string.unpack` 的初值 0 与位置 0**：`utf8` 的 0 在参考里是越界、方言里
> 是首字符，映射成 `-1 - #s`；`table.unpack(t,1,args.n)` 的具名计数字段要
> `(args.n) and (args.n - 1) or nil`（nil 必须保留成"没给"，用默认末端）。
>
> **`gmatch`/`gsub` 的位置捕获**：`for p,c in gmatch(s,"()(...)")` 的第一个
> 变量、`(pos - 1)` 作为闭区间末端时的"0 == 串首之前"（`-1 - #s`），以及
> `p + j - 1` 这种"位置 + 键"混合和（键补回参考值，不整体 −1）。
>
> **人工分支机制**（`HAND`）：方言里没有机械对应的形状逐条列出、**恰好命中
> 一次**（0 次/多次都当场炸）。现有：pm 的 gsub 期望串与 `()` 循环计数、
> nextvar 的 `__pairs` 合成键、db/errors/literals 的**嵌套源码**（load 的
> 源码串没经过转换器）、files 的 currentline 期望、sort 的 minI 块（无方言像，
> 且这些断言不打印输出）、math 的 low-level 随机数断言（AGENTS §7 已定：整体
> 删除）。`heavy` 单列 **MEMLIMIT**：它的进度/`memory:`/`size:` 是分配器口径，
> OOM 路径由 `memcap.py` 把关，不假装逐字节可比。
>
> **`vmdriver --m8` 的 chunk 名改用真实文件名**：官方 db.lua 断言
> `debug.getinfo().source` 形如 `@.*db%.lua$`；写死 `@vm` 是在测驱动。m8diff
> 把转换后文件按原名写进临时目录，并把该路径也掩成 CHUNK。
>
> **顺带修的一处产品缺陷（有负对照）**：`table.move` 的**目的地溢出上限**要按
> 方言坐标写成 `t <= maxinteger - n`（参考是 `- n + 1`）。照抄参考常量会让
> `move({}, 0, maxI-1, 1)` 通过检查后跑 maxI 次（sort.lua:229 实测挂住）。
> tablediff 的生成器相应把 move 边界用例里的 `maxinteger` 按侧翻成
> `maxinteger-1`；negctl 新增 `table-move-dest-bound` + `move-overflow` 探针
> （Lua 断言失败不会改 vmdriver 退出码，探针用 `os.exit(1)`）。
>
> 剩余 23 个文件的**第一处差异全部转到 VM/解析器侧**（本轮逐条核对）：
> 分配驱动 GC 不跑终结器（gc）、尾调用多返回值不补 nil（vararg / locals ——
> 两处同一个根因）、长串常量不按 chunk 去重（literals）、跨 `__pairs` 的
> yield 恢复错帧（nextvar）、C 临时槽的 getlocal 值布局（db）、
> `('_ENV').x` 的错误名推断（errors）、`debug.sethook`/闭包返回后的 upvalue
> （closure）、`global X<close>` 未拒绝（goto/解析器）、分代屏障（gengc）、
> coroutine 关闭序列（coroutine）。
>
> **`cstack` 与 `calls` 是同一个根因，且早先的登记是错的**：`cstack` 不是死在
> 模式匹配段——它在**第一节**（`xpcall(loop, loop)`，栈溢出时的消息处理）就
> core dump；`calls:164` 的 `assert(pcall(loop))` 是同一形状。也就是说"栈溢出
> 时再溢出"这条路径本身没有保住 C 栈余量（参考靠 `LUAI_MAXCCALLS` 与
> `luaE_...` 的错误状态机），不是塌方在模式匹配器。
>
> **`events:187` 的"assert 变数字"也不是它自己的问题**，而是比较元方法的
> **结果槽取早了**：`ltm::callorder_tm` 里 `res = vm.top()` 发生在
> `call_tmres → raise_top` **之前**；当 `vm.top()` 还低于帧的活跃寄存器窗口时，
> 元方法返回值被写回调用者的活槽（正好是"等待调用的那个函数"的槽）。四行复现：
> `local a = setmetatable({}, {__lt=function() return true end})` 之后
> `print("x", a < 10)` 报 `attempt to call a boolean value (global 'print')`；
> `local q = a < 10; print("x", q)` 正常（没有待发起的调用 ⇒ 槽不被踩）。
> `__add` 一族的 `call_tmres` 走的是显式目标槽，不受影响。
> 修法方向：`res` 必须在 `raise_top` 之后取（或直接用帧顶 `ci.top`），
> 与参考 `luaT_callorderTM` 用 `L->top.p` 的前提（savestate 已抬顶）对齐。
>
> **M8 波 12（2026-11-01 夜）：元方法结果槽三连修 —— `events` 转绿（12/34）**
>
> `events` 一个文件里其实叠了三处、四个 bug，修完逐条对拍通过：
> * `callorder_tm`（`__lt`/`__le`）与 `equalobj`（`__eq`）的**结果槽**都取在
>   `raise_top` 之前。改成先抬顶再取；`vm.ensure` 那行顺手删掉（`call_tmres`
>   里的 `ensure(func+3)` 已覆盖，且先 ensure 后拷贝会让 p1/p2 悬空）。
> * **nil 也是假**：两处都写成 `tag != tt::VFALSE`，把 `__eq`/`__lt` 返回 nil
>   当成真。参考是 `!l_isfalse`（nil / false）。改用 `is_false(&vm.s(res))`。
> * `luaV_concat` 的**元方法分支自己又减了一次** `total/top`，而末尾统一那条
>   `total -= n-1; top -= n-1`（n=2）已经减过。参考 lvm.c:728 只在末尾减。
>   症状是长链拼接在第一个 `__concat` 处提前收工（`0.."a".."b"..c..d.."e".."f"..8.."g"`
>   只剩 `"0a"`）。同时 `tryconcat_tm` 要**还原 top**：`call_tmres` 把 top 留在
>   抬顶后的位置，而 concat 的调用方拿 top 做算术。
> * 转换器：新增**函数返回值形状**分析（`local function Set(x) return
>   setmetatable(...) end` ⇒ `Set{...}` 是表键，不平移）。events.lua:313 的
>   `t[Set{1,3,5}]` 以前被减一成 `t[(Set{...}) - 1]` ⇒ arithmetic on a table。
>
> 负对照：`tm-order-result-before-raise` / `tm-eq-result-before-raise` /
> `tm-nil-is-false`（两处一起改，否则只改一处仍有别的路可走）/ 
> `concat-tm-double-count`，探针 `tm-slot` 与 `concat-chain`（失败走
> `os.exit(1)`，vmdriver 的 Lua 错误不改退出码）。
>
> **M8 波 13（2026-11-02 凌晨）：尾调用帧的两个记账 —— `vararg` 转绿（13/34）**
>
> * `OP_TAILCALL` 的 Lua 分支把复用的帧 `ci.nresults = kMultRet`。**这是错的**：
>   `nresults` 是"调用方要几个结果"，参考 `luaD_pretailcall` 的 Lua 分支从头到
>   尾不碰它。改成全收之后 `poscall` 不再补 nil，调用方的槽里留着上一个表达式的
>   旧值——`local a,b,c = t(3)` 得 `1 2 1`（参考 `1 2 nil`）。这就是 `vararg`
>   与 `locals:389` 的共同根因。
> * `raise_top` 原先是**无条件**把 top 压回 `ci->top`。多返回值调用允许结果窗口
>   暂时**越过**帧顶（`return f()` 的 result 就在 maxstacksize 之外），压回去
>   之后 `__close` 的调用帧正好盖掉那些结果——实测带 `<close>` 的帧
>   `return foo()` 返回 `(1, __close 函数, false)`。改成"只升不降"。
> * 转换器三处：`next()` 的首返回值是**方言键**（键位置不许再 −1，vararg.lua:117
>   的嵌套 `next(t, next(...))` 曾报 invalid key）；负数 `select` 索引原样
>   （`select(-1,…)` 两侧同义）；键形状未知时用 `_ENV.math.type` 的**运行期**
>   条件式（`t[k]` 的 k 来自混合键表，vararg.lua:237），并让形状收集**迭代到
>   不动点**（形参常把另一个形参原样传进来，bwcoercion 的 `trymt(x,y,mtname)`
>   单趟只看到"上游未知"，于是把字符串键当整数平移）。
>
> 负对照：`tailcall-nresults-multret` + 探针 `tail-return-fill`、
> `raise-top-lowers-to-frame-top` + 探针 `close-return-results`。
>
> **M8 波 14（2026-11-02 凌晨）：报错文案的身份来源 + 解析期属性 —— `goto` 转绿（14/34）**
>
> 这一批全是"文案/身份"层面的缺口，单看每条都很小，但都是**程序可见**的：
> * 解析器 `globalnames` 走的是 `getvarattribute`，少了 `getglobalattr` 的
>   "global variables cannot be to-be-closed" 检查 ⇒ `global X<close>` 被接受
>   （goto.lua:302 的 checkerr）。
> * `isEnv` 只判 `what == nullptr`，把**常量**也当成 `_ENV`；参考要求
>   `local`/`upvalue`。`('_ENV').x` 里的 `'_ENV'` 是字符串常量 ⇒ 参考报
>   `field 'x'`，本侧曾报 `global 'x'`。
> * `OP_SETTABUP` 把上值**拷进 C++ 局部**再传给 `finishset`，而 `varinfo` 靠
>   **地址**认上值 ⇒ `a.x = 1`（a 是 nil 上值）丢掉了 `(upvalue 'a')`。改用
>   `upval_ref`。
> * `pos_prefix` 对"剥掉调试信息"的 chunk（`string.dump(f, true)`）返回空串；
>   参考 `luaG_addinfo` 在 `src == NULL` 时打的是字面量 `"?:?: "`。
> * `check_num`（luaL_checknumber）用 `luaO_typename`，漏了元表 `__name`；
>   参考走 `luaL_typeerror → luaT_objtypename`，所以 `math.sin(io.input())`
>   报 `FILE*` 而不是 `userdata`。
> * io 的 `tolstream` 用 `present` 当 `narg` 用（`arg_at(base, present?1:0, 1)`），
>   缺席实参时读到 base 槽的残留值（报 "got table"）；参考对 `LUA_TNONE`
>   一律 "got no value"。改成接 `narg`，全族调用点一起传。
> * 转换器：`%:2%:` 形态的行号模式（`%:` 才是转义冒号，两条模式不是可选
>   百分号）；全局库别名 `_G.D = debug` **按位置**生效（第 263 行赋值、第 269
>   行清掉）；`debug.upvalueid` 的嵌套源码行进 HAND。
>
> 负对照：`parse-global-close-accepted`、`env-name-from-constant`、
> `varinfo-settabup-copy`、`error-prefix-no-null-source`、
> `checknum-typename-without-name`、`io-tolstream-ignores-narg`；
> 探针 `global-close`、`err-names`、`io-absent`。
>
> **`errors` 现在卡在一条已登记的债上**：`table.sort({1,2,3}, coroutine.yield)`
> 必须报 "attempt to yield across a C-call boundary"，本侧安静穿过（§7 债-2：
> `VM::call` 要进不可让出区，同时 pcall/xpcall/resume 三条**该让出**的路径
> 要换成可让出变体）。那是"一批"的量级，不塞进文案批。
>
> **M8 波 15（2026-11-02 凌晨）：错误展开关上值 —— `closure` 转绿（15/34）**
>
> * `VM::try_call` 的 catch 只关了 tbc（`closeprotected_fn`），**没关上值**。
>   参考的次序是 `luaD_pcall → luaD_closeprotected → luaF_close`，而
>   `luaF_close`（lfunc.c:230）**先 `luaF_closeupval` 再遍历 tbc**。漏了这一半，
>   错误展开后闭包指向的还是那个已被复用的栈槽：`pcall(f, 4)` 之后
>   `b('get')` 返回 nil（参考 `'xuxu'`）。补上 `close_upvals(func)`。
> * 转换器：`debug.upvaluejoin(f1, n1, f2, n2)` 的位置表写成 `{1, 2}`，把第 2
>   个实参（**函数**）也当索引减一 ⇒ `((foo2) - 1)`（closure.lua:264）。
>   改成 `{1, 3}`。
>
> 负对照：`pcall-unwind-keeps-upvals-open` + 探针 `upval-unwind`。
>
> **M8 波 16（2026-11-02）：chunk 内的长串字号 —— `literals` 转绿（16/34）**
>
> * **长串常量要在一个 chunk 内归一**。参考在词法层做（`llex.c:135 anchorstr`
>   查 `ls->h`），dump/load 那条路是同一件事的另一份实现（`lundump.c:145` 的
>   `S->h`，5.5 的 dump 格式给串编了号）。本侧 Proto 常量是 `std::string`，
>   加载期逐个 `set_str` 新建对象 ⇒ 同一个字面量写在两个函数里是两个对象：
>   `literals.lua:228` 的 `getadd(s1) == getadd(foo2())` 实测不成立。
>   修法在 `load_proto`：一个 chunk 一份 `unordered_map<string, Value>`，只收
>   **长串**（短串本来就被 `internshrstr` 归一到全局同一份）。池里存裸 Value
>   是安全的——第一份已经挂进某个已锚 proto 的 `rp->k`，随锚可达。
>   三条反向约束同时钉住：运行期拼接出来的长串**不**归一（literals.lua:233）、
>   池子**不**跨 chunk（两次 `load` 各自一份）、dump/load 往返**仍**归一。
> * **locale 块不是 bug，是方言收紧**。`literals.lua` 会主动
>   `os.setlocale("pt_BR")` 测 locale 小数点；DIALECT §2 把浮点 I/O 钉死 C
>   locale，这条差异是**有意**的。m8diff 不再假装它不存在：给两侧的
>   `LOCPATH` 指一个空目录（glibc 于是只有 C/POSIX），块走它自带的
>   "locale not available" 分支，两侧输出仍逐字节可比。**不**在归一化里掩这
>   一块——那会把块内与 locale 无关的断言（`load("a = (3,4)")`）一起藏掉。
>
> 负对照：`loadproto-no-longstr-pool` + 探针 `longstr-dedup`。
>
> **M8 波 17（2026-11-02）：可 yield 的 C 函数 —— `nextvar` 转绿（17/34）**
>
> `pairs(t)` 的 `__pairs` 里可以 yield（参考 `luaB_pairs` 用
> `lua_callk(..., pairscont)`）。本侧的 C 函数契约是 `run_c` 直接调 `ci.cf`，
> 而 yield 抛出后 **C++ 栈已经解退、CI 却还在链上**：resume 后控制流回到这个
> C 帧，`run_c` 于是把 `c_pairs` **从头再跑一遍** ⇒ `__pairs` 被第二次调用，
> 每次都从 `coroutine.yield()` 重新开始，循环一次也跑不到
> （nextvar.lua 的 "testing yield inside __pairs"）。
>
> 机制其实已经在（`CallInfo::cont` + `run_c` 的"跑续延而非原函数"分支，
> M5c-2 为 pcall 建的；`dofile` 也用过同一个套路）。缺的是 `pairs` 这一格：
> `call_metafield` 加可选续延参数，**在 `vm.call` 之前 arm**（yield 一抛出就
> 没有第二次机会），正常返回 disarm、错误展开也 disarm（那不是"挂起的保护
> 帧"，留着会把 `n_cont` 记错）；续延 `c_pairs_cont` 从**栈顶**取那 4 个结果
> 搬回 base——`out` 是 C++ 局部数组，跨 yield 活不下来。
>
> 负对照：`pairs-no-continuation` + 探针 `pairs-yield`（钉"`__pairs` 只被调
> 一次"和三个值，重跑会打出 `calls=2`）。
>
> **M8 波 18（2026-11-02）：让出资格与被打断的指令 —— `coroutine` 转绿（18/34）**
>
> 这一批把"yield 到底能不能穿过 C 边界"从一条粗规则拆成了参考的三条，
> `coroutine.lua` 从 184 一路推到 OK（同时把 `errors` 推过栈溢出段）：
> * **`lua_call` 是不可让出的**（5.5 的 `luaD_call` 传 `nyci`，`lua_callk`
>   带续延才让出）。`VM::call` 补 `NoYieldGuard`，另开 `VM::callk` 给
>   pcall/xpcall/resume/dofile/带续延的元方法。`table.sort` 的比较器、
>   `string.gsub` 的替换函数因此第一次真的报 "attempt to yield across a
>   C-call boundary"（errors.lua:401）。
> * **元方法只在 Lua 代码触发时能让出**（ltm.c:113/129 的 `isLuacode(ci)`）。
>   `tm_call` 按当前 CI 分流；`__close` 走 `callk`（`callclosemethod` 的 yy=1）。
> * **resume 要补完被打断的指令**（`luaV_finishOp`）。yield 时把指令下标记在
>   `CallInfo::yield_pc`（参考 `savedpc-1`），`execute` 回到本帧先 `finish_op`：
>   MMBIN 族搬结果、GET 族搬结果、比较族按结果跳、CONCAT 族把元方法结果摆回
>   左操作数位再续拼。拼接收尾要求结果槽可反推剩余个数，所以 `tryconcat_tm`
>   **不能 raise_top**。
> * `error(msg, level)` 的 `level` 是**帧层级**，本侧此前当布尔用、恒取 1
>   （errors.lua:472-475 的 XX=0..3 四格）。改成 `pos_prefix(level)`。
> * `try_call` 出错后要把 top 收回到函数槽（参考 `luaD_pcall` 的
>   `seterrorobj(status, oldtop)`）：不收的话栈溢出被吃掉后 top 还在
>   kMaxStack 附近，xpcall 调 msgh 又撞一次且没有保护点（errors.lua 的
>   "stack overflow" 段）。
> * `xpcall` 的栈布局改成参考的 `<f | msgh | f | args>`（msgh 留在 base+1），
>   并挂 yield 续延；下移盖掉 msgh 的老写法让续延根本没法实现（coroutine.lua:357）。
> * `coroutine.close` 三处：`__close` 自己报错要用新错误**继续关剩下的**
>   （`luaD_closeprotected` 的 for(;;)）；`__close` 里关自己（`CoClose`）不是
>   新错误（`luaD_throwbaselevel`），外层按内层落定的状态收尾；一次 close 消费掉
>   "错死"状态（`resetCI` 把 status 写回 OK），所以第二次 close 返回 true。
> * 转换器：`lineerror(s, l, w)` / `stxlineerror` 的**期望行号实参**要减一
>   （套件约定，只认解析到本文件局部声明的同名函数；`false` 那格不动）。
>
> 负对照：`call-not-noyield`、`tm-call-always-yieldable`、
> `finishop-missing-mmbin-store`、`finishop-missing-condjump`、
> `finishop-missing-concat-store`、`yield-pc-not-recorded`；探针 `tm-yield`
> （六格：add 结果 / lt 分支 / concat / index 四格可让出 + table.insert 的
> __newindex 与 table.sort 比较器两格必须报错）。

> **M8 波 19（2026-11-02）：GC 记账/终结器/错误栈 —— `db` 转绿（19/34）**
>
> * **`luaE_setdebt` 的不变式**：`restart()` 和 `step_bytes()` 直接写
>   `debt_ = 0` / `debt_ -= n`，把 `collectgarbage("count")` 的账
>   （`totalbytes_ - debt_`）改写成初值——gc.lua 的 steps 段之后 count 从
>   600KB 跳到 **17GB**，`until gcinfo() > 2*x` 于是把堆撑到 20GB，在
>   m8diff 的 2GB 帽下变成 TIMEOUT。两处都改走 `set_debt`。
> * **`OP_NEWTABLE` 的 checkGC**（lvm.c:1431）原来错放在 `OP_SETLIST`：
>   `repeat local a = {} until finish` 这种"靠分配推进 GC、等 `__gc` 置位"的
>   循环永远等不到终结器（gc.lua / db.lua 直接挂死）。
> * **`CIST_FIN`**：`__gc` 里 `debug.getinfo(1)` 的 namewhat/name 是
>   `metamethod`/`__gc`（ldebug.c:665）。终结器调用期间给调用者帧置
>   `CallInfo::fin`，`funcname_fromcall` 认它。
> * **关闭期终结器**：`~VM` 先 `Collector::close_state()`（separatetobefnz +
>   callallpendingfinalizers）再清 `Collector::ctx`。以前 Collector 比 VM 活得久，
>   等 `~Collector` 再跑时 VM 已经没了 ⇒ 程序结束时 `__gc` 静默消失
>   （gc.lua 末尾的 `>>> closing state <<<`）。
> * **`collectgarbage()` 在 `__gc` 里返回 nil**：参考 `lua_gc` 在 GCSTPGC 时
>   返回 -1，`checkvalres` 让调用**不返回值**。新增 `internal_stop_` 与用户
>   stop 分开（用户 stop 后 `"count"` 仍然有值）。
> * **错死协程的错误栈**：参考的错误展开只 longjmp、不弹 CI 链，所以
>   `debug.traceback(co)` 还看得到整条栈。本侧在展开状态机 pop 之前记一份
>   有上限的快照（头 32 + 尾 32 + 总数，与 luaL_traceback 的折叠口径一致），
>   协程错死时装回 `cis`。**活区判据也修了**：挂起协程的局部可以停在 top
>   之上、由开态上值指着，原子阶段清死切片时不能清它们。
> * **`remarkupvals`**：死线程的开态上值要重标槽值（且只在**已访问过**的
>   上值上做，否则会把"死协程里刚建的可终结对象"救活，gc.lua 的
>   `assert(collected)` 就永远等不到）。
> * **`OP_SETUPVAL` 的写屏障**（lvm.c:1303）。`debug.setupvalue` 那半边还没核。
> * **`error(msg, level)` 的 level 是帧层级**（wave 18 的 src 已包含，探针补齐）。
> * **`xpcall` 的栈布局/续延**：msgh 留在 base+1（参考 lua_rotate），续延从
>   栈上取；两个「msgh 只活在 C++ 局部」的锚点因此变成死机制，删掉
>   （连带 `xpcall-msgh-anchor` 变异与 `xpcall-msgh-inv` 探针）。
> * **negctl 源码档切块**（`--chunk=I/N`）：单条增量重建让整档贴到 560s 的
>   10 分钟上限；切 3 块后每步 ~3 分钟，阈值回到"抓挂死"的本职。
>
> **已知未修（一行）**：`gengc.lua:105`。诊断已缩小到"老闭包不再被遍历后，
> 它闭态上值的**值**在下一轮 minor 里没人标"——`markold` 的 OLD1→OLD 那一
> 步的遍历、上值自身的年龄推进，二者必有一处与参考不同。修它之前先别动
> `remarkupvals` 的判据（上面的 gc.lua 反例钉着）。

> **M8 波 20（2026-11-02）：msgh 在 raise 侧 —— `calls`、`errors` 转绿（22/34）**
>
> * **msgh 移到抛出那一刻**（参考 `luaG_errormsg`）：`Thread::errfunc` 存 msgh
>   的栈槽号，`raise_value` 在 throw 之前用 `luaD_callnoyield` 调它、用返回值
>   替换错误对象。**`VM::error` 也走同一条**（以前它自己 push+throw，绕过了
>   msgh——`error("x")` 是最常见的形状，所以这一条不补等于没做）。OOM 路径
>   （`error_plain`/`raise_no_memory`）仍绕开（参考 `luaM_error` 不跑 msgh，
>   否则报错自己还要分配）。
> * `try_call` 负责设置/恢复 `errfunc`（**closeprotected 跑完才还原**，
>   参考 `luaD_pcall` 的次序）；yield 路径把旧值存 `CallInfo::old_errfunc`，
>   `run_c` 在进续延前还原（参考 `finishpcallk`）。`c_xpcall` 的 catch 侧不再
>   跑 msgh。
> * 两级 C 栈：`CCallGuard` 按参考三档（==200 报 C stack overflow、201..219
>   放行、>=220 errerr），`kMaxStack` 改成参考的 **1000000**（原来 1<<20），
>   增长夹到 MAXSTACK，溢出时先扩到 `ERRORSTACKSIZE`（+40）再报错，
>   `try_call` 收尾 `shrink_stack()`（参考 `luaD_shrinkstack`）。
> * **msgh 递归的两档上限**（`kMsghSoftDepth=175`/`kMsghHardDepth=190`）：
>   本侧每个 msgh 层级的 C++ 帧比参考大（实测 ~197 层爆原生栈），所以在
>   参考的 220 之前就要收：软层把错误对象换成 "C stack overflow"（仍跑一次
>   msgh，errors.lua:639 的 300 层），硬层 errerr（errors.lua:591）。
>   170 层那条（errors.lua:635）刚好在软层之下，仍然是 "END"。
> * `coroutine.close` 清 `errfunc`（参考 `resetCI`）：否则挂起中的 xpcall 的
>   msgh 会吃掉 `__close` 的错误（coroutine.lua:560 的 134）。
> * 加载：**每个 upvalue 建一个闭态 nil 的 UpVal**（`luaF_initupvals`）——
>   binary chunk 的 upvalue 在 load 时全是 nil，空指针会让
>   `debug.getupvalue` SIGSEGV（calls.lua:427）。loop 里每次分配前已写进
>   `cl->upvals`（随锚可达）。
> * 转换器：`checksyntax` 的期望行号（4 参文件级版本；3 参局部版本由
>   pos-param 管，别重复编辑）、字符串里的 `"line N"`、calls 的二进制头版本
>   字节 0xD5（ADR-0007）、`sub(c,1,i-1)` 在 i==1 时的空区间（`-1 - #c`）、
>   `xpcall(string.find, …)` 的返回值穿透。
>
> 负对照新增 5 条：`msgh-not-at-raise` / `msgh-soft-depth-off` /
> `msgh-hard-depth-off` / `coroutine-close-keeps-errfunc` /
> `load-no-upvalue-init`；探针 `msgh-trace` / `err-chain` / `errerr` /
> `close-errfunc` / `load-upvals`。
>
> **剩下的三个（诊断已缩小）**：
> * `cstack`：`final count` 250005 vs 250044（差 39）。逻辑计数来自
>   CCallGuard/栈上限，但 msgh 递归的深度上限与参考不同（本侧 190 vs 216），
>   第二段计数会差；要逐字节对齐得让原生栈装下参考的层级，或让计数不依赖它。
> * `locals`：`call_close` 拿到的 `<close>` 值是一张**元表被收掉**的表
>   （同一指针、tt 仍是 table，但 `__close` 查不到）。与 gengc:105 同族：
>   分代下"老/被触碰的容器收新引用"的屏障某一格没覆盖。
> * `gengc`：105 行，见上。

> **M8 波 21（2026-11-02）：分代屏障的"闭态上值"、tbc 两格、cstack —— 全绿**
>
> 34 个文件里 25 个**可比**的全部逐字节通过（其余 9 个是 `[VACUOUS]` /
> `[HARNESS]` / `[MEMLIMIT]`：ltests 门后两侧一起跳过、或参考侧输出 0 字节、
> 或需要内存帽，都不是"失败"也不是"通过"）。
>
> * **`luaF_closeupval` 的 GC 半边**（lfunc.c:205-208）：开态上值被
>   `reallymarkobject` 涂灰（lgc.c:349，它们不进灰名单）；如果这枚上值是在
>   **线程死亡 / 帧退出**时才关闭的，灰会永久留下——下一轮 `markold` 只重扫
>   OLD1 里的**黑**对象，它的值再也没人标。`Collector::close_upval` 补
>   `nw2black` + `luaC_barrier`，两个 close 站点（`close_upvals` 与
>   `ext_destroy` 的 VTHREAD）都走它。**这是 `gengc` 与 `locals` 共同的根**：
>   gengc:83-105 的 asan 报告是 heap-use-after-free（`f()` 读已释放的表），
>   locals 里同一族表现为"`<close>` 的元表被收掉"。
> * **`__close` 可以在注册之后被删掉/改坏**（locals.lua:557-562 的
>   `getmetatable(xyz).__close = nil`、:574 的 `= 4`）：参考 `callclosemethod`
>   把元方法**原样压栈**再 `luaD_call`，所以 nil 走的是普通"attempt to call
>   a nil value"路径、名字由**调用方那条 OP_CLOSE/OP_RETURN** 给出
>   （ldebug.c:644 ⇒ `(metamethod 'close')`）。本侧此前直接 `*tm` ⇒ SIGSEGV。
> * **`coroutine.wrap` 的协程错死时要跑 `lua_closethread`**（lcorolib.c:135 的
>   `auxwrap`）；`coroutine.resume` **不跑**。差这一格 ⇒ 协程里 error 之后
>   它的 `<close>` 永远不关（locals.lua:1031-1051 的 `x` 停在 false）。
>   实现是 `reset_dead_thread`（与 `c_close` 同一套 `for(;;)` +
>   closeprotected 语义），注意**先 `vm.cur = c`** 再清 CI 链——不然清的是
>   调用者的。
> * **`STACKERRSPACE = 200`**（ldo.c:182），不是 2*LUA_MINSTACK。这个数直接
>   进可观测面：cstack.lua 的 `final count: 250044` = (MAXSTACK+200)/每帧 4 槽。
>   以前推成 40 ⇒ 250005。
> * **`checkstackp` 的语义是"top 之上还要 fsize 个槽"**：本侧 `precall` 里
>   写的是 `ensure(func + 1 + fsize + 1)`，**没算实参个数** ⇒ 溢出层级差一格。
>   改成 `func + narg + fsize + 2` 后 c1/c2 两个形状分别对到 250044 / 249996。
> * **`xpcall` 的栈布局差一格**：参考 `luaB_xpcall` 的 rotate 结果是
>   `[f][msgh][true 占位][f(copy)][args…]`，被保护函数从 **base+3** 起；本侧
>   此前把它放在 base+2（少了那个 `true` 占位）。**它是可观测的**：被保护
>   递归整体下移一格，4 槽一帧 ⇒ 溢出层级差一格（250045≠250044）。
>   这个偏差直到 cstack 才暴露，是因为它对别的可观测面都不敏感。
> * **负对照**：退役 `err-top-not-restored`（波 20 的 `shrink_stack()` 把
>   那条摘法变成**等价变异**——实测摘掉 top 收回仍全绿），换成
>   `stack-no-shrink`（摘掉 `shrink_stack()` ⇒ ERR_TOP 立刻红）。新增
>   `close-upval-stays-gray` / `close-metamethod-deref-null` /
>   `wrap-errored-no-closethread` / `precall-stack-check-ignores-args` /
>   `xpcall-called-at-result-slot`，探针 `close-upval` / `tbc-nil-tm` /
>   `wrap-close` / `cstack-count`。
> * **取证方式**（值得复用）：`git worktree add` 一份独立树 + 自己的
>   `build`/`build-asan`，在里面加 `getenv` 门控的打印随便重建；主树不动，
>   也不会和 negctl 抢。gengc 那格就是靠 asan 的 `freed by` 栈直接指到
>   `sweep_gen` 才定位的。
> * 一个**教训**：`probe` 想复现 gengc 那格必须带
>   `collectgarbage("generational") + collectgarbage()`——少了这两行，
>   进程停在增量模式，同一个形状**不触发**（实测）。这类"前置状态"要在
>   语料注释里写清楚，否则负对照会假绿。

> **M8 波 22（2026-11-03）：全门 21/34 → 25/34，0 个 DIFF —— 只有一个真 bug**
>
> 起因是用户问"还有多少测试过不了"。查下来全门 6 个红里只有 `errors` 是
> **产品**问题，其余是转换器/预言机/已登记例外。逐条收口：
>
> * **`errerr` 在栈顶分配**（真 bug）。`luaD_errerr` 原来写
>   `new_string("error in error handling") + push`，而 `push` 走 `ensure`，
>   `ensure` 看到"额外区还要更多"又调 `errerr` ⇒ **errerr/ensure/push 三帧
>   无限递归**。一个合法程序直接 SIGSEGV（rc=139）：
>   `pcall(function() xpcall(深递归, function (m) pcall(深递归) end) end)`。
>   修法照参考（它的 `luaD_errerr` 也是"写一个字再抛"，只是数组多用
>   `EXTRA_STACK=5` 格）：消息串装配期预 intern（`init_errerrmsg`，与 memerrmsg
>   同族），`ensure` 在扩到 ERRORSTACKSIZE 时**多留一格**给 errerr 当预留槽，
>   业务代码写不进去（上限仍是 `n > ERRORSTACKSIZE ⇒ errerr`）。
> * **处理栈溢出期间不许收栈**（参考 ldo.c:419 的 `inuse <= MAXSTACK`）。
>   我们的 `shrink_stack` 无条件夹到 kMaxStack，把内层 pcall 的**边界槽**
>   （在额外区里）剪掉了；于是 `try_call` 的 `ensure(func+1)` 在 catch 块里
>   重新报 stack overflow，ERRERR 从内层 pcall 穿出去，冒充外层 xpcall 的
>   结果（errors.lua 全门 `assert(msg == 15)`）。次序也照参考改成
>   "seterrorobj（降 top）→ shrinkstack"，否则 inuse 还停在溢出高度，第二次
>   溢出的计数从 999966 变 1000166。
> * **`errors` 余下两件**：① 转换器把 `l1`（currentline 派生）当计数 +1，
>   而 `stack` 表里也是方言行号 ⇒ HAND 补一条；② 输出里的绝对深度
>   999965/999966 是 AGENTS §7 的已登记偏差，norm 只掩计数——深度机制本身由
>   `cstack.lua` 的 `final count: 250044` 逐字节钉着。
> * **`big` / `verybig` 是转换器，不是引擎**：两处的生成串里是参考写法的源码
>   （`format` 的哪个实参是键、`b[1]`/`b[#b-1]`/`xxxx(3)`）。HAND 各补一条，
>   实测改完两侧逐字节相同。`big` 另需按 all.lua:178 放进 `coroutine.wrap`
>   （它末尾 `coroutine.yield'b'` 是设计；单跑时**参考也**报 "outside a
>   coroutine"）。降门档（`_soft`）连协程都不起、什么都不打印，这样 VACUOUS
>   判据才仍然认得出"没跑"。
> * **`files` / `main` 必须用真解释器跑**（CLI_TESTS）。`refrun`/`vmdriver`
>   没有 `arg` 表、没有"用 progname 起子进程"。新增：stdin 给**空管道**
>   （`/dev/null` 可 seek，参考侧自己就先在 files.lua:272 断言失败）、
>   `-e "dofile(prelude)"` 注入 gates（`-e` 在方言里是严格 chunk，直接赋值
>   会报未声明）、本侧用 `exec -a` 包装脚本带 `--lua55-compat`（progname 起
>   的子进程也要非严格档）、`cwd=TESTS`（官方套件本来就是从测试目录跑）。
> * **`attrib`/`main` 的 GATED 是量出来的，不是认领的**：`_probe_dlopen_gap()`
>   每次跑都做一次真 `package.loadlib("libs/lib1.so")`，参考 `LOADED`、本侧
>   `NO` 才允许记 GATED，报告里打出这条依据和第一处分叉。`fetch_tests.sh`
>   现在负责编 `libs/*.so`——不编的话参考侧在 attrib:272 就中止，
>   **整段 C 模块测试根本没被比较过**（以前就是这样，假覆盖）。
> * **顺带抓出的两个 CLI 可观测面**（`main.lua` 全门）：① `LUA_INIT` 的
>   chunk 名是 `=LUA_INIT`/`=LUA_INIT_5_5`，以前一律 `=(command line)`，
>   官方断言 `LUA_INIT:1: msg` 直接过不了；② 多段警告的前缀只该打一次
>   （`warn("a","b","c")` ⇒ `Lua warning: abc`），以前每段都打。
> * **判据的判据**：m8diff 的 `--negctl` 从 7 格扩到 12 格（H–L 打 `_gate_note`：
>   名单 + 能力差 + **两侧都死在 C 模块那一步** ⇒ GATED，任一条件不成立 ⇒ DIFF；
>   M 在真实资产上量能力差）。negctl 新增 4 条变异（`errerr` 分配、溢出期间
>   收栈、`LUA_INIT` chunk 名、警告前缀）与两个探针 `m8-cli`（真解释器端到端）、
>   `m8-errors`（errors.lua 全门）。`test.sh full` 加 `m8diff --gate=full`（+19s）
>   ——只跑降门的话全门回归可以带着过关。
>
> **M8 波 22 补（2026-11-03）：两条新变异被实测降级——一条换判据、一条登记压不到**
>
> 跑 `./test.sh negctl` 时这两条各暴露一件事，都不是"网有洞"，是**变异本身不成立**：
>
> * `shrink-stack-during-stack-error` 原来挂 `vm_tests`，报"无人抓到"（复跑一致，
>   不是 flake）。查下来：摘掉 guard 之后 `errors.lua` 全门**稳定**红在
>   `assert(msg == 15)`，但 V139 那种"外面再包一层 pcall"的写法走不到收栈那一步
>   （`inuse > kMaxStack` 不成立）；换成顶层写法（h7）行为又随内联而变——加一行
>   `fprintf` 就从"看起来正确"翻成"msgh 被反复重入"。**看代码生成的判据不能当
>   负对照**（AGENTS §5 的 flake 教训），所以改挂 `m8-errors`：跑官方文件本身，
>   语义判据，不依赖布局。
> * `errerr-allocates-on-full-stack` 同样"无人抓到"，而这次是**等价变异**，三个
>   形状全压不出差别：① 把 errerr 换成 `push(msg)` ⇒ h5 / V139a/b / errors.lua
>   全门全部照旧；② 连"去掉预留槽那个 +1"一起摘（= 修复前的 ensure + 修复前的
>   errerr）⇒ 仍然不崩、仍然 PASS；③ 三处一起摘（再加溢出期间收栈）⇒ h5 不崩，
>   errors.lua 红，但那个红是收栈单独就能造出来的。gdb 给了原因：现在 `ensure`
>   把数组扩到"errerr 触发阈值 +1"，而 push 只在 `top == size` 时才再撞 errerr，
>   实测 errerr 触发时 top=1000196 / size=1000201 ⇒ push 必成功。**修复前那个
>   SIGSEGV 是合取**：收栈 bug 把 top 停在数组末尾，push 才绕得回去。
>   预留槽的越界写也追不到（`std::vector` 容量富余，asan 档 vm_tests 370/370 全绿，
>   与 `result-fail-second-slot-unensured` 同一条已登记的 uncatchable）；零分配
>   那一半要压出来需要"第 N 次分配恰好失败"的确定性探针（债-6b），而这份语料
>   光栈数组就 ~16MB，内存帽的窗口不可能稳定命中。
>   ⇒ 登记 `uncatchable=`，并把 `errerr`/`ensure` 的注释从"再 push 就是无限递归"
>   改成带条件的说法（**这条注释此前把合取写成了单因**，照着它写负对照必然扑空）。
>
> 一条可复用的判据：**写负对照之前先问"摘掉之后是哪个可观测量会变"**，并且**手工
> 施加变异跑一遍**再登记（这两条都是跑工具才发现的，读代码读不出来）。机制本身
> 保留——它照抄参考的边界纪律（`luaD_errerr` 也是"写一个字再抛"），与
> `init_memerrmsg` 同族；删实现只在"机制是本仓自造的余量"时才做。

> **M7 波 23（2026-11-03）：类型表工具的第一块 = 形状语料 + 三方对账**
>
> 用户定："RGL 里还没有头文件、遵循 impl 分离的 modules、那边还没接脚本，
> 所以先造一些形状测试。" 于是这一刀做的是**语料 + 对账器**，不是生成器：
> `tests/ffi_shapes/shapes.hpp`（28 格期望，全部现量）+
> `tools/ffi/shape_dump.cpp`（libclang 游标 → JSON）+
> `tools/ffi/reconcile.py`（A=AST、B=编译器 `offsetof`/`sizeof`/traits、
> E=期望表 三方对账）。`test.sh quick`/`full` 各加一格 `shape-reconcile`
> （0.5s），`selftest` 加它自己的七格负对照。
>
> **三条实测改变了设计**（都在 `shape_dump.cpp` 头部，写代码前谁都不知道）：
>
> * **`clang -Xclang -ast-dump=json` 不能用**：它**不输出基类说明符**
>   （`grep -c CXXBaseSpecifier` = 0，clang 21/22、JSON 与文本 dump 都一样），
>   而 libclang 的游标看得见。拿 JSON 当源的实现会在 `Derived` 上**静默少一个
>   字段**。语料那一格 + 负对照 N4 专门钉它。
> * **别名游标的 size 恒 0，而且不带错误码**（连 `using AliasOfEmpty = Empty;`
>   这种指向 `sizeof==1` 的也是 0）⇒ "从别名取布局"会安静拿到 0 并以为合法。
>   规则改成：别名必须顺着 `canonical` 解析到真实记录，解析不到就拒
>   （`using Vec2F = VecT<float>;` **不实例化**模板，AST 里根本没有那个布局）。
> * **匿名 union 有两种**：`union {…};` 是**无法命名的成员**（libclang 不交
>   FieldDecl，只能从"子节点有匿名记录且没被任何字段的类型指向"推），
>   `union {…} u;` 是**有名字的字段**（该走"字段是 union"那条拒绝）。粗判据
>   会把后者误判成前者——实测错过一次。
>
> **对账器抓到了自己的一处错**（这就是双源的价值）：B 侧探针我写成
> `sizeof(offsetof(T,F)) * 8`——那是"结果的字节数 ×8"，恒 64。所有偏移全报
> 64bit，A↔B 当场全线不一致。修成 `((size_t)offsetof(T,F)) * 8`。
>
> **顺带**：`test.sh full` 的降门档出现一次红、随后单跑与整档重跑都是绿。
> 没有当成"环境抖"放过，而是给 m8diff 加了**红了复跑一次**：两次不一致就点名
> `判定不可复现` 并**仍然判红**（与 negctl 的复跑同一条路）。理由：把"抖"与
> "回归"混成一句"需要处理"，下一个人只会重跑一遍然后忽略这条网。
>
> 还剩两件事没做：**注册表 ↔ AST 的对账**（`Field("x", &Vec3::x)` 里手抄的
> 名字，走编译期 `__PRETTY_FUNCTION__` 反查，零 clang 依赖，是产品代码路径），
> 以及 `--negctl` 里那条"字段数对不上"（要靠结构化绑定的 arity 探针，
> 或等 C++26 反射）。

> **M7 波 24（2026-11-04）：自动化的边界 = 三档，`glm::vec3` 落在"半自动"**
>
> 用户定："我确实不想手抄，但对自动化到什么程度要把控好，因为大部分情况下不会
> 去绑特别复杂的模板库。" 于是先把**边界**定死，再实现：
>
> | 档 | 判据 | 人写什么 |
> |---|---|---|
> | 全自动 | 平凡聚合体（public、标准布局、标量/已注册聚合体/指针） | 什么都不写 |
> | 半自动 | 同型同址的**别名**（`glm::vec3` 的 x/r/s 都是 `float` 且在 0） | 写"选哪一套"，工具验存在性 + 每组恰选一个 + 不许重叠 |
> | 拒绝 | 位域 / 异型同址（类型双关）/ 引用 / const / 柔性数组 / 多态 / 非平凡 / packed / 未实例化模板 / 解析不了的别名 | ——（报原因码） |
>
> **关键的一条：匿名不再是拒绝理由。** 上一版规则"有匿名成员就拒"会把
> `glm::vec3` 拒掉——它是合法且已在用的宿主类型。真正的判据是**同址的成员类型
> 是否相同**：同型同址 = 别名（可选一套），异型同址 = 类型双关（`int` 与 `float`
> 叠着，脚本改一个另一个跟着变）。
>
> **`glm::vec3` 逼出来的三个实测结论**（都写进了 `shape_dump.cpp` 的注释）：
> * 它是 `typedef vec<3,float,defaultp>`，而 `clang_Type_getSizeOf` 对 **typedef
>   游标恒返回 0 且不带错误码**（连别名到 `sizeof==1` 也报 0）⇒ 必须走
>   `clang_getCanonicalType` 才拿到 12 字节；
> * **游标遍历看不见实例化**（`vec<3,float,defaultp>` 不是声明），所以新增
>   `--type=NAME` 入口：按名字找声明 → canonical → `clang_Type_visitFields` +
>   `clang_visitCXXBaseClasses`（后两个按**类型**工作，正好覆盖别名与实例化）；
> * 它的字段是三个**匿名 union**，真正的名字在 union 里 ⇒ 必须**下钻**，偏移用
>   `clang_Type_getOffsetOf(父类型, 注入名)` 算（实测 x、r 都报 0，同级 tail 报 32）。
> * 顺带：**结构化绑定数不了字段**——`glm::vec3` 含匿名成员，绑定直接不合法
>   （编译器原话 "cannot bind … because it has an anonymous union member"）。
>   上一轮"字段数用结构化绑定钉死"的方案对真实宿主类型是空的，已废弃。
> * clang 22 的 API 漂移（与注解 API 消失同族）：`clang_Type_getNumFields` **已不
>   存在**，数成员只能在 `clang_Type_visitFields` 的回调里数。
>
> 负对照从 7 格扩到 10 格：别名组恰选一个 / 同址两别名 ⇒ 重叠 / 漏选分量 /
> 异型同址的拒绝规则摘掉必须红。语料加 `AliasUnion`（glm 式）与"匿名 struct 接受"
> 两格，`AnonUnion` 的拒绝理由从 `anonymous-member` 改成 `union-not-supported`。
>
> **仍然不做生成器**：名字与偏移都已由成员指针给出，"缺字段/布局变"靠**对账**就够；
> 生成器要额外付"入库文件 + 防漂移 + 评审"的代价，而大部分场景字段数不足以失控。
> 真出现 40 字段的平凡结构体时，从同一个 AST 倒 `.Field` 链只是加一个输出模式。

> **negctl 提速（2026-11-02 晚）：24 分钟 → 13.2 分钟，分片真并发**
>
> 用户否过"顺序切块"：那不减总墙钟，只把 600s 的挂死阈值摊开。现在的做法：
>
> * **插桩档**：同一份二进制、只读语料 ⇒ 5 个 `--chunk=i/N` 进程并发
>   （489s → 62-87s）。
> * **源码档**：每个分片一棵 `git worktree` + 自己的 `build-asan`
>   （`NEGCTL_ROOT` 让工具换树工作，`NEGCTL_ROOT` 时 ASAN 跟着树走），
>   `--jobs=3`；750s（3 片顺序）→ ~300s。
> * 工作树准备与插桩档**重叠**（两者互不依赖），省 ~90s。
> * `run_caps` 的帽梯子**内部并行**：梯子密度是判据（窗口可能只有一次分配那么
>   宽），只能并行不能减档；以前一条 `cap-*` 串行 400 次进程启动。
> * **单次探针超时** `negctl.probe_timeout_s=30`。以前只有整条命令的 1800s
>   兜底——`table-sort-pivot-i`（摘掉 table.sort 的非法比较器自检）让语料进入
>   长循环，一条就把分片从 45s 拖到 402s。超时 = rc 124 ≠ 0：对变异是"抓到
>   了"，对预检是"这条探针自己会挂"。
>
> **剩下的固定成本**（下一步的靶）：插桩生成器 ~210-240s，其中约 150s 是
> "逐文件重置整棵树再单独编译"的隔离裁决（7 个文件 × ~21s）。它必须串行，
> 因为裁决要复用同一棵树。可行的下一步：整树构建用 `ninja -k 0` 一次拿全
> 报错文件列表，只对**那几个**做隔离裁决（实测整树必被几条模板产出的坏站点
> 挡住 ⇒ 单一"整树通过就跳过"的快路径几乎不命中，已回退）。
>
> 两个**自己造出来的坑**（都记下来）：
> * 两次在插桩态的工作树上 `git add -A` 提交，HEAD 里带着 MUT 标记；于是
>   **并行分片的 worktree 全部带着插桩**，源码档整档拒绝开工。生成器当时
>   还"0.1s 退 0"（看起来跑过了）。现在：生成器开工前扫 NEGCTL 标记、有就
>   退 2；test.sh 的工作树预检同时查 `git status` **和** NEGCTL-INSTR。
> * 分片的墙钟由**最慢的那条变异**决定，并行度再高也救不了单条 400s——
>   所以"单条超时"比"多开两个分片"重要。
>   所以"单条超时"比"多开两个分片"重要。

> **`coroutine` 全门偏差：已修 —— 根因是 `auxresume` 少一格 checkstack（2026-11-02）**
>
> 症状：三门全开时本侧打印完 `coroutines closing itself` 就 `ERR stack overflow`，
> 参考继续跑完（`+` / `testing yields inside for iterators` / `OK`）。
>
> **本条目上一版写的结论是错的，这里连错法一起留。** 上一版说"定位到
> `coroutine.lua:291`，但那个块单独拿出来不炸，要靠文件里的**累积状态**"。
> 真相：**291 只是出错前最后一次 `print`**，出事的地方在 **835 行**
> （`if not _soft then -- bug (stack overflow)` 那一节）。291 与 835 之间的
> 591-822 行整个在 `if not T then … else … end` 的**另一支**里（`T=nil` ⇒ 走
> then 支，那一支只调 `Message`，而 harness 里的 `Message` 是空函数），
> **所以中间一个字符都不打印**。"最后一次打印在哪" 与 "错在哪一行" 之间
> 隔着一整个不产出的分支 —— 拿前者定位后者，就把三个最小复现全送去了错的块。
>
> **定位方法**（这次真的按二分做了，但比预想的便宜得多）：把文件按**顶层语句**
> 切开（括号深度 + Lua 块深度，`function/if/do` 开、`end` 关，字符串/注释里的
> 关键字不计数），然后**线性扫前缀**而不是二分——151 档 × 0.6s = 90 秒，
> 换来的是"哪一档翻、会不会翻回去"的完整曲线（二分假设单调，扫是测量）。
> 判据两条一起用：**本侧溢出** 且 **参考侧仍 rc=0**（只查前者，会把"删坏了、
> 后面断言先炸"误判成"这一节不是前提"）。结果：翻在 `#150`，即 591 行那个
> `if not T then`，而它 673 行——再切一层就落到 835。
>
> **12 行复现**（`tools/reftable/negctl.py` 的 `resume_cap.lua` 是它的加固版）：
>
> ```lua
> local co = coroutine.create(function() return table.unpack({}, 1, 999990) end)
> local r, msg = coroutine.resume(co)      -- 参考：false, "too many results to resume"
> print(r)                                 -- 本侧（修前）：true，然后…
> ```
>
> 参考的 `auxresume`（lcorolib.c:41-45）在搬结果**之前**做
> `lua_checkstack(L, nres + 1)`（那个 +1 是 `luaB_coresume` 要插的 ok 位），
> 放不下就**一个值都不搬**、`lua_pop(co, nres)`、报 `too many results to resume`。
> 本侧没有这一格 ⇒ 近一百万个值真的被写进调用者栈 ⇒ 越限 ⇒ 从"协程结果太多"
> 变成**逃到顶层的 `stack overflow`**。所以这条偏差错的不是文案，是**错误的性质**：
> 参考那个错在协程外面、可被 `coroutine.resume` 的返回值表达；本侧它只能往上逃。
>
> **修**：`resume_into` 交回结果前做同一格检查，新增 `Kind::NoSpace`。
> 为什么不能塞进 `Kind::Errored`：参考的 `auxwrap` 只在
> `stat != LUA_OK && stat != LUA_YIELD` 时才跑 `lua_closethread`（lcorolib.c:135），
> 而 checkstack 失败时协程状态是 OK/YIELD ⇒ **不许**关 tbc。这一条的判据是
> 探针第 ④ 格：yield 出来的值放不下时，挂着的 `<close>` 变量**不许被关**、
> `status` 必须留在 `suspended`。（`return` 的形状照不出来——函数正常返回时
> `OP_CLOSE` 本来就要关，两侧都关，那一格是空的。）
>
> **一条登记为偏差的东西（不修）**：`nres` 的**确切阈值两侧不同**。参考在
> 999988 翻、本侧在 999989（官方 coroutine.lua 的形状），换个形状差到 15-20。
> 原因与 AGENTS §7 的"C 栈深度 +3"同族：**一个程序占多少格 Lua 栈是实现细节**
> （帧布局不同），而 `MAXSTACK` 是按绝对槽数计的。所以探针**不钉 n**，改成
> "把调用者的栈基抬到 60 万格、协程交回 50 万个值"——两侧各有 10 万格余量，
> 改帧布局不会假红。（对照：`cstack-count` 探针钉的是**本侧**的 250044，
> 那是自家实现的断言，不是跨侧对拍，两件事别混。）
>
> **顺手量到、尚未修的下一条**（同一族的第二个实例，先记不接着做）：
> `table.unpack` 的容量检查用 `base`（第一个实参所在槽）而不是真正的 `top`，
> 比参考松 2-3 格。后果：在**深帧**里 unpack 到极限时，参考报
> `too many results to unpack`（它自己的、带位置的错），本侧逃出一个
> `stack overflow`。实测形状：`coroutine.wrap` + `<close>` + `n=999995`。
> 官方套件照不到（它不在深帧里 unpack 到 100 万），但这是"检查对着错误的量"
> 那一类，与 §五"探针从内部接口打进去"同族。
>
> **`verybig` 那条**：`verybig.lua:50` 的 `if _soft then return 10 end`，
> 全门下本侧 `assertion failed`（参考 rc=0）。**仍未定位**。这次的方法可以直接搬：
> 切顶层单元 + 线性扫前缀 + 两条判据一起用。
>
> **教训**（把上一版那条改对）：把降门档打开只花 10 秒，掉出两条产品偏差；
> 而**"最后一次打印"不是定位依据**——中间可能整段代码在一条不产出的分支里。
> 定位要靠**切+扫**，不要靠"把这段抄出来试试"：抄出来的那段，恰好就是
> 我以为是出事那段的那一段。
>
> **跑官方 coroutine.lua（全门、asan）掉出一个真 UAF：而 m8diff 从来不在 asan 下跑（2026-11-02）**
>
> 复现（本侧，无需变异）：
>
> ```bash
> python3 tools/m8/dialect_trans.py $TESTSDIR/coroutine.lua -o /tmp/co.lua
> ASAN_OPTIONS=detect_leaks=0 ./build-asan/vmdriver --m8 -e "$PRELUDE_FULLGATE" /tmp/co.lua
> ```
>
> `ERROR: AddressSanitizer: heap-use-after-free`，写在
> `c_pcall`（`lua.vm.cppm:2219` 的 `self->cont_err = false`），释放在
> `c_close`（`lua.vm.cppm:2660` 的 `vm.cis().clear()`）。
>
> **形状**：`c_pcall` 在入口取 `CallInfo* self = &vm.cis().back()` 并**跨调用**
> 持有它；`coroutine.close()` 关自己时走 `resetCI` 等价物 `cis().clear()`，而
> `std::deque::clear()` **连节点一起释放** ⇒ 那个指针悬空，catch 路径一写就是 UAF。
> 2204 行上面那句注释"deque 端插不失效引用（标准保证），故 self 跨 call 有效"
> **只对 `push_back` 成立**，`clear` 是另一回事——一条正确的引理被用在了它管不到的地方。
>
> **参考为什么没有这一格**：它的 CallInfo 是**链表**，`resetCI`（lstate.c）只把
> `L->ci` 挪回 `base_ci`、`nci = 0`，**不释放节点**（释放由 `luaE_shrinkCI` 慢慢做）。
> 所以参考里跨 resetCI 的 `CallInfo*` 一直是活的。本侧换成 deque 之后，这条
> 隐含前提没人继承过来。
>
> **不是本次改动引入的**：本次 diff 只碰 `resume_into` / `c_resume` /
> `c_wrap_call` / `Kind`，`c_pcall` 与 `c_close` 一行未动（`git show` 可核）。
>
> **真正值得记的是它为什么现在才被发现**：`test.sh full` 里 m8diff 只跑常规档，
> 注释写的是"asan 不改变语义，双档跑是把墙钟花在重复上"。**前半句对，后半句
> 错**——asan 不改变语义，但它改变**看得见什么**：AGENTS §4.2 早就写过
> "值比对型测试对 use-after-free 天生失明，判据是 asan 不是 CHECK"。于是
> "M8 的验收预言机"这条路上**从来没有 asan**，官方 34 个文件里最碰内存的
> 协程/`<close>`/错误展开那一片，只被值比对扫过。
>
> **待办**（下一步，两条一起才成立）：
>   1. ~~修 UAF~~ **已修**（见下一条目"CI 链的释放后使用：修了"，提交 `d8ad168`）。
>   2. 给 `full` 加一档 `m8diff [asan]`。**顺序不能反**：先加档会当场红，
>      而"永远红的判据"正是这一轮刚拆掉的东西。
>      加档时顺手把"asan 不改变语义"那句注释改对。
>      —— 这一条**卡住了**，原因与三条候选出路记在下一条目末尾（一句话：
>      `RLIMIT_AS` 与 asan 的影子地址 reserve 冲突，加档等于 34 格全灭）。
>
> **教训**：一条"两个构建比的是同一件事，所以只跑一遍"的省时间理由，听起来和
> "值对上了就说明没问题"是**同一句话**。它俩都只在"判据要看的东西 = 被比的东西"
> 时才成立。
>
> **`m8diff [asan]` 加上了，卡点是内存帽；选的是看门狗而不是 cgroup（2026-11-02）**
>
> 上一条记的三条出路，落成了**第二条（RSS 看门狗）**，并且**两条帽并存**：
>   * 对**每个二进制单独探**能不能用 `RLIMIT_AS`（`_as_usable`）。常规构建能，
>     就用；asan 构建不能（影子预留 14TB 撞 `RLIMIT_AS`），就只剩看门狗。
>     不靠构建目录名猜——"以为有帽其实没帽"是这一族里最坏的错。
>   * 看门狗**永远开**（默认 20ms 采一次 `/proc/<pid>/statm`），它同时是
>     "RLIMIT_AS 哪天悄悄失效"的兜底。
>   * 帽的口径打在输出行上（`内存帽：RSS≤2048MB…；vmdriver=仅RSS看门狗`），
>     换了机制一眼看得见。
>   * 子进程输出**改重定向到文件**而不是管道：看门狗要一边等一边查 RSS，
>     不是一直在读管道，而管道写满 64KB 就阻塞子进程——那是死锁配方。
>   * 杀的时候杀**整个进程组**（AGENTS §5：官方 files.lua 会 spawn 子进程）。
>
> **为什么没选 cgroup**：`systemd-run --user -p MemoryMax=` 实测可用、且记的是
> 真实页（没有采样窗口），但它把提交门槛绑在 user bus 上，容器/CI 里就没有；
> 而"拿不到就静默不封顶"不可接受，"拿不到就判红"又让门槛换台机器就跑不起来。
> 看门狗的代价是**软边界**：超帽的进程最多多跑「分配速率 × 20ms」才被打断。
> 这条取舍写进了 m8diff 的文件头，不留在提交信息里。
>
> **帽自己有两格负对照**（`--negctl` 的 F/G，两个构建各跑一遍，已进 selftest）。
> 而这两格本身也被弄坏过一遍验证：
>   · 把 `_rss_bytes` 写死成返回 0 ⇒ **F 变红**（证明 F 不是"今天没响"）；
>   · 把帽压到 1MB ⇒ 正常程序**确实被杀**（证明 G 那句"不许 MEMOUT"有内容）。
> 顺手一条：`TIMEOUT`/`MEMOUT` 放在 stderr **第一行**，因为 `our_side` 取的是首行
> ——asan 起不来时如果只报"本侧无输出"，第一眼看起来像转换器坏了。
>
> **这一档不是装饰，验过了**：把 `c_pcall` 的 CoClose 判据与 backstop 一起摘掉，
>   · 常规档 `coroutine` **PASS**（1/1）——写进已 free 内存的字节没改任何输出；
>   · asan 档 `coroutine` **FAIL**（0/1，降门与全门两档都响）。
> 这是 AGENTS §4.2"值比对型测试对 use-after-free 天生失明"第一次有了正面证据，
> 而不是只作为理由写着。
>
> 帽的大小也是量的（不是拍的）：官方语料峰值 RSS 最大的是 `coroutine`，
> 常规构建 286MB、asan 构建 724MB（第二名 `calls` 216MB）⇒ 2048MB 有 ~2.8× 余量。
>
> **CI 链的释放后使用：修了；顺手量到"为什么 m8diff 不能简单加 asan 档"（2026-11-02）**
>
> 根因与修法见提交 `d8ad168`。这里补三条量出来的事实，因为它们各自都会改变结论：
>
> 1. **`xpcall(f)` 少第二个参数会当场报错**（`bad argument #2 to 'xpcall'
>    (function expected, got no value)`，两侧同）。探针 ② 第一版就是这么写的，
>    于是 `coroutine.close()` **从来没被调用**，那一格两侧都"通过"。这是本轮
>    第三次犯"格子是空的"（前两次：clidiff 的标记串含 `-`、`-E` 那三格）。
>    **写完一格先问：把实现摘掉，这一格的声音从哪来？**
> 2. **`sizeof(CallInfo)` = 0x80 = 128**（llvm-dwarfdump 量的），libstdc++ 的
>    deque 节点 512 字节 ⇒ **一个节点 4 帧**。`clear()` 只在元素跨过一个节点时
>    才真的 `free`，所以 asan 的"两层不响、三层必响"不是玄学，是 4 vs 6。
>    推论：**"这个形状测不出 UAF"不等于"这个形状没有 UAF"**——写进已析构元素的
>    内存同样错，只是没有页可报。探针注释里把这条写死了。
> 3. **两条负对照响的方式不同**（都手工施加变异复现过）：只摘 guard 留 backstop
>    ⇒ `CI chain lost at pcall` + abort，**非 asan 构建也响**（rc 134）；
>    guard 与 backstop 一起摘 ⇒ asan 报（rc 1），**只在 asan 构建响**。
>    所以 backstop 不是装饰：它是这一族里唯一让 release 构建也有声音的东西。
>
> **加 `m8diff [asan]` 这件事卡在一个没想到的地方**：`m8diff` 的内存帽是
> `RLIMIT_AS = 2048MB`，而 **asan 启动时要预留 ~14TB 影子地址空间**
> （实测 `AddressSanitizer failed to allocate 15392894357504 bytes`，而同一个
> 进程 `VmRSS` 只有 17MiB —— 是预留不是占用）。
> `RLIMIT_AS` 卡的正是预留 ⇒ 加上 asan 档之后
> **34 个文件全灭在启动期**，而 m8diff 只报"本侧无输出"，看起来像转换器坏了。
> —— **已解决，asan 档在册**：三条出路的取舍、实现细节与"这一档不是装饰"的
> 正面证据见上一条目。
>
> **`verybig` 那条仍未定位**（全门下本侧 `assertion failed`，参考 rc=0）。
> 方法已经成型：切顶层单元 + 线性扫前缀 + 两条判据（本侧坏 & 参考侧仍 rc=0）。
>
> **m8diff 一直在**降门**档跑，而账上没写（2026-11-02）**
>
> 官方 `all.lua:25-29` 的默认是 `_soft = _port = _nomsg = false`（全测）；三个
> 都置 true 是官方自己的**降门模式**（`_U`）。我们的 PRELUDE 写死了
> `true, true, true`，于是"25/34 PASS"的真实含义是"25 个文件在降门档下逐字节
> 同形"。把三门全开实测：**25 → 20**，掉下来的 5 个：
>
> | 文件 | 掉下来的原因 | 性质 |
> |---|---|---|
> | `coroutine` | `coroutine.lua:835` 的 `if not _soft` 一节：参考 rc=0 通过，本侧 `ERR stack overflow` | ★ **真的产品偏差** |
> | `verybig` | `verybig.lua:50` 的 `if _soft then return 10`：参考 rc=0 通过，本侧 `assertion failed` | ★ **真的产品偏差** |
> | `errors` | `errors.lua:539` 的"打爆 Lua 栈"一节会打印 `(expected stack overflow after N calls)` | 撞上已登记的 C 栈深度 +3 偏移 ⇒ **AGENTS §7 那句"官方 errors.lua 不受影响"只在降门下成立**，已更正 |
> | `attrib` | 要 `libs/names.lua`（官方 makefile 生成的资产） | 资产缺口 |
> | `files` | `files.lua:771-776` 用 progname 扫描 + `io.popen`/`os.execute` 跑**真的解释器二进制**，需要 `arg` 与 CLI 当宿主 | 宿主缺口 |
>
> **与 VACUOUS/MODULE 同族**：判据比它的标签弱。现在 `m8diff` 的汇总行会把档位
> 打出来（`25/34 … [降门(_soft/_port/_nomsg=true)]`），因为这条区别只写在注释里
> 等于没写。
>
> **顺带一条 M8 特例清单的订正**：我上一轮写 progname 下界扫描"官方套件就这一处
> （main.lua）"——**错了**，`files.lua:771-776` 是第二处，同一个惯用法
> （`local i = 0; while arg[i] do i = i - 1 end; arg[i+1]`）。命中面不是 1 处。
>
> **由这个实验排出来的真活（按价值）**：
>   1. `coroutine` 的 stack overflow —— 降门档掩盖的一条产品偏差，优先查；
>   2. `verybig` 的断言失败 —— 同上；
>   3. 生成 `libs/`（`names.lua` + 测试 C 模块）→ `attrib` 可开全门；
>   4. 让 harness 能以 CLI 当宿主跑 `files.lua` 的 popen 段（第十二/十三刀的
>      CLI 能力正好是它的前提）；
>   5. 三门全开是 M8 真正的终点线，`--require-all` 之外还该有一个
>      "全门 + 全 PASS"的收尾判据。
>
> **`ltests` 到底值不值得移植：先量化（2026-11-02，用户定"只量化不决定"）**
>
> `api`/`code`/`memerr` 三个文件卡在 `if not T then return end` 后面。要不要移植
> `ltests.c`（2247 行）？把官方套件里 **482 处 `T.*` 调用点**按能力分了桶
> （脚本一次性统计，17 个文件用到 `T`）：
>
> | 桶 | 处数 | 占比 | 移植它意味着什么 |
> |---|---|---|---|
> | **B** C 栈槽与值栈操作（`testC` 那台小字节码机：`pushvalue R; settop 10; absindex -1`、`makeCfunc`、`doremote`、`stacklevel`） | 208 | **43%** | **就是 `lua_State` 形状的表面**。`embed::State` 存在的理由正是不暴露它（ADR-0015 决策 11）。移植不是"写个 shim"，是**长出一个第二公共 API** |
> | **A** GC 内省与记账（`totalmem` 33、`alloccount` 24、`gcage` 24、`gcstate` 13、`gccolor` 12、`checkmemory`…） | 109 | 23% | 概念我们**全有**（Collector / `--inv-check` / `--gc-stress` / memcap）。但这块**已经有自己的网**：`gc_tests`、`weakdiff`、`orderdiff`、`memcap`。移植过来是**用参考的字段名重复覆盖**，不是新增覆盖 |
> | **E** 编译器/VM 内部（`querytab` 9、`listk`/`listcode` 10、`getref` 8、`upvalue` 5、`newstate` 8、`hash` 2、`reallocstack` 2、`resetCI` 2、`externstr`/`externKstr` 9…） | 87 | 18% | 同 B：测的是参考实现细节。`listk`/`listcode` 那一族我们由 `codediff`/`dumpdiff` 从**方言自己的**格式侧覆盖 |
> | **C** userdata 与 registry 引用（`newuserdata` 31、`pushuserdata` 8、`ref`/`unref`/`deref` 18、`udataval` 9、`makewtable`） | 60 | **12%** | ★ **唯一一处 ltests 能带来我们没有的覆盖**。AGENTS 明记："uservalue 的**写**路径没有产品入口——io 句柄的 `nuvalue` 是 0，Lua 侧造不出带 uservalue 的 userdata，barrier 的判据等 M7 的 FFI" |
> | **D** 故障注入（`stopsbarrier`/`startbarrier`/`failalloc`/`allocfailnext`） | 18 | 4% | 同一块地 `--max-mem` + `memcap.py` 已经翻过一遍（含 `RETRY` 计数那条判据） |
>
> **数据给出的结论（不是决定，决定留给用户）**：61%（B+E）要求我们去建 ADR-0015
> 明确不要的那个面；23%+4%（A+D）是**用参考的口径重复我们已有的覆盖**；剩下
> **12% 是真缺口，但它的解法是 M7 计划里本来就有的"FFI 给出 uservalue 的写入口"**，
> 不是 ltests。
>
> 所以三条路各自的代价说清楚了：
>   · 移植 = 长出第二公共 API + 大量重复覆盖，换 12% 的新覆盖；
>   · 判超范围 = 把那 12% 单独记成一条待办（FFI uservalue 入口 + 它的 barrier 判据），
>     它本来就在 M7 清单上；
>   · 无论哪条，`api`/`code`/`memerr` 都该像 `heavy` 的 MEMLIMIT 那样**显式登记**，
>     而不是留在 VACUOUS 里让人以为是"还没查的洞"。
>
> **顺带一条 m8diff 的账本问题**：`bwcoercion`/`tracegc` 也在 VACUOUS 里，但它们
> 是**模块文件**，且**真的被覆盖**——`bitwise` require bwcoercion、`cstack`/`locals`
> 调 `tracegc.start()/stop()`，这三个文件都在 PASS 列。VACUOUS 对"单跑这个文件
> 不可能失败"是对的，但作为**覆盖率账本**它把已覆盖的与没覆盖的混在一个标签里，
> 于是 25/34 这个数字**低报**了。该拆一个 MODULE-COVERED 类出来，并把"被谁覆盖"
> 写成机器可核验的断言（`bitwise` 不再 require 它就要报）。
>
> **CLI 的环境与 `-l`：一个 optlim 漏设，三个症状（2026-11-02）**
>
> 第十二刀做 `-E`/`LUA_INIT`/`LUA_PATH`/`-l`（官方 `main.lua` 的 5 格靠它，正好
> 与 M7 的 CLI 收尾重合）。`clidiff` 从 26 格长到 42 格，其中三格抓的是同一个根：
>
> **`collectargs` 找到脚本时只设了 `script`，没设 `optlim`** ⇒ 后面处理 `-e`/`-l`
> 的循环一路扫过脚本名，把**脚本参数当解释器选项执行**。三个症状：
>   · `luacpp f.lua -e 'print(1)'` 多跑一句 print（参考不跑）；
>   · `luacpp f.lua -l` 走到 `argv[argc]`（**空指针**）去构造 `std::string`
>     ⇒ `std::logic_error` 直接 abort，退出码 -6；
>   · `-l str=string` 写在脚本之后时两侧行为不同。
> 参考的对应物是 `pmain:735` 的 `optlim = (script > 0) ? script : argc`。
> 顺手加了一道不依赖上游的界内检查（CLI 里 NULL 解引用代价太高）。
>
> **两条"我自己现犯 AGENTS 已写着的错"，都是靠把格子做**实**才发现的**：
>
> 1. **`-E` 那三格一度是空检查。** 标记串我写成 `zzz-marker`，而 `string.find`
>    默认按 **Lua 模式**匹配，`-` 是"前一个字符零或多次"的量词 ⇒ 找的是
>    `zz`+任意个`z`+`marker`，**两侧恒 false**。把 `-E` 的实现整个摘掉，
>    clidiff 照样全绿。是"跑一遍变异"抓到的，不是读代码抓到的。
> 2. **换成 `find(x, 1, true)` 之后报"参考 true / 本侧 false"**，长得像一个
>    `LUA_PATH` 的产品 bug，我差点去改 `set_path`。实际是 `find` 的第二个参数是
>    **位置**，方言 0-based ⇒ 本侧从第 2 个字符开始找。**AGENTS §6 明列
>    `s:sub(a, b)` 属于"跟着索引基变、别放进跨侧语料"那一族**，我照样踩了。
>    ⇒ 定则：**跨侧对拍的格子里，标记串不含模式元字符，且不传位置参数。**
>
> **所以"格子中不中"要跑变异才知道**：这一刀 5 条变异里，3 条一次就红
> （optlim / do_library 少 msghandler / 名单），1 条因为格子是空的而**假绿**
> （`-E`），1 条是我自己写错格子造成的**假红**（find 的 init）。两条都不是
> "网没用"，是"网还没被证明有用"。
>
> 另外三条实测规格：`-E` 的范围**只有** loadlib 取路径那一处（`os.getenv`
> 照样看得见环境）；`-l g=mod` 之外还有 `LUA_IGMARK`（`-l lib2-v2` require
> 模块 `lib2-v2`、写进全局 `lib2`）；参考的 `-i` **蕴含** `-v`。
>
> **M8 的一条新特例**：官方 `main.lua:157` 的 `LUA_INIT="X=tonumber(arg[1])"`
> 是**环境里的字符串**，转换器看不见它（与 big.lua 里运行时拼出来的
> `assert(X[%d] == %d)` 同一族）。方言里对应的是 `arg[0]`，所以那一格要么在
> 跑套件时改写环境，要么进 HAND 清单。
>
> **严格模式的免声明名单：规格写了、文档说做了、代码里没有（2026-11-02）**
>
> `DIALECT §6` 写着"stdlib 预声明：print/pairs/... 由编译器内建预声明"，
> `ADR-0011 §91` 写着"名单成为方言规格…M6 落地"，`§2.4` 还补了一句"`arg` 在主
> chunk 预声明"。**实测：一个都没有**——默认严格档下连 `print` 都报
> `variable 'print' not declared`。而 CLI 的默认档就是严格档 ⇒ 上一刀刚 ship 的
> 运行模式**跑不了任何普通脚本**。compat 档的 26 格差分全绿。
>
> 三件事值得分开记：
>
> 1. **"文档里有"与"代码里有"是两个独立的事实**，而前者会主动掩盖后者：我读着
>    §6 那句话写了 §2.4 的补充说明，还在里面写"实测过它**曾经**没被预声明"——
>    把"没实现"写成了"曾经过、现在好了"。**一条没有可运行判据的规格，写进文档
>    就等于把它标成"已解决"**，之后没人会再查。现在它有九格单测 + 两档差分 +
>    两条变异。
> 2. **实现选了推导而不是断言**。ADR 原案是"名单版本化 + 启动时与 openlibs 一致性
>    断言"。改成走一遍 `globals` 表之后，**没有第二份名单可以漂移**，断言就
>    不需要了（AGENTS §4"推导值不落盘"的又一次应用）。顺带白拿三条：逐库裁剪时
>    名单自动跟上；`require` 的模块名不在名单里（运行期写全局≠声明）；只影响
>    编译期报错，差分网零改动。
> 3. **`arg` 的"转换器不需要特例"这句话是错的**（同日写的）。官方 `main.lua:23-27`
>    找解释器路径用的是**变索引下界扫描**：`local i = 0; while arg[i] do i=i-1 end;
>    progname = arg[i+1]`。实测参考 `i` 终值 −2、`arg[i+1]` 是解释器；方言里要平移
>    的是**循环初值**（0 → −1），`arg[i+1]` 一个字不许动。Q4 的"常量键 ⇒ 平移"
>    覆盖不到它。**M8 特例清单 +1**（命中面很窄，官方套件就这一处，但"机械规则
>    覆盖不了"与"不用管"是两回事）。
>
> **CLI 的 msghandler 落地，顺带挖出"第 0 行"这个方言级判据错误（2026-11-02）**
>
> 上一刀留的"先造网再决定 msghandler 怎么做"这一刀补完了，顺序是对的：
> `clidiff`（第十三张网，两侧都是真 CLI，比 stdout+stderr+退出码）先立起来，
> msghandler 才有 oracle 可对齐，而不是我先猜一个形状再去补一个能过它的测试。
>
> **① 参考 CLI 多出来的那一帧不是 VM 的事。** 我登记过"参考在 main chunk 之下
> 有一帧 `[C]: in ?`，来自 `lua_pcall` 建的 C CallInfo ⇒ 要么动 VM 要么永远少
> 一帧"。**归因错了**：同一份脚本在 `refrun`（同样 `lua_pcall`）下**没有**那一帧。
> `debug.getinfo` 数层数：`lua` CLI = 3、`refrun` = 2、本侧 `vmdriver` = 2
> ⇒ **VM 在保护边界处与参考同形**。那一帧的真身是 `lua.c:785`：`main` 把
> **`pmain` 这个 C 函数**压栈再 `lua_pcall`，脚本整个跑在它的 C 帧里。
> 补它就是补一个 C 函数（CLI 层），26 格当场全绿。
> **教训：把"两侧差一帧"归因给某个机制之前，先找一个只用该机制的最小宿主量一遍。**
> 我带着这个错假设写了三处文档，而 `refrun` 就在手边。
>
> **② `lauxlib` 的 `addinfo` 写 `if (ar.currentline <= 0)` 判"没有行信息"——
> 抄过来就是方言 bug。** 参考 1-based，行 0 永不出现，那个测试于是**同时**兼着
> "没有行信息"与"第 0 行"两件事；本方言行号 0-based、哨兵是 -1（DIALECT §3），
> 第 0 行是**真行**，`<= 0` 会把 `t.lua:0: in main chunk` 打成 `t.lua: in main chunk`
> （整个 `:0` 消失）。改成 `< 0`。**这条不是"翻译时小心点"，是一类**：
> **参考里那些"看起来是防御、其实是 1-based 副产品"的比较，逐字照抄就是错的。**
> 值得 M8 转换器按同一口径过一遍（`<= 0` / `> 1` / `== 1` 落在行号、索引、
> `select` 位置上的那些）。
>
> **③ 判据的判据没人跑。** `netcheck.py --negctl` 写完了放在那儿，**没有任何
> 地方跑它**——正是 AGENTS 第二节那条老话的新形状。现在 `clidiff --negctl` 与
> `netcheck --negctl` 都进了 `./test.sh selftest`。clidiff 的 A 格（关掉行号映射
> 必须判红）尤其要紧：一个把所有输出都归一化掉的比较器是满分选手。
>
> **④ 参考的 msghandler 六格实测**（`/tmp/opencode/cli/c*.lua`，全部进语料）：
> `error(42)` 数字强转、`error(1/3)` 17 位、`error({})`/`error(nil)`/`error(print)`
> 走 `(error object is a %s value)`（**★ nil 不透传**）、`__tostring` 产出串则
> **只输出它、连 "stack traceback:" 都没有**、`__tostring` 返回非串则退回兜底且
> 用**原对象**的类型名。`__tostring` 里再抛错那一格我原本以为对不上（要复刻
> 处理器重入），**实测直接过**——所以别去"修"它。
>
> **⑤ 又踩了一次 `git checkout -- src/`**（同日第二次，记下来因为它重复了）。
> 这次是给"第 0 行"造负对照时用的。除了又丢一次未提交的实现，还多暴露一层：
> 我第一版负对照跑完 dbgdiff **仍然全绿**，看着像"判据是假的"，实际是那一格
> 本身是**空的**——`tb:match("TB0LINE:(%-?%d+)")` 只捕获数字，映射找不到
> `CHUNK:` 锚点，两侧都按字面比；而帧形态是 `in function <...:N>` 不在映射的
> 四条里。改成捕获 `TB0LINE:<n>` 整体 + 刻意不用尾调用之后才真的承重。
> **所以负对照的正确顺序是：先证明"改坏之后判据变红"，再证明"它红的原因
> 是我说的那个"**——第一版连"改坏了会红"都没成立，我却差点去怀疑 dbgdiff。
> 现在这条变异在册（`traceback-line0-treated-as-no-line`，dbg 两探针都抓），
> 而**改之前 dbgdiff 是绿的**：语料里此前没有任何一帧落在第 0 行。
>
> **下一步**：REPL（`-i`）与环境那一组（`-E`/`LUA_INIT`/`LUA_PATH`）各一刀，
> 都进 clidiff 加格。CLI 还剩 SIGINT。
>
> **写文档这件事本身是一种判据形式（2026-11-02，M7）**
>
> 用户让"跑 negctl 的间隙去写 FFI 方言文档：裁决了什么、怎么用、坑在哪、要不要填"。
> 写"空借用怎么用"就得真去跑 `of(99).x`，**当场 SIGSEGV**。259 条负对照在册，
> 一条都没照到——原因不是那条判据写错了，是**没有任何探针走过"宿主返回
> nullptr"这条路**（`ffi_host` 的 `body_of` 本来就会返回它，只是没人读它的字段）。
> 顺着又摸出第二条：字段路径的 14 条错误统统**没有 `文件:行:` 前缀**
> （`skip=2` 落到 `__index` 那个 C 帧上，`pos_prefix` 见 `is_c` 返回空串）。
>
> **可迁移的结论有三条**：
>
> 1. **"负对照数量"不是覆盖率**。判据只覆盖"有探针走到的路径"，而**没人写下来的
>    路径连"没测到"这个事实都不存在**。文档的"怎么用"一节强迫我把每种值都真跑
>    一遍，那是负对照台账里不会出现的形状。所以 `docs/FFI-方言手册.md` 的**缺口表
>    是工作清单**，填一条改一行，别让它变成一份过期说明书。
> 2. **错误位置是方言的可观测面**（DIALECT §3，行号 0-based），不是"诊断信息可省"。
>    同文件 `bad argument #N to 'f'` 一直带位置，说明那 14 条是漏了不是刻意。
>    查过有没有同类：**没有**——全仓库 56 处 `skip=1`、2 处 `skip=0`（都在 VM
>    指令派发里，那里没有 C 帧，skip=0 就是当前 Lua 帧）。FFI 字段路径是唯一一处。
> 3. **外部值没有参考可对照，所以 ffi_host 是唯一判据**。差分网比的是"两侧同形"，
>   而 `Borrowed<T>`/聚合体在参考里根本不存在 ⇒ 这一整面**只能靠自写断言**，
>    断言写弱了没有任何别的网会补上。这也是为什么那两条新负对照必须**手工验
>    "摘掉之后输出真的变了、而且变的正是登记的道理"**（前者实测打出 asan 的
>    `SEGV on unknown address 0x…10`，不是随便一个非 0 退出）。
>
> **顺带把自己按在 AGENTS 已写着的坑上了一次**：手工施加变异后用
> `git checkout -- src/` 还原，而那次 src/ 里还有**没提交**的修复 ⇒ 整文件被
> HEAD 覆盖。症状极具误导性：`git status` 干净、`ninja` 说 "no work to do"、
> 跑起来还是崩——看起来像"还原之后仍有第二个 bug"，差点去查一个不存在的东西。
> AGENTS 为 negctl 写着"跑之前先提交"，**同一条对任何手工 `checkout -- src/`
> 一样成立**：它的还原粒度是整个文件，不认"我以为只改了一行"。
>
> **CLI 运行模式挖出的两条（2026-11-02）**
>
> **① 现有差分网从来没比过"顶层栈回溯"。** `vmdriver` 打 `ERR\t<值>`，
> `refrun` 打 `消息\nstack traceback:` 然后**一帧都没有**——它在 `lua_pcall`
> 返回之后才调 `luaL_traceback`，那时 Lua 帧已经全没了。所以"保护边界处的
> 回溯"这一整面是盲区，`luacpp` 的运行模式是第一个撞上它的东西。连带一个**已被实测否掉的猜测**（记下来，因为它一度像"必须动 VM 的大决定"）：
> 参考 CLI 在 main chunk 之下多一帧 `[C]: in ?`，我登记成"来自 `lua_pcall` 建的
> C CallInfo ⇒ 本侧 `try_call` 不建 CI ⇒ 要么改 VM、要么回溯永远少一帧"。
> **归因错了。** 同一份脚本在 `refrun`（也是 `lua_pcall`）下**没有**那一帧，
> `debug.getinfo` 数层数：`lua` CLI = 3（`C getinfo field` / `main` / `C nil`），
> `refrun` = 2，本侧 `vmdriver` = 2 ⇒ **VM 在保护边界处与参考同形，没有偏差**。
> 那一帧的真身是 `lua.c:785`：`main` 把 **`pmain` 这个 C 函数**压栈再
> `lua_pcall`，脚本整个跑在它那个 C 帧里面。所以补帧是 **CLI 层**的事
> （把运行体包进一个经保护边界调用的 C 函数），不是 VM 层的。
> **教训：把"两侧差一帧"归因给某个机制之前，先找一个只用该机制的最小宿主量一遍**
> ——`refrun` 就在手边，五秒钟就能否掉这个假设，而我带着它写了三处文档。
>
> **② 参考的 CLI msghandler 会调 `__tostring`，而且调成就只输出它、不带回溯**
> （`lua.c:141`）。这与"`__gc` 那条吞错误的路径**不**调 `__tostring`"
> （`luaE_warnerror` 走 `lua_tostring`）是两条不同的规格，别互相推断。
> 三条实测：`error(42)` → 数字强转 + 回溯；`error({})` →
> `(error object is a table value)` + 回溯；带 `__tostring` 的表 → **只有串，
> 没有回溯行**。规格全文在 `src/main.cpp` 的注释里，那一刀没做（先做一个形状
> 错的回溯比没有更坏：它会静默污染将来的逐字节比对）。
>
> 顺带一条踩过的坑：**msgh 必须插在函数之下**（参考 `lua.c:165` 的
> `lua_insert(L, base)`）。本侧 `errfunc` 只是个槽号，看着像"放哪儿都行"——
> 但函数一开帧，`func+1` 就是它的第一个局部槽，msgh 放上面会被第一个赋值踩掉，
> 于是 `raise_value` 把一个局部变量当函数调，症状是错误变成
> "error in error handling" 而不是"少了回溯"。参考那个 lua_insert 不是
> `lua_pcall` 的索引要求，是**存活性**要求。
>
> **③ `arg` 的索引方言里从来没定过**（DIALECT §6 只说它预声明，而且实测
> **连预声明都没生效**）。CLI 逼着关这个口，规格见 DIALECT §2.4。
>
> **④ CLI 的 `arg` 平移是机械的**：`arg[1]` 就是"常量 1 的表访问"，转换器按
> Q4 的规则自动处理，**不需要特例**——这是选这个方案的理由，不是它的副产品。
>
> **negctl 每次运行泄漏几 GB（2026-11-02 定位并修）**
>
> 症状不是"negctl 慢"，是"跑几次 negctl 之后微信和 clangd 被杀"——dmesg 里
> 只看到受害者，看不到凶手。凶手是**孤儿探针**：11 条 `vmdriver`，父进程
> systemd，最长 13h50m，RSS 0.4–2.4GB，合计 12GB；swap 21G 全满。
>
> **机制是"外层超时比内层短"**：探针 = `python3 tablediff.py`，它再 fork
> `vmdriver`。变异让 VM 死循环 ⇒ vmdriver 卡住 ⇒ tablediff 的 180s 超时会收它，
> **但 negctl 的 30s 先到**，`subprocess.run(timeout=)` SIGKILL 掉的是 tablediff，
> 那个 180s 定时器是 tablediff 进程里的 Python 逻辑，随它一起消失。于是
> **每一次挂死必然漏一个孙子**，而且漏的是最费内存的那个进程。修法：
> `start_new_session=True` + 超时 `killpg` 整组端掉；再加每次运行**开头和结尾**
> 各一次孤儿清扫（开头那份是必需的——SIGKILL 不走 atexit，而 AGENTS 已写明
> "后台跑时 SIGINT 叫不动，只能 SIGKILL"）。
>
> **清扫器的判据比修复更难写对**：四道闸（exe 在构建目录里 / **父进程已是
> systemd** / 不是本次运行的后代 / 活了 5 分钟以上），少一条就误杀。"父进程是
> systemd"是孤儿的签名——开发者手跑的进程父进程是 shell，扫不到。
> `procreap_selftest.py` 四格（已进 `./test.sh selftest`）里两格是负对照：
> ① 旧写法**必须真的留下孤儿**，否则"孙子不见了"可能只是检测本身坏掉；
> ② 清扫器**必须不杀本次运行的后代**，否则"见谁杀谁"也算通过，而它会在真跑时
> 端掉正在跑的探针（那比泄漏更难查：判定会随机变红）。
>
> **写自测时当场抓到自己的 bug**：`/proc/<pid>/stat` 的 comm（第 2 项）可以带
> 空格和括号，按最后一个 `)` 切完之后 `tail[i]` 是第 **i+3** 项。我把 pgrp 当
> ppid、把 vsize 当 starttime（错三位）⇒ 清扫器一条都找不到，表现是"没有泄漏"。
> **一个找不到东西的清扫器和一个干净的系统，输出完全一样**——这就是本仓
> "正向判据必须配负对照"的又一例。偏移现在写成带注释的常量。
>
> **修完之后顺手量到一件之前记错的事**：同一套变异、同一台机器，墙钟
> **1029s → 634s**（源码档 422→226、插桩档 127→69、生成器 281→172），跑动期间
> 可用内存最低 13.3GB（此前是贴 0），跑完孤儿 0 条。**每一步都快了约 2 倍，
> 而代码一行没改**——快出来的全是 swap 抖动。所以我上一轮记的"negctl 时间趋势
> 808 → 955 → 941 → 1019 → 1029，涨的是变异条数（每条 +13s 固定税）"**这个归因
> 是污染的**：那几轮是在累积的孤儿上测的，涨的有多少来自内存压力根本分不开。
> 干净基线现在是 634s。**教训不是"别记数字"，而是"记数字要写下当时的资源状态"**
> ——同一台机器、同一份代码，内存满与不满差一倍，而趋势看起来完全像"在变慢"。
>
> **第二因不是泄漏，是并发写死**：五棵分片树各 `-j2` 做全量 asan 构建 = 10 路
> 并发编译。实测 `-j8` 时 clang++ **峰值合计** 11.5G ⇒ 每路约 1.4G，10 路 ≈ 14G，
> 再和插桩档那段重叠，机器长期贴在 OOM 边缘——**边缘状态下任何一点泄漏都由
> 内核挑受害者**。所以并发不写死，按当下可用内存夹（可用MB/1792，平摊到每树）：
> 健康机器上不咬，紧张时才退让。这条与 §4"帽要锚在现量的数上"是同一条：
> **锚在常量上的判据会失效，锚在常量上的并发度会把机器搞坏。**

> **M7 切片 15：每帧指令预算的策略层（2026-11-02）**
>
> ADR-0008 档位节的四件硬隔离，这是第三件。**先记一条我自己说错的账**：切片 15
> 的提交信息里写的是"四件硬隔离的最后一件"，**错了**。当场核对代码之后的真相是
> ——严格全局 ✅（ADR-0011，逐 chunk 的 `global`）、指令预算 ✅（本切片）、
> **白名单库 ❌**（`libs::open(vm)` 无条件开全部十个库，ADR-0008 档位节第 2 条
> 要求的"逐库可裁剪"根本没做）、**宿主可设的内存上限 ❌**（`src/` 里搜
> `max_memory`/`RLIMIT` 全空，只有测试工具里的 `RLIMIT_AS` 与 RSS 看门狗，
> 那是**判据**不是**产品能力**）。所以 M7 的验收项"外部样例脚本在四件隔离下
> 跑通"**尚未达成**，风险登记册那条也不能勾掉。
>
> 说错的原因值得记：我把"追加项 ①②③ 做完了"顺手读成了"四件隔离做完了"，
> 而这两句话中间隔着 ADR-0008 档位节的第 2 条与第 4 条——**追加项是 ①②③，
> 硬隔离是四件，两套编号不是一回事**。以后引用"第 N 件"要指着哪张表说。
>
> 底座（debug 计数钩子）M6 就位在，缺的是策略：超限之后 Raise 落在哪、`<close>`
> 谁关、引擎状态谁收拾、预算按帧怎么 replenish。四个决定都不是显然的，每个都有
> 具体的逃逸形状逼出来：
>
> 1. **不挂在计数钩子上**。钩子是 Lua 可见的——`debug.sethook(f,"c",N)` 会重置
>    `hookcount`，一份能碰 debug 库的脚本就能清掉自己的配额。预算与钩子**共用
>    同一个逐指令入口**（`hook::trace_exec`，本 VM 唯一的每指令停点），字段完全
>    独立。判据：格子 ⑧。
> 2. **走普通错误展开，不走 `raw_unwind`**，这样 `<close>` 照常跑。代价是
>    "脚本接不住"不能靠展开方式实现，只能**在每一处投递点检查**。投递点有**三处**：
>    `pcall`、`coroutine.resume`、被 yield 打断过的 `xpcall` 续延。三条各自独立，
>    漏一条只有对应那格会响（实测：摘 pcall 那处，resume 那格照样绿）。
>    为什么必须拦：`pcall` 吞掉之后脚本继续跑，而清理预算已重新充满 ⇒ 它可以
>    反复这样活着。**一条能被接住的资源上限等于没有上限。**
> 3. **清理也要计费**。第一次耗尽抛普通错误并**再给一份等额的**预算（不是常量，
>    锚在本题的预算上——AGENTS §4"锚在常量上的判据一定会失效"）；清理自己也烧完
>    就放弃剩下的 finalizer 硬展开（`DeoptReason::BudgetAbort`），并在
>    `Outcome::finalizers_ran = false` 里明说。反面写法"展开期停止计数"看着更
>    安全，实际是把 `__close` 变成免费指令——`__close = function () while true
>    do end end` 就挂在清理里，**要防的挂死换了个地方发生**。
> 4. **报错路径不跑 msgh**（与 OOM 同族，但理由是逃逸不是递归）：msgh 是脚本给的
>    函数，配额之外跑它就是再送一段可无限的指令。判据：格子 ⑫。
>
> **零成本是测出来的，不是推的**：没开预算时逐指令路径一个字节都不多读（预算
> 复用 `ci.trap` 闸门）。A/B 交替五轮，改动前均值 0.5302s、改动后 0.5304s，
> 测不出差别。——第一版我**单跑**三次得到 0.574~0.612，看着像"贵了 12%"，差点
> 据此去改设计；那是刚跑完构建的机器噪声。**单跑的数字不能判性能，必须与被测
> 改动交替跑。** 这条方法值得记，因为它差点把一次正确的实现改成错误的设计。
>
> **两条自己抓自己的判据**：
> ① 格子 ③④ 第一版是**空的**。`budget_trip()` 会重新充满预算，所以 pcall 吞掉
> 之后脚本跑一阵还会再撞、最后照样 `over_budget=true` ⇒ 只判 `over_budget`
> **两侧都绿**。真正分得开的是 `finalizers_ran`（第一次就穿出去 vs 清理烧完）
> 与"控制流有没有越过那个 pcall"（用宿主 extern 数次数）。
> ② 格子 ① 的下界我按"100 次循环 × 每次若干条"推成 300，实测 **206** 当场判红。
> 又一次 §8"期望值必须量，不能推"。现在钉 50..100000 并写下实测值。
> 加这个量级判据的理由很硬：**"预算没生效"在输出上与"预算很大"完全一样**，
> 只判"有没有超限"永远分不开这两者。
>
> **顺手挖出一条既有 bug**：`State::run` 失败路径不收回栈顶（`try_call` 把错误
> 对象留在 `top = func+1` 交给调用方，宿主读走 message 之后没人管那格）。后果
> 不是崩：错误串**一直被当根**，而 `idle()` 从此失真——错误之后与成功之后不同形，
> 而"每帧进一次脚本"的引擎恰恰靠这个断言决定能不能关状态、换脚本。是**对照格 ⓪**
> （"普通错误也不许漏栈槽"）把它逼出来的，**不是预算本身**。又一例：给新机制
> 写对照格，会顺带把旧机制的洞照出来。
>
> **判据成本也要算**：`expect` 原来只累加失败数继续往下走，于是格子 ① 已经报红
> 之后仍会撞进后面**故意跑不完**的死循环，被 30s 超时收掉——"便宜且精确的红"
> 被换成"昂贵且含糊的 124"。改成失败即退出：两条变异 44.5s/124 → 12.4s/1。
> **但 `budget-cleanup-uncounted` 仍然挂死（46s/124），这是诚实的**：它前面每格
> 都过，只有 ⑥ 能抓，而 ⑥ 的表现就是跑不完。第一版注释我写成"那两条变异降到
> 14s"，是把三条当两条数了——**改动的效果要逐条量，不能按"这一族"报**。
>
> 现在的账：变异 **278 条**（+9），`./test.sh negctl` 全绿 **~745s**（插桩档 77s +
> 源码档 323s + 生成器 206s），`full` 全绿。budget 族 14 格在 `ffi_host` 里
> （宿主侧，因为预算是宿主给的，脚本没有 API 能碰它）。
>
> **同批处置的一次插桩档抖动**：`test.sh negctl` 报"1 个探针在干净构建上就失败"
> （`vm_tests-gen`，内容只有 `367/368`），单独跑那份插桩构建三次 **368/368 全过**，
> 五个分片只有第 5 片响。**没有据此下"探针坏了"或"机器太忙"的结论**——两个都
> 解释不了"叫不出那条用例的名字"。改成让工具自己抓得住：预检失败**立刻复跑**
> （首跑失败、复跑通过 ⇒ 明写"不可复现"且**不**说"先修探针"，因为那是两种病），
> 并把诊断从 140 字符放开到 4000 字节。两条分支都用临时注入验过再还原。
> 复跑只在失败时发生，happy path 零成本。

> **M7 切片 16：逐库可裁剪的 `open()`（2026-11-02）**
>
> "外部用户脚本档"能不能存在的**前提**。原来 `libs::open(vm)` 无条件开十个库，
> 所谓"档位"只活在文档里——这正是 ADR-0008 档位节第 2 条那句"`open()` 必须是
> 逐库可裁剪的接口"要防的状态。
>
> 形状是 `Lib` 位掩码 + `open(vm, which)`。**为什么不是 `enum class Tier`**：
> ADR 的原话是"档位差异只体现在开了哪些库，不体现为两台 VM"，所以档位应该是
> 两个**命名常量**而不是一个枚举——枚举的代价是"改档要改 VM 侧的表"，而宿主
> 迟早会想"全开但不要 io"（引擎内跑只读配置）或"外部档 + debug"（开发期）。
>
> `Lib::External = Base | Table | String | Math | Utf8`，去掉的四样各有具体理由：
> io 读写宿主文件系统；os 起子进程、读时钟；debug 能读**别的**脚本的栈与上值、
> 还能改钩子（那正是指令预算不能挂在钩子上的原因）；package 能加载任意模块。
> **`require` 由 package 提供，所以它跟着一起消失**——这一条单独钉：它是"删了
> package 表但留下 require"这类半吊子实现唯一的漏点，而 require 能把整个白名单
> 绕过去。
>
> **M7 验收项的那一半达成了**：`tests/m7/contract_sample.lua` 现在在外部档下
> 跑通（`tests/m7/external_acceptance.sh`，quick 与 full 两档都跑，两个构建都跑）。
> 另一半（宿主可设的内存上限）仍然没有——所以验收项整体**未达成**，见下面的账。
>
> **三件事是我写错、被实测打回来的**：
> ① **"两台 State 并存是支持的"——错。** 第一版在同一个进程里再装一台
>    `State(Lib::External)`，`ffi_host` 立刻报
>    `bad argument #1 to 'find' (string expected, got function)`。根因是
>    `state::current_vm` 是 `inline thread_local VM*`（`Collector::error_fn` 的
>    签名只有 `Collector&`，靠它找回 VM）⇒ **一个线程只认一台活跃 VM**，构造
>    第二台把第一台的指针顶掉。**2026-11-08 已修**：Collector 带 `ctx()`，
>    error/roots/终结器/紧急抬根都从它拿 VM；同线程多台 State 已进闸
>    （`multivm_host` + `vm-ctx-not-set`）。
>    报错离原因极远（是 `string.find` 的参数类型错），所以这条值得写进台账。
> ② **判据挂在了没人跑的地方。** 第一版把外部档判据挂在 `--libs=external` 上，
>    而探针跑的是无参 `ffi_host` ⇒ 那格**没有任何网会跑**（AGENTS §2 的原话：
>    新增一张网而没人跑它，与那张网不存在，在输出上一模一样）。给 `exe` 探针
>    加了 `args`，新增 `ffi-host-external`。
> ③ **两半判据缺一不可。** 只验"禁止的不在"，一个"什么都没开"的空 VM 也全绿；
>    只验"允许的在"，一个"全开"的 VM 也全绿。所以两条变异各打一半：
>    `libs-mask-ignored`（忽略掩码，四处逃逸口全回来）与
>    `libs-external-overpruned`（白名单少一个库，"够用"那半先红）。
>
> **同批发现 `/tmp` 的参考资产被清了**（`/tmp/opencode/lua551` 整个不见，那个
> 目录里现在是另一个项目的文件）。按 AGENTS §3 重建：`build_ref.sh` **+
> `fetch_tests.sh`**，两步都要（第一步之后 `refdbg` 才产出，因为它要
> `ltests/ltests.c`）。不是代码问题，但会让 `negctl --static` 在"参考侧跑不起来"
> 上一头雾水——那一步抛的是 `FileNotFoundError`，而 `--static` 本不该需要参考
> 二进制（它只需要锚点）。这条是工具的小瑕疵，记下来，不修。
>
> 现在的账：变异 **280 条**（+2），三档全绿。

> **M7 切片 17：堆上限的宿主入口（2026-11-03）**
>
> 四件硬隔离的最后一件，也是 M7 验收项缺的那一块。在此之前"内存上限"只活在
> 测试工具里（`memcap.py` 用 `RLIMIT_AS`）——**那是判据不是产品能力**：宿主
> 拿不到它，就没法给外部脚本一个配额。这句话是核对代码之后才写下的，切片 15
> 的账里我一度以为它已经"有了"。
>
> 形状是 `Collector::set_mem_limit(n)` + `embed::State::set_memory_limit(n)`，
> 0 = 不设限。语义照参考的"用户分配器返回 NULL"：超限按**分配失败**处理，于是
> `reallocate` 里那条既有的"紧急全量 GC → 重试一次 → 仍不行才 not enough
> memory"原样生效。**不新开第二条 OOM 通路**——两条早晚会有一条少做一步
> （少记账、少抬根）。
>
> 三个不显然的决定：
> ① **判据是增量不是总量**：只拦增长，释放与等长重分配永远放行。否则超限之后
>    连"把内存还回去"都做不到，OOM 变成不可恢复的死结。
> ② **OOM 可以被 `pcall` 接住**（参考同形），与指令预算**刻意不同**。预算接住 =
>    永久挂死（所以做成接不住）；内存接住只是"每次分配都失败"，内存本身仍有界。
>    把 CPU 也管住的是预算那一件，**两件互补而不是重复**。判据是格子 ⑤。
> ③ **上限值不写死**：验收时先无帽跑一遍量出真实用量 `used` 与指令数 `ins`，
>    再设 `2×used` / `2×ins` 跑第二遍。写死在这件事上尤其站不住——脚本会长、
>    库会长、基线会涨，而**一个宽到测不出东西的帽与一个没有帽在输出上完全一样**
>    （AGENTS §4 记过三次腐化）。
>
> **M7 验收项达成**：`contract_sample.lua` 在**四件同时在场**下跑通——白名单库
> （切片 16）+ 严格全局 + 帽 83872B（实测用量 41936B）+ 预算 458 条指令
> （实测 229 条）。`tests/m7/external_acceptance.sh` 的内容自动跟着升级。
>
> **三个自己抓自己的现场**：
> ① **成功路径也在漏栈**。写格子 ③ 时发现 `idle().top` 从 0 变成 2：`State::run`
>    用 `kMultRet` 调 `try_call` ⇒ **脚本的返回值留在栈上**，而宿主只拿得到
>    `Outcome`（没有值的通道）⇒ 那些值谁也读不到，却一直是 GC 的根。与切片 15
>    修的错误槽是同一族（"宿主读不到的东西留在栈上"）。
> ② **加载期 OOM 穿到宿主**。`load::load_main` 原来在 try **外面**，帽设得比当前
>    用量低时第一个分配就失败 ⇒ `terminate called after throwing 'lua::Raise'`。
>    正是 ADR-0015 决策 11 明令禁止的形状。挪进 try，并顺带接住 `std::bad_alloc`
>    （parser/arena 走 host 分配器，不归 Collector 管）。
> ③ **格子 ⑥ 的帽按基线比例铺是错的**。基线 60KB 而这份脚本要 320KB，六档
>    `base + base/div` 全太紧，一个 retry 都观察不到。改成**二分出最小可跑帽
>    再密扫**（与 memcap.py 同一套办法）——实测最小可跑帽 1100011B，就在那一档
>    观察到重试。**"按基线比例铺梯子"这个想法在 CPU/内存/并发三处都被证伪过了，
>    这次是第四处。**
>
> 现在的账：变异 **283 条**（+3），三档全绿。

> **M7 CLI 收尾①：REPL（2026-11-03）**
>
> 之前 `-i` 只打一句 "interactive mode is not implemented"。现在是真的 REPL，
> 参考 `lua.c` 的四件都照了：`return <行>;` 试表达式、`<eof>` 结尾判续行、
> `l_print` 打结果、`_PROMPT`/`_PROMPT2` 可覆盖。
>
> **一个必须做的决定：REPL 一律按非严格档载入**（脚本档默认仍严格，ADR-0011
> 不动）。严格模式的约定是**逐 chunk** 生效，而 REPL 一行一个 chunk ⇒ 严格档下
> `x = 1` 之后 `print(x)` 都过不去，每行都要重新 `global` 一遍。那不是一种模式，
> 那是惩罚。参考 Lua 的 REPL 压根没有严格档，兼容档是它最接近的对应物。
>
> 四件事看着小、缺了就用不了：
> ① **`1+1` 要打 2**——少了 `return <行>;` 那一步它在提示符下是语法错误，而这
>    正是 REPL 与脚本最不一样的地方；
> ② **多行输入**（`function`/跨行表在交互时是常态，不是边角）；
> ③ **打印不走全局 `print`/`tostring`**（用 `libs::tostring`，lauxlib 语义），
>    否则脚本里 `print = function() end` 就把 REPL 的输出关了；
> ④ **非 tty 一个提示符都不打**——提示符是 REPL 唯一多出来的输出，管道跑时会
>    把输出污染成没法比对的东西。这也正是本刀能被精确断言的原因：非 tty 下
>    "一串输入 → 一串输出"是纯函数。
>
> 判据 `tools/replcheck.py`：13 个用例**逐行精确比对**（不是 grep 子串——REPL
> 最典型的坏法就是**多打**东西，比如提示符漏进管道、横幅打两遍），外加 4 格
> 自检。四条变异各打一个独立半边：表达式糖 / 续行 / 打印 / 严格档。
>
> **两处自己抓自己的**：① 工具第一版把 `-i` 写在 `run()` 里而 CASES 又各带一份，
> 于是实际跑的是 `luacpp` + stdin（当文件跑）而不是 REPL，12 个用例全红，而
> **红的原因与 REPL 无关**；② asan 档的 `luacpp` 是旧的（不认识 `-i`），预检当场
> 报"2 个探针在干净构建上稳定失败"——上一刀把预检改成"失败打全量输出"，这次
> 诊断只花了一眼（上次同样签名只能看到 140 字符，查不出是哪条用例）。
>
> **明说的缺口**：tty 分支（提示符、`_PROMPT`）不在判据射程内——它需要 pty，
> 而 pty 的时序会让判据变成"有时候过"。SIGINT 也没做，现在 Ctrl-C 直接结束
> 进程，下一步做。
>
> 现在的账：变异 **287 条**（+4），三档全绿。

> **M7 CLI 收尾②：SIGINT（2026-11-03）**
>
> REPL 做完之后 Ctrl-C 还会直接结束进程，手用必然撞到。
>
> **设计上比参考更安全的一处**：参考的 `laction` 在信号处理器里 arm 一个计数
> 钩子（`lua_sethook` → `settraps` 遍历 CallInfo 链），而链是 `std::deque`——
> 处理器撞上 `push_back` 的中间态就是 UB。本侧把"要中断"降成一个
> `std::atomic<bool>`，处理器里**只有一次原子写 + 一次 sigaction**，逐指令路径
> 自己读它。`static_assert(is_always_lock_free)` 钉死——非 lock-free 的 atomic
> 会在处理器里取锁，那是死锁的直接来源。
>
> **为什么那个读必须常开、而且必须便宜**：先量了两个备选——全程挂 trap（让
> `trace_exec` 每指令跑一次）0.547s → 0.637s，**贵 16%**；而一个 relaxed 原子读
> + 一个几乎不可能跳的分支是 **0.520/0.529/0.524/0.528（基线 0.524–0.551，
> 测不出差别）**。所以常开，不让所有人替"只有 Ctrl-C 才会变真"的东西付 16%。
>
> 四条语义，各有判据：① 中断是普通错误、**能被 `pcall` 接住**（参考同规）；
> ② **第二次 Ctrl-C 直接结束进程**（处理器换成 `SIG_DFL`）——这是给"被 pcall
> 吞掉的死循环"留的后门，没有它 `while true do pcall(f) end` 就再也停不下来；
> ③ **提示符处按 Ctrl-C 只丢半行**，这要求 `install_sigint` 不带 `SA_RESTART`，
> 而 `fgetc` 一被打断就返回 EOF 并置 `EINTR` ⇒ `read_line` **必须把 EINTR 与
> 真 EOF 分开**，否则按一下 Ctrl-C 就把 REPL 关了；④ REPL 每次中断之后重新装回
> 处理器（否则 ② 会咬到自己）。
>
> 判据 `tools/sigintcheck.py`：三格，每格都先确认"**发信号之前进程真的在跑**"
> （跑循环的靠它在 stdout 打的那行 `started` 定位）——少了这条，测试就退化成
> "发了信号，然后断言某件事"，而那件事可能本来就会发生。空闲那格的主判据是
> "进程还活着"而不是"下一条命令打出 2"：后者有时序（信号可能在进阻塞读之前就
> 到），会被误判成失败。
>
> **同批修掉一条只在并发下出现的假失败**（这条比 SIGINT 更值得记，因为它坑了
> 我两轮）：`test.sh negctl` 的源码档间歇报"1 个探针在干净构建上稳定失败"，
> **永远是 `vm_tests`、永远 367/368、单独复跑必过**。前两次我都归因成"机器太忙"
> ——都没有证据，也都没解释"为什么总是同一份、同一个数"。根因是
> `vm_test.cpp` 的 `fx()` 把 loadfile 语料写到**固定路径**
> `/tmp/opencode/vmw3_<name>`，而五个分片同时跑这份测试，`fopen(...,"wb")` 是
> truncate ⇒ 另一个进程读到半截文件，`V134g loadfile` 失败。
> **先复现再改**：把路径改回固定值，5 路并发 20 轮 ⇒ 第 16 轮命中、红的正是
> V134g；改成进程号前缀之后 5 路并发 **200 次运行 0 命中**。
> 方法论：**症状的形状比"机器忙不忙"有用得多**——"只在并发时、总是同一份、
> 复跑就过"指向**进程间共享状态**，而"机器太忙"解释不了"总是同一份"。

> **三条流程级教训（都花了时间，都机制化了）**：
> ① **"通过"必须是可失败的**。第一轮差分报"6 个文件通过"，实测其中 5 个是
> **0 字节对 0 字节**：`api.lua`/`code.lua`/`memerr.lua` 开头就
> `if not T then return end`（ltests 门后，两侧一起跳过），`big`/`bwcoercion`
> 被 `_soft` 挡掉。现在 `m8diff.py` 把"参考侧输出 < 32 字节"判成 **VACUOUS**，
> 不算通过（AGENTS §1.3 的又一种形态：不是断言写错，是**语料压根没跑**）。
> ② **债-7 的前提是错的，当场订正**：登记说"缺 ltests.c 的测试版解释器 ⇒ 官方
> 分母只有 30/34"。实测真正缺的是 **`LUA_PATH`**：`tracegc` 不是 C 模块，是
> 测试目录里的 `tracegc.lua`（纯 Lua，用 `require"debug"`）。设了 path 之后
> 参考侧 **34 个文件全部可跑**（`cstack`/`locals`/`bitwise` 都过）。refdbg 仍然
> 建了（它能量化 `T` 门后的 459 处调用，官方 17 个文件用到），但它**不是**分母
> 的瓶颈。教训与前几批同族：**"缺什么"要跑一遍才知道，读文档+推理会错**。
> ③ **手工跑官方套件必须带 RLIMIT_AS**（这条 triage.py 早就写了，我在 triage
> 之外手写循环时绕过了它，一个进程吃到 24GB）。机理：`heavy.lua:173` 无条件调
> `toomanyidx()`，里面是 `for i = 1, math.huge do a[i] = i end` —— 它**要求**分配
> 失败才算通过；没有地址空间上限时"失败"由内核 OOM killer 决定，测试就变成事故。
> 实测撞 8GB 帽仍不满足。已把测量固化成 `tools/m8/mempeak.py`（默认 2GB 帽）。
>
> **span 精确性：新判据当场抓到三条老缺陷**（都在前端，八网+差分网此前全绿）：
> ① `Token` 只有首偏移，`Span.end` 取的是**下一个 token 的首字符** ⇒ 每个节点的
> span 都把后面的空白/注释算进来；② `fieldsel`（`A.b` 的键）在消费名字**之后**才
> 捕获起点 ⇒ 空区间，官方套件里 3184 处；③ 表达式 `function() end` 的 FuncE 起点
> 落在 `(`、`local function f() end` 的语句起点落在 `f` ⇒ 片段解析不回去。
> 判据是 `spanselftest.py`：对**每个节点**要求"span 恰好覆盖一个可重解析的同形
> 语法单元"（上下文清单见 `astdump.cpp` 的 `probe_ok`）。现在 33 个官方文件
> **83376 个节点，0 处不精确**（另 2 个首行 `#` 的文件按设计排除：跳 shebang 会
> 让 span 相对文件字节整体偏移一格，而转换器是拿 span 改文件的）。
>
> **转换器的一条算法结论**（值得记，因为它否掉一种"看起来对"的写法）：
> 表索引出现在位置上下文里 ⇒ **只平移键，不平移取出来的值**。`t[k]` 的值是程序
> 自己存的：存的是 find/match 的位置时本侧库已经返回 0-based，再减一就偏两格
> （实测 pm.lua:117 `string.sub(s, t[1], t[#t] - 1)`）。"值也需要减一"的情形
> （存的是计数）静态分不出来，交给差分当预言机。同类被否掉的还有：字符串字面量
> 不是位置（`select('#',…)` 走计数分支）、`nil`/`true`/表/函数不是键、形参的形状
> 要看**调用点**（`a.b.c:f2('k',12)` 的 x 是串；方法调用的接收者不对应形参，
> `FuncBody::params` 里没有 self，实测）。

> **M7 切片 14：注册表 dump + 离线调用点校验器（2026-11-02）**
>
> ADR-0008 那句"宿主注册表是契约的唯一真相源"，此前只是**说**：没有任何东西
> 能读它。这一刀把它变成一条数据流——注册表现场生成 JSON（`VM::contract_json`）
> → 仓库外的 Python 工具读它（`tools/fficontract.py`）→ 用**我们自己的解析器**
> （`build/astdump`）扫脚本调用点。清单与报错消息**同源**（类型标签都走
> `extern_type_name`），所以"清单里写的"与"报错里说的"不可能各说一套；哪天
> 名字退化成兜底的 `"extern"`，两边一起变差，而校验器专门有一格钉它。
>
> **三条实测，都是"我以为对"被跑打回来的**：
> ① `Label<Borrowed<T>>` 第一版写 `registered_id<T>`，启动期 abort
> "类型未注册（typeid=9Transform）"——`Borrowable<T>` 把类型绑在
> `typeid(Borrowed<T>)` 上，只可借用的类型在表里**根本没有** `typeid(Transform)`
> 这一项。推理告诉我"借用就是 T 的引用"，注册表告诉我不是。
> ② 清单里的 `size` 对标量与"只可借用"的类型是 **0**，含义是"没记"不是
> "零字节对象"（`register_extern_type` 只有 `Aggregate<T>` 传 `sizeof`）。
> 读清单的人在仓库外，这种"同一个数两种含义"必须写进注释，否则它一定会被
> 当成尺寸用。
> ③ 校验器第一版在真实语料上直接崩：`bin.c` 是**数组**（两个操作数）、
> `if.cl` 是 `[[条件,块]…]`、`table.r` 是 `[[键,值]…]`。我按"每个 kind 各写
> 一遍下钻"来写，写漏一个就是"那一片调用点静默看不见"。现在 `walk` 在入口
> 统一展开数组与字典——**漏一个 kind 的代价从"静默少看"变成"不可能少看"**。
>
> **两个"零"改成判红，是这次最值钱的机制化**：清单 0 个 extern（`record_contract`
> 被摘掉的形状）、命中 0 个调用点（清单改名 / AST 换格式 / 语料被清空，三种失效
> 长同一个样），在旧写法下都会一路走到"✓ 没有静态可判的错"。**一条什么都没匹配
> 上的校验器和一条没写的校验器，输出完全一样**（AGENTS §1.3 的又一形态）。
> 工具自己的十格里有三格是**反失明**判据：N7"解析器加了节点类型而这里没跟上要
> 响"（做法：临时把 `paren` 从 KNOWN 摘掉，跑一份含括号的脚本，必须报）、
> N8"**那份**真实样例脚本确实在被检查"（35 个调用点，不是恰好 0 个）、
> N9"借用与按值在清单里可区分"（那个尾随 `&` 的唯一判据——没有它，`&` 就是
> 没有可观察行为的装饰，按本仓规矩不留）。
>
> **`kind = "tool"` 探针是 negctl 长出的新探针类型**：这条机制的产物不是运行期
> 行为，而是"跑之前能不能发现契约破了"，没有 Lua 语料可写。它带来两个坑，
> 都是"两处各写一份同一件事"的老病：
> ① 工具自己读 `LUACPP_BUILD` 找可执行文件，默认 `build`；我只在**变异循环**里
> 把它指到 `build-asan`，**预检**那条没指 ⇒ 五个分片树里没有 `build/`，两条探针
> 在"干净构建"上就响。**预检验证的二进制与变异循环跑的不是同一个，预检就等于
> 没验。** 现在 `probe_env(name)` 是唯一出处（net 类原本也抄了一份，一并收）。
> ② tool 探针的 `cmd[0]` 是 `python3`，`targets_for` 从命令推不出真正要跑什么
> ⇒ 显式声明 `targets = ["ffi_host","astdump"]`，没声明就**回落全量构建**
> （猜错 = 跑旧二进制 = 把"没抓到"写成结论），且预检核这些目标在 `PROBE_TARGETS` 里。
>
> **一条锚点写错的变异，红得毫无道理**：`contract-label-drops-borrow-mark` 把
> `... ) + "&";` 换成 `... );`，少闭一个 `std::string(` 的括号 ⇒ 变异编不过，
> 被判"未跑成（构建失败）"。这是**正确的**判定（一条没产出可运行程序的变异是
> 假对照，判红），但红的理由是锚点写错，不是机制被摘。修法不是"跑一遍让它过"，
> 而是**施加之前先自证**：把变异后的文本在内存里拼出来打印所在函数体，数一眼
> 括号。这与 §5"改坏之后必须先自证真的坏了"是同一条，只是方向反过来——
> **那次是"改坏了却没改"，这次是"想改好却改坏了"**，两者都该在施加前看见。
>
> 现在的账：变异 **269 条**（+3），`./test.sh negctl` 全绿 **~648s**（插桩档 79s +
> 源码档 270s + 生成器 187s + 两次收尾重建 54s），`full` 全绿（含新增的
> `fficontract[build]` / `fficontract[build-asan]` 两档与 `ffi_host[sample]`）。
> `--run` 那一步**必须 grep `contract_sample ok`**：只判退出码的话，"打开文件但
> 不执行"也是 0。

> **性能第一夜：4.88x → 3.0x，一条语义偏差，三条被实测否掉的假设（2026-11-03）**
>
> 目标线是 PLAN §0 那句"解释器不慢于官方 Lua 20% 以上"。开工前先立一句实话：
> **本侧当时是 4.94x（几何均值），不是 1.2x**——差的是数量级，不是抠细节能补的。
> 这一夜做到 **3.03x**。口径是**同一轮里交替跑同一份语料**（5 轮取 min，
> 基线 = `d040248` 的无 LTO 构建，现 = `a6f0efd`）：
>
> | | 总比值 | 几何均值 |
> |---|---|---|
> | 起点（无 LTO） | 6.32x | 4.94x |
> | 现在 | **3.56x** | **3.03x** |
>
> 19 格里 18 格变好（唯一变差的 `pattern` 是 5ms 的短格子，噪声）。
> 最差的三格现在是 `coroutine` 7.2x、`pcall` 5.5x、`field`/`meta` 4.6-4.9x；
> 最好的已经贴住参考：`concat` 1.3x、`format` 1.5x、`startup` 0.7x。
> **更重要的是把剩下的差距拆成了四条有编号、有实测成本的债**（P1b/P2 要架构
> 决策，P4 只要称量），
> 而不是一团"VM 慢"。
>
> ### 一、测量台（`tools/perf/`，**不进 test.sh**，与 ffi_bench 同一档）
>
> 三个工具，各治一种"量出来的数不可信"：
>
> * `gen_bench.py` + `run_bench.py`：19 格混合负载，两侧**同一份源码只差基常量 B**。
>   **不用 `dialect_trans.py`**——它是 M8 的验收预言机、带人工分支表，拿它当基准工具
>   会把"VM 慢"和"转换器歪"混成一个数。当场就抓到两处：`sort.lua` 转换失败被**静默
>   丢掉**，`pattern.lua` 两侧输出不同（`2304000` vs `2280000`，字符串位置平移没转全）。
>   语料自己也不干净：`t[i + 0]` 在本侧被常量折叠掉一次加法、参考侧 `t[i + 1]` 折不掉
>   ⇒ 参考多做功、比值偏乐观。
> * `instr_audit.py`：两侧同一形状用计数钩子数 **VM 指令条数**，逐格必须相等。
>   **它是这一夜唯一抓到真 bug 的判据**（见下）。
> * `prof.cpp` + `symbolize.py`：这台机器**没有 perf 二进制**，所以自带 1kHz
>   `ITIMER_PROF` 采样 + `addr2line` 离线符号化。两个自己的坑记在
>   `tools/perf/README.md`：必须 `-no-pie`；`it_value.tv_usec` 写 `1000000` 会被
>   `setitimer` 判 `EINVAL`，而旧代码不看返回值 ⇒ **静默 0 样本**，看着像"程序太快
>   采不到"。第一版还把"按函数"取成内联链最内层，于是热点全记在
>   `std::vector::operator[]` 头上，看不见真正该改的调用方。
> * `micro_ops.py`：每格只做一个操作，报 ns/op。**混合负载会藏人**——`co_create`
>   单独量是 20x，摊进整段程序只剩 1.2x。
>
> ### 二、根因不是"VM 写得烂"，是 modules 把内联拿走了
>
> 反汇编一眼看穿：`VM::s(int)`、`VM::cis()`、`VM::top()`、`VM::pending()`、
> `Collector::stress()/inv_check_on()/stopped()` 这些**一行 getter**，跨模块
> （lua.state / lua.gc → lua.vm）调用时 clang **不内联**（`nm` 里是 `T` 不是 `W`）。
> `execute` 循环头 0x4079a8 起就是 `call cis()` → `call stress()` →
> `call inv_check_on()` → `call pending()` → `call cis()`：**每条 VM 指令 5-6 次真调用**。
> C++20 modules 不把函数体序列化进 BMI 供消费者内联，而本项目的热路径**全部**由
> 跨模块小 getter 拼成——ADR-0013 的接口/实现分离同向加重它。
>
> ⇒ **ThinLTO 是默认项，不是可选优化**：在同一份代码上只翻这一个开关，几何均值
> **5.10x → 2.96x**（合计 6.64x → 3.56x，**1.72 倍**，单项最大的账），干净构建
> 10.0s → 10.8s；代价是 negctl 源码档 345s → ~550s（每条变异一次 LTO 链接）。
> `-DLUACPP_LTO=OFF` 只留一个正当用途：怀疑 LTO 自己误编译要 A/B。
>
> ### 三、`instr_audit` 抓到一条语义偏差：EXTRAARG 被当成指令执行
>
> `OP_NEWTABLE` 以前只在 `k` 置位时跳 EXTRAARG。但 `luaK_settablesize` 是**无条件**
> 写 `*(inst+1) = EXTRAARG` 的（`k` 只表示"高位非零"），参考 lvm.c:1425 的 `pc++`
> 也在 `if (TESTARG_k)` **外面**——参考里 `vmcase(OP_EXTRAARG)` 是 `lua_assert(0)`，
> 即"永不被分发"。本侧 k=0 时把它取指分发，落到那个注释写着"永不执行"的空 case。
> 后果不止白跑一次分发：**计数钩子多数一条指令**，`local t = {1,2,3}` 两侧指令数
> 差 1/11，audit 当场报 newtable 格 **+9.08%**；修完 **+0.00%**。
> 对照：**SETLIST 的 EXTRAARG 是条件发射**（lcode.c:1903 的 else 分支），那边按 k
> 跳是对的——**两条不许一起改**。
>
> 顺带三条 CLI 现账（**都未修**，每条都会改可观测行为，等用户定）：
> ① `luacpp --compile -l f.lua` 自打 "unknown option"（`--compile` 没被
> `compile_main` 消费）；② `luacpp -ll f.lua` 对 `print(1)` 报
> `variable 'print' not declared`——**编译模式没有 VM，免声明名单是空的**，
> 于是 `-ll` 在默认严格档下跑不了任何真实程序（codediff/dumpdiff 都带
> `--lua55-compat` 才没暴露）；③ **`./build.sh` 在 master 上退出码 1**：它的冒烟行
> `luacpp --lua55-compat -p smoke.lua` 走的是**运行**模式，而 `main` 的编译模式
> 判定只认 `-ll`/`-o`/`--compile`，`-p` 落进 `collectargs` 被判 unrecognized。
> 根因是 M4b 之后 `-p` 变成了"只有 luac 侧才有"的旗标，判定表没跟着加。
> ⇒ 一个**文档里的入口**坏了而没人发现，正因为 `test.sh` 不调它（AGENTS 说
> "测试只有一个入口"，这条是对的副作用）。要么把 `-p` 加进 `has_compile_flag`，
> 要么把冒烟改成 `-ll`。
>
> ### 四、取指路径的依赖链（合计 3.90x → 3.62x）
>
> * `CallInfo` 缓存 `code`/`k` 两个派生指针：`ci.p->src->code[k]` 是 p→src→
>   vector.data **三次依赖加载**，而它在每一条指令的路上。只有两处写 `ci.p`。
> * `CallStack` 包装 `std::deque<CallInfo>` 并缓存"深度 + 栈顶帧"。理由在反汇编里：
>   libstdc++ 的 `deque::size()` 编出来是 **20 条指令含两次 64 位乘法**（除以节点
>   步长的魔数 `0x8e38e38e38e38e39`）。包装类把底层 deque 藏成私有 ⇒ **缓存过期这种
>   写法编不过**（AGENTS §5：判据机制化，不靠人记得）。
> * `step` 头的 `Closure* cl = cl_value(&vm.s(ci.func))` 挪进 lambda：全部分发只有
>   3 个 case 要它，以前 MOVE/LOADI 也付。
> * `CallInfo` 字段按冷热重排（热区 42 字节进第一个缓存行）。
> * `precall` 就地构造 CallInfo（原来每次调用搬 136 字节）。**顺序是承重的**：
>   补 nil 实参的 `vm.ensure` 会报栈溢出，那时本帧还不许上栈。
>
> **协程创建单独拎出来：20x → 9.2x。** `Thread::stack` 初值 256 槽，参考也是 256 槽
> 但它的 `TValue` 是 16B ⇒ 4KB；本方言 `Value` 是 **32B**（ADR-0008）⇒ **8KB 现
> alloc 现清零**。开销随初值线性（256→139ms、128→96、64→69、32→58，6 万次创建），
> 而"创建 + 跑一轮"的格子测不出 32 与 256 的差别 ⇒ 初值改 32。另：
> `Thread::unwind_tail` 是 `std::deque`，**一构造就抢节点 + map**，而它只有协程
> 错死才用得到 ⇒ 换 `std::vector`（上限 32 项，`pop_front` 用 `erase(begin())` 的
> O(32) 挪动换掉常驻分配：错误路径慢一点没关系，创建路径是热的）。
> **栈占多少字节不是可观测面**（AGENTS §7 已登记 `collectgarbage("count")` 绝对值
> 不可对拍；栈深度阈值锚在 `kMaxStack`，与初值无关）。
>
> ### 五、三条被实测否掉的假设（这三条最省将来的时间）
>
> 1. **构建参数在 ThinLTO 之后榨干了。** `-mtune=native`、`-march=native`、
>    **PGO**（`-fprofile-generate` 跑完 19 格再 `-fprofile-use`）同一轮 A/B 交替测：
>    几何均值 4.11 / 4.15 / 4.13x——**全在噪声内**。别再试。
> 2. **"循环头那堆检查是瓶颈"是错的。** 做了一次性实验：把 `execute` 换成只留
>    `is_c` + 取指分发的骨架，结果**慢 30%**（`step` 的内联形态跟着变了）。
>    于是**没有做**"把 GC/中断/pending/close/yield 全折成一个 trap 位"的改造——
>    那是这一夜风险最高的一类改动（漏置一位 = 某条机制静默失效），而实测收益为零。
> 3. **算术 fast path 让 `int_arith_rt` 从 profile 里彻底消失，但墙钟没动。**
>    那个 14 路 `switch (op)` 大到内联器拒绝展开（开 LTO 后仍占 loop 格 24% 样本），
>    `int_arith_fast` 把它折叠掉了；可 `loop` 格被 `i % 7` 的 **idiv（~20+ 周期）**
>    盖住，调用成本本来就在延迟影子里。
>    ⇒ **"样本没了"不等于"时间没了"，这两件事要分别量。**
>
> 还有一条方法学上的自错：`array` 格一度读成"2.77x 退到 3.72x"，同一对二进制跑到
> 11 轮是"2.93x 改到 2.72x"——**4ms 的短格子噪声能到 30%，根本没退**。
> ⇒ 短于 ~20ms 的格子不许进结论（已写进 `tools/perf/README.md`）。
> 同理，`./test.sh negctl` 的源码档这一轮读成 573s（台账里是 345s），**是我自己在
> 它跑的时候开基准抢 CPU**——AGENTS"跑 negctl 期间不许碰工作树"背后还有一层：
> 也别抢它的机器。
>
> ### 六、剩下的差距已经拆成四条有编号的债（P1b/P2 要架构决策；P4 不要决策，
> 要的是逐项称量——它才是主矛盾，见下文 perf 一节）
>
> `micro_ops.py` 的 ns/op 表就是路线图（本侧/参考）：
>
> | 债 | 实测 | 根因 | 要谁的决策 |
> |---|---|---|---|
> | **债-P1 协程往返** | `coroutine.resume`+`yield` 一次往返 2880 → **844ns**（对参考 10.5x → **5.0x**） | yield 走 `Raise` C++ 异常。**第①条已做**（2026-11-04）：`execute` 改返回 `Expected<void>`，消掉"接住再重抛" | 剩 **P1b**：让 `c_yield` 根本不抛（要动 `call_fn` 边界 + 配负对照 ⇒ 先写 ADR） |
> | **债-P2 报错** | `error()` + pcall 接住 **8.0x**（3687ns vs 463ns） | 同一条根：参考 `luaD_throw` 是 longjmp（实测 ~490ns/次）。本侧错误只展开到 `execute` 的内层 try（转成数据后逐层弹帧），**帧数比 yield 少**，3.7µs 里还含错误消息构造 | 同上 |
> | **债-P3 `Value` 32 字节** | 把 stride 撑到 64B 的探针：**总账 +15%**（vararg +21%、array +38%、field +19%） | ADR-0008 的 16B 内联载荷。风险登记册那条"M5 基准对比 16B 原型；回滚条款：16B + slot-pair"**至今没执行** | 今晚把它的成本**量出来了**：线性外推 32→16 大约值 10-15%，**换不掉 3x**，而会砸掉 ADR-0008 的零拷贝验收（Vec3 往返零分配）。建议：**不执行回滚条款**，把这条从"未知大小的风险"改成"已知约 15%" |
> | **债-P4 循环头每轮检查** | 称量：本侧 **132.0** 条机器指令/字节码、参考 **29.0**，IPC 持平；5 个检查一起摘省 60 条（58%）。**第一刀已做**：折 `close_level`+`yield_pc` 两个相邻检查 ⇒ 骨架 **132→92**、几何均值 **3.23→2.54**、19/19 格变好 | 一条分支的代价不是那条分支，而是它封锁了周围的重排与寄存器分配（两个 `>=0` 判断本身值 6 条，摘掉值 47 条） | 剩：GC 三标志 + 中断（10 条，改成只在控制流转移处查，不新增置位点）、`pending`（11 条，要 14 处置位点，最贵的一类） |
>
> **协程为什么慢（2026-11-04 补，含一条自我订正）**
>
> 先记一条**我自己写错的解释**：这一节初稿把 P1 的成本归给"穿过 `execute`
> 这个巨型 landing-pad 区"。做了对照实验就否掉了——一个函数里放 1 个还是 8 个
> try 清理区，一次 throw+catch 是 **712.7ns vs 715.1ns**，**完全不动**。
>
> 真正的机制是**帧数**。用"每层两个待析构局部对象"的递归函数量成本随帧数的变化：
>
> | 穿过的 C++ 帧数 | 1 | 2 | 5 | 9 | 17 | 33 |
> |---|---|---|---|---|---|---|
> | 一次抛+接 (ns) | 677 | 948 | 1833 | 2998 | 5251 | 9601 |
>
> ⇒ **固定开销约 680ns，之后每层帧约 290-330ns**（libgcc 要按 DWARF 表逐帧解释）。
> 三条独立证据对上了：
> ① 从 **30 层 Lua 调用**深处抛，成本与浅处基本一样（4109 vs 3687ns）——因为
>    Lua→Lua 调用**不新增 C++ 帧**（`execute` 单循环压 `CallInfo`）；
> ② 让抛出点多穿一层 **C** 帧（`table.sort` 的比较器里 `error`），涨到 **5762ns**；
> ③ `co_resume` 的 2880ns ≈ 8 层帧的成本，而 yield 的路径是：`c_yield` 抛 →
>    `execute` 内层 try **接住** → `if (raw_unwind) throw;` **原样重抛** → 一路到
>    `resume_into` 的 catch。
>
> **成本模型（`tools/perf/catch_cost_probe.cpp` 实测，订正一处措辞）**：
>
> | 情形 | 实测 |
> |---|---|
> | 不抛异常，`try` 摆在那儿 | 11.2ns vs 10.6ns ⇒ **零成本**（差值是噪声） |
> | 抛一次，穿过 N 层**调用帧** | 1层 1158 / 9层 2964 / 17层 5302ns ⇒ 固定 ~1µs + **每层 ~260ns** |
> | 中途"接住再重抛" | 多 **~1100ns** |
>
> 三条要说清的：**花钱的不是 `catch`**（不抛时它免费），是抛出之后"找处理器"
> 那段逐帧展开；**`try` 的嵌套层数无关，调用的帧数强相关**；而"接住再重抛"
> 的代价 ≈ **再付一次固定开销**（第一次展开的结果被丢掉），
> **不是把整段展开重走一遍**——我上一版写的"走两趟展开"是**说过头了**，
> 按 C 组实测改成本句。
>
> ⇒ 消掉 `execute` 里那次对 yield 的"接住再重抛"，理论收益是 co_resume
> 2880 → ~1800ns（**39.6x → 约 24x**）。这是**从合成探针外推的估计**，
> 落地前要在真 VM 上复量。
>
> 参考的 longjmp 实测 ~490ns/次，而且它**不跑析构器**——这一条正是下面
> "为什么不能照抄 longjmp"的原因。
>
> ### 债-P1 的第一刀：让解释器用**值通道**交出 yield（协程往返 3.4 倍）
>
> 上一节登记了三条路，第 ① 条（"消掉 `execute` 里对 yield 的接住再重抛"）已做。
> 做法不是加缓存、不是换实现，是**把 `execute` 的返回类型从 `void` 改成
> `Expected<void>`**：`raw_unwind` 那一族（yield / `co.close()` 关自己 / 预算硬
> 中止）不再"接住 → `throw;` 原样上抛"，而是当数据交回。
>
> **实测（同一棵树、同一套旗标、同一轮里交替跑、13 轮取 min；对照 = 只把
> `src/vm/lua.vm.cppm` 还原到改动前）**：
>
> | | 改前 | 改后 |
> |---|---|---|
> | `coroutine.resume` + `yield` 一次往返（micro） | 2880 ns | **844 ns**（3.4x） |
> | `coroutine` 格对参考 | 10.5x | **5.0x** |
> | 19 格几何均值 | 3.30x | **3.18x** |
> | 其余 18 格 | — | **无一变差**（`vararg` 3.55 → 3.51） |
>
> `tools/perf/instr_audit.py` 确认**两侧指令条数逐字不变**（17263000 → 17263000），
> 省的是纯机制开销。
>
> ### 这一夜最贵的两条**负面**结论（都推翻了我自己的第一版）
>
> **① 顺手把"底部错误重抛"也改成返回值，代价是全表慢 3% —— 已回退。**
> 我第一版把 `execute` 里 8 处 `throw` 全改成了 `return`，其中第 8 处是循环底部
> "值驱动展开状态机走到入口帧、把 pending 错误交回 C 调用方"那条。它让
> `error()`+pcall 快 22%，**但 19 格里 15 格慢 1-8%**，包括 `field`/`fib`/`loop`
> 这些**从不抛异常**的程序。几何均值 3.36 → 3.25 看着还是赢，那是被协程一格
> 撑住的假象。回退这一处之后：协程收益全留，其余格子一分不亏。
> ⇒ **改冷路径要付在热路径的账**：一个只在抛错误时走到的 `return`，靠改变
> `execute` 的代码布局/寄存器分配，让不抛错误的程序也变慢。
> **"这段代码在冷路径上，所以改它免费"是错的**——编译器不按你的路径注释分寄存器。
>
> **② 转换点写在 `vmcall` 里，`vararg` 格慢 6.8% —— 已修。**
> `vmcall` 被内联进 `step` 的 OP_TAILCALL，而 `vararg` 语料大量尾调用。我在
> `vmcall` 里写的是 `const Error e = r.error(); throw Raise{...};`——一个物化 +
> 一个抛出点，实测 3.55x → 3.79x（21 轮，稳定）。改成调用
> `[[gnu::noinline]] [[noreturn]] rethrow_escape(const Error&)` 之后回到 3.51x。
> ⇒ **"异常表归 helper，热路径里只留一次不返回的 call"** 这个写法是量出来值得的。
>
> 顺带否掉两个猜测（都实测过）：**不是返回值的尺寸**（改成返回 `bool` + 载荷放
> 线程槽，反而更慢）；**不是函数对齐**（两边都加 `-falign-functions=64`，差距
> 原样保留）。
>
> ### 为什么"当场 catch 后返回 std::expected"只在**一处**成立
>
> 用户问的是这个。答案分两半，第二半是这一刀真正的边界：
>
> * **能改成值通道的**：`execute` 的 4 个调用点全在 `lua.vm` 内部，都是我们的
>   代码 ⇒ 它们能直接吃返回值。
> * **不能改的**：`vmcall` 是库与宿主的边界（`VM::call_fn` 那个函数指针的落点）。
>   它的调用者是**任意 C++ 帧**——`table.sort` 的内部、将来宿主写的 FFI 回调——
>   它们只认异常这一种语言。所以 `vmcall` 必须把值通道**转回异常**。
>
> ⇒ 这不是"把异常换成 expected"，是**把异常的作用范围缩到真正需要它的那段**：
> 从"穿过 C++ 帧"到"穿过不认识我们的 C++ 帧"。宪法 4 一个字没动（`Raise` 仍是
> 唯一异常类型、载荷仍只有槽号 + 原因、仍只在保护边界捕获），改的是**边界画在哪**。
>
> **一条机制化的保险**：`execute` 标了 `[[nodiscard]]`。忘记传播的后果不是报错，
> 是**让出之后接着跑字节码**（`step` 把"迭代器 yield"当"迭代器正常返回"），
> 那是静默的栈损坏。所以让编译器拦下它，而不是写注释提醒。双向验过：正确代码
> 不响，故意 `execute(vm, entry);` 丢返回值 ⇒ `-Wunused-result` 当场响。
>
> **留下的不对称（现账，不是漏改）**：`resume_into` 的**首跑**那条走
> `callk` → `call_fn` → `vmcall`，仍要付一趟展开；只有**续跑**那条吃到了值通道。
> 要抹平得在 `VM` 上再加一个"可让出且交回 Expected"的入口（连 `call_fn` 的签名
> 一起换），而首跑每个协程只有一次。收益/风险不划算，登记在此。
>
> **还剩什么**：844ns 里仍有一次真抛（`c_yield` 抛 → `run_c` 的帧展开 →
> `execute` 的处理器）。要再往下只有**让 `c_yield` 根本不抛**：设一个 per-thread
> 的"要挂起"标志后正常返回，`run_c` 看到标志就**跳过** RET 钩子重摆与 `poscall`
> 直接返回。这条路省掉最后那趟展开，但风险等级完全不同——`run_c` 里那个"跳过"
> 漏写，`poscall` 会把 yield 的 C 帧弹掉，之后 resume 的 `poscall` 弹的是**别人的**
> 帧。要做得配一条"摘掉标志检查必挂"的负对照，且要动 `call_fn` 边界，**值得先写
> ADR**。登记为债-P1b。
>
> ### 一条测量方法上的自错（写下来防复发）
>
> 上面②的"改成返回 `bool` 反而更慢"这一条，**第一版测量是在一个坏程序上做的**：
> 脚本用**子串**替换 `return std::unexpected(...)`，而那 7 处是
> `if (raw_unwind(...)) return ...;` 的单行形式，替换后 `return` 掉到了 `if`
> 外面 ⇒ 所有错误都变成逃逸。它"没跑挂"只是因为协程语料恰好不触发那条路径。
> 重做时改成**整行替换 + 断言每行的前缀形状**（`改写 7 处带 if 守卫 + 1 处无条件`），
> 并且**先跑 `./test.sh quick` 再量数**。
> ⇒ 与 §5"改坏之后必须先自证真的坏了"是同一条：**改动的语义要先自证，
> 否则你量到的是 bug 的开销。**
>
> ### `perf` 上手第一天：差距在**指令条数**，不在执行效率（2026-11-04）
>
> 这条把整晚的诊断换了根轴，所以单独记。量法是**一条纯分发骨架**：
> `for i = 1, 4e7 do end` —— 每次迭代恰好 1 条 FORLOOP（用步长 1 的计数钩子数准），
> 机器指令数用 `perf stat -e instructions,cycles` 量，减掉同侧"进程启动 + 建 VM +
> 开库"的常数（参考 52.8 万 / 本侧 303.6 万，**这个常数本身就差 5.7 倍**，
> 是 `startup` 格外子的另一面）。
>
> | | 机器指令 / 字节码 | IPC |
> |---|---|---|
> | 参考 Lua | **29.0** | 3.70 |
> | 本侧 | **132.1** | 3.30 |
>
> ⇒ **IPC 基本持平，差距 4.55 倍全在"每条字节码执行了多少条机器指令"。**
> 之前整晚按"分发被跨模块真调用与异常开销拖慢"找 —— 那是 **IPC 低**才会有的形状。
> 实测 IPC 与参考相当，所以那些不是主矛盾：**每条字节码里有 ~103 条机器指令是
> 参考不做的**。
>
> **由此推翻一条我自己写进台账的"实测否掉"**：上一节第 ② 条说"循环头那堆检查不是
> 瓶颈——全砍掉反而慢 30%"。那个实验**无效**：我把整个 `execute` 换成了另一个骨架，
> `step` 的内联形态跟着变了，量到的不是"检查的代价"而是"代码布局的差"。
> 正确的做法是**逐项**摘（一次一项，其余不动），并用 `perf record -e instructions:u`
> 按**指令数**采样（不是时间 ⇒ 不受同机其他负载影响）。登记为**债-P4**。
>
> **候选（待逐个称，不是结论）**：循环头每轮都读的 GC 三标志
> （`stress()` / `inv_check_on()` / `stopped()`）、`pending().has_value()`、
> `ci.close_level`、`ci.yield_pc`、`ci.trap`、中断原子读；`step` 头部无条件算的
> 7 个字段（op/a/b/c/bx/sbx/ra，而多数指令只用其中两三个）；以及 32 字节的
> `Value` 步长放大了每次槽访问。
>
> **工具**：`tools/perf/opcode_cost.py` 把"每条字节码的机器指令数"拆到 22 个形状
> （每个形状只加一种操作），第一版结果：**各形状都稳定在 ~132**，与操作码几乎无关
> ⇒ 印证"钱在分发骨架，不在具体指令"。两个必须记住的坑写在该文件头部：
> ① **字节码条数只能用小 N + 步长 1 的钩子数**（步长 1000 会按形状虚高 2~143 倍）；
> ② **机器指令要用不带钩子的那次运行量**（带钩子会把钩子自己的指令算进来）。
>
> **`perf` 在这台机器上的边界**（记下来免得踩）：`perf_event_paranoid = 2` 就够
> 用户态计数，**不需要 sudo**；计数器标定过（1 周期依赖链 ×1e8 → `cycles` 报
> 100,808,575，`branches` 精确到个位），可以信。但 `perf annotate` 在这台机器上按
> "局部周期"归一化、单样本行显示成 100%，**不可用**；`perf report --sort=srcline`
> 会把内联行归错（把 58% 记到 `hook::mask_string` 头上，而那是空循环里不可能执行的
> 代码）—— 与自写剖析器"必须取内联链最外层"是同一类坑。指令级归因要用
> `perf record -e instructions:u` + 自己按地址做直方图。
>
> ### 债-P4 称量结果：循环头那 5 个检查占整个差距的 58%（2026-11-04）
>
> `tools/perf/ablate.py`（**一次只摘一项**，数 `perf stat -e instructions`，
> 启动常数每个变体现量）。骨架 = `for i=1,4e7 do end`，每次迭代恰好 1 条 FORLOOP。
>
> | 摘掉的每轮检查 | 条/字节码 | 省下 | 占该还的账 |
> |---|---|---|---|
> | `ci.close_level >= 0`（`<close>` 续关重入） | 116.0 | 16.0 | 15.5% |
> | `ci.yield_pc >= 0`（resume 后补做 finish_op） | 117.0 | 15.0 | 14.6% |
> | `pending().has_value()`（值驱动展开入口） | 121.0 | 11.0 | 10.7% |
> | GC 三标志 `stress()/inv_check_on()/stopped()` | 124.0 | 8.0 | 7.8% |
> | 中断原子读（Ctrl-C 检查点） | 128.0 | 4.0 | 3.9% |
> | **5 个一起摘** | **72.0** | **60.0** | **58.3%** |
>
> 基线 132.0，参考 29.0 ⇒ 要还 103 条。**单项之和 54 < 合起来 60**（不是不可加，
> 是**互相放大**：留着任何一个，编译器就得把 `ci` 的字段、`vm.cur` 的解引用
> 全都维持在可访问状态）。⇒ **只折掉一两个没用，要折就全折。**
>
> 这 5 个检查**全都是"极少为真"**：GC 两标志只在 vmdriver 的调试档为真；
> `pending` 只在错误在飞时为真；`yield_pc` 只在 yield 之后那一轮；
> `close_level` 只在有 `<close>` 帧挂起时；中断只在收到信号时。
> 但它们在**每一条字节码**上都要过一遍，合计 60 条机器指令 —— 而参考一条都不做。
>
> **由此正式推翻昨晚那条"实测否掉"**（上一节第 ② 条）：我说"循环头那堆检查不是
> 瓶颈——全砍掉反而慢 30%"。**那个实验无效**：我把整个 `execute` 换成另一个骨架，
> `step` 的内联形态跟着变了，量到的是代码布局之差。这次的量法是**一次只动一行、
> 其余字节不动**，且看的是确定性的指令条数。
> ⇒ 教训写进 `ablate.py` 头部：**"一次性大改反而不慢"不能否掉"其中某一项很贵"。**
>
> **两道护栏（缺一条这工具就会骗人）**，都是这次现场长出来的：
> ① 锚点必须恰好出现一次，否则报错 —— 静默跳过会把"没摘成功"读成"摘了没用"；
> ② **骨架必须真的跑完**（查输出哨兵）。第一版没有这道护栏，两个退化消融
> （摘掉 `ci.is_c` ⇒ 段错误；摘掉 `step` 的字段 ⇒ 报错退出）显示成
> **"省了 128% 的指令"**，看着像巨大的赢。加上护栏后它们被正确判成"无效"。
>
> **下一步（要动循环结构，先登记不擅自做）**：把这 5 个检查折成**一个**
> "本轮要不要停下来看"的标志，循环头退化成一次 load + 一次分支。
> 上限 = 132 → 72 条/字节码。风险很具体：**漏置一个 setter，那条机制就静默失效**
> （钩子不响、`<close>` 不续关、Ctrl-C 失灵、GC 调试档空转）。所以必须
> **一个机制配一条负对照**（摘掉某个 setter ⇒ 对应探针必红），共 5 条。
> 一个设计细节别漏：`close_level`/`yield_pc` 是 **per-CallInfo** 的，线程级标志
> 只能**保守置位**（任一帧可能要用就置真），否则会假阴。
>
> ### 债-P4 第一刀：把循环头两个相邻检查折成一次分支（几何均值 3.23 → **2.54**）
>
> **改动全文只有两行**：
>
> ```cpp
> - if (ci.close_level >= 0) { …重入续关… continue; }
> - if (ci.yield_pc   >= 0) { …补做 finish_op… continue; }
> + if (ci.close_level >= 0 || ci.yield_pc >= 0) [[unlikely]] {
> +   if (ci.close_level >= 0) { …原样… continue; }
> +   if (ci.yield_pc   >= 0) { …原样… continue; }
> + }
> ```
>
> 语义逐条不变（`close_level` 那一支结尾本来就 `continue`，永远走不到下一支），
> **不新增任何置位点**。
>
> **实测**（同一轮交替、13 轮取 min，对照 = 当前 master）：
>
> | | 改前 | 改后 |
> |---|---|---|
> | 骨架每条字节码的机器指令 | 132.0 | **92.0** |
> | 19 格几何均值 | 3.23x | **2.54x** |
> | 19 格总比值 | 3.64x | **2.91x** |
> | 变差的格子 | — | **0 / 19** |
>
> 单格最狠的几个：`arith_float` 4.68 → 2.78、`arith_int` 3.43 → 2.16、
> `loop` 4.36 → 2.95、`call` 4.41 → 3.21、`field` 5.09 → 3.85。
>
> ### 三条要从这一刀里拿走的认识
>
> **① 一条分支的代价不是那条分支，而是它周围不许做什么。** 两个 `x >= 0` 判断
> 本身各值 3 条指令，合起来"摘掉"值 47 条，"合并"实际拿到 40 条。差的那 40−6
> 不是测量误差：每一个独立的每指令分支都是编译器**不敢把 `ci` 的字段留在寄存器
> 里、不敢重排循环体**的一个理由。⇒ 循环头加检查的真实价格要按"它封锁了什么"
> 算，不是按 `cmp+jcc` 算。
>
> **② 消融量到的是上限，落地要单独称。** 上限 47、实得 40（85%）。这两个数
> 都记，因为下次有人拿消融数当预算会高估 18%。
>
> **③ 按"改造风险"分组称，比按功能分组称更有用。** 同一批检查，按功能分是
> 5 项各 4-16 条；按"要不要新增置位点"分立刻变清楚：
>
> | 组 | 省下 | 要不要新增置位点 |
> |---|---|---|
> | `close_level` + `yield_pc` | 47 | **不要** ← 先做这个 |
> | GC 三标志 + 中断原子读 | 10 | 不要（改成只在控制流转移处查） |
> | `pending` | 11 | **要**（14 处置位点） |
>
> 最大的一块恰好是**最安全**的那块 —— 这个结论只有分组称才看得见，
> 按功能一项项称会给出"五件事差不多贵"的错觉。
>
> **④ 这一刀同时正式推翻了昨晚那条"实测否掉"。** 我昨晚写"循环头那堆检查不是
> 瓶颈——全砍掉反而慢 30%"。真相是循环头的检查值**全部性能的 21%**。
> 那个实验错在把整个 `execute` 换掉（`step` 的内联形态跟着变了）。
> ⇒ **"一次性大改反而不慢"不能否掉"其中某一项很贵"**；而"测不出差别"也不是
> "代价为零"，只是噪声底高于效应（同一条见 SIGINT 注释的订正）。
>
> **验证**：`./test.sh full` 全绿 + `./test.sh negctl` 全绿（两档）。
> 判据面本来就够：`close_level` 那条有 `<close>` 系列网（`m8diff` 的 coroutine、
> `vmdiff` 的 close 语料），`yield_pc` 那条有 coroutine.lua 的
> "yields inside metamethods" 整段 —— 这一刀是**纯重排**，没有新机制，
> 所以按 §5 不需要新增变异（有新机制才要配负对照）。

> ### 债-P4 第二刀：GC 三标志折成派生位 + 中断挪到控制流转移处（**指令数降了，时间没降**）
>
> 两笔改动都在"不需要新增置位点"那一组里：
>
> | | FORLOOP 骨架 | 混合骨架（ADD+FORLOOP） | 参考 |
> |---|---|---|---|
> | 改前 | 92.0 | 97.0 | 29.0 / 31.0 |
> | **改后** | **88.0** | **91.0** | — |
>
> 墙钟（同轮交替 13 轮取 min，对照 = 上一版二进制）：
> **几何均值 2.56x vs 2.55x，总比值 2.91x vs 2.92x —— 等于没变。**
>
> ### 这是本节最值钱的一条：**"少 4 条指令"不等于"快 4%"**
>
> 上一刀（合并 `close_level`/`yield_pc`）少 40 条指令换来 **21%** 墙钟，
> 于是很容易以为"指令数就是时间"。这一刀少 4 条，**时间一条都没动**。
> 差别在哪：
>
> - 上一刀砍掉的是**两个分支**（`if (a) … if (b) …` → `if (a||b)`）。
>   分支预测器少了一个可能误判的点，编译器还因此敢把 `ci` 的字段留进寄存器。
> - 这一刀砍掉的是**取指流里的 load 与"几乎不可能跳"的分支**。那种分支
>   **本来就预测得完美**（永远 not-taken），少它不省一个周期；而 CPU 在这里
>   也不是前端受限。
>
> ⇒ **指令计数是"必要不充分"的判据**：它能告诉你"这一块有很多工作"，
> 不能告诉你"少做这些工作会更快"。判据的措辞要改成
> **"省掉的是不是分支 / 是不是解锁了寄存器分配"**，而不是"省了几条指令"。
> （同一件事的另一面见 §4 的"64B 探针：指令数完全不变、墙钟 +11%"——
> 那边是"指令不变但慢了"，这边是"指令少了但没快"，合起来正好把
> "指令数当唯一指标"这条路封死。）
>
> **这条仍然保留**（不是白做）：指令数是真的少了，风险有 T34 兜着，
> 而且它是下一步的前提 —— 见下面"下一步"。
>
> ### 试过并否决：把派生位提到寄存器（负结果）
>
> 只声明、不在循环体里赋值时是 **88.0**（比 89.0 好）。但 `stopped_` 确实会
> 在运行期变（`collectgarbage("stop")`/`"restart"`），所以必须在 C 调用返回后
> 刷新 —— **一加那句刷新就跳到 144.0**。
> 原因不是"多一个 bool"：**赋值把它从"循环不变"变成"跨整个 loop 活着"，
> 编译器只能放到栈上，顺手把别的热状态也挤出去**。
> ⇒ 能被编译器证明循环不变的东西才能留在寄存器里，`stopped_` 不是。
> 同一类边界：`pending` 可以（它的入口检查只需一个位），`ci.pc` 不行。
>
> ### 顺带抓到一个静默 bug，而仓库里没有任何网能发现它
>
> 中断检查从循环头挪到"控制流转移处"（与参考 `updatetrap` 同规）时，
> **泛型 for 死活不响应 Ctrl-C**，而 `while true do end` 照常。根因：
> `OP_TFORPREP` 把 TFORCALL/TFORLOOP **融合**了，泛型 for 的后续迭代从
> `OP_TFORCALL` 重新进入 —— 只挂 `OP_TFORLOOP` 时那条回边永远不经过检查。
>
> 为什么网没发现：`sigintcheck` 原来只有 `while true do end` **一种**回边形状，
> 而 `clidiff` 明确不收 SIGINT（AGENTS 早已登记）。⇒ **一条只在某一种循环
> 形状上验过的判据，等于没验过这一族**。手工试五种形状才发现。
> 现在 `sigintcheck` 有 **D 格**：数字 for / 泛型 for / 条件跳转 / repeat，
> 每格都有"发信号前必须已打出 started"的非空判据。
> 新增变异 `interrupt-forloop-no-check` 钉住它（摘 FORLOOP 那处 ⇒ D 格"数字 for"
> 必须红，而其余三种照绿 —— 这正是"逐形状"的意义）。
>
> ### 第三刀：试过，**已回退**（合并 GC+pending 只省 1 条，墙钟 0）
>
> 按第二刀"省分支有用"的教训，把循环头相邻的
> `if (urgent) {…} if (pending) {…}` 并成一个 `if (urgent || pending) [[unlikely]] {…}`。
> 结果：88.0 → **87.0**（FORLOOP 骨架）、91.0 → **90.5**（混合骨架），
> 墙钟 **3.04x vs 3.04x —— 几何均值完全相同** ⇒ 回退。
>
> **为什么只省 1 条**：`||` 是**短路**语义，`a || b` 编译成"test a；真就跳；
> test b；真就跳"，**仍然是两个条件跳转**。编译器只有能证明两边都无副作用、
> 且愿意用按位或时才合成一个分支，这里没有。
> ⇒ **上一刀那 40 条不是"少了一个分支"挣来的，是 `[[unlikely]]` 把两段冷代码
> 挪出热路径、顺带解锁了寄存器分配。**"合并分支"这个说法要修正成
> **"把冷代码标成 unlikely 并挪开"**。
>
> **一个差点炸掉的现场**：第一版把外层 `if` 从 GC 块一路包到 close_level/yield_pc
> 块，而中间夹着 `CallInfo& ci = vm.cis().back();` 的声明与 C 帧分派 ——
> 条件为假时**整个循环体不执行**。编译期靠 `use of undeclared identifier 'ci'`
> 拦下了；如果那几行恰好不引用 `ci`，这会是一个编得过、跑起来什么都不做的改动。
> ⇒ 往循环头包 `if` 之前，先确认包里没有"后续代码依赖的声明"。
>
> ### 结论：**循环头这张桌子已经擦干净了**
>
> 从 132 条走到 88 条（FORLOOP 骨架），剩下的可摘项（全部 5 个检查一起摘）
> 只到 72 —— 而第三刀证明了**再摘也换不来时间**（那 15 条都在"本来就预测得完美"
> 的分支里）。**下一个真目标是那 43 条未归因的指令**：取指、分发跳转、
> 以及 32B 步长访问的依赖链。那不是"再折几个分支"，是把解释器主循环重写成
> "热状态常驻寄存器"的形状 —— 也就是第一夜标为 M9 量级的那件事。
> ### 那 43 条未归因指令：**第一次称到真东西 —— 分发/寄存器压力约 28 条**（2026-11-04）
>
> 称法（测量专用，不进主干）：在 `execute` 里给 `OP_FORLOOP` 开一条**绕过
> `step` 的 switch** 的快路径，其余指令照旧走 `step`。骨架仍是 `for i=1,4e7 do end`。
>
> | | 条/字节码 |
> |---|---|
> | 基线（走 switch） | 88.0 |
> | FORLOOP 绕过 switch | **60.0** |
> | 参考 | 29.0 |
>
> **差 28 条，比循环头剩下的全部（15 条）还多。** 拆一下这 28 的来源：
> 快路径省掉的是「取出 op → 在 ~90 路的 switch 里定位 → 跳」；而实测
> `execute` 里**已经有跳转表**（`notrack jmp *`），所以纯分发只值 5-6 条。
> 其余二十几条来自**寄存器分配**：那个巨型 switch 让编译器不敢把 `ci` 的字段
> 留在寄存器里，而专用快路径上它们能待住。
> ⇒ 结论与第一刀同源：**贵的不是那条指令，是它逼着周围不许做什么。**
> （快路径还顺手省了 `check_interrupt` ≈ 3 条，所以"分发+布局"更接近 25 条。）
>
> **墙钟（同轮交替 11 轮取 min，7 个格子）**：
>
> | 格子 | 基线 | 快路径 | |
> |---|---|---|---|
> | `empty` | 2.09x | **1.44x** | −31%，**已进目标线内的邻域** |
> | `loop` | 2.91x | **2.60x** | −11% |
> | `arith_int` | 2.11x | 2.06x | −2% |
> | `arith_float` | 2.63x | 2.61x | −1% |
> | `field` | 3.77x | 3.95x | **+5%（变差）** |
> | `call` | 2.99x | 3.03x | 变差 |
> | `closure` | 2.55x | 2.60x | 变差 |
> | **几何均值** | **2.67x** | **2.51x** | −6% |
>
> ⇒ **这一刀真的换到时间了**（与第二刀"省 4 条、时间 0"形成对照，因为这次动的是
> 寄存器分配）。代价是 `field`/`call`/`closure` 反而变差：它们各自的热字节码不是
> FORLOOP，却要为那个多出来的 `if (op == FORLOOP)` 付一次判断。
>
> **所以正确的形状不是"只给 FORLOOP 开快路径"，是"热/冷分发分离"**：
> 一条只处理**真正热的那十来个操作码**（FORLOOP/FORPREP、ADD/ADDI/SUB/MUL、
> MOVE、GETTABLE/GETTABUP、JMP、TEST 系列）的小循环，让 `ci` 的热字段待住；
> 冷操作码回落到 `step`。
> **代价要说清**：那些 opcode 的函数体就**不能只有一份**了 —— 这与"唯一真相来源"
> 冲突，是这个项目第一次要在解释器核心上接受这种重复。要么接受，要么走另一条路
> （把 `pc`/`base`/`code`/`k` 提到 `execute` 的局部变量、`step` 只通过参数读写，
> 即参考 `startfunc:` 的形状）——后者不重复代码，但要把 `step` 的签名与
> 所有 `ci.pc` 写入点重构一遍，风险在"漏一处同步"。
>
> **两条路都还没做，登记在这里等决策。**

> 其余格子（`select_count` 4.1x、`recursion` 4.0x、`pcall_ok` 3.6x、`setmetatable`
> 3.5x、`tonumber_str` 3.1x、`rawget_set` 3.1x）没有单一热点，profile 平摊在
> `execute` 的取指-分发上 ⇒ 那是**分发形态**的差距（参考把 `pc`/`base`/`cl`/`k`
> 全留在寄存器，本侧每轮从 `CallInfo` 重载），要动的是"寄存器化的局部槽 +
> 计算跳转 + 热指令特化"这一整档，属于 M9 的量级。
>
> **验收**：`./test.sh full` 全绿 ×3 次提交（含 asan 双构建、全部差分网、m8diff
> 降门/全门）；`./test.sh negctl` 对 ThinLTO 那次**单独跑过且全绿**（插桩档 122s +
> 源码档 573s）；`negctl.py --static` 每次改动后跑（293 条锚点，其中两条跟着
> `ci.code` 改了文本）。**未 push**：当前分支是 `testconfig`，而 AGENTS 写的是
> `git push origin master`——两者不一致时不自作主张推远端。

## 5. 测试策略

> **记账（2026-10-30 定，未做）**：**RGL 那套源码风格检查（`RGL/tools/checks`，
> 43 文件：libclang 单遍 parse + 样式指标 + Doxygen 声明表 + 分层/ECS/RPC 规则 +
> `*_baseline.json` 棘轮）暂不引入，等要开 FFI / JIT 时再引入。**
> 理由三条，都是实测或现场：
> 1. **方法论冲突**：本项目的核心手段是照抄参考 C，而参考的 C 就是宏控流、计算
>    goto、`l_castS2U`、甚至"两个 `luaL_checknumber` 写在同一表达式里"（第六批
>    实测的 `math.fmod` 参数号就来自这个未定义行为）。样式规则压到照抄区，要么逼
>    我改形 ⇒ 差分保证没了，要么到处写豁免 ⇒ 检查退化成噪声。
> 2. **收益不对口**：这两轮真出的事是"网静默通过"（570 行里 466 行在报调用字符串）、
>    "语料生成器把转义按八进制写"、"负对照没还原干净就绿着退出"、比较精度、
>    缺写屏障——**样式指标与 Doxygen 覆盖率一条都抓不到**。
> 3. **返工量已量化**：全仓 14.6k 行、约 1000 个函数/声明，**只有 21% 头上带
>    `///`**（`lua.code` 0/141、`lua.parse` 2/119、`lua.proto` 0/36），超 60 行的
>    函数 23 个。按 RGL 严格度，Doxygen 存量欠账约 **790 条**——一次性还清才是
>    "进度爆炸"，用棘轮钉成基线则是零返工。
> **真要引入时的切法**（已经想清楚，别重新讨论）：按**区域**不按仓库——照抄区
> （`lua.str`/`lua.libs`/`lua.lex`/`parse`/`code`/`dump`/`num`）不套注释覆盖率与
> 函数长度，改套**引用有效性**（引用的 `lxxx.c:NNN` 必须存在、行号可解析、范围
> 长度与代码块相称；这条治的是"散文注释漂移"，本批就错过两次：`%f` 的消息注释、
> `stlen` 的理由注释）；设计区（`lua.gc`/`state`/`vm`/`err`/`core`）才套指标与
> 覆盖率，**带棘轮基线 + 每批至少降一次**（防基线化石）。明确不搬：ECS/反射/RPC
> 规则、libclang 重管线（解析 C++20 modules 的 BMI 竞态坑要连 bug 一起继承）。
> **为什么是 FFI/JIT 这个触发点**：那两处是本侧**自己设计**的大块代码（不再是
> 照抄），且要接宿主、要热更、要跨边界传结构体——正是 RGL 那套规则的设计对象。

- **差分测试**：同一逻辑脚本，1-based 原版（官方 lua 跑）与 0-based 转换版
  （lua_cpp 跑）输出必须逐字节一致。这是对抗 0-based off-by-one 的唯一可靠武器，
  尤其针对 M2 的 rehash 规则和 M4 的 RK 编码。
- **八张差分网**（`tools/reftable/`，逐层对参考）：difftest（pairs 顺序/成员）、
  floatdiff（数字 I/O 位相同）、strdiff（字符串位置）、lexdiff（词法）、
  parsediff（语法）、dumpdiff（字节码格式互斥）、codediff（codegen 指令流）、
  **vmdiff（VM 运行时）**。vmdiff 喂参考 lua 与本 VM 同一份**基无关 + 无 stdlib**
  程序（禁位置列表/#t/串位置/pairs/stdlib 全局），逐字节比返回值/错误；错误位置
  参考 1-based → 映射 -1 对齐本侧 0-based；元方法经 setmt/rawset 桥对拍。战役
  规模 6000+ 例零差异（regular + asan）。
- **第十三张网 tablediff（table 库，M6 第八批）**：三种形状里的第三种——
  "同一批用例生成**两份程序**"（matchgen 也是两份，但它只平移位置实参；table 要
  平移**全体整数键**，含 0 与负数，因为表键没有"从尾算"这回事），外加一处
  **输出期**映射：`at index N` 与元方法日志里的键是库运行时算出来的下标，靠驱动
  里的常量 `SH`（参考 0 / 方言 1）加回参考系。sort 的判据是**比较序列**（值对，
  与坐标系无关）+ 排序结果 + `__eq`/`__index`/`__newindex` 的调用计数；数组上限
  40（参考的随机主元要 n > 128 才可能被启用，且每进程随机）。**会报错的形状全部
  点名生成**（131 条必到用例）：`__len` 的 5 个消费者 × 12 种返回值、create 容量
  闸门逐个边界、checktab 的 6 函数 × 6 种非表、partition 两条自检 × 6 种长度。
  上线第一天抓出两条 M1 就在的既有偏差（`new_table` 漏设 lenhint、
  `t_set_existing` 把空槽当存在），详见 §4 第八批那段。
- **第十二张网 namediff（报错消息里的函数名，M6 第七批）**：对像不是库，是
  `luaL_argerror` 那条"名字从调用点推"的链。语料是**调用形式 × 触发器**的矩阵
  （点号 / 局部别名 / 上值 / 表字段 / 动态键 / 括号 / 尾调用 / pcall / 冒号 /
  `__call` 转发 / 14 个元方法 / 泛型 for / 调用 nil / 缺席实参 / nil 错误对象），
  **每格都写成字面量 Lua**——统一走一个 helper 的话名字全成了它的形参名，网等于
  没测。两侧跑同一份程序（无位置参数要平移），比对前剥 `chunk:line: ` 与地址。
  它同时是"缺席实参文案"的判据网（`arg_at` 那一族）；上线第一天就抓出三条既有
  偏差（缺席文案与参数号、`ipairs` 不走 geti、`error(nil)` 的兜底串）。
  **别名场景刻意不进网**：参考与本侧都靠遍历 loaded 的哈希序，建表历史不同就不
  保证同序——写进去只会得到一条追不动的噪声。
- **第十一张网 mathdiff（math 库，M6 第六批）**：从 matchdiff 的骨架派生——
  生成器 + 自带驱动的模板，**去掉位置映射**（math 一个位置参数都没有，两侧程序
  只差 `SEL0`），加上两条新形状：① **官方 `math.lua` 的表达式原样重放**（正因为它
  们的实参全是字面量、且 math 无位置，抽出来就能在两侧跑同一件事）；② 随机数走
  **性质档**——不比值，只比返回个数/类型/区间端点可达/同种子重播/逐位均衡，
  错误消息照比（"interval is empty" 这些是规格，跟引擎无关）。
  驱动尾部那三条固定输出（`REPLAY`/`INTERVALS`/`BITRATE`）就是负对照的靶子：
  把区间投影的梅森数摊开摘掉，`INTERVALS` 会翻成 false。
- **第十张网 matchdiff（模式匹配器，M6 第五批）**：一张自带 Lua 驱动的 DSL
  对拍——`matchgen.py` 生成**同一批用例的两份程序**（参考侧发原始位置、本侧发
  平移后的位置，两侧必须指到同一个字符），参考跑真 `string.find/match/gmatch/
  gsub`，本侧跑 `lua.str` 匹配器 + `lua.libs` 胶水，输出按字段机械映射后逐字节
  比。为什么必须专门一张：匹配器是带回溯的状态机，ADR-0009 剩下的出口站点
  （#718/#814/815）都在它身上，而 vmdiff 的语料是"基无关"的——位置一进去两侧
  就必然不同，映射不了；strdiff 又只覆盖非匹配器面。
  **两个使用要点**：① 语料要**够大**（加载期能踩进分代周期才算覆盖到
  lua.load 那条路径，见 M6 第五批的加载期屏障）；② 驱动里每个调用点都要
  包 pcall，两侧同时死在一处不是"一致"，是网没张开。
- **第九张网 orderdiff（hash 可观测面，2026-10-30 补）**：短串/长串 pairs
  顺序、整数键顺序（同键集）、带洞表 `#t`。**这张网的前提是把参考侧从官方
  CLI 换成 `tools/reftable/refrun.c`**——CLI 每进程随机化 `G->seed`，而
  pairs 顺序（`luaS_hash`）与带洞表 `#t`（`hash_search` 拿 seed 当随机源）
  都吃它，用 CLI 跑参考这两个面就是不可复现的。详见 ADR-0009 判据修正二。
  负对照 = 参考换种子必须出现差异（否则用例没走到种子路径，网是空的）。
- **套件转换**：`tools/dialect_trans.py` 基于 AST 的源到源转换（`for i=1,n` →
  `for i=0,n-1`、`t[1]` → `t[0]`、string 库位置参数等），用官方 lua 5.5 解释器
  执行转换脚本本身。机械转换覆盖不了的白名单进 `tests/manual-review/` 人工改。
- **GC 压力**：`vmdriver --gc-stress`（execute 循环头每步一逼，等价官方 ltests 的
  `luai_tracegc`）——`VMFLAGS=--gc-stress python3 tools/reftable/vmdiff.py`
  就把整套差分语料变成 GC 压力网，**不必等 ltests.c 移植**（M5b-2a 已这么验收：
  4000 例零差异）。仍待移植 `ltests.c`（内存分配失败注入、`gcpause`、`gc1st`），
  测试套件的 `gc/` 目录原样转换后必须全绿（这验证宪法 6：GC 行为与官方一致）。
- **GC 模式是一个独立的对拍轴，不是"跑过就行"**（M5b-3 的教训）：增量与分代
  minor 是两套生死判据（颜色 vs 年龄 + 屏障 + `sweepgen`），增量下全对的代码
  分代下可以完全错——`sweep2old`/`correct_graylist` 各漏一条"线程不许涂黑"，
  分代模式从 M5b-2a 起就是坏的，八张网一张都没响，因为**它们一律只跑增量**。
  `vmdriver --gc-gen` 补上这一档（`VMFLAGS=--gc-gen` 就是分代语料网，
  可与 `--gc-stress --inv-check` 叠）。同理还有 `--load-gc-stress`
  （加载期安全点做完整一轮收集）与 `--max-mem`（紧急回收），见 memcap.py。
  **注意适用域**：三色不变式自检在分代 minor 下不成立，别把那里的
  "零违规"读成"GC 正确"（理由见 PLAN 的 M5b-3 那节）。
- **单测 harness**：自研最小宏（`CHECK`/`REQUIRE`），不引外部依赖。

## 6. FFI 设计草图（M7 定稿，现在定调）——零拷贝是硬指标（ADR-0008）

定位：游戏引擎脚本层。每帧 10⁵–10⁶ 次跨界调用，**零拷贝是验收指标**：
FFI 调用 = 栈槽 load 参数 + 一次间接 call，预算 ≤5ns + callee 本体。

1. **值类型非装箱**：`Value` = 32B（16B 内联 payload）。float2/3/4、quat、
   color、引擎句柄直接存栈槽、按宿主 ABI 传值。>16B 结构体走引擎 arena +
   借用句柄，无隐式拷贝。
2. **借用视图**：`std::string_view`/`std::span` 参数直指脚本字符串/buffer
   字节（GC 非移动 → 调用期内指针稳定）。`Borrowed<T>` 一次性类型，
   存不过调用期（clang-tidy 执法）。
3. **类型化 buffer**：`FloatBuffer`/`StructArray<T>`，`verts[i].pos` 即
   `base + i*stride` 直接 load（0-based 红利），无每元素对象。
4. **回调**：`function<sig>` 类型化引用 → 稳定 native trampoline，
   引擎热循环零 push/pop。
5. **表永不跨界**：无隐式 table↔struct 转换；显式 `to_table()` 是标注的
   慢路径逃生门。绑定由 API 生成器从宿主头文件生成。
6. **热重载**：句柄身份独立于 Proto，脚本重载后引擎对象引用存活。
7. **两档（2026-10-30 用户层改判，细则见 ADR-0008 档位节）**：引擎内脚本 / 外部用户脚本，差异只在
   "开了哪些库 + 四件隔离"，同一台 VM。宿主注册表是契约的唯一真相源，dump 成机器可读清单喂离线
   校验器与文档。**cdef 与裸指针永不进核心**——需要全功率的逻辑走 C++ 脚本 so（import 引擎 API
   模块、编译期 BMI），见 RGL `docs/脚本长期规划.md` §1.5。

```cpp
// 宿主侧注册：类型化、属性化、无栈可翻、无拷贝
lua::Extern("load_asset", &load_asset)
    .Args({lua::Borrowed<lua::StrView>})
    .Returns(lua::Handle<Asset>)
    .Attrs{.nothrow = false, .leaf = true};
```

- `pure` → 未来 JIT 可 CSE/提升；`nothrow` → 无错误边；`leaf` → 不重入 VM。
- 需要重入 Lua 的宿主函数必须显式声明为 `reentrant`，JIT 见之即 deopt。
- 栈视图：脚本函数参数从 slot 0 开始，只读视图 + 显式 `varargs` 对象。

## 7. JIT 接缝（今天付最小成本，M9 兑现）

1. `Error` 载荷含 `DeoptReason { None, GuardFail, Yield, Error, StackFull, Hook, ... }`。
2. GC 非移动 → M1 起对 `Table`/`TString`/`Proto` 热字段 `static_assert(offsetof(...))`，
   偏移从此是 ABI。
3. 栈槽之上不加抽象层（宪法 3/热循环豁免区），native 帧可直接寻址。
4. VM 循环回边收敛到单一处（未来 safepoint 轮询点）。
5. 解释器状态 = (CI 链, 栈槽) 二元组，任何时刻可序列化/重建（deopt 的可行性前提，
   M5 的退出标准之一）。

## 8. 风险登记册

| 风险 | 等级 | 缓解 |
|---|---|---|
| M5 可恢复展开状态机写不对（偶发 UAF） | **高** | 先 spike；asan + GC 校验模式（每次 step 后全堆标记一致性检查） |
| 0-based rehash/RK 的 off-by-one | 高 | 差分 fuzz（§5），不靠人肉 |
| **换 hash 打穿 pairs/#t 顺序对拍**（hash 是可观测规格非内部债） | 高 | `luaS_hash`/seed 消费逐位照抄（ADR-0009 判据修正）；xxHash3 仅 M9 备选且须显式方言偏离 |
| **lstrlib/utf8lib 位置站点漏改 ±1** | 高 | 站点清单锚定（ADR-0009 纪律节）+ string 位置专项 fuzz；匹配器核心零改动 |
| clang modules 编译时间失控 | 中 | 模块宁粗勿细；pimpl 隔离模板重灾区 |
| 挂起帧局部变量藏 GC 指针 | 中 | M1 起用自定义 clang-tidy 检查：协程体内禁止 GC 指针类型局部变量跨挂起点 |
| 32B `Value` 使 VM 栈流量翻倍，纯计算吞吐回退 | **已关闭** | **已量（2026-11-04 重测）**：`Value` 撑到 64B（流量再翻倍）与 32B 同轮交替 9 轮取 min ⇒ 10 格**几何均值 +1%**、总比值 +11%、`vararg` +20%、**骨架机器指令 0%（92.0 vs 92.0）**。⇒ 32→16 约值 10-20%，**正好压在 ADR-0008 回滚条款的 10% 门槛上**。**但降级方案已作废**：`Borrowed<T>` 是 ptr+epoch = **16B**（ADR-0008 决策原文误写 8B，已订正），缩到 16B 等于把借用装箱 —— 正是本 ADR 点名要消灭的 GC 压力。⇒ **改 Value 宽度的路关闭**，除非同时重定 ADR-0015 决策 4。旧登记（2026-11-03 的"总账 +15%，array +38%"）**作废**：`array` 格 ref 只 3ms，低于 20ms 的噪声门槛，那个 +38% 是噪声（§4"短格子噪声可达 30%"的又一例）。见 ADR-0008 订正 |
| 官方 `api/` 测试与新 FFI 冲突面太大 | 中 | 已授权破坏语义；该目录按新 FFI 重写，不追求转换率 |
| Raise 逃逸到非保护边界（析构器/FFI/宿主回调） | 中 | FFI 边界 catch-all 转错误值；clang-tidy 检查禁止边界外 `catch(Raise)`；析构器 noexcept 约定 |
| **指令预算超限的 Raise 撞上 `__close`/`__gc` 执行中途**（半关闭的变量、不可重入的终结器） | 中 | 预算只在 VM 回边（安全点）触发；终结器与 `__close` 执行期**关钩子**（参考的 hook mask 同此选择）；配一条负对照——探针形如"`<close>` 里一个死循环"，看是否响 |
| **配置层迁到本方言时 0-based 改号改错数据**（配置里的 `1` 有一部分是语义编号：枚举值、descriptor 槽号、美术手写的"第 3 帧"，机器分不出下标与编号） | 中 | 迁移前先普查 RGL 全部配置 `.lua` 并人工分类；转换脚本只动有标注的下标；**逐值比对**迁移前后配置读数（不是"跑起来不崩"）。排期见 RGL `docs/脚本长期规划.md` P4 |
| 用户层四件隔离已齐，但宣称"能给外部用户用"仍早 | 中 | **2026-11-03**：四件硬隔离全部到齐（严格全局 / 指令预算 / 白名单库 / 堆上限），验收脚本 `tests/m7/external_acceptance.sh` 在四件同时在场下跑通。**但"能用"还差**：CLI 的 REPL 与 SIGINT 未做、契约 B 静态检查未做、类型表生成器未做，同线程多台 State 已修（2026-11-08），但同一台 VM 仍不可跨线程并发（AGENTS §7）。在此之前只写"引擎内脚本档可用" |
| std::generator/expected 与协程 promise 组合的边角 bug | 低 | M0 冒烟已覆盖基本组合；M5 spike 覆盖深水区 |

## 9. 工具链

- clang 22 + libstdc++ 15（`std::expected`/`std::generator`/ranges 齐备）
- **没有 `import std`**：libstdc++ 不提供标准库模块。标准库一律在 global module
  fragment（GMF）里 `#include`；header units（`import <vector>;`）C++23 已弃用，
  禁止。后果：modules 编译防火墙只护住自家代码，标准库头成本保留——接受，
  别为 `import std` 换 libc++（那是另一个泥潭）。
- CMake ≥ 3.30（原生 `FILE_SET CXX_MODULES`）+ Ninja
- `-std=c++23 -Wall -Wextra`（M1 起 `-Werror`）；`./build.sh asan` 跑 sanitizer
- 平台：x86-64 为主，aarch64 预留（M9 前不写第二套后端）

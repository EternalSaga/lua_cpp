# lua_cpp — 当前路线、缺口与重开条件

> 2026-12-30 重写：只保留现行里程碑、架构口径、已知缺口与重开条件。
> 历史开工流水账（M1–M8 逐波记录、早期性能实验与已办清单）原文见
> `git:PLAN.md`（2026-12-30 前的版本）；现行规范见 `DIALECT.md`、
> `docs/规范-*.md`、`docs/FFI-方言手册.md` 与 `docs/adr/`。
>
> 项目定位：用 C++23 重写 Lua 5.5.1 的纯实验项目——**彻底的 0-based 方言**，
> modules / coroutines / ranges / concepts / `std::expected` / 严格 RAII-管根，
> GC 逐行照抄 `lgc.c`，FFI 重设计为类型化 extern，JIT 接缝第一天就留好。

---

## 0. 性能与验收口径

### 0.1 性能目标（2026-11-04 重定，以 CPython 为外部锚）

- 主判据：`本侧 / CPython ≤ 2.0x`（若该题 `参考Lua / CPython ≥ 0.8`，放宽到 3.0x）。
- 拉伸目标：真实程序回到参考 Lua **2.5x 以内**；`1.2x` 保留为最终愿望，不作验收线。
- 判据面 = `tools/perf/`（数字会漂，不进 `./test.sh`）；方法学见
  `tools/perf/README.md`。最近一次完整读数（2026-11-19，Ryzen AI MAX+ 392，
  clang 22.1.8 / RelWithDebInfo + ThinLTO）：微基准 19 格几何均值 **1.89x**
  （相对参考 Lua），Benchmarks Game 三题 **1.69–2.15x**，三题均过 CPython 底线。
- 当前弱项：`pcall` / `meta` / `coroutine`（调用、异常、元表路径）；若脚本量级
  成为瓶颈，再按 profile 决定下一刀，M9 JIT 独立立项。

### 0.2 已落地机制的当前结论（细节以专题文档为准）

- **§0.2b 选定类型 + 成员函数 + 三档所有权**：`Aggregate`（≤16B 平凡聚合）、
  `Boxed`（>16B 平凡值）、`Borrowable`/`Borrowed`（借用 + epoch）、
  `OwnedType`/`Owned`、`SharedType`/`Shared`/`SharedRef`、`Method<&T::f>`、
  `Close<T>` 均已落地；用法与已知边界见 `docs/FFI-方言手册.md` §4–§6、§11。
- **§0.2d 16B Value 实验（已关闭）**：`Value` 维持 32B，不追求 16B 降级；
  实验分支 `exp/16b-value` 未合入。收益与代价见 ADR-0008。
- **§0.2k 类型表与 Lua stub 生成器**：`tools/ffi/apigen.py`（`fields` /
  `stub` / `check` / `bind`）从 C++ AST + 运行时契约清单生成类型表注册与
  Lua 注解；语义来自 `--dump-contract`，参数名来自 `tools/ffi/sig_dump.cpp`；
  闸里 `apigen check` 逐字节比对。入口说明见 `README.md`「生成物」。
- **§0.2l embedding 严格全局与文件头策略**：`embed::State` 默认严格，免声明
  名单从当前 `globals` 现量推导；`--!strict` / `--!compat` 只能收紧；`lua.header`
  统一解析顶部 `--!` 指令，`State::set_header_policy` 在 AST 解析前裁决，
  `lua.data` 复用同一语法。规范见 `docs/规范-文件头与受控导入.md` 与
  `DIALECT.md` §6。
- **§0.2m 外部字段访问内联缓存**：`GETFIELD`/`GETTABUP`/`SETFIELD`/`SETTABUP`
  单态缓存（类型 id + 注册表代数 + `__index`/`__newindex` 仍是内建函数才命中）；
  命中后字段读约 10–20ns，未命中走元方法。说明见 `docs/FFI-方言手册.md` §5。

### 0.3 已关闭 / 不重开的方向

- 不追求与官方 Lua 的 C ABI / 字节码 / 源码兼容（这是方言，不是移植）。
- 不换 `luaS_hash` / 表布局（`pairs` 顺序与带洞表 `#t` 是可观测规格，ADR-0009）。
- 不做并发 GC / 多线程同一 `lua_State`（ADR-0003）；不做阶段一 JIT（M9 独立）。
- 不做隐式 table↔struct 转换 / `from_table<T>()` 反射；表访问走显式值拷贝或原始句柄。
- 不把类型推断结果注入 VM 运行时（静态校验器活在工具层；运行期可观测面不动）。
- `State::call` 维持宿主顶层调用，v1 不支持重入；事件/回调总线不在核心内建。

---

## 1. 宪法（代码评审按此执行，无豁免）

1. **0-based 一切索引，无例外**：表、字符串、C 栈槽、错误消息里的数据位置、
   源码行号/列号全 0-based（见 `DIALECT.md` §3.1）。
2. **GC 对象没有所有权**。RAII 只拥有根句柄与非 GC 资源；`__gc` / `__close`
   走 GC 终结队列，不用析构器实现。
3. **协程帧纪律**：跨挂起点的局部变量不得持有 GC 指针；根注册在 promise 成员里；
   每次恢复后重新 load 栈指针。
4. **错误双通道，一个转换点**：`Raise` 只允许在保护边界内抛出并在边界转 `expected`；
   宿主可见入口永远只走值通道（`Outcome` / `expected`）。
5. **C 函数永不 yield**；yield 只发生在解释器循环（它本身是 C++ 协程）里。
6. **GC 逐行照抄 `lgc.c`**：三色增量 + 分代 + ephemeron 弱表，非移动。
7. **FFI 类型化 + 属性化 + 零拷贝**：禁止隐式拷贝与表跨界（ADR-0008/0015）。
8. **解释器是参考实现**：未来 native 代码必须能在 safepoint deopt 回解释器状态
   并得到相同结果。

## 2. 核心技术决策（论证过程见 `docs/adr/`）

| 决策 | 选择 | 被否掉的替代 | ADR |
|---|---|---|---|
| 索引基 | 0-based 方言，测试套件机械转换 | 保留 1-based | 0001 |
| 协程 | 每个 Lua 协程 = 一个 C++ 协程；CallInfo 链手动管理 | 每调用一个协程帧 | 0002 |
| GC | 照抄 lgc.c，非移动，三色增量/分代/弱表 | ZGC 式并发/relocation | 0003 |
| RAII 边界 | 管根和资源，不管对象 | `unique_ptr<Table>` 式所有权 | 0004 |
| 错误 | Raise（构造/深层分配）+ expected，保护边界唯一转换点 | 全 expected / 全异常 | 0005 |
| FFI | 类型化 extern + 属性 + 零拷贝（ADR-0008/0015） | 保留 lua_CFunction 栈协议 | 0006 |
| 值模型 | `Value` = 32B，≤16B 数学类型/句柄非装箱 | 16B Value + 结构体装箱 | 0008 |
| 字符串/表 | hash 与布局逐位照抄；位置站点统一映射 | 换 hash / 重定义表语义 | 0009/0012 |
| 标准库 | 接口只放声明，实现进模块实现单元 | 接口内 `inline` 函数体扇出 | 0013 |
| 测试/负对照 | 参数外部化；共享库插件式变异，源码零插桩 | 源码插桩 / worktree 全建 | 0014/0016 |
| 文件头/导入/插件 | 头部策略 + `Lib::External` 收口 + 受控 `import(id)`；native 双重 opt-in | 放开 `package.loadlib` / 脚本任意见 `.so` | 0017 |

## 3. 模块架构（C++23 named modules，粒度宁粗勿细）

`src/` 模块清单（唯一真相源 = `CMakeLists.txt`）：

- 前端与数据：`lua.core` `lua.err` `lua.obj` `lua.num` `lua.str` `lua.lex`
  `lua.ast` `lua.proto` `lua.parse` `lua.code` `lua.dump` `lua.header` `lua.data`
  `lua.data_embed`
- 运行时：`lua.gc` `lua.state` `lua.ltm` `lua.vm` `lua.load`
- 库与宿主面：`lua.libs`（接口；实现 `src/lib/lua.libs.impl.cpp` 是模块实现单元，
  按普通 PRIVATE 源文件登记）`lua.ffi` `lua.vecmath`（数学库）
  `lua.embed`（宿主只许 import 这一个，`tools/hostsurface.py` 检查）
- 解释器/工具目标：`src/main.cpp`、`spikes/m7/*`、`tools/reftable/*`、`tools/ffi/*`

依赖方向：`core ← err ← obj ← {num,str} ← gc ← {lex,ast,proto} ← {parse,code} ←
state ← ltm ← vm ← load ← {libs,ffi,embed}`；`header`/`data` 零 VM 依赖，
`data_embed` 是显式桥。`state→vm→ltm→state` 用装配期函数指针接通。
`lua.embed` 的 `State::native_libs_` 声明在 `roots_`/`collector_`/`vm_` 之前，
保证析构序为 `alive_.reset()` → `~vm_()`（跑完 `__gc`）→ `~collector_()` →
`~roots_()` → `~native_libs_()`（`dlclose`）。

## 4. 里程碑与当前缺口

### 4.1 里程碑状态

| # | 内容 | 状态 |
|---|---|---|
| M0 | 骨架 / 工具链 / 宪法与 ADR | ✅ |
| M1 | 对象模型 + 分配器 + GC 照抄 | ✅ `gc_tests` |
| M2 | TString / UTable / 数字 I/O / 位置站点 | ✅ 四张差分网 |
| M3 | 词法 + 解析 → AST | ✅ `lexdiff` / `parsediff` |
| M4 | 字节码格式 + codegen + loader/dumper | ✅ `codediff` / `dumpdiff` |
| M5 | VM / 协程 / pcall / `__close` / `__gc` / 写屏障 | ✅ `vm_tests` |
| M6 | 标准库（含逐库裁剪与 debug 计数钩子） | ✅ 22 张差分网；库面 138/139，`debug.debug` 为 HOST 口子 |
| M7 | 新 FFI + CLI（REPL / SIGINT）+ 四件硬隔离 + 契约清单与离线校验 | ✅ 见 README 与 FFI 手册 |
| M8 | 官方测试套件转换与 `m8diff` | 降门/全门均 **25/34 PASS、0 DIFF**；明细见下 |
| M9 | baseline copy-and-patch JIT | 另立项 |

**M6 定位**：标准库是面向差分测试的薄壳，实际部署能力来自宿主 FFI；但两处是规格
不是质量：`lstrlib` 保持字节语义（不引 Unicode 库），UTF-8 内核属于 `utf8lib`
（已定 simdutf 方向）。逐库裁剪见 `Lib` 位掩码（`Lib::External` 不含 `Load`）。

**M8 账本（当前）**：两档均 25 PASS、0 DIFF。降门 GATED =
`api big code main memerr`；全门 GATED = `api attrib code main memerr`
（`api`/`code`/`memerr` 在 ltests 门后；`attrib`/`main` 的能力差每次现量）；
`bwcoercion`/`tracegc` = MODULE（已被 PASS 文件加载，派生边会检查）；
`all` = HARNESS；`heavy` = MEMLIMIT。

### 4.2 当前缺口与重开条件

| 事项 | 现状 | 重开条件 |
|---|---|---|
| M8 收尾 9 个文件 | 两档 25/34；GATED/MODULE/HARNESS/MEMLIMIT 如上 | 产品要求官方套件 100% 或外部脚本完整 5.5 兼容时：编译/挂接 ltests 测试版解释器与测试 C 模块，补 `package.loadlib`/searcher C 能力或扩展受控 native 通道；在此之前不把 `package.loadlib` 放开 |
| 编辑器档与 CLI 装配对齐 | `luapp-lsp`/`luapp-dap` 直接装配 `state::VM` + `libs::open(vm, Lib::All)`，不装 `vecmath`；CLI 已装 `vecmath` | 编辑器需要运行/补全 `vec3/vec4/mat4`、或要收窄标准库档位时，裁决是否迁到 `embed::State` 以及 `vecmath` 是否并入 `embed` / `Lib::External` 白名单 |
| `lua.vm` 编译扇出 | `lua.libs` 已按 ADR-0013 分离；改 `lua.vm` 仍扇出到消费者（同种病在上一层） | negctl/增量构建耗时重新成为瓶颈时，先量 `lua.vm` 跨模块使用面，再决定是否拆接口 |
| native `.so` 接入 Knodax（RGL） | `lua_cpp` 独立构建默认 `lua_core` SHARED 并验证 `test_native_mod.so`；RGL 子项目默认 `LUACPP_PLUGIN_RIG=OFF` 仍静态链 | RGL 真正启用运行期 native 模块时必须统一为单份共享 `lua_core`（或统一符号归属），避免插件链入第二份静态核心；这是链接拓扑前置，不是 ABI 兼容承诺 |
| native 模块热卸载/热重载 | 当前插件与 `State` 同生共死：`__gc` 跑完才 `dlclose`；`State` 存活期间不卸载 | 需要帧边界 unload/reload 的 C++ 脚本 `.so` 时，先设计对象引用计数/退出条件，再改生命周期（不能只靠 `dlclose`） |
| 契约 B 静态检查 | `invalidates_borrows` 靠宿主声明；没有扫函数体（`destroy`/`erase`/`remove`）的静态检查 | 宿主 extern API 面扩大或出现漏标事故时，按 RGL `tools/checks` 形状加扫描工具 |
| C++ 对象持有 Lua 值 | shared/owned 控制块不 trace 任意 C++ 成员里的 `LuaValue`/函数；`SharedObject<T>` 不强制继承；别名共享 box 的 `close` 语义已知 | ECS/玩法对象需要持久持有 Lua 回调/值时，迁到 UData uservalue/registry，或加显式 trace 钩子 |
| 性能下一刀 | 解释器相对参考 Lua 约 1.7–2.15x，弱项在 `pcall`/元表/协程 | 实际 profile 证明 Lua 成为帧瓶颈时再动；优先按 `tools/perf` 复测，M9 JIT 仍独立立项 |
| 配置层 0-based 迁移（RGL 侧） | 非 lua_cpp 核心缺口；宿主配置迁移与编号字段人工分类在 RGL 推进 | RGL 要迁移配置 `.lua` 时按 `../../docs/脚本长期规划.md` 执行，并逐值对拍照旧 |

## 5. 测试策略

**唯一入口 `./test.sh`**（`check` / `quick` / `full` / `negctl` / `selftest`），
网清单从磁盘派生（`netcheck.py --nets`），当前 22 张差分网；`test.sh` 的
`UNIT_NETS` 是 10 张单测网，另有宿主机验收与工具闸（详见 `README.md` 与
`AGENTS.md` §2）。关键判据：

- **差分对拍**：两侧同一语义程序（可经索引映射）逐字节比对；参考侧必须用固定
  hash 种子的 `refrun`，否则 `pairs`/`#t` 每进程漂移。
- **压力/内存档**：`--gc-stress --inv-check`、`--gc-gen`、`--load-gc-stress`、
  `--max-mem` 与 `memcap.py`（帽按现量基线生成，不写死梯子）。
- **负对照**：`negctl.py` 共享库变异（不插桩、不改源码，只重编被改 TU + 重链
  `liblua_core.so`）；每条机制配"摘掉必挂"探针，锚点静态预检进 `check`。
- **m8diff**：降门与全门两档都进 `full`；asan 档同样跑，账本查 MODULE 派生边与
  内存帽；`--negctl` 自检 12 格。
- **契约/生成物**：`ffisigcheck.py`、`fficontract.py`、`apigen.py check`、
  `shape-reconcile`、`hostsurface.py` 均在闸里；缺 libclang 判红不跳过。
- **参数外部化**：`tools/reftable/testconfig.toml` 只管跑多少/跑多久/探针表；
  expected、映射、锚点、ASan 形状等判据不可配。

## 6. FFI 设计原则（细节见 ADR-0008/0015 与 `docs/FFI-方言手册.md`）

- 两条通道：脚本通道（双向、低频、重鲁棒）与加速通道（Lua→C++ 批量内核，
  跨界次数 O(系统数) 而非 O(entity 数)）。
- 批量 kernel 由 C++ 写死；不把表达式/闭包传给通用 kernel。
- 表永不跨界：无隐式 table↔struct 转换；宿主读表走显式 `LuaTable` 原始访问。
- 类型身份来自 C++ 类型（短名全局唯一）；借用由 epoch 失效，毁对象函数声明
  `invalidates_borrows`；`Result<T,E>` 失败返回 `(nil, code)` 且错误载荷为枚举。
- 宿主拿不到 `VM`，只拿 `embed::State`；`Raise` 不上宿主栈。

## 7. JIT 接缝（今天付最小成本，M9 兑现）

1. `Error` 载荷含 `DeoptReason`；保护边界把 Raise 转 expected。
2. GC 非移动；热字段 `static_assert(offsetof(...))` 即布局契约。
3. 栈槽之上不加抽象层；native 帧可直接寻址热循环栈槽。
4. VM 循环回边收敛到单一处（未来 safepoint 轮询点）。
5. 解释器状态 = (CI 链, 栈槽) 二元组，可在任意 safepoint 序列化/重建。

## 8. 风险登记册（现行）

| 风险 | 缓解 |
|---|---|
| 改动核心/GC 破坏隐含不变量（根、屏障、栈顶、`__close`） | 差分网 + ASan 双构建 + 压力档 + `negctl` 负对照；新机制先补判据 |
| native `.so` 生命周期/符号归属 | `native_libs_` 析构序 + ASan 析构用例；单份共享核心；同树同工具链，无稳定 ABI 承诺 |
| 宿主扩展 API 膨胀/静态契约漏检 | 契约清单由注册表现场生成；`fficontract`/`ffisigcheck`/`apigen check` 与 `llbuild` 一致 |
| C++ 对象藏 Lua 引用造成 GC 漏标 | 文档明确边界；需要时用 UData uservalue/registry 或 trace 钩子（见 §4.2） |
| 性能退化/测量漂移 | `tools/perf` A/B 交替取 min；短格噪声门槛；性能不进 CI 硬阈值 |
| 官方套件覆盖盲区 | `m8diff` 双门档 + 逐文件账本；GATED/MODULE 每次现量，不用认领替代能力差 |

## 9. 工具链

- 当前实测：clang 23.1.6 / CMake 4.3.6 / Ninja 1.13.2（最低要求 CMake ≥ 3.30，
  跟随 PATH 的 `clang++`；跨步骤不要混编译器版本，`.pcm` 跨版本不兼容）。
- **没有 `import std`**：标准库一律在 `.cppm` 的 global module fragment 里
  `#include`；header units 不用。
- `-std=c++23 -Wall -Wextra`；`./build.sh asan` 跑 ASan+UBSan；构建与测试入口
  见 `README.md` / `AGENTS.md`。
- 平台：x86-64 为主，aarch64 预留（M9 前不写第二套后端）。

# lua_cpp

用 C++23 重写 Lua 5.5.1 的纯实验项目：**彻底的 0-based 方言**，
modules / coroutines / ranges / concepts / `std::expected` / 严格 RAII-管根，
GC 逐行照抄 `lgc.c`，FFI 重设计为类型化 extern，JIT 接缝第一天就留好。

- 计划、现状与重开条件：[PLAN.md](PLAN.md)
- 方言规范：[DIALECT.md](DIALECT.md)
- FFI 方言手册：[docs/FFI-方言手册.md](docs/FFI-方言手册.md)
- C++ 读取 Lua table：[docs/host-table.md](docs/host-table.md)
- 文件头策略、外部沙箱与受控导入：[docs/规范-文件头与受控导入.md](docs/规范-文件头与受控导入.md)
- 宿主回调句柄 / extern 上下文：[docs/规范-宿主回调与extern上下文.md](docs/规范-宿主回调与extern上下文.md)
- 可编辑数据表（序列化/反序列化/修改）：[docs/规范-数据表序列化与修改.md](docs/规范-数据表序列化与修改.md)
- 决策记录：[docs/adr/](docs/adr/)

## 构建与测试

```sh
./build.sh            # clang++ + CMake + Ninja，构建 + 冒烟
./build.sh asan       # ASan + UBSan
```

要求：clang++（当前实测 23.1.6）、CMake ≥ 3.30、Ninja、libstdc++ 15 +
Boost 头（探针宿主用 `Boost.DLL`，头文件库）。**没有 `import std`**——标准库一律在 `.cppm` 的 global
module fragment 里 `#include`（PLAN §9）。

**测试只有一个入口 `./test.sh`**，网清单从磁盘派生，不手抄：

```sh
./test.sh check       # 完整性 + 资产预检（秒级，不建不跑）
./test.sh quick       # + 常规构建 + 全部单测/宿主/工具闸 + 差分网 + m8diff
./test.sh full        # + asan 双构建 + 全部网×2 + 全门 m8diff
./test.sh negctl      # 负对照（共享库变异：每条只重编被改 TU + 重链核心）
./test.sh selftest    # 测试入口自己的负对照
```

提交门槛是 `full` 全绿；push 门槛是 `negctl` 全绿（`tools/install_hooks.sh`
装 pre-push 钩子）。负对照回答的是"这些网真的会响吗"：一个不可能失败的检查
比没有检查更糟。

参考源码与官方测试套件随仓库放在 `reference/`（Git LFS 跟踪：
`lua-5.5.1-src.tar.gz`、`lua-5.5.1-tests.tar.gz`）；`tools/build_ref.sh` /
`tools/fetch_tests.sh` 默认从本地包解压到 `/tmp/opencode`，不再联网下载。
首次 clone 后先 `git lfs pull`。参考侧**必须**用 `tools/reftable/refrun`
（固定 hash 种子），不然 `pairs` 顺序与带洞表的 `#t` 每进程都不同。

## 状态

| 里程碑 | 内容 | 状态 |
|---|---|---|
| M0 | 骨架 / 工具链 / 宪法与 ADR 落地 | ✅ |
| M1 | 对象模型 + 分配器 + **GC 照抄**（三色增量 / 分代 / 弱表与 ephemeron / 终结队列） | ✅ `gc_tests` |
| M2 | TString（hash 逐位照抄）/ UTable（0-based 混合哈希重推）/ 数字 I/O / 位置站点 | ✅ 四张差分网 |
| M3 | 词法器 + 解析器 → AST（arena、平凡析构、解析期语义检查） | ✅ `lexdiff` / `parsediff` |
| M4 | 字节码格式（版本 0xD5）+ codegen + loader/dumper + CLI 严格档 | ✅ `codediff` / `dumpdiff` |
| M5 | VM：协程 / pcall / 可恢复 `__close` / yield 穿 pcall / `__gc` / 写屏障 | ✅ `vm_tests` 370+ |
| M6 | 标准库：base / string / utf8 / table / math / io / os / debug / package | ✅ 22 张差分网 |
| M7 | 新 FFI + CLI（REPL / SIGINT）+ 四件硬隔离 + 契约清单与离线校验 | ✅ 见下 |
| M8 | 官方测试套件转换（`tools/m8/m8diff.py`） | 25/34 同形、**0 个 DIFF**；余下是显式登记的 GATED / MODULE / HARNESS / MEMLIMIT |
| M9 | baseline copy-and-patch JIT | 另立项 |

2026-11 至 12 月增补（均已落地并进闸）：`lua.data` 数据表序列化/修改、
宿主回调与 extern 上下文、类型表 / Lua stub 生成器、`lua.header` 文件头策略、
`Lib::External` 收口与受控 `import(id)`、显式 opt-in native `.so` 加载、
`vecmath` 进标准 CLI。

单测网（`test.sh` 的 `UNIT_NETS`，10 张）：`gc_tests` `str_tests` `num_tests`
`lex_tests` `parse_tests` `dump_tests` `code_tests` `vm_tests` `data_tests`
`data_bridge_tests`。另有宿主机验收 `ffi_host` / `object_host` / `table_host` /
`multivm_host` / `vecmath_cli` / `vecmath_selftest`，以及工具闸
`ffisigcheck` / `fficontract` / `apigen` / `replcheck` / `sigintcheck` /
`shape-reconcile`。差分网（逐层对参考）：
`difftest` `floatdiff` `strdiff` `lexdiff` `parsediff` `dumpdiff` `codediff`
`vmdiff` `orderdiff` `matchdiff` `mathdiff` `namediff` `tablediff` `basediff`
`weakdiff` `dbgdiff` `clidiff` `iodiff` `osdiff` `packdiff` `utf8diff` `memcap`。

M8 的账本不是"多少文件全过"：`PASS` / `MODULE`（单跑无输出但被某张 PASS 网
加载）/ `GATED:<原因>`（ltests 门后、CLI / C 模块能力差——**每次现量**）/
`HARNESS` / `MEMLIMIT` / `UNCLASSIFIED`（判红）。`--gate=full` 与默认降门档都跑，
档位名打在汇总行上。

## 嵌入形状（M7 的窄接口）

宿主只许 `import lua.embed`（`tools/hostsurface.py` 机器检查）。最小闭环：

```cpp
import lua.embed;

struct World { /* registry / physics world / ... */ };
enum class BodyId : std::uint32_t {};
enum class Err : std::int32_t { none, no_slot };
using BodyResult = lua::ffi::Result<BodyId, Err>;

// 宿主对象作为上下文，脚本看不到它（不是全局、也不是脚本参数）
static BodyResult spawn_box(World& w, double x, double y, double z);

lua::embed::State st{lua::embed::Lib::External};   // 外部脚本档：不给 io/os/debug/package
st.Scalar<BodyId>("BodyId");
st.Scalar<Err>("Err");
st.Extern("spawn_box", world, &spawn_box);

// 装载期：取出函数句柄（一次）
auto setup = st.run_values(source, "@physics.lua");
auto onFrame = *setup.values[0].as_function();

// 每帧：类型化实参，零重解析、零全局表写
st.set_budget(20'000);                 // 每帧 CPU 配额
st.set_memory_limit(8u << 20);         // 堆上限
auto out = st.call(onFrame, std::int64_t(frame), 1.0 / 60.0);
if (!out.outcome.ok) log(out.outcome.message);   // 值通道：不抛 C++ 异常
```

- **错误永远是返回值**（`Outcome`）：`error()`、语法错误、指令预算、堆上限、
  宿主异常都走同一条路；`Raise` 不许出现在宿主的栈上。
- **`State::call` 不可重入**：从 extern 里再调它返回
  `"State::call is not reentrant"`，外层调用正常结束（v1 刻意不做重入）。
- **句柄不会悬垂**：`LuaFunction` / `LuaValue` / `LuaTable` 共用一套根槽，
  State 析构后 `valid() == false`，调用返回点名原因的错误。
- **契约清单是机器可读的**：`st.dump_contract()` 从注册表现场生成；
  `tools/fficontract.py` 扫脚本调用点验名字 / 实参个数 / 字面量冒充外部类型。
  extern 的宿主上下文**不进**脚本可见签名，清单里只多一个 `has_context` 标记。
- **四件硬隔离**：白名单库、默认严格全局、每帧指令预算、堆上限。
  验收脚本 `tests/m7/external_acceptance.sh` 四件同时在场跑一份外部样例。
  严格全局（ADR-0011）**embedding 与 CLI 同一档**：未声明的全局读写都报错，
  免声明名单从当前 `globals` 现量推导（宿主注册的 extern / 标准库 / `_G`
  天然免声明）。`State::set_strict(false)` 退参考语义；首行 `--!strict` 只能
  **收紧**（`--!compat` 不能放宽宿主策略），错误行号不受 pragma 影响。
  探测某个全局不存在要写 `rawget(_G, name)`——直接写 `io == nil` 在严格档是
  parse error（名字不在名单里通常是笔误，这正是 strict 要拦的）。

## 生成物：类型表与 Lua stub

手抄的字段表和 `---@param` 注解由 `tools/ffi/apigen.py` 从 C++ AST 生成：

```sh
python3 tools/ffi/apigen.py fields   # 类型表 → tests/ffi_shapes/api_registration.gen.hpp
python3 tools/ffi/apigen.py stub     # Lua 注解 → tests/m7/api_stub.lua
python3 tools/ffi/apigen.py check    # 闸里跑：重新生成 + 逐字节比对
```

两个来源，职责不重叠：

- **语义**（脚本侧名字、arity、返回值、可失败、所有权、`has_context`）来自
  运行时契约清单（`<producer> --dump-contract`）——注册表是唯一真相源；
- **参数名**只能来自 AST（`tools/ffi/sig_dump.cpp`，libclang）。C++ 的函数指针
  类型里没有参数名，手写名字表就是要消掉的那种硬字符串。

所有权档按**尺寸**推导：≤16B 走 `Aggregate`，>16B 走 `Boxed`。非平凡类型会在
生成物的 `static_assert` 上编不过——那需要手写 `Borrowable`/`Owned`/`Shared`，
所有权是策略，工具不猜。两个策略注解：`/// @lua name` 改脚本侧名字，
`/// @ffi skip` 让某个类型/函数不进生成物。

生成物**不进手改**：闸里的 `apigen check` 重新生成后逐字节比对，改头文件不改
生成物（或改注册点不改 stub）都会红；缺 `sig_dump`（没装 libclang）判红而不是
跳过。

## 已知限制（最常撞的几条）

- 标准库是**面向差分测试的薄壳**；生产路径走 FFI。`lstrlib` 保持字节语义。
- `math.random` 用自己的确定性引擎，不与参考逐位同形（`randomseed()` 仍可复现）。
- `table.sort` 在 n > 128 时可能启用随机主元，这一档不进差分网（n ≤ 128 逐位对拍）。
- `table.create` 的巨大容量上限受本侧 `Value[]` 内存口径限制（两侧行为在可行量级内同形）。
- 一台 VM 单线程；协程是协作式的。同一线程可以并存多台 VM，但对象不能跨过去。
- extern 上下文 v1 只支持自由函数 `R(*)(C&, A...)`（无捕获 lambda 加 `+` 也行）；
  **成员函数指针**留作后续语法糖（Itanium ABI 上 16B，且虚函数里是 vtable 偏移）。
- 严格全局是**宿主入口的编译期策略**，不是沙箱边界：`load()` 出来的 chunk 仍按
  参考语义解析（差分网需要这一档）。`Lib::External` 不含 `Load`，且
  `embed::State` 构造时会清空动态加载钩子；`--!` 文件头策略在解析 AST 前裁决
  （见 `docs/规范-文件头与受控导入.md`）。

更细的偏差与"为什么"在 [AGENTS.md](AGENTS.md) 的「已知偏差 / 边界」与 [PLAN.md](PLAN.md)。

## 许可证

本项目以 GNU General Public License v3.0 发布，全文见 [LICENSE](LICENSE)。
其中移植/改写自 Lua 5.5.1 的部分保留 Lua 的 MIT 许可声明，见
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

# AGENTS.md — 在这个仓库里工作

**lua_cpp**：Lua 5.5.1 的 C++23 重写，**彻底的 0-based 方言**。不是移植，是方言：
语言语义层没有任何 1-based 例外。最终验收标准是**转换后的官方测试与参考逐字节
对得上**。

## 真相来源（冲突时以这些为准）

- `DIALECT.md` — 0-based 规范（表、字符串、`select`、`ipairs`、`#t`、错误位置、全局声明）
- `PLAN.md` — 当前路线、里程碑、缺口与**重开条件**（已作废结论也在此；历史流水账见 `git:PLAN.md`）
- `docs/adr/` — 架构决策，尤其 `0009`（字符串/hash 可观测面）、`0011`（默认严格、
  `global` 逐 chunk 生效）、`0015`（FFI 类型映射/插件）、`0017`（文件头/受控 import/native）
- 现行契约：`docs/FFI-方言手册.md`、`docs/host-table.md`、`docs/规范-*.md`
- **代码、测试与生成物是最终裁决**；文档与事实矛盾时就地改文档，别留双层结论。

## 不可谈判的四条

1. **0-based 无例外。** 表、字符串、C 栈槽、错误位置、源码行/列全 0-based，
   行号哨兵是 `-1`。遇到具体函数该不该改，答案永远是"改"。
2. **差分对拍是命根子。** 可观测行为必须与参考逐字节一致（经索引映射后）；
   范围由 ADR-0009 界定（含 `pairs` 顺序与带洞表 `#t`）。
3. **每个正向断言都要配"机制缺席必挂"的负对照。** 不可能失败的检查比没有检查更糟。
   新机制同步补正反用例与 `negctl` 变异；先手工验"摘掉后真的变了"，再登记。
4. **提交门槛 = `./test.sh full` 全绿；push 门槛 = `./test.sh negctl` 全绿。**
   变异构建与执行约 7 分 25 秒（346 条），由 pre-push 钩子承担；装钩子：
   `tools/install_hooks.sh`（每个 clone/worktree 各装一次）。

## 构建与验证

**测试只有一个入口 `./test.sh`**，网清单从磁盘派生（`tools/reftable/netcheck.py --nets`），
不手抄名单（新增网须同步磁盘与 `testconfig.toml`，`netcheck` 双向核对）：

```bash
./test.sh check      # 完整性与资产预检（秒级，不建不跑）
./test.sh quick      # 常规构建 + 单测/宿主/工具闸 + 22 张差分网 + m8diff
./test.sh full       # + asan 构建 + 上述网×2 + 全门 m8diff   ← 提交门槛
./test.sh negctl     # 共享库变异 5 路并发                   ← push 门槛
./test.sh selftest   # 测试入口自己的负对照
```

- 单测网 = `test.sh` 的 `UNIT_NETS`（10 张：`gc/str/num/lex/parse/dump/code/vm/
  data/data_bridge`）；另有宿主验收（`ffi_host`/`object_host`/`table_host`/
  `multivm_host`/`vecmath_*`）与工具闸（`ffisigcheck`/`fficontract`/`apigen`/
  `replcheck`/`sigintcheck`/`shape-reconcile`）。
- `m8diff` 降门/全门均 25/34 PASS、0 DIFF；GATED/MODULE/HARNESS/MEMLIMIT 是显式
  账本，不是认领。两档都进 `full`，asan 档也跑。
- 参考源码/官方测试套件随仓库在 `reference/`（Git LFS，先 `git lfs pull`）；
  `tools/build_ref.sh` / `tools/fetch_tests.sh` 从本地包重建到 `/tmp/opencode`。
  参考侧一律用 **`refrun`**（固定 hash 种子），别用 CLI。
- `tools/reftable/testconfig.toml` 只管跑多少/跑多久/探针表；**判据不可配**，
  推导值不落盘。自测：`testconfig_selftest.py`。
- 两个构建都是 `RelWithDebInfo` + `-DNDEBUG`，**`assert` 被编掉**：要响的检查走
  返回值/显式 abort，不靠 assert。
- `negctl` 走共享库插件工装（ADR-0016）：不插桩、不改源码树；每条只重编被改
  TU + 重链临时 `liblua_core.so`。**`.cppm` 里普通函数不写 `inline`**
  （`constexpr`/`inline constexpr` 除外）；模板里的运行期判定下沉到非模板核心
  函数，否则变异打不中。改源码后先跑 `python3 tools/reftable/negctl.py --static`。
- 正在执行的 `test.sh` / `negctl` 期间别改被它读的文件（脚本按偏移增量读取；
  正在跑的源码/脚本只读）。
- 详细事故史与方法论见 `git:AGENTS.md`（2026-12-30 前版本）、ADR-0014/0016 及
  RGL skills：`kdx-build`、`kdx-test-discipline`、`kdx-subagent-review`。

## 代码约束

- 符号在 `namespace lua`；模块用 `.cppm` + GMF `#include`，**没有 `import std`**，
  不用 header units。模块粒度宁粗勿细；依赖方向 `core ← err ← obj ← {num,str} ←
  gc ← {lex,ast,proto} ← {parse,code} ← state ← ltm ← vm ← load ← {libs,ffi,embed}`。
- `lua.libs` 接口只放跨模块真要用的声明，实现在 `src/lib/lua.libs.impl.cpp`
  （模块实现单元，按普通 PRIVATE 源文件登记，ADR-0013）；标准库内部函数不导出。
- `lua.embed` 是宿主唯一可 `import` 的窄接口（`tools/hostsurface.py` 检查）；
  宿主拿不到 `VM`、看不到 `Raise`。宿主入口一律值通道（`Outcome`/`expected`）。
- **错误双通道**：`Raise` 只在保护边界内抛出并在边界转 `expected`；构造函数/深层
  分配允许 `Raise`，但错误对象先入链、先挂根。CFn 契约：**结果写回 base，而 base
  同时是第一个实参槽**（先写结果再读实参必错）。
- 协程帧纪律：跨挂起点的局部不得持有 GC 指针；根在 promise 成员；恢复后重载栈指针。
  GC 算法/布局照抄 `lgc.c`（ADR-0003/0009）；新对象先挂根再可能触发分配。
- **不设计稳定 C ABI / ABI 兼容层**（都同树同工具链一起编译）；跨共享库只需守
  线程、生命周期与内存归属：native 插件与 `State` 同生共死，`native_libs_` 声明在
  `roots_/collector_/vm_` 之前，保证 `__gc` 跑完才 `dlclose`；`lua_core` 必须单份
  （独立构建默认 SHARED；RGL 子项目默认静态，启用 native 前须统一拓扑）。
- 标准库定位是面向差分测试的薄壳（生产路径走 FFI），但 `lstrlib` 保持字节语义、
  `utf8lib` 的 UTF-8 语义是规格，不许将就。
- 改用户可见行为同步更新现行规范/手册；新知识按 RGL `kdx-doc-placement` 五问路由，
  过期文档按 `kdx-doc-stale` 就地修。计划完结后沉淀成规范或删除（原文留 git），
  尾巴写进 `PLAN.md` 的重开条件，不在文档里留流水账。

## 已知偏差 / 边界（细节见所指文档）

- `math.random` 用本侧确定性引擎，不与参考逐位同形（可复现 seed）。
- `table.sort` n > 128 可能随机主元，不进差分网；n ≤ 128 逐位对拍。
- `table.create` 巨大容量受本侧 `Value[]` 内存口径限制（可行量级内同形）。
- 整数键的 `pairs` 顺序跨方言不可比（只对串键做顺序对拍）；参考键 `minI` 无方言像。
- `collectgarbage("count")` 绝对值不可对拍；绝对栈/C 栈深度阈值两侧不同，语料不钉死。
- `math.lua` 写死参考随机数种子的段落永远过不去（M8 转换时删）；见 `AGENTS` 历史或
  `git:PLAN.md` 的 M8 记录。
- 严格全局与 `--!` 文件头策略是宿主入口策略，不是沙箱边界；`Lib::External` 不含
  `Load` 并清空加载钩子，但 `load()` 出来的 chunk 仍按参考语义解析（差分网需要）。
- `State::call` v1 只允许宿主顶层调用（不可重入）；C++ 对象成员里的 Lua 值 GC
  看不见（放 UData uservalue/registry）；`SharedObject<T>` 不强制继承。
- native 模块：默认关闭，需 `set_native_import_enabled(true)` + resolver 返回
  `ResolvedNativeModule`；同树同工具链编译，无第三方 ABI 承诺；`State` 存活期间不卸载。

## 其他文档

- 现状/重开条件：`PLAN.md` · 0-based 规范：`DIALECT.md` · 决策：`docs/adr/`
- FFI 用法与坑：`docs/FFI-方言手册.md` · 宿主读表：`docs/host-table.md`
- 文件头/沙箱/import/native：`docs/规范-文件头与受控导入.md`
- 宿主回调/extern context：`docs/规范-宿主回调与extern上下文.md`
- 数据表序列化/修改：`docs/规范-数据表序列化与修改.md`
- 编辑器集成：`editors/README.md` · 性能装置：`tools/perf/README.md`

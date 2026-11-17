# 需求：宿主回调句柄（`LuaFunction` / `State::call`）与 extern 宿主上下文

> **状态**：需求 / 草案（2026-11-16 立）。**已实现（2026-11-17）**：
> `LuaFunction` / `CallArg` / `State::call`、extern 的两个 context 重载、契约清单的
> `has_context`、以及八条负对照全部落地。第一消费者 = RGL 的刚体物理脚本
> system（`physics_script`，已经在用本仓库的 FFI 跑通 `on_start` / `on_frame`）。
> 本文只写**要什么、API 长什么样、验收怎么判**；实现落点与顺序见 §8。
> 读完本文再看 [FFI-方言手册](FFI-方言手册.md) §1（两条通道的方向与量级）与
> ADR-0015 §11c（事件通道的既定形态）。
>
> **实现时定下的两处**（与本文原稿的差异，已实测）：
> - §3.1 的例子写的是**成员函数指针**，而 §3.2 的 API 是自由函数
>   `R(*)(C&, A...)`。v1 按后者落地：成员指针在 Itanium ABI 上是 16B（虚函数里
>   还是 vtable 偏移），塞进 lightuserdata 要么动 upvalue 布局、要么绕 ABI。
>   需要成员函数时写一行适配器，或直接用无捕获 lambda：
>   `Extern("f", ctx, +[](C& c, double x) {...})`。加成员指针那一档是后续语法糖。
> - extern 签名判定现在**拒绝普通引用**：否则 `C&` 会被 `decay` 成按值聚合体，
>   "上下文函数按无上下文注册"就能编过（运行期按值拷贝）。判据在
>   `tools/ffisigcheck.py` 的"必须编不过"格。
>
> **顺带补的洞（2026-11-17）**：`embed::State` 之前**没有严格全局**（只有 CLI
> 有），所以本文 §5.3 说的"四件隔离"里严格那一件在 embedding 路径上是空的。
> 现在默认严格、免声明名单从当前 globals 现量推导、首行 `--!strict` 只能收紧；
> 副作用与判据见 PLAN §0.2l。

---

## 0. 结论（先看这一段）

现在能用，但 RGL 的物理脚本 system 撞到了两个**宿主侧**缺口：

1. **C++ 没有「持有并调用一个 Lua 函数」的句柄**。现在只能每帧
   `State::run("on_frame()")`，于是每帧都重新走一遍 lexer / parser / AST / Proto
   的分配。RGL 当前的脚本只有一个函数、开销被渲染帧盖住了，但这不是脚本 system
   该有的形状，也无法把 `frame` / `dt` 作为**类型化实参**传进去（现在只能写全局再读）。
2. **`State::Extern` 没有宿主上下文参数**。extern 是裸函数指针，拿不到 `this`，
   RGL 只能放一个文件静态 `g_context` 指向宿主对象；这条被 RGL 的 ECS「全局可变状态」
   护栏当场点名，最后登记进基线。不是崩溃，但是一个**本不该存在的全局**。

这两个都补上之后：

- RGL 可以在装载期取出 `on_frame` 的 `LuaFunction`，每帧 `call(fn, frame, dt)`，
  **零重解析、零格式化字符串、零全局表写**；
- RGL 可以 `st.Extern("spawn_box", *this, &PhysicsScript::ffi_spawn_box)`，
  删掉 `g_context` 与那条 ECS 基线例外；
- 对 lua_cpp 自身：FFI 从「脚本调宿主」补成**双向**，且不破坏既有
  `Extern(name, fn)` / `run` / `run_values` 的任何语义。

---

## 1. 第一消费者：RGL 物理脚本 system 的现状

RGL 的 `physics_script` 已经用本仓库的 FFI 跑通（不是纸面需求）：

```cpp
// 现在的形状（每帧）：
lua::embed::State state{lua::embed::Lib::External};
// 启动期
state.run(source, "@physics_demo.lua");
auto g = state.run_values("return _G", "@physics_globals");       // 拿全局表
// 每帧
globals.set("action_throw", actions.throwBall);                   // 全局表写
globals.set("action_push", actions.pushTower);
globals.set("frame", frameIndex);
globals.set("dt", 1.0 / 60.0);
state.run("on_frame()", "@physics_frame");                        // 重新解析
```

已经实测可用的 FFI 面（全部跑过，`errors=0`）：`Scalar<enum>`、`Aggregate<struct>`
+ 字段、`Extern` 的 `double` / `bool` / `int64_t` / `string_view` / 枚举 / 聚合体 /
`Result<T,E>` / `Result<void,E>`，以及宿主读回聚合体（`body_position` → `.x/.y/.z`）。
**没有发现 correctness bug。** 两个缺口都是宿主侧 API 的形状问题。

---

## 2. 需求 A：`LuaFunction` + `State::call`

### 2.1 目标形态

```cpp
// 装载期：取出函数句柄（一次）
auto r = state.run_values("return on_frame", "@physics_demo.lua");
std::optional<lua::embed::LuaFunction> onFrame =
    r.values.empty() ? std::nullopt : r.values[0].as_function();

// 每帧：类型化实参，直接调用（零重解析）
auto out = state.call(*onFrame,
    lua::embed::CallArg{frameIndex},
    lua::embed::CallArg{1.0 / 60.0});
if (!out.outcome.ok)
    log(out.outcome.message);
```

### 2.2 API

```cpp
namespace lua::embed {

/// 一个被宿主根住的 Lua 函数值。可拷贝/移动；State 析构后自动失效（不悬垂）。
class LuaFunction {
 public:
  bool valid() const;             // State 还活着且函数仍被根住
  explicit operator bool() const { return valid(); }
  // 可选（见 §7 开放问题）：std::string_view debug_name() const;
 private:
  std::shared_ptr<detail::Root> root_;
  std::weak_ptr<detail::Liveness> live_;
  friend class State;
};

/// 一次调用的实参。设计目标是**栈上、零堆分配、无类型擦除开销**。
class CallArg {
 public:
  CallArg(bool v);
  CallArg(std::int64_t v);
  CallArg(double v);
  CallArg(std::string_view v);        // 调用期内有效（VM 当场 intern）
  CallArg(const LuaValue& v);         // 必须与目标 State 同源
  CallArg(const LuaTable& v);         // 必须与目标 State 同源
  CallArg(const LuaFunction& v);      // 必须与目标 State 同源
  // 不提供 int / float / std::string 隐式入口：避免 int64/double 两义与隐式分配。
 private:
  std::variant<bool, std::int64_t, double, std::string_view,
               LuaValue, LuaTable, LuaFunction> value_;
};

/// 调用一个 Lua 函数（**宿主顶层入口**；见 §2.4 重入约束）。
/// - 成功：values = 脚本全部返回值（已根住，可活过 collectgarbage）
/// - 失败：outcome.ok == false，message 带函数源码位置
/// - 实参个数/类型错 = Lua 错误（值通道），不抛 C++ 异常
RunResult State::call(const LuaFunction& fn,
                      std::span<const CallArg> args = {});

// 便利重载：实参少时栈上数组，不强制调用方写 span。
template <class... A>
RunResult call(const LuaFunction& fn, A&&... args);
```

### 2.3 语义（逐条都要有判据）

| 条目 | 规定 |
|---|---|
| **根** | `LuaFunction` 与 `LuaValue` / `LuaTable` 同一套根槽；`collectgarbage` 不会回收它。 |
| **生命周期** | State 析构后 `valid() == false`；`call` 返回 `outcome.ok == false`（消息点名 State 已销毁），**不崩溃、不读悬垂**。 |
| **同源** | `CallArg` 里的 `LuaValue` / `LuaTable` / `LuaFunction` 必须来自同一个 State。跨 State = `outcome.ok == false`（或注册期 abort；二选一，见 §7）。 |
| **错误** | 函数体 `error()`、调用错类型、参数个数错 → 全部进 `Outcome`；调用后 `State` 回到 `idle()`（frames=0/top=0），下一次调用照常。 |
| **返回值** | 全部返回值按位置进 `RunResult.values`（0-based 方言，`values[0]` = 第一个）。 |
| **重入** | v1 **只允许宿主顶层调用**：`call` 内先看 `idle()`；不在静止态（例如从 extern 里再调 `call`）= 返回 `outcome.ok == false`，消息 `"State::call is not reentrant"`。不要 abort（宿主可能只是在写一个诊断探针）。 |
| **线程** | 与 VM 相同：单线程；`call` 不做锁。 |
| **零分配承诺** | 实参走栈上 `std::array<CallArg,N>` + `span`，**不分配**；返回值 0 个时 `RunResult.values` 为空 vector（libstdc++ 空 vector 不分配）。不得为「方便」把实参复制进 `std::vector`。 |

### 2.4 为什么 v1 不做重入

`State::run` 本身也是顶层入口。ADR-0015 的宿主边界是「值通道 + 拿不到 VM」，
而重入需要保证：

- 当前 `CallInfo` 链上有一个 **C 帧**（extern）仍在运行；
- 重入后 Lua 的 yield / `pcall` / `<close>` 收尾顺序仍然是确定的；
- 错误对象不能把外层的 C 帧栈搞乱。

这些都能做，但这是**第二刀**。v1 先返回错误，避免「看起来支持、实际在
`pcall` 里丢帧」那种最坏的半成品。判据：从 extern 里调 `call` 必须拿到
`not reentrant` 的值通道错误，且**外层调用仍正常返回**。

---

## 3. 需求 B：`Extern` 的宿主上下文

### 3.1 目标形态

```cpp
struct PhysicsScript {
  // 脚本可见签名：spawn_box(x, y, z, half, mass, friction) -> BodyId | nil, Err
  BodyResult ffi_spawn_box(double x, double y, double z,
                           double half, double mass, double friction);
  VoidResult ffi_throw();
};

// 注册期：context 是宿主对象；脚本看不到它
state.Extern("spawn_box", *this, &PhysicsScript::ffi_spawn_box);
state.Extern("physics_throw", *this, &PhysicsScript::ffi_throw);
```

### 3.2 API

```cpp
namespace lua::embed {

// 强类型上下文（推荐）：C& 只在宿主侧存在，脚本签名 = A...
template <class C, class R, class... A>
void State::Extern(std::string_view name, C& context,
                   R (*fn)(C&, A...), ffi::Attrs attrs = {});

// 裸 void* 上下文（C 互操作 / 类型擦除场景）
template <class R, class... A>
void State::Extern(std::string_view name, void* context,
                   R (*fn)(void*, A...), ffi::Attrs attrs = {});

// 既有重载不变（无上下文）
template <class R, class... A>
void State::Extern(std::string_view name, R (*fn)(A...), ffi::Attrs attrs = {});
}
```

### 3.3 语义

| 条目 | 规定 |
|---|---|
| **调用** | FFI 记录里存 `void* context` + 一个 `R (*)(void*, A...)` thunk；调用点先加载 context，再转成 `C&` 调 `fn`。 |
| **脚本可见面** | context **不是**脚本参数；`contract_json` / `fficontract` / `ffisigcheck` 的 arity 与参数表都**不含** context。注册表里加 `has_context: true` 标记。 |
| **生命周期** | context 必须活过 State（或至少活过所有调用）。v1 不提供 unregister；文档写明契约。 |
| **类型安全** | 强类型重载在编译期把 `C&` 固定进 thunk；不存在「注册时传 A 类型、调用时当 B 类型」的运行期路径。 |
| **空上下文** | `void*` 重载允许 `nullptr`（宿主自己判）；`C&` 重载不允许空。 |
| **线程** | 与 VM 相同：单线程；context 不做同步。 |
| **性能** | 一次指针 load + 一次寄存器传参；不得引入 `std::function`、捕获 lambda、堆分配或查表。 |

### 3.4 为什么不是 `std::function` / 捕获 lambda

- `std::function` 要类型擦除 + 可能堆分配，且每次调用多一层间接；
- 捕获 lambda 不能落到 `R (*)(A...)`，会逼 FFI 记录持有任意可调用对象，
  进而把「注册表 = 纯函数指针 + 上下文」这条简单性破坏；
- 上下文已经是「把 `this` 带进 extern」的最小机制。需要多个对象就注册多个
  extern 名，或让 context 指向一个包含多个子系统的宿主对象。

---

## 4. 性能分析与目标

### 4.1 当前 `run("on_frame()")` 的成本

每帧都发生：

1. lexer 扫描 `on_frame()`（约 11 字节）；
2. parser 建一个小 AST / Proto；
3. load 成 closure；
4. `try_call` 执行；
5. 每帧创建一个新 chunk 名（`"@physics_frame"`）与相关对象，给 GC 添垃圾。

RGL 实测（本机，headless，1500 帧物理 demo 总墙钟 0.9s）里这部分被渲染帧盖住，
但**它不是零**，而且随脚本数量/长度线性增长。更关键的是它**拿不到类型化实参**，
只能走全局表写（每帧 5 次 `LuaTable::set`）。

### 4.2 `State::call` 的成本

- 一次 `cpp→lua` 调用，手册实测 ≈ 64ns（会漂，只作量级参考）；
- 实参：`std::array<CallArg,N>` 在宿主栈上，`span` 传入；每个 `CallArg` 是
  variant（≤ 32B），不分配；
- 返回值：`RunResult.values` 为空时零分配；非空时每个返回值一个根（shared_ptr）；
- **没有 lexer/parser/AST/Proto**。

预期：同一个 `on_frame()` 的 `call` 路径比 `run("on_frame()")` 快一个数量级以上
（解析成本 ≫ 调用成本）。这是**待测**目标，不是已测结论：

- 在 `spikes/m7/ffi_bench.cpp` 加三臂（**待做**：本轮只落语义与判据，
  基准是报告项、不进 CI 硬阈值）：
  A. `run("on_frame()")` 每轮；
  B. `call(fn)` 每轮（0 实参）；
  C. `call(fn, frame, dt)` 每轮（2 实参）；
- 固定迭代 10k/100k，交替取最小值；报告 ns/call 与分配次数（可挂
  `operator new` 计数或 `mallinfo2`，与现有 FFI 基准同口径）；
- **不把绝对 ns 写进 CI 硬阈值**（机器会漂，FFI 手册 §1 已有同样警告）；
  硬判据是「B/C 不得比 A 慢」，以及「C 的实参路径不分配」。

### 4.3 extern 上下文的成本

一次额外 pointer load + 一次参数传递；应在 FFI 调用噪声内（< 1ns）。
微基准加一臂「同一 extern 无 context vs 有 context」，只报告、不设阈值。

### 4.4 不要做的优化（v1）

- 不做 inline cache / JIT 提升（`pure` 属性已经留着，JIT 是 M9）；
- 不为 `CallArg` 做小对象池（栈上已经零分配）；
- 不把 `RunResult` 改成回调式收集器（返回值通常 0–2 个，vector 够用）；
- 不做「按名查找函数」的缓存（`LuaFunction` 就是缓存本身）。

---

## 5. 验收与测试

### 5.1 正向

- `spikes/m7/ffi_host.cpp` 新增：
  1. 取 `on_frame` 的 `LuaFunction`，连续调用 3 次，Lua 侧 upvalue 计数器递增
     （证明是同一个 closure，不是每次新 load）；
  2. `call(fn, true/int64/double/string)` 四类实参各一格，脚本回显类型与值；
  3. 返回值 0 / 1 / 多值三格（`select('#', ...)` 或位置赋值）；
  4. 函数体 `error()` 后 `Outcome` 带位置，且下一次调用仍成功；
  5. State 析构后 `LuaFunction::valid() == false`，`call` 返回错误，不崩；
  6. 从 extern 里调 `call` → `not reentrant` 值通道错误，外层调用正常返回；
  7. 两个 extern 共享一个 context，各自改同一个计数器；
  8. 两个不同 context 的 extern 互不影响；
  9. `dump_contract()` 里 context extern 的 arity/params 不含 context。
- `tools/ffisigcheck.py`：
  - “必须编过”：`Extern(name, ctx, &fn)` 的 typed/void* 两种；既有无 context 形态；
  - “必须编不过”：把带 context 的函数按无 context 注册；把无 context 的函数
    按带 context 注册；`int` / `float` / `std::string` 等既有禁用类型仍编不过；
  - `int` 那条既有坑（曾被当聚合体）不能因新重载重新开口。
- `tools/ffi/reconcile.py`：context 不参与字段/签名对账；contract JSON 的
  arity 与 params 与脚本可见面一致。

### 5.2 负对照（`./test.sh negctl`）

每条都要能“摘掉机制必挂”：

- 摘掉 `LuaFunction` 的根 → `collectgarbage` 后调用报错/崩（必须在测试里
  显式 `collectgarbage`）；
- 摘掉 State-析构后的 liveness 检查 → 调用读悬垂（asan 档必须红）；
- 摘掉 `idle()` 重入检查 → 从 extern 里调 `call` 不再返回 `not reentrant`
  （允许它变成未定义行为不是判据，必须红）；
- 摘掉 context 传递（传 `nullptr`）→ 共享 context 的两个 extern 读到不同对象 /
  计数器不递增；
- 把 context 算进 contract arity → `fficontract` 对脚本调用点判错。

**实际落地的 7 条**（比上面多出的两条是把“存活”拆成了“诊断”与“安全网”）：
`lua-fn-liveness-message`、`handle-liveness-not-checked`（真正的 UAF 判据，
asan 档）、`call-reentrant-allowed`、`extern-context-dropped`、
`extern-contract-counts-context`、`extern-has-context-not-recorded`，外加把
`host-roots-not-marked` 的探针扩到 `ffi-host`（`LuaFunction` 与 `LuaValue`
共用根槽，不是新机制——这一点按实测登记，不假装它有独立的根路径）。

### 5.3 提交门槛

按本仓库 AGENTS §一：`./test.sh full` **和** `./test.sh negctl` 全绿才提交；
提交后 `git push origin master`。如果新增了网/基准，先确保 `netcheck` 的清单闭合
（磁盘 ↔ 配置层）与 `m8diff` 不受影响。

---

## 6. 兼容性与迁移

- `Extern(name, fn)`、`run`、`run_values`、`LuaValue`、`LuaTable` 的行为**一律不变**；
- 新增 `LuaFunction` / `CallArg` / `State::call` / 两个 context 重载；
- `lua.embed` 的公开面增加，消费者重编译；没有 `.so` 插件 ABI 承诺（插件仍未做）；
- RGL 侧的迁移验收：
  - `physics_script` 保存 `LuaFunction onFrame`，每帧 `call`；
  - `g_context` 与 `ecs_global_baseline` 里那条例外一起删掉；
  - 物理 demo 的三张截图（动作/复位）与 `just test` 全绿。

---

## 7. 开放问题（实现前定，别在代码里悄悄选）

1. **跨 State 实参**：返回 `Outcome` 错误还是注册期/调用期 `abort`？
   倾向：值通道错误（宿主可能只是拿错了句柄；abort 太硬）。
2. **`LuaFunction::debug_name`**：v1 是否要给函数一个 `chunk:line` 名字用于诊断？
   函数体内 `error()` 的位置已经由 VM 给出；宿主日志里只有句柄时，名字有帮助。
3. **`const C&` context**：v1 只支持 `C&`；只读 context 用 `C&` + 成员函数
   `const` 即可，是否值得加一个重载？
4. **`State::removeExtern` / 重绑**：v1 不做；插件/热重载出现时再定。
5. **`CallArg` 是否支持 `Owned<T>` / `Shared<T>` 句柄**：v1 先经 `LuaValue`
   传（如果句柄本身是 Lua 值）；不要为「所有类型都能当实参」开一个泛型口子。
6. **返回值上限**：`call` 默认取全部返回值；是否要 `call(fn, args, max_results)`
   以便热路径只取前 N 个？v1 先不做，`RunResult` 的 vector 已经够用。

---

## 8. 实现落点与顺序（给实现者）

1. **`src/embed/lua.embed.cppm`**
   - 把 `State::run_values` 里的「push 函数 + try_call + 收结果 + 生根」抽成
     私有 `call_impl`；
   - 新增 `LuaFunction`、`CallArg`、`State::call`；
   - `LuaValue::as_function()`（与 `as_table()` 同形）；
   - 复用 `detail::Root` / `detail::Liveness`，不要新造生命周期机制。
2. **`src/ffi/lua.ffi.cppm`**
   - `ExternInfo` 增加 `void* context`、`has_context`；
   - 新增 typed/void* 两个 `Extern` 重载 + thunk 模板；
   - 既有 `Extern(name, fn)` 走 `context = nullptr` 路径，行为不变；
   - `contract_json` 的 arity/params 跳过 context。
3. **`tools/ffisigcheck.py` / `tools/fficontract.py` / `tools/ffi/reconcile.py`**
   - 按 §5.1 加“必须编过/必须编不过”格；contract 对账。
4. **`spikes/m7/ffi_host.cpp`**：按 §5.1 加用例；**`spikes/m7/ffi_call_bench.cpp`**
   按 §4.2 加三臂。
5. **`./test.sh full` + `./test.sh negctl`**，再回来改 RGL 的
   `physics_script`（删 `g_context`、删基线例外、改用 `call`）。

### 8.1 一句话判据

> **`LuaFunction` 不是「又一个 LuaValue 包装」**：它证明的是「宿主可以在帧与帧之间
> 持有一个 Lua 函数，直接调用，且不重解析、不悬垂、不依赖全局表」。
> **extern context 不是「给全局开个口子」**：它证明的是「extern 可以携带宿主对象，
> 而脚本可见签名与 contract 里看不到它」。

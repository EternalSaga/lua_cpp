# 规范：宿主回调句柄与 extern 宿主上下文

日期：2026-12-30 ｜ 状态：现行规范（落地代码：`src/embed/lua.embed.cppm`、
`src/ffi/lua.ffi.cppm`）

本规范定义两件宿主侧能力：

1. **`LuaFunction` + `State::call`**：宿主在帧与帧之间持有一个被根的 Lua 函数，
   用类型化实参直接调用，**零重解析**，不依赖全局表写与源码拼接；
2. **extern 宿主上下文**：`Extern` 的强类型 `C&` 与裸 `void*` 重载，把宿主对象
   带进 C++ 函数，而**脚本可见签名与契约清单的 arity/params 里看不到 context**。

两者都不改变既有 `Extern(name, fn)` / `run` / `run_values` / `LuaValue` /
`LuaTable` 的语义。

## 1. `LuaFunction`

```cpp
class LuaFunction {
 public:
  LuaFunction() = default;
  bool valid() const;
  explicit operator bool() const;
};
```

- 由 `LuaValue::as_function()` 取得（返回 `std::optional<LuaFunction>`；非函数
  时为 `nullopt`）。`LuaFunction` 是值类型，可拷贝/移动；内部与 `LuaValue` /
  `LuaTable` 共用同一套宿主根槽（`host_roots`），`collectgarbage` 不会回收它。
- `valid()`：State 仍存活（存活令牌未过期）且根槽里仍是一个函数。
- **State 析构后**句柄自动失效：`valid() == false`，对它的 `call` 返回错误
  （消息点名 State 已销毁），**不读悬垂内存、不崩**。实现必须先判存活令牌、
  再碰根槽（负对照 `lua-fn-liveness-message` 与 asan 判据
  `handle-liveness-not-checked`）。

## 2. 调用实参 `CallArg` 与 `CallArgCompatible`

```cpp
class CallArg {
 public:
  CallArg(bool v);
  CallArg(std::int64_t v);
  CallArg(double v);
  CallArg(std::string_view v);   // 调用期内有效（VM 当场 intern）
  CallArg(const char* v);        // 精确入口，防止 "x" 选到 CallArg(bool)
  CallArg(const LuaValue& v);
  CallArg(const LuaTable& v);
  CallArg(const LuaFunction& v);
};
```

- 设计目标：**栈上、零堆分配、无类型擦除开销**。实参走
  `std::array<CallArg,N>` + `span`，不得复制进 `std::vector`；`std::string_view`
  的字节只需活过本次调用。
- **刻意不提供** `int` / `float` / `std::size_t` / `std::string` 的隐式入口：
  `int` 在 `int64_t`/`double` 之间两义，`std::string` 会引入分配。
- 便利重载 `State::call(fn, args...)` 用概念 `CallArgCompatible` 在**编译期**
  钉死白名单：`bool`、`std::int64_t`、`double`、`std::string_view`、`const char*`、
  char 数组字面量、`LuaValue`、`LuaTable`、`LuaFunction`。其余类型编不过。
- `CallArg` 内的 `LuaValue` / `LuaTable` / `LuaFunction` 必须与目标 State
  **同源**；跨 State 的实参是**值通道**错误（消息点名 `CallArg`），不是 abort。

## 3. `State::call`

```cpp
struct RunResult {
  Outcome outcome;
  std::vector<LuaValue> values;
};

RunResult State::call(const LuaFunction& fn,
                      std::span<const CallArg> args = {});

template <class... A>
  requires (CallArgCompatible<A> && ...)
RunResult State::call(const LuaFunction& fn, A&&... args);
```

语义（每条均有判据，见 `spikes/m7/ffi_host.cpp` 的 `check_call`）：

| 条目 | 规定 |
|---|---|
| 入口 | `call` 是**宿主顶层入口**（与 `run` 同档）；不做锁，与 VM 同为单线程。 |
| 校验顺序 | 先判句柄存活 → 同源 → 根槽里确为函数 → 重入 → 实参同源；任一失败返回值通道错误且恢复栈顶。 |
| 成功 | `outcome.ok == true`，`values` 为脚本全部返回值（0-based，`values[0]` 是第一个返回值；0 个返回值时为空 vector），每个返回值已生根。 |
| 错误 | 函数体 `error()`、调用错类型、参数个数错等都进 `Outcome`（不抛 C++ 异常）；错误消息带函数源码位置；失败时 `values` 为空。 |
| 重入 | v1 **只允许宿主顶层调用**。当前线程存在活的 `CallInfo`（例如从 extern 里再调 `call`）时返回 `outcome.ok == false`，消息 `"State::call is not reentrant"`；外层调用仍正常返回。判据是 `vm_.cis().empty()`，不是近似看栈顶。 |
| 同源 | 跨 State 的 `LuaFunction` 返回消息含 `different State` 的错误；跨 State 的 `CallArg` 返回点名 `CallArg` 的错误。 |
| 生命周期 | 句柄所属 State 析构后：消息点名 State 已销毁；不触碰已释放根槽（asan 判据）。 |
| 静止态 | 调用结束（成功或失败）后 `State` 回到 `idle()`：`frames == 0`、栈顶回到入口值；出错后下一次调用照常。 |
| 分配 | 实参路径不分配；每个返回值在 `values` 中占一个根。 |

v1 不做重入的原因：重入需要保证当前 `CallInfo` 链上仍有 C 帧时的 yield /
`pcall` / `__close` 收尾顺序与错误对象栈隔离；在这些语义没有独立判据前，
返回明确的 `not reentrant` 错误，避免"看起来支持、实际在 `pcall` 里丢帧"。

## 4. extern 宿主上下文

```cpp
// 强类型上下文（推荐）：C& 只在宿主侧存在，脚本签名 = A...
template <class C, class R, class... A>
void Extern(std::string_view name, C& context,
            R (*fn)(C&, A...), ffi::Attrs attrs = {});

// 裸 void* 上下文（C 互操作 / 类型擦除）
template <class R, class... A>
void Extern(std::string_view name, void* context,
            R (*fn)(void*, A...), ffi::Attrs attrs = {});

// 既有重载不变（无上下文）
template <class R, class... A>
void Extern(std::string_view name, R (*fn)(A...),
            ffi::Attrs attrs = {});
```

`State::Extern` 转发到 `ffi::Extern`（`State` 不暴露 VM）。同样的三个重载也
存在于表级注册 `State::ExternInto` / `ffi::ExternInto`，把函数挂到指定表
（native 模块的 `exports` 表）而不写全局表（见 `docs/规范-文件头与受控导入.md`）。

### 4.1 语义

| 条目 | 规定 |
|---|---|
| 调用 | FFI 记录保存 `void* context` + 一个 `R(*)(void*, A...)` thunk；调用时把 context 插在实参最前面，强类型重载转成 `C&` 调 `fn`。 |
| 脚本可见面 | context **不是**脚本参数；`dump_contract()` / `tools/fficontract.py` / `tools/ffisigcheck.py` 的 arity 与 params 都不含 context。契约记录里加 `has_context: true` 标记；无上下文 extern 为 `false`。 |
| 生命周期 | context 必须活过 `State`（或至少活过所有调用）。v1 不提供 unregister/重绑。 |
| 类型安全 | 强类型重载在编译期把 `C&` 固定进 thunk；不存在"注册时传 A 类型、调用时当 B 类型"的运行期路径。普通引用一律不进 extern 签名类型表：否则 `R(*)(C&, A...)` 按无上下文注册时 `C&` 会 decay 成按值聚合体而编译通过（见 `tools/ffisigcheck.py` 的必须编不过格）。 |
| 空上下文 | `void*` 重载允许 `nullptr`（由宿主函数自行判断）；`C&` 重载不允许空。 |
| 线程 | 与 VM 相同：单线程；context 不做同步。 |
| 性能 | 一次指针 load + 一次寄存器传参；不引入 `std::function`、捕获 lambda、堆分配或查表。 |

### 4.2 写法约束

- v1 只支持自由函数指针 `R(*)(C&, A...)` / `R(*)(void*, A...)`。
- 需要成员函数时写适配器，或使用无捕获 lambda 并加一元 `+` 转成函数指针：
  `Extern("f", ctx, +[](C& c, double x) { ... });`（`+` 是承重的：lambda 闭包类型
  不是函数指针，模板推导不看用户定义转换）。
- 成员函数指针**不在 v1**：Itanium ABI 上可能是 16B（含虚函数 vtable 偏移），
  塞进 lightuserdata 需改 upvalue 布局或绕 ABI；作为后续语法糖，不改变现有形状。
- 不在 v1 提供 `std::function` / 捕获 lambda / 可调用对象的注册表：那会引入
  类型擦除与额外间接层，而上下文已经是"把 `this` 带进 extern"的最小机制。
  需要多个对象就注册多个 extern 名，或让 context 指向组合对象。

## 5. 验收与判据

- **正向宿主验收**（`spikes/m7/ffi_host.cpp`）：
  - `check_call`：装载期取 8 个函数句柄、连续 3 次调用 upvalue 递增（同一闭包）、
    四类实参、0/1/多返回值、`error()` 值通道与位置、`collectgarbage` 后仍可调、
    出错后恢复静止态、从 extern 重入被拒且外层正常、跨 State 句柄/实参错误、
    State 析构后 `valid()==false` 与安全调用、共享/独立 context、契约清单
    arity 不含 context 且 `has_context` 标记正确。
- **签名编译判据**（`tools/ffisigcheck.py`，当前 23 格、9 格必须编过）：
  带强类型/`void*` 上下文的 `Extern` 与无上下文形态必须编过；带上下文函数按
  无上下文注册、无上下文函数按带上下文注册、成员函数指针按上下文注册、`int` /
  `float` / `std::string` 等禁用类型必须编不过。
- **负对照**（`tools/reftable/negctl.py` 在册）：
  `lua-fn-liveness-message`、`handle-liveness-not-checked`（asan UAF 判据）、
  `call-reentrant-allowed`、`extern-context-dropped`、
  `extern-contract-counts-context`、`extern-has-context-not-recorded`；`LuaFunction`
  与 `LuaValue` 共用根槽，根标记由既有 `host-roots-not-marked` 探针覆盖到
  `ffi_host`（不是独立的根路径，不重复登记）。
- **重开条件**（需要时先立规范与判据，不改当前约定）：
  - 需要 `State::call` 重入 → 先定义 C 帧上的 yield/`pcall`/`__close` 收尾与
    错误栈隔离判据；
  - 需要第二消费者持久持有 Lua 函数/值并跨 C++ 对象存根 → 按
    `PLAN.md` 的"对象持有 Lua 值"重开条件走 UData uservalue/registry 或 trace 钩子；
  - 需要 extern unregister/重绑或成员函数指针 → 先定生命周期与 ABI 形状。

// lua.embed —— **宿主能碰到的全部**（ADR-0015 决策 11）。
//
// 为什么要这一层，而不是把 `VM` 直接给宿主：
//
//  1. **`Raise` 不许上宿主的栈。** 本方言的错误就是 C++ 异常（宪法 4）。实测
//     宿主帧标 `noexcept` 时，Lua 里一个普通 `error()` 直接 `std::terminate`
//     （2026-11-02）。而"除构造失败外不许抛异常"的宿主代码库里 noexcept 是
//     随手写的。所以宿主可见的调用入口**必须只有值通道**。
//     为什么不是把 `VM::call` 改成 private + friend：跨模块 friend 实测**不给
//     授权**（声明附到 lua.state、定义附到 lua.ltm，clang 按两个实体做访问检查，
//     而且对跨模块重复声明**不报任何诊断**）。既然拦不住，就别假装拦住了。
//  2. **插件是 `.so`。** 把解释器核心对象的引用递过 .so 边界，等于把它的内存
//     布局变成 ABI 面（不同编译选项 / STL 版本都会炸）。不透明句柄是本来就要
//     走的路。
//
// **这一层的存在本身就是一条判据**：宿主验收程序 `spikes/m7/ffi_host.cpp`
// 只许 import 本模块。它编不过 = 窄接口不够用。这比访问控制强，因为它同时
// 回答"够不够"和"漏了什么"。
module;
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

export module lua.embed;

import lua.core;
import lua.err;
import lua.obj;
import lua.gc;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.proto;
/// 文件头指令的类型词汇表（`Header` / `StrictDirective`）是宿主写
/// `HeaderPolicy` 时必须看见的东西，随本模块一并导出。
export import lua.header;
/// **export import**：宿主的类型词汇表（`Borrowed<T>`、`Attrs`、
/// `TypeBuilder<T>`）就住在 lua.ffi 里。不导出的话宿主为了写一个
/// `Borrowed<Transform>` 还得自己去 import 内部模块，窄接口就白设了。
/// 它导不出 `state::VM`——那个在 lua.state 里，本模块只是 import。
export import lua.ffi;

export namespace lua::embed {

namespace detail {
/// `import(id)` 的 C 函数入口（State 持有它的 C 闭包，upvalue 是 `State*`）。
int c_import(state::VM& vm, int base, int narg);
}

/// 标准库选择（ADR-0008 档位节第 2 条）。**导出成 `embed::Lib`**：宿主的词汇表
/// 里不该出现 `lua::libs`——那个模块的门槛是"只有驱动真的要从模块外调，才许进
/// 接口"，而"我要哪一档"是宿主**必须**能指定的东西，所以它属于窄接口。
/// 只导出这一个名字（不 `export import lua.libs`），`open`/`alias_flat` 仍然
/// 留在那个模块里。
using Lib = libs::Lib;
/// 让宿主能组合档位（如 `external_lib() | Lib::Load`）。
using libs::operator|;
using libs::operator&;

/// 运行期读取外部档位（见 lua.libs `external_lib`）。
Lib external_lib();

/// 一次宿主调用的结果。**只有值通道**：解释器的错误在这里是返回值，不是异常。
struct Outcome {
  bool ok = true;
  /// 失败消息。错误对象**不是字符串**时给 `kNonStringError`，**不去 tostring**：
  /// 那会调用用户的 `__tostring`，而"刚展开完一次错误"的位置再跑用户代码就是
  /// 二次错误。参考同规（`luaE_warnerror` 走 `lua_tostring`，对表返回 NULL）。
  std::string message;
  bool error_was_string = false;
  /// 这次是因为**指令预算耗尽**而停的（ADR-0008 档位节第三件硬隔离）。
  /// 宿主必须能把它与"脚本有 bug"分开：前者是**预期内**的每帧事件（降级、
  /// 记一笔、下帧重试），后者要报给脚本作者。混成一个 bool 就没法分。
  bool over_budget = false;
  /// 这次是因为**堆上限**（`set_memory_limit`）而失败的。与 `over_budget`
  /// 分开：一个是 CPU 配额用尽，一个是内存配额用尽，宿主的处置不同
  /// （前者下一帧重试即可，后者通常意味着脚本在攒数据）。
  bool over_memory = false;
  /// 脚本给的 `__close` 是否**全部跑完**了。`false` 只有一种来路：清理自己也
  /// 烧完了预算，于是放弃剩下的 finalizer 硬展开（见 `DeoptReason::BudgetAbort`）。
  /// **这是"引擎状态谁收拾"这个问题的答案**：答案是"宿主得知道没收拾干净"，
  /// 而不是假装 `ok == false` 就够了。
  bool finalizers_ran = true;
};

/// 解释器的静止态快照。宿主用它断言"不在任何 Lua 调用中间"——引擎在帧中间
/// 不该关状态、换脚本、跑下一帧。
///
/// 它同时是**宿主异常边界的判据**：实测没有边界 catch 时，宿主抛异常穿过 VM 的
/// C++ 帧之后调用帧从 0 涨到 3、栈顶不回零，**而下一个 chunk 照样能跑**
/// （脏帧的代价延迟发作：错误位置指向别的函数、GC 把死栈槽当根）。"没崩"
/// 不是判据，"回到静止值"才是。
struct Idle {
  std::size_t frames = 0;
  int top = 0;
  bool operator==(const Idle&) const = default;
};

namespace detail {
/// State 的存活令牌：句柄持 weak_ptr，State 析构后句柄自动变 nil/no-op。
struct Liveness {};
/// 宿主句柄的根槽。句柄只持 `shared_ptr<Root>`，**不持 VM 栈指针**：
/// 栈会 resize，表会 rehash，裸指针一个月后就是 UAF。
struct Root;
/// 极薄的 `dlopen` RAII 句柄：析构时 `dlclose`。失败路径（dlsym/ABI/init）
/// 随局部对象析构立即释放；成功时移交给 `State::native_libs_`（最后析构）。
struct LoadedSharedLib {
  void* handle = nullptr;
  LoadedSharedLib() = default;
  explicit LoadedSharedLib(void* h) noexcept : handle(h) {}
  LoadedSharedLib(const LoadedSharedLib&) = delete;
  LoadedSharedLib& operator=(const LoadedSharedLib&) = delete;
  LoadedSharedLib(LoadedSharedLib&& o) noexcept : handle(o.handle) {
    o.handle = nullptr;
  }
  LoadedSharedLib& operator=(LoadedSharedLib&& o) noexcept {
    if (this != &o) {
      if (handle != nullptr) ::dlclose(handle);
      handle = o.handle;
      o.handle = nullptr;
    }
    return *this;
  }
  ~LoadedSharedLib() {
    if (handle != nullptr) ::dlclose(handle);
  }
};
}  // namespace detail

class State;
class LuaTable;
class LuaFunction;
class CallArg;

/// 原生共享库模块的 ABI 版本（宿主与插件共同约定）。插件入口必须接收宿主
/// 传入的 `host_abi_version`；也可额外导出 `<entry_symbol>_abi()` 供宿主在
/// 调用入口前预检（存在时先比对，不匹配直接拒绝并 `dlclose`）。
inline constexpr std::uint32_t kNativeAbiVersion = 1;

/// 插件 `.so` 导出的入口函数契约：必须 `noexcept`，异常不过界。返回值：
/// `true` = 初始化成功且 `exports` 表即为 `import()` 的返回值；`false` =
/// 失败（错误原因写入 `err_out`）。
using NativeModuleInitFn = bool (*)(std::uint32_t host_abi_version, State& state,
                                    LuaTable& exports,
                                    std::string* err_out) noexcept;

/// 句柄 → 根槽里的内部 Value；State 析构/根无效时返回 nullptr。
const Value* lua_value_of(const std::shared_ptr<detail::Root>&);

/// 一次求值返回的 Lua 值。**句柄保持值被 GC 标根**，所以可以安全地活过
/// `collectgarbage`；它的生命周期不依赖 VM 栈/表内部的指针。
///
/// 这是**显式**的慢路径（ADR-0008 §5：表永不隐式跨界）；不提供 table↔struct
/// 反射。类型错误一律返回 nullopt，不抛异常、不在宿主栈上跑 Lua 代码。
class LuaValue {
 public:
  enum class Kind { Nil, Boolean, Integer, Number, String, Table, Function, Other };

  LuaValue() = default;  // nil，无根
  Kind kind() const;
  bool is_nil() const { return kind() == Kind::Nil; }
  bool is_boolean() const { return kind() == Kind::Boolean; }
  bool is_number() const {
    const Kind k = kind();
    return k == Kind::Integer || k == Kind::Number;
  }
  bool is_string() const { return kind() == Kind::String; }
  bool is_table() const { return kind() == Kind::Table; }

  std::optional<bool> as_bool() const;
  std::optional<std::int64_t> as_int() const;
  std::optional<double> as_number() const;
  /// 复制成 `std::string`：返回的句柄哪怕随后消失，字节也不会悬垂。
  std::optional<std::string> as_string() const;
  std::optional<LuaTable> as_table() const;
  /// 取出函数句柄（**同一个根**，不是拷贝一份闭包）。宿主用它把"装载期取一次、
  /// 每帧直接调"变成可能；`call` 见 `State::call`。
  std::optional<LuaFunction> as_function() const;

 private:
  explicit LuaValue(std::shared_ptr<detail::Root> root)
      : root_(std::move(root)) {}
  std::shared_ptr<detail::Root> root_;
  friend class State;
  friend class LuaTable;
  friend class LuaFunction;
  friend class CallArg;
};

/// Lua table 的宿主句柄。**原始访问**（不做 `__index`/`__newindex`）：宿主在
/// 一次求值返回后读数据，让元方法在宿主栈上跑会把错误/重入重新引进来。
/// 需要元方法语义时先在脚本里 `local t = ...` 求值完再返回。
class LuaTable {
 public:
  LuaTable() = default;
  /// 表句柄仍指向一张真实的表（默认构造/State 析构后为 false）。
  bool valid() const;
  /// 缺失键返回 nil（`LuaValue{}`）。索引是 **0-based**。
  LuaValue get(std::string_view key) const;
  /// 字符串字面量的精确入口：没有它，`t.get("name")` 会选中 `get(bool)`
  /// （指针→bool 是标准转换，比 →string_view 更优）。
  LuaValue get(const char* key) const {
    return get(std::string_view(key));
  }
  LuaValue get(std::int64_t index) const;
  /// 覆盖 `t.get(0)` 的 int 字面量（否则 int→int64/double 两义）。
  LuaValue get(int index) const { return get(static_cast<std::int64_t>(index)); }
  LuaValue get(double key) const;

  /// 原始写；失败（类型/跨 State/OOM）返回 false。
  bool set(std::string_view key, const LuaValue& v);
  bool set(std::int64_t index, const LuaValue& v);
  bool set(int index, const LuaValue& v) {
    return set(static_cast<std::int64_t>(index), v);
  }
  bool set(std::string_view key, std::int64_t v);
  bool set(std::string_view key, int v) {
    return set(key, static_cast<std::int64_t>(v));
  }
  bool set(std::string_view key, double v);
  bool set(std::string_view key, bool v);
  bool set(std::string_view key, std::string_view v);
  /// 字符串字面量精确入口（否则 `set("k", "v")` 会选中 `set(..., bool)`）。
  bool set(std::string_view key, const char* v) {
    return set(key, std::string_view(v));
  }
  /// 任意标量键（布尔/整数/浮点/字符串）的原始写；`key`/`v` 必须与表同源。
  bool set(const LuaValue& key, const LuaValue& v);

  /// `#t`（0-based 方言的边界）。
  std::size_t length() const;
  /// 数组部分 `0..length()-1`；洞返回 nil 句柄。
  std::vector<LuaValue> array() const;
  /// (key, value) 对，`pairs` 顺序（原始遍历）。键/值都各自生根。
  std::vector<std::pair<LuaValue, LuaValue>> entries() const;
  /// 把整张表当值（用于 set 到别的表）。
  LuaValue value() const;

 private:
  explicit LuaTable(LuaValue v) : table_(std::move(v)) {}
  const Value* table_value() const;
  bool same_state(const LuaValue& v) const;
  LuaValue table_;
  friend class LuaValue;
  friend class State;
};

/// 一个**被宿主根住的 Lua 函数值**。装载期取一次，之后每帧直接调。
///
/// 它证明的不是"又一个 LuaValue 包装"，而是：宿主可以在帧与帧之间持有一个
/// Lua 函数，直接调用，**不重解析、不悬垂、不依赖全局表**（RGL 的物理脚本
/// system 是第一个消费者：`run("on_frame()")` 每帧都要走一遍
/// lexer/parser/AST/Proto，而 `call` 只走一次调用）。
///
/// 根与 `LuaValue` / `LuaTable` 同一套根槽（`host_roots`）：`collectgarbage`
/// 不会回收它。State 析构后 `valid()` 变 false，句柄不会悬垂。
class LuaFunction {
 public:
  LuaFunction() = default;
  /// State 还活着（存活令牌未过期）且根槽里仍是一个函数。
  bool valid() const;
  explicit operator bool() const { return valid(); }

 private:
  explicit LuaFunction(LuaValue v) : fn_(std::move(v)) {}
  LuaValue value() const { return fn_; }
  LuaValue fn_;
  friend class LuaValue;
  friend class State;
  friend class CallArg;
};

/// 一次宿主调用的实参。设计目标：**栈上、零堆分配、无类型擦除开销**。
///
/// 不提供 `int` / `float` / `std::string` 的隐式入口——`int` 会在
/// `int64_t`/`double` 之间两义，`std::string` 会逼出一次分配。宿主侧写
/// `std::int64_t(...)` 是刻意的摩擦。
///
/// `LuaValue` / `LuaTable` / `LuaFunction` 必须与目标 State 同源；跨 State 的
/// 实参是**值通道**错误（`Outcome.message` 点名），不是 abort。
class CallArg {
 public:
  CallArg(bool v) : value_(v) {}
  CallArg(std::int64_t v) : value_(v) {}
  CallArg(double v) : value_(v) {}
  CallArg(std::string_view v) : value_(v) {}
  /// 字符串字面量的精确入口：没有它 `CallArg("x")` 会选中 `CallArg(bool)`
  /// （指针→bool 是标准转换，比 →string_view 更优）。
  CallArg(const char* v) : value_(std::string_view(v)) {}
  CallArg(const LuaValue& v) : value_(v) {}
  CallArg(const LuaTable& v);
  CallArg(const LuaFunction& v);

 private:
  std::variant<bool, std::int64_t, double, std::string_view, LuaValue> value_;
  friend class State;
};

/// `State::call(fn, ...)` 的实参白名单。**写成概念而不是一堆重载**：它要让
/// `int` / `float` / `std::size_t` / `std::string` 在**编译期**就失败。
/// 理由不是洁癖——`int` 在 `int64_t`/`double` 之间两义，`std::string` 每次
/// 调用都会多一次分配，而调用路径上的 `std::string` 是"性能悄悄没了"的典型。
///
/// 字符串字面量（`A` 推导成 `const char(&)[N]`）单独放行：它走的是
/// `CallArg(const char*)`，与 `CallArg(bool)` 的指针→bool 竞争，必须精确。
template <class T>
concept CallArgCompatible =
    std::same_as<std::remove_cvref_t<T>, bool> ||
    std::same_as<std::remove_cvref_t<T>, std::int64_t> ||
    std::same_as<std::remove_cvref_t<T>, double> ||
    std::same_as<std::remove_cvref_t<T>, std::string_view> ||
    std::same_as<std::remove_cvref_t<T>, LuaValue> ||
    std::same_as<std::remove_cvref_t<T>, LuaTable> ||
    std::same_as<std::remove_cvref_t<T>, LuaFunction> ||
    std::same_as<std::remove_cvref_t<T>, const char*> ||
    (std::is_array_v<std::remove_cvref_t<T>> &&
     std::is_same_v<std::remove_extent_t<std::remove_cvref_t<T>>, char>);

CallArg::CallArg(const LuaTable& v) : value_(v.value()) {}
CallArg::CallArg(const LuaFunction& v) : value_(v.value()) {}

/// `run_values` / `call` 的结果：错误通道与 `run` 相同，额外带回脚本的返回值。
struct RunResult {
  Outcome outcome;
  std::vector<LuaValue> values;
};

/// 文件头校验策略（`--!` 头指令见 `lua.header`）。**在解析 AST 之前**被调用：
/// 返回 `std::nullopt` 表示放行；返回非空字符串表示拒绝原因（原样进
/// `Outcome.message`，正文一行都不执行）。默认未设置 = 全放行。
using HeaderPolicy = std::function<std::optional<std::string>(
    std::string_view chunkname, const header::Header& hdr)>;

/// `import(id)` 的宿主解析请求。`requester_chunk` / `requester_roles` 描述
/// **直接发起 import 的那一层 chunk**（见 `State::set_module_resolver`）。
struct ImportRequest {
  std::string_view requester_chunk;              // 发起 import 的 chunk 名
  std::span<const std::string> requester_roles;  // 发起方的 --!role 列表
  std::string_view module_id;                    // 脚本传入的模块标识
};

/// resolver 解析出的 Lua 模块。
struct ResolvedLuaModule {
  std::string canonical_id;  // 规范化唯一键（缓存与循环检测键）
  std::string chunkname;     // 错误栈显示名（如 "@scripts/lib/math.lua"）
  std::string source;        // 模块源码文本
};

/// resolver 解析出的 **native shared library** 模块。脚本永远看不到磁盘路径：
/// 路径与入口符号都来自宿主白名单（resolver），且仅当
/// `State::set_native_import_enabled(true)` 显式开启后才进入 `dlopen` 路径。
struct ResolvedNativeModule {
  std::string canonical_id;     // 规范化唯一键（缓存与循环检测键）
  std::string shared_lib_path;  // 宿主白名单内的 .so 路径
  std::string entry_symbol;     // 插件入口符号（如 "luacpp_module_init"）
};

using ModuleResolution =
    std::variant<ResolvedLuaModule, ResolvedNativeModule>;

using ModuleResolver = std::function<
    std::expected<ModuleResolution, std::string>(const ImportRequest&)>;

/// 一个解释器实例。拥有收集器、VM、语法树暂存区。
class State {
 public:
  /// `which` = 装配哪些标准库（ADR-0008 档位节第 2 条）。
  ///
  /// **这是"档位"这个概念的**唯一**实现**：引擎内脚本档 = `Lib::All`（默认），
  /// 外部用户脚本档 = `Lib::External`（不给 io/os/debug/package）。两档是**同一台
  /// VM 的两次装配**，不是两条代码路径——ADR 的原话是"档位差异只体现在开了哪些
  /// 库"，说这句话的理由就是防后者。
  ///
  /// **为什么用位掩码而不是 `enum class Tier { Engine, External }`**：档位是宿主的
  /// 策略，不是 VM 的知识。宿主完全可能想要"全开但不要 io"（引擎内跑只读配置）
  /// 或"外部档 + debug"（开发期）。给一个位掩码，档位就只是两个**命名常量**；
  /// 给一个 Tier 枚举，每次这种需求都要改 VM 侧的表。
  ///
  /// **装配顺序是承重的**：Collector 先于 VM 构造、后于 VM 析构（`~VM` 要跑
  /// `__gc` 终结器，那时收集器必须还活着）。声明顺序即构造顺序，析构反序
  /// ⇒ `vm_` 在 `collector_` 之前走。
  explicit State(libs::Lib which = libs::Lib::All);
  State(const State&) = delete;
  State& operator=(const State&) = delete;
  ~State();

  // ---- 注册：转发到 lua.ffi，VM 引用不外泄 ----

  /// 强类型标量（`enum class`）。
  template <class T>
  void Scalar(std::string_view name) {
    ffi::Scalar<T>(vm_, name);
  }
  /// 聚合体（按值进出、不可做表键、字段只读）。返回 builder 接 `.Field(...)`。
  template <class T>
  ffi::TypeBuilder<T> Aggregate(std::string_view name) {
    return ffi::Aggregate<T>(vm_, name);
  }
  /// 借用句柄（可写字段、受 epoch 保护）。同样返回 builder。
  template <class T>
  ffi::TypeBuilder<T> Borrowable(std::string_view name) {
    return ffi::Borrowable<T>(vm_, name);
  }
  /// >16B 的平凡值类型（`glm::mat4`）：按值进出，VM/GC 持有一个 UData 拷贝。
  /// **不可变**——`=` 共享同一个 box，要改就返回新值。
  template <class T>
  ffi::TypeBuilder<T> Boxed(std::string_view name) {
    return ffi::Boxed<T>(vm_, name);
  }
  /// 宿主对象的成员函数：`w:inc()`。`T` 必须已经 `Borrowable<T>` /
  /// `OwnedType<T>`。
  template <auto M>
  void Method(std::string_view type_name, std::string_view method_name,
              ffi::Attrs attrs = {}) {
    ffi::Method<M>(vm_, type_name, method_name, attrs);
  }
  /// VM 拥有的对象（`close` 档）：构造函数写成返回 `ffi::Owned<T>` 的 extern。
  template <class T>
  ffi::TypeBuilder<T> OwnedType(std::string_view name) {
    return ffi::OwnedType<T>(vm_, name);
  }
  /// C++/Lua 共主对象：`T` 用 `std::shared_ptr` 交接，Lua 的 close/`__gc`
  /// 只释放自己那一份。
  template <class T>
  ffi::TypeBuilder<T> SharedType(std::string_view name) {
    return ffi::SharedType<T>(vm_, name);
  }
  /// 给 OwnedType / SharedType 的对象登记 `o:close()`
  /// （幂等；`<close>`/`__gc` 同一控制块）。
  template <class T>
  void Close(std::string_view type_name,
             std::string_view method_name = "close") {
    ffi::Close<T>(vm_, type_name, method_name);
  }
  /// 把一个 C++ 函数接进全局表。签名支持的类型见 `lua.ffi`；**不支持的在
  /// 编译期就编不过**（判据：`tools/ffisigcheck.py`）。
  template <class R, class... A>
  void Extern(std::string_view name, R (*fn)(A...), ffi::Attrs attrs = {}) {
    ffi::Extern(vm_, name, fn, attrs);
  }
  /// 带**强类型宿主上下文**的 extern（推荐）。脚本面不变，`C&` 只在宿主侧
  /// 存在；无捕获 lambda 也能传（`Extern("f", ctx, +[](C& c, double x) {...})`）。
  template <class C, class R, class... A>
  void Extern(std::string_view name, C& context, R (*fn)(C&, A...),
              ffi::Attrs attrs = {}) {
    ffi::Extern(vm_, name, context, fn, attrs);
  }
  /// 带 `void*` 上下文的 extern：C 互操作 / 类型擦除场景。
  template <class R, class... A>
  void Extern(std::string_view name, void* context, R (*fn)(void*, A...),
              ffi::Attrs attrs = {}) {
    ffi::Extern(vm_, name, context, fn, attrs);
  }

  /// 把 C++ 函数接进**指定的 Lua 表**（不写全局表）。native 插件用它在
  /// `import()` 的 `exports` 表上挂导出函数；trampoline / 类型检查 / 契约
  /// 记录与 `Extern` 完全同一条路。
  template <class R, class... A>
  void ExternInto(LuaTable& target, std::string_view name, R (*fn)(A...),
                  ffi::Attrs attrs = {}) {
    ffi::ExternInto(vm_, table_for_register(target), name, fn, attrs);
  }
  /// 带强类型宿主上下文的表级注册（见 `Extern`）。
  template <class C, class R, class... A>
  void ExternInto(LuaTable& target, std::string_view name, C& context,
                  R (*fn)(C&, A...), ffi::Attrs attrs = {}) {
    ffi::ExternInto(vm_, table_for_register(target), name, context, fn, attrs);
  }
  /// 带 `void*` 上下文的表级注册（见 `Extern`）。
  template <class R, class... A>
  void ExternInto(LuaTable& target, std::string_view name, void* context,
                  R (*fn)(void*, A...), ffi::Attrs attrs = {}) {
    ffi::ExternInto(vm_, table_for_register(target), name, context, fn, attrs);
  }

  /// 契约清单（JSON，字段见 `state::VM::contract_json`）。
  ///
  /// **为什么这是宿主必须能拿到的东西**：ADR-0008 说"宿主注册表是契约的唯一
  /// 真相源"，而"真相源"只有在**能被机器读**的时候才成立——否则离线调用点
  /// 校验器只能读一份手抄名单，而手抄名单一定会过期（git:AGENTS.md §4：推导值不落盘、
  /// 锚在常量上的判据一定会失效）。清单从注册表**当场生成**，没有第二条路可以
  /// 走，也就没有可以漂移的第二份真相。
  std::string dump_contract() const { return vm_.contract_json(); }

  /// 设置文件头校验策略（`--!role` 等）。不设置 = 全放行；传空函数清除策略。
  /// 头语法错误与策略拒绝都在解析 AST 之前返回，不执行任何一行脚本。
  void set_header_policy(HeaderPolicy fn) {
    header_policy_ = std::move(fn);
  }

  /// 设置受控 `import(id)` 的宿主 resolver。**不设置 = 全局不注册 `import`**
  /// （纯数据档零可见面）；传空函数清除 resolver 并移除 `import` 全局与缓存。
  ///
  /// 模块的执行仍落在同一台 VM 上：头校验、严格全局、指令预算与内存帽全部
  /// 继承本 State 当前口径。`canonical_id` 是缓存/循环检测键；模块返回值为
  /// 空时按惯例缓存 `true`。解析/执行失败不缓存，`import` 的错误可由 `pcall`
  /// 捕获。
  void set_module_resolver(ModuleResolver fn);

  /// 显式开启受控 native shared library 加载（默认 `false`）。即使 resolver
  /// 返回 `ResolvedNativeModule`，开关关着也必须直接拒绝、绝不 `dlopen`。
  void set_native_import_enabled(bool enabled) {
    native_import_enabled_ = enabled;
  }
  bool native_import_enabled() const { return native_import_enabled_; }

  /// 跑一段脚本（解析 → 加载 → 执行）。**不抛异常**：解析失败与运行期错误
  /// 都进 `Outcome`。
  Outcome run(std::string_view src, std::string_view chunkname);
  /// 同 `run`，但把脚本返回值带回。值已经被**宿主根槽**钉住，可以活过
  /// `collectgarbage`；句柄在 `State` 析构后自动变成 nil/no-op（不会悬垂）。
  RunResult run_values(std::string_view src, std::string_view chunkname);

  // ---- 宿主构造 Lua 值（数据树桥 / 配置生成的最小入口）----
  // 返回值同样被根槽钉住；内存不足返回 nil/无效句柄（不把 Raise 抛过宿主栈）。
  LuaValue new_bool(bool v);
  LuaValue new_int(std::int64_t v);
  LuaValue new_number(double v);
  LuaValue new_string(std::string_view v);
  LuaTable new_table();

  /// 调用一个由本 State 取出的 Lua 函数（**宿主顶层入口**）。
  ///
  /// 与 `run("f()")` 的分工：`run` 是"跑一段源码"（解析 → 加载 → 执行），
  /// `call` 是"跑一个已加载的闭包"（零重解析）。每帧调用的热路径用后者。
  ///
  /// 语义（每条都有判据，见 `spikes/m7/ffi_host.cpp` 的 call 一节）：
  ///   · 成功：`values` = 脚本全部返回值（0-based，已生根）；
  ///   · 失败：`outcome.ok == false`，函数体 `error()` 的消息带源码位置；
  ///     实参个数/类型错也是 Lua 错误（值通道），不抛 C++ 异常；
  ///   · **不可重入**：从 extern 里再调 `call` 返回
  ///     `"State::call is not reentrant"`，外层调用仍正常返回。v1 不做重入——
  ///     "看起来支持、实际在 pcall 里丢帧"是最坏的半成品（见 docs/规范-宿主回调与extern上下文.md §3）；
  ///   · 函数必须来自**本 State**；State 析构后句柄 `valid() == false`，
  ///     `call` 返回点名 State 的错误，不读悬垂内存；
  ///   · 调用结束（成功或失败）后回到静止态：`frames=0`、栈顶回到入口值。
  RunResult call(const LuaFunction& fn,
                 std::span<const CallArg> args = {});

  /// 便利重载：实参少时在栈上组一个数组，不分配。
  /// 类型被 `CallArgCompatible` 钉死——`int` / `float` / `std::string` 会
  /// **编不过**（而不是悄悄走一次隐式转换或分配）。
  template <class... A>
    requires (CallArgCompatible<A> && ...)
  RunResult call(const LuaFunction& fn, A&&... args) {
    if constexpr (sizeof...(A) == 0) {
      return call(fn, std::span<const CallArg>{});
    } else {
      const CallArg arr[] = {CallArg(std::forward<A>(args))...};
      return call(fn, std::span<const CallArg>(arr, sizeof...(A)));
    }
  }

  Idle idle();
  /// 装配时选了哪些库（见构造参数）。宿主用它断言"我拿到的是这一档"。
  libs::Lib libs_enabled() const { return which_; }

  /// **严格全局**（ADR-0011）。默认开：未声明的全局**读和写都报错**。
  ///
  /// 免声明名单**从当前 `globals` 表推导**（`collect_global_names`），不是
  /// 另一份手写清单——所以宿主在加载脚本之前注册的 extern、标准库函数、
  /// `_G` 全部天然免声明。这话有两个后果，都是刻意的：
  ///   · 注册 extern 的顺序有意义：先注册、后 `run`，脚本里就能直接叫它；
  ///   · 某个 chunk 用 `global x` 建出来的全局，下一个 chunk 读它时已经在名单里
  ///     （名单是"现量"的），与"`global` 逐 chunk 生效"不冲突。
  ///
  /// `false` = 参考 5.5 的宽松语义（差分网/兼容老脚本用）。**它不是一个
  /// 安全边界**：`load()` 出来的 chunk 仍按参考语义解析（见下面的已知限制）。
  void set_strict(bool on) { strict_ = on; }
  bool strict() const { return strict_; }

  /// 错误对象不是字符串时的固定文案（导出给宿主，别各抄一遍）。
  static constexpr std::string_view kNonStringError =
      "error object is not a string";

  /// 开/关**本次宿主入口**的指令预算（ADR-0008 档位节第三件硬隔离）。
  /// `n < 0` = 关（引擎内脚本档的默认）。
  ///
  /// **这就是"按帧 replenish"的唯一出口**：宿主每帧进脚本之前调一次。
  /// 上一帧的耗尽状态跟着一起清（`budget_tripped`）——它若漏到这一帧，
  /// 第一格投递点就会把一次正常执行判成超限。
  ///
  /// 为什么是宿主调而不是脚本：预算是**宿主给脚本的**配额，脚本能改自己的配额
  /// 就等于没有配额。它也因此**不挂在 debug 计数钩子上**（`debug.sethook`
  /// 会重置 `hookcount`，那是 Lua 可见的）。
  void set_budget(std::int64_t n) { vm_.set_budget(n); }
  /// 本次入口已消耗的指令数（诊断/调预算用；预算关着时是 0）。
  std::int64_t budget_used() const { return vm_.budget_used(); }

  /// **本 VM 的堆上限**（字节）。0 = 不设限（引擎内脚本档的默认）。
  ///
  /// 这是 ADR-0008 档位节四件硬隔离的最后一件——在此之前"内存上限"只存在于
  /// 测试工具里（`memcap.py` 用 `RLIMIT_AS`），那是**判据**不是**产品能力**：
  /// 宿主拿不到它，就没法给外部脚本一个配额。
  ///
  /// 语义与参考的"用户分配器返回 NULL"同形：超限按分配失败处理，于是
  /// "紧急全量 GC → 重试一次 → 仍不行才报 not enough memory"那条既有路径原样
  /// 生效。**OOM 是能被 `pcall` 接住的**（参考同形，`lua_resume` 返回
  /// `LUA_ERRMEM` 之后 `coroutine.resume` 交回 `false, "not enough memory"`）：
  /// 这与指令预算不同，**也不需要**做成接不住——内存是有界的，接住之后每次
  /// 分配仍会失败；把 CPU 也管住的是预算那一件，两件互补。
  void set_memory_limit(std::size_t n) { collector_.set_mem_limit(n); }
  std::size_t memory_limit() const { return collector_.mem_limit(); }
  /// 当前活跃堆字节（走 Collector 记账的那部分）。给宿主做诊断与断言用：
  /// **"帽到底有没有生效"能直接问出来**，不用靠"脚本有没有崩"去猜。
  std::size_t memory_used() const {
    return static_cast<std::size_t>(collector_.total_bytes());
  }
  /// "分配失败 → 紧急 GC → 重试成功"发生过几次。宿主用它验"帽紧但活着"
  /// 这件事真的发生过（与 `memcap.py` 同一口径）。
  std::size_t gc_retry_count() const { return collector_.retry_count(); }

 private:
  /// `run`/`run_values` 的共用实现；`values == nullptr` 时不创建根槽。
  Outcome run_impl(std::string_view src, std::string_view chunkname,
                   std::vector<LuaValue>* values);
  /// `run` / `call` 的**共用调用体**：函数在 `func` 槽、`narg` 个实参紧随其后，
  /// 都已经在 VM 栈上。抽出来不是为了省行数——两份错误恢复路径迟早会不一样，
  /// 而"第二份忘记收栈/忘记抬根"正是这一层最难查的 bug（见 run_impl 的注释）。
  Outcome call_pushed(int func, int narg, std::vector<LuaValue>* values,
                      std::size_t oom0, int entry_top);
  /// 把一个 Lua 值放进 VM 的宿主根槽，返回句柄。
  LuaValue make_value(const Value& v);
  void release_root(int index);

  /// 活动 chunk 栈条目（供 import resolver 拿到直接发起方的 chunk + roles）。
  struct ActiveChunk {
    std::string chunkname;
    std::vector<std::string> roles;
  };

  /// `import(id)` 的实现（由 `detail::c_import` 从 C 闭包取回 State* 后调用）。
  int import_entry(state::VM& vm, int base, int narg);
  friend int detail::c_import(state::VM& vm, int base, int narg);
  /// 把宿主 `LuaTable` 句柄解析成 VM 内部的表指针；无效/跨 State 是注册期
  /// 错误，直接 abort（与 `ffi::Extern` 的装配期错误同档）。
  obj::Table* table_for_register(const LuaTable& target) const;
  /// native import 路径：dlopen + ABI 预检 + init；成功时把句柄交给
  /// `native_libs_` 并返回 `exports` 表的 Value。失败走 `vm.error`。
  Value load_native_module(state::VM& vm, std::string_view module_id,
                           const ResolvedNativeModule& mod);

  /// **生命周期铁律**：`native_libs_` 必须声明在 `roots_` / `collector_` / `vm_`
  /// 之前 ⇒ 逆序析构时它在最后 `dlclose`，保证 `~vm_()` 跑完所有 `__gc`
  /// 终结器（其中可能调用插件注册的类型析构/方法代码）时 `.so` 仍加载。
  std::vector<detail::LoadedSharedLib> native_libs_;

  /// 句柄存活令牌；**声明在 vm_ 之前**没有语义依赖，析构函数里会先 reset。
  std::shared_ptr<detail::Liveness> alive_ =
      std::make_shared<detail::Liveness>();

  gc::RootTable roots_;
  gc::Collector collector_{roots_};
  state::VM vm_;
  friend class LuaValue;
  friend class LuaTable;
  friend struct detail::Root;
  friend const Value* lua_value_of(const std::shared_ptr<detail::Root>&);
  /// 装配时选了哪些库。**暴露出来**是为了让宿主能断言自己拿到的是哪一档
  /// （判据要能问"这真的是 External 吗"，而不是"我记得我传了 External"）。
  libs::Lib which_ = libs::Lib::All;
  /// 严格全局（ADR-0011）。默认开——**embedding 与 CLI 是同一档**。
  bool strict_ = true;
  /// 文件头校验策略；空 = 全放行（既有默认行为）。
  HeaderPolicy header_policy_;
  /// 受控 import 的状态。全部声明在 `vm_` 之后：析构反序时它们先于 VM 释放，
  /// `LuaValue` 根槽归还时 vm_ 还活着。
  ModuleResolver module_resolver_;
  std::vector<ActiveChunk> active_chunks_;
  std::unordered_map<std::string, LuaValue> loaded_modules_;
  std::vector<std::string> loading_stack_;
  bool native_import_enabled_ = false;
};

Lib external_lib() { return libs::external_lib(); }

namespace detail {
template <class F>
struct ScopeExit {
  F fn;
  explicit ScopeExit(F f) : fn(std::move(f)) {}
  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;
  ~ScopeExit() { fn(); }
};

[[noreturn]] void native_import_error(state::VM& vm,
                                      std::string_view module_id,
                                      std::string msg) {
  vm.error("import '" + std::string(module_id) + "': " + std::move(msg),
           /*skip=*/1);
}
}  // namespace detail

Value State::load_native_module(state::VM& vm, std::string_view module_id,
                                const ResolvedNativeModule& mod) {
  ::dlerror();
  void* raw = ::dlopen(mod.shared_lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (raw == nullptr) {
    const char* e = ::dlerror();
    detail::native_import_error(
        vm, module_id,
        "cannot load native module '" + mod.canonical_id + "': " +
            (e != nullptr ? e : "dlopen failed"));
  }
  detail::LoadedSharedLib lib(raw);

  // 可选 ABI 预检：若插件导出 `<entry_symbol>_abi()`，宿主必须在调用 init
  // 前比对版本（同时 init 强制接收 host_abi_version 参数，由插件侧再校验）。
  const std::string abi_symbol = mod.entry_symbol + "_abi";
  ::dlerror();
  void* abi_ptr = ::dlsym(lib.handle, abi_symbol.c_str());
  const char* abi_err = ::dlerror();
  if (abi_ptr != nullptr && abi_err == nullptr) {
    auto abi_fn = reinterpret_cast<std::uint32_t (*)()>(abi_ptr);
    const std::uint32_t module_abi = abi_fn();
    if (module_abi != kNativeAbiVersion) {
      detail::native_import_error(
          vm, module_id,
          "native module '" + mod.canonical_id + "' ABI mismatch (host " +
              std::to_string(kNativeAbiVersion) + ", module " +
              std::to_string(module_abi) + ")");
    }
  }

  ::dlerror();
  void* sym = ::dlsym(lib.handle, mod.entry_symbol.c_str());
  const char* sym_err = ::dlerror();
  if (sym == nullptr || sym_err != nullptr) {
    detail::native_import_error(
        vm, module_id,
        "native module '" + mod.canonical_id + "' missing entry symbol '" +
            mod.entry_symbol + "'" +
            (sym_err != nullptr ? std::string(": ") + sym_err : std::string{}));
  }

  LuaTable exports = new_table();
  if (!exports.valid())
    detail::native_import_error(vm, module_id, "not enough memory");

  // 不直接把 dlsym 的 void* 当 noexcept 函数指针调用：先经非 noexcept 类型
  // 接一层 try/catch，对不守契约的插件也不让异常越过 C 帧边界。
  using RawInitFn = bool (*)(std::uint32_t, State&, LuaTable&, std::string*);
  auto init = reinterpret_cast<RawInitFn>(sym);
  std::string init_err;
  bool ok = false;
  try {
    ok = init(kNativeAbiVersion, *this, exports, &init_err);
  } catch (const std::exception& e) {
    ok = false;
    init_err = std::string("native module init threw: ") + e.what();
  } catch (...) {
    ok = false;
    init_err = "native module init threw an exception";
  }
  if (!ok) {
    if (init_err.empty()) init_err = "native module init returned false";
    detail::native_import_error(vm, module_id, init_err);
  }

  const Value* tv = exports.table_value();
  if (tv == nullptr)
    detail::native_import_error(vm, module_id,
                                "native module returned an invalid exports table");
  Value result = *tv;

  // 成功：句柄移交 `native_libs_`（最后析构 ⇒ dlclose 晚于所有 __gc）。
  native_libs_.push_back(std::move(lib));
  return result;
}

void State::set_module_resolver(ModuleResolver fn) {
  module_resolver_ = std::move(fn);
  loaded_modules_.clear();
  loading_stack_.clear();

  const int entry = vm_.top();
  if (!module_resolver_) {
    // 默认不可见：清除 resolver 时连全局名一起去掉。
    vm_.ensure(entry + 1);
    vm_.set_str(&vm_.s(entry), "import");
    vm_.top() = entry + 1;
    Value nilv;
    set_nil(&nilv);
    vm_.gc_.t_set(vm_.globals, vm_.s(entry), nilv);
    vm_.top() = entry;
    return;
  }

  // 注册 `import` 为带 `State*` upvalue 的轻 C 闭包。声明顺序照 git:AGENTS.md §4:
  // 名字先上栈当根 → 建闭包 → 立刻进栈 → 才 t_set。
  vm_.ensure(entry + 3);
  const int kslot = entry;
  vm_.set_str(&vm_.s(kslot), "import");
  vm_.top() = kslot + 1;
  Value up;
  set_lightuserdata(&up, this);
  state::Closure* cl =
      vm_.new_c_closure(&detail::c_import, std::span<const Value>(&up, 1));
  const int cslot = kslot + 1;
  state::set_closure(&vm_.s(cslot), cl);
  vm_.top() = cslot + 1;
  vm_.gc_.t_set(vm_.globals, vm_.s(kslot), vm_.s(cslot));
  vm_.top() = entry;
}

State::State(libs::Lib which) : vm_(collector_), which_(which) {
  load::open(vm_);
  // **`load::open` 与 `libs::open` 是两步，不是一回事**：前者建 VM（globals /
  // loaded / base 桩 / **coroutine 库**），后者按掩码挂标准库。所以 coroutine
  // 对所有档都在——它不在 `libs::Lib` 里，见那个枚举的注释。
  libs::open(vm_, which);
  // 纵深防御：外部档不给 `Load` 位时，`load::open` 无条件挂上的三个读盘/加载
  // 钩子也必须清掉——不依赖"base 没注册 load/dofile 所以够不到"这一层。
  if (!libs::has(which, libs::Lib::Load)) {
    vm_.load_file_fn = nullptr;
    vm_.load_stdin_fn = nullptr;
    vm_.load_text_fn = nullptr;
  }
}

State::~State() {
  // 先让存活令牌失效：**之后**任何仍活着的 `LuaValue`/`LuaTable` 句柄都不会
  // 回头碰已经析构的 VM。句柄的 Root 析构时 weak_ptr 已过期，直接跳过。
  alive_.reset();
}  // 声明顺序保证 vm_ 先于 collector_/roots_ 析构，native_libs_ 最后 dlclose

namespace detail {
/// 头部严格指令（`--!strict` / `--!compat`，语法见 `lua.header`）。**只能收紧，
/// 不能放宽**——宿主给一批脚本定了严格，单个脚本写 `--!compat` 无效（否则策略
/// 就由被检查方决定）。
bool effective_strict(const header::Header& hdr, bool host_strict) {
  if (hdr.strict == header::StrictDirective::Strict) return true;
  return host_strict;
}
}  // namespace detail

Outcome State::run_impl(std::string_view src, std::string_view chunkname,
                               std::vector<LuaValue>* values) {
  Outcome out;
  // **入口栈顶：所有失败路径都要收回到这里**（见下面 restore() 的注释）。
  const int entry_top = vm_.top();
  // OOM 计数在入口处的快照：`over_memory` 靠它算出来，而不是去比对错误
  // 消息串（"not enough memory" 与用户自己 `error("not enough memory")`
  // 在这条路上长得一模一样，用消息判会把后者误报成配额用尽）。
  const std::size_t oom0 = collector_.oom_count();
  auto restore = [&] {
    // 实测（M7 切片 15 的对照格 ⓪）：`error('boom')` 之后 top 停在 1 而不是 0。
    // 来源是 `try_call` 的 `top() = func + 1`——它把错误对象留在函数槽上交给
    // 调用方，而调用方（宿主）读走 message 之后就再没人管那格。后果不是崩：
    // ① 那条错误串**一直被当根**，直到下一次 push 覆盖；② 宿主用 `idle()`
    // 断言"不在任何 Lua 调用中间"从此失真——错误之后与成功之后不同形，
    // 而"每帧进一次脚本"的引擎恰恰靠这个断言决定能不能关状态、换脚本。
    vm_.top() = entry_top;
  };
  // 文件头（`lua.header`）：**在解析 AST 之前**解析并交给宿主策略裁决。头语法
  // 错误或策略拒绝都直接返回值通道失败——不解析一行 AST、不执行一行代码。
  auto hdr = header::parse(src);
  if (!hdr) {
    out.ok = false;
    out.message = chunk_id(chunkname) + ":" +
                  std::to_string(hdr.error().line) + ": " +
                  hdr.error().message;
    out.error_was_string = true;
    restore();
    return out;
  }
  if (header_policy_) {
    if (auto why = header_policy_(chunkname, *hdr)) {
      out.ok = false;
      out.message = *why;
      out.error_was_string = true;
      restore();
      return out;
    }
  }
  // 活动 chunk 栈：`import` 的 resolver 据此拿到直接发起方的 chunk/roles。
  const std::size_t active_mark = active_chunks_.size();
  active_chunks_.push_back(ActiveChunk{std::string(chunkname), hdr->roles});
  detail::ScopeExit active_pop{[this, active_mark] {
    if (active_chunks_.size() > active_mark) active_chunks_.resize(active_mark);
  }};
  ast::Arena arena;
  // 严格全局（ADR-0011）与头部 pragma。**embedding 与 CLI 是同一档**：
  // 默认严格，免声明名单从当前 globals 现量推导（不落第二份名单）。
  const bool chunk_strict = detail::effective_strict(*hdr, strict_);
  std::set<std::string> predeclared;
  parse::Parser::Options opts;
  opts.default_strict = chunk_strict;
  if (chunk_strict) {
    vm_.collect_global_names(predeclared);
    opts.predeclared_globals = &predeclared;
  }
  parse::Parser p(src, chunkname, arena, opts);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    // **加载期错误走返回值，不走异常**：语法错误发生的时候还没有 Lua 栈，
    // 压根没有可以展开的东西（ADR-0015 决策 11 的 B 通道）。
    //
    // 🔴 用 `message` 而不是 `body`：`body` 刻意不含 `chunk:line:` 前缀（它是给
    // 差分网/编辑器拆分用的半成品），而宿主入口的契约是「消息带 chunk 名」。
    // 2026-11-12 RGL 侧实测：`parseLuaConfig("return {", "bad_chunk")` 拿到的
    // 消息里没有 `bad_chunk`，排查时无法定位到是哪份配置。`cstack_overflow`
    // 那条的 `message` 与 `body` 相同（无前缀），所以这个切换对它是 no-op。
    out.ok = false;
    out.message = chunk.error().message;
    out.error_was_string = true;
    restore();
    return out;
  }
  // **装配这个 chunk 本身也可能 OOM**（帽设得比当前用量还低时第一个分配就失败），
  // 而它原来在 try 外面 ⇒ Raise 直接穿到宿主。实测症状是
  // `terminate called after throwing an instance of 'lua::Raise@lua.err'`——
  // 这正是 ADR-0015 决策 11 明令禁止的形状（"Raise 永远不许出现在宿主的栈上"）。
  int func = -1;
  try {
    func = load::load_main(vm_, p.take_proto());
  } catch (const Raise& r) {
    if (raw_unwind(r.reason)) throw;  // 装配期不该有 yield，真出现就别吞
    const Value e = vm_.s(static_cast<int>(r.err_value.raw()));
    out.ok = false;
    out.over_memory = collector_.oom_count() != oom0;
    if (is_string(&e)) {
      out.message = std::string(state::VM::string_view_of(e));
      out.error_was_string = true;
    } else {
      out.message = std::string(kNonStringError);
    }
    restore();
    return out;
  } catch (const std::bad_alloc&) {
    // 宿主的堆也满了（parser/arena 走的是 host 分配器，不是 Collector）。
    // 同一道边界要一起接：宿主栈上不许有异常，这条与错误是什么样的无关。
    out.ok = false;
    out.over_memory = true;
    out.message = "not enough memory";
    restore();
    return out;
  }
  return call_pushed(func, 0, values, oom0, entry_top);
}

Outcome State::call_pushed(int func, int narg,
                                  std::vector<LuaValue>* values,
                                  std::size_t oom0, int entry_top) {
  Outcome out;
  auto restore = [&] { vm_.top() = entry_top; };
  try {
    auto r = vm_.try_call(func, narg, state::kMultRet);
    if (r) {
      // 成功路径：返回值从 `func` 起（第一个结果覆盖函数槽）。**先做成
      // `LuaValue` 根槽再 restore**：restore 之后栈槽会被复用，值就不能再
      // 从栈上取了。
      if (values != nullptr) {
        try {
          for (int i = func; i < vm_.top(); i++)
            values->push_back(make_value(vm_.s(i)));
        } catch (const std::bad_alloc&) {
          out.ok = false;
          out.over_memory = true;
          out.message = "not enough memory";
          restore();
          return out;
        }
      }
      // **成功路径也要收栈**：`try_call` 用 `kMultRet` ⇒ 脚本的返回值留在
      // 函数槽之上，而 `run` 不读值；那些值一直占着栈且是 GC 的根。
      restore();
      return out;
    }
    const Value e = vm_.s(static_cast<int>(r.error().value.raw()));
    out.ok = false;
    out.over_budget = vm_.budget_tripped;
    out.over_memory = collector_.oom_count() != oom0;
    if (is_string(&e)) {
      out.message = std::string(state::VM::string_view_of(e));
      out.error_was_string = true;
    } else {
      out.message = std::string(kNonStringError);
    }
    restore();  // **必须在读走 e 之后**：e 就住在 entry_top 之上
    return out;
  } catch (const Raise& r) {
    // **只有 BudgetAbort 会走到这里**：`raw_unwind` 那一族（Yield / CoClose）
    // 到不了宿主入口——Yield 只能从协程里发，而协程的 resume 自己收；CoClose
    // 同理。所以这一格是"清理也烧完预算"的专属出口。
    //
    // 这里**必须把状态清干净**，不能只报个错就走。理由实测过（ADR-0015 决策 11）：
    // 脏帧的代价是延迟发作的——错误位置取自"最上面那帧"于是指向别的函数，
    // GC 沿帧扫栈把死栈槽当根（对象永不回收，槽被复用时还会标到半写的 Value）。
    // 而 `std::deque::clear()` 是连节点一起 free 的，所以清完 CI 链之后
    // 谁都不许再持有 CallInfo*。
    if (r.reason != DeoptReason::BudgetAbort) throw;
    vm_.clear_unwind();
    vm_.cis().clear();
    vm_.tbclist().clear();
    vm_.openupvals().clear();
    vm_.pending().reset();
    vm_.top() = 0;
    out.ok = false;
    out.over_budget = true;
    out.finalizers_ran = false;  // 明说：有 __close 没跑
    out.message = "instruction budget exceeded during cleanup";
    restore();
    return out;
  }
}

int State::import_entry(state::VM& vm, int base, int narg) {
  const int entry_top = vm.top();
  if (narg != 1) {
    vm.error("bad argument count to 'import' (1 expected, got " +
                 std::to_string(narg) + ")", /*skip=*/1);
  }
  const Value& arg = vm.s(base);
  if (tt::novariant(arg.tt) != tt::TSTRING) {
    vm.error("bad argument #1 to 'import' (string expected, got " +
                 std::string(state::VM::typename_of(arg.tt)) + ")",
             /*skip=*/1);
  }
  const std::string module_id(state::VM::string_view_of(arg));
  if (module_id.empty()) {
    vm.error("bad argument #1 to 'import' (module id must not be empty)",
             /*skip=*/1);
  }
  if (!module_resolver_) vm.error("import is not available", /*skip=*/1);

  ImportRequest req;
  req.module_id = module_id;
  if (active_chunks_.empty()) {
    req.requester_chunk = std::string_view{};
    req.requester_roles = std::span<const std::string>{};
  } else {
    const ActiveChunk& ac = active_chunks_.back();
    req.requester_chunk = ac.chunkname;
    req.requester_roles =
        std::span<const std::string>(ac.roles.data(), ac.roles.size());
  }

  std::expected<ModuleResolution, std::string> res;
  try {
    res = module_resolver_(req);
  } catch (const std::exception& e) {
    res = std::unexpected(std::string("resolver threw: ") + e.what());
  } catch (...) {
    res = std::unexpected(std::string("resolver threw an exception"));
  }
  if (!res) {
    vm.error("import '" + module_id + "': " + res.error(), /*skip=*/1);
  }

  ModuleResolution resolution = std::move(*res);
  // 双重显式开启：`native_import_enabled_` 默认 false，即使 resolver 返回
  // `ResolvedNativeModule` 也必须在进入 dlopen 前直接拒绝。
  if (std::holds_alternative<ResolvedNativeModule>(resolution) &&
      !native_import_enabled_) {
    vm.error("import '" + module_id +
                 "': native module loading is disabled",
             /*skip=*/1);
  }
  const std::string canonical_id =
      std::visit([](const auto& m) -> const std::string& {
        return m.canonical_id;
      }, resolution);

  // 缓存命中：直接返回此前缓存的返回值（根槽保证 GC 压力下不丢）。
  if (auto it = loaded_modules_.find(canonical_id);
      it != loaded_modules_.end()) {
    const Value* cached = lua_value_of(it->second.root_);
    if (cached == nullptr) set_nil(&vm.s(base));
    else vm.s(base) = *cached;
    vm.top() = entry_top;
    return 1;
  }

  // 循环检测：当前 canonical_id 仍在 loading_stack_ 里 ⇒ 完整链报错。
  if (auto cyc = std::find(loading_stack_.begin(), loading_stack_.end(),
                           canonical_id);
      cyc != loading_stack_.end()) {
    std::string msg = "import cycle: ";
    for (auto it = cyc; it != loading_stack_.end(); ++it)
      msg += *it + " -> ";
    msg += canonical_id;
    vm.error(msg, /*skip=*/1);
  }

  // 入栈即登记 RAII 退栈：头错/策略拒/解析错/运行期错/构建失败都不能留栈。
  const std::size_t load_mark = loading_stack_.size();
  loading_stack_.push_back(canonical_id);
  detail::ScopeExit pop_loading{[this, load_mark] {
    if (loading_stack_.size() > load_mark) loading_stack_.resize(load_mark);
  }};

  Value result;
  if (auto* mod = std::get_if<ResolvedLuaModule>(&resolution)) {
    auto hdr = header::parse(mod->source);
    if (!hdr) {
      const std::string msg = chunk_id(mod->chunkname) + ":" +
                              std::to_string(hdr.error().line) + ": " +
                              hdr.error().message;
      vm.error(msg, /*skip=*/1);
    }
    if (header_policy_) {
      std::optional<std::string> why;
      try {
        why = header_policy_(mod->chunkname, *hdr);
      } catch (const std::exception& e) {
        why = std::string("header policy threw: ") + e.what();
      } catch (...) {
        why = std::string("header policy threw an exception");
      }
      if (why) vm.error(*why, /*skip=*/1);
    }

    // 子模块执行期间成为"直接发起方"；嵌套 import 看到的是它而不是外层。
    const std::size_t active_mark = active_chunks_.size();
    active_chunks_.push_back(ActiveChunk{mod->chunkname, hdr->roles});
    detail::ScopeExit pop_active{[this, active_mark] {
      if (active_chunks_.size() > active_mark)
        active_chunks_.resize(active_mark);
    }};

    // 与 run_impl 同一口径：头策略之后，再走严格全局 + 同一 VM 的预算/内存帽。
    const bool chunk_strict = detail::effective_strict(*hdr, strict_);
    std::set<std::string> predeclared;
    parse::Parser::Options opts;
    opts.default_strict = chunk_strict;
    if (chunk_strict) {
      vm.collect_global_names(predeclared);
      opts.predeclared_globals = &predeclared;
    }
    ast::Arena arena;
    parse::Parser p(mod->source, mod->chunkname, arena, opts);
    auto chunk = p.parse_chunk();
    if (!chunk) vm.error(chunk.error().message, /*skip=*/1);
    const int func = load::load_main(vm, p.take_proto());

    // import 是 C 帧且没有续延：禁止模块顶层 yield 穿过它（否则 resume 会从头
    // 重跑 c_import ⇒ 重复求值/双份缓存）。受保护调用把错误交回 Lua 错误通道。
    state::VM::NoYieldGuard nog{vm};
    auto called = vm.try_call(func, 0, state::kMultRet);
    if (!called) {
      const DeoptReason why = called.error().deopt;
      if (why == DeoptReason::Budget)
        vm.raise_value_budget(vm.s(func));
      vm.raise_value(vm.s(func));  // 原错误值仍在 func 槽（try_call 的约定）
    }

    const int nres = vm.top() - func;
    if (nres == 0) set_bool(&result, true);
    else result = vm.s(func);
  } else {
    const auto& nmod = std::get<ResolvedNativeModule>(resolution);
    result = load_native_module(vm, module_id, nmod);
  }

  // 先做成宿主根再进缓存：缓存值必须活过 GC 压力；写入失败（bad_alloc）时
  // ScopeExit 仍会把 loading_stack_ 退回，且不留下缓存项。
  LuaValue rooted = make_value(result);
  loaded_modules_.emplace(canonical_id, rooted);

  // 返回值写回 base（CFn 契约：base 同时是第一个实参槽，实参已读完）。
  vm.s(base) = result;
  vm.top() = entry_top;
  return 1;
}

namespace detail {
int c_import(state::VM& vm, int base, int narg) {
  Value& self = vm.s(base - 1);
  auto* cl = state::cl_value(&self);
  State* st = static_cast<State*>(cl->upvalues[0].payload.p);
  return st->import_entry(vm, base, narg);
}

struct Root {
  State* state = nullptr;
  std::weak_ptr<Liveness> alive;
  int index = -1;
  Root() = default;
  Root(State* s, std::weak_ptr<Liveness> a, int i)
      : state(s), alive(std::move(a)), index(i) {}
  ~Root() {
    if (auto a = alive.lock(); a && state != nullptr) state->release_root(index);
  }
};
}  // namespace detail

obj::Table* State::table_for_register(const LuaTable& target) const {
  if (!target.table_.root_ || target.table_.root_->alive.expired() ||
      target.table_.root_->state != this) {
    std::fprintf(stderr,
                 "lua.embed: ExternInto 目标表无效或属于另一台 State\n");
    std::abort();
  }
  const Value* v = target.table_value();
  if (v == nullptr || tt::novariant(v->tt) != tt::VTABLE) {
    std::fprintf(stderr, "lua.embed: ExternInto 目标不是表\n");
    std::abort();
  }
  return obj::gco2t(gc_value(v));
}

Outcome State::run(std::string_view src, std::string_view chunkname) {
  return run_impl(src, chunkname, nullptr);
}

RunResult State::run_values(std::string_view src,
                                   std::string_view chunkname) {
  RunResult rr;
  try {
    rr.outcome = run_impl(src, chunkname, &rr.values);
  } catch (const std::bad_alloc&) {
    rr.outcome = Outcome{};
    rr.outcome.ok = false;
    rr.outcome.over_memory = true;
    rr.outcome.message = "not enough memory";
  }
  if (!rr.outcome.ok) rr.values.clear();
  return rr;
}

LuaValue State::make_value(const Value& v) {
  int idx = -1;
  if (vm_.host_root_free.empty()) {
    idx = static_cast<int>(vm_.host_roots.size());
    vm_.host_roots.push_back(v);
  } else {
    idx = vm_.host_root_free.back();
    vm_.host_root_free.pop_back();
    vm_.host_roots[static_cast<std::size_t>(idx)] = v;
  }
  try {
    return LuaValue(
        std::make_shared<detail::Root>(this, alive_, idx));
  } catch (...) {
    release_root(idx);  // 根槽不能泄漏；异常留给 run_values/宿主
    throw;
  }
}

void State::release_root(int index) {
  if (index < 0 || static_cast<std::size_t>(index) >= vm_.host_roots.size())
    return;
  set_nil(&vm_.host_roots[static_cast<std::size_t>(index)]);
  vm_.host_root_free.push_back(index);
}

// ---------------------------------------------------------------------------
// LuaValue / LuaTable：宿主侧的安全句柄
// ---------------------------------------------------------------------------

const Value* lua_value_of(const std::shared_ptr<detail::Root>& r) {
  if (!r || r->index < 0 || r->alive.expired()) return nullptr;
  const auto& roots = r->state->vm_.host_roots;
  if (static_cast<std::size_t>(r->index) >= roots.size()) return nullptr;
  return &roots[static_cast<std::size_t>(r->index)];
}

LuaValue::Kind LuaValue::kind() const {
  const Value* v = lua_value_of(root_);
  if (v == nullptr) return Kind::Nil;
  switch (tt::novariant(v->tt)) {
    case tt::TNIL: return Kind::Nil;
    case tt::TBOOLEAN: return Kind::Boolean;
    case tt::TNUMBER:
      return v->tt == tt::VNUMINT ? Kind::Integer : Kind::Number;
    case tt::TSTRING: return Kind::String;
    case tt::TTABLE: return Kind::Table;
    case tt::TFUNCTION: return Kind::Function;
    default: return Kind::Other;
  }
}

std::optional<bool> LuaValue::as_bool() const {
  const Value* v = lua_value_of(root_);
  if (v == nullptr) return std::nullopt;
  if (v->tt == tt::VTRUE) return true;
  if (v->tt == tt::VFALSE) return false;
  return std::nullopt;
}

std::optional<std::int64_t> LuaValue::as_int() const {
  const Value* v = lua_value_of(root_);
  if (v != nullptr && v->tt == tt::VNUMINT) return v->payload.i;
  return std::nullopt;
}

std::optional<double> LuaValue::as_number() const {
  const Value* v = lua_value_of(root_);
  if (v == nullptr) return std::nullopt;
  if (v->tt == tt::VNUMFLT) return v->payload.n;
  if (v->tt == tt::VNUMINT) return static_cast<double>(v->payload.i);
  return std::nullopt;
}

std::optional<std::string> LuaValue::as_string() const {
  const Value* v = lua_value_of(root_);
  if (v == nullptr || tt::novariant(v->tt) != tt::TSTRING)
    return std::nullopt;
  return std::string(state::VM::string_view_of(*v));
}

std::optional<LuaTable> LuaValue::as_table() const {
  if (kind() != Kind::Table) return std::nullopt;
  return LuaTable(*this);  // 共用同一个根
}

std::optional<LuaFunction> LuaValue::as_function() const {
  if (kind() != Kind::Function) return std::nullopt;
  return LuaFunction(*this);  // 同一个根：不是拷贝闭包，是钉住它
}

bool LuaFunction::valid() const {
  const Value* v = lua_value_of(fn_.root_);
  return v != nullptr && tt::novariant(v->tt) == tt::TFUNCTION;
}

const Value* LuaTable::table_value() const {
  const Value* v = lua_value_of(table_.root_);
  if (v == nullptr || tt::novariant(v->tt) != tt::VTABLE) return nullptr;
  return v;
}

bool LuaTable::valid() const { return table_value() != nullptr; }

bool LuaTable::same_state(const LuaValue& v) const {
  if (!table_.root_ || table_.root_->alive.expired()) return false;
  if (!v.root_) return true;  // 默认 nil，无 State
  return v.root_->state == table_.root_->state && !v.root_->alive.expired();
}

LuaValue LuaTable::get(std::string_view key) const {
  const Value* tv = table_value();
  if (tv == nullptr) return {};
  State* s = table_.root_->state;
  Value k;
  try {
    s->vm_.set_str(&k, key);
  } catch (...) {
    return {};
  }
  const Value* v =
      s->vm_.gc_.t_get(obj::gco2t(gc_value(tv)), k);
  if (v == nullptr) return {};
  try {
    return s->make_value(*v);
  } catch (...) {
    return {};
  }
}

LuaValue LuaTable::get(std::int64_t index) const {
  const Value* tv = table_value();
  if (tv == nullptr) return {};
  State* s = table_.root_->state;
  Value k;
  set_int(&k, index);
  const Value* v = s->vm_.gc_.t_get(obj::gco2t(gc_value(tv)), k);
  if (v == nullptr) return {};
  try {
    return s->make_value(*v);
  } catch (...) {
    return {};
  }
}

LuaValue LuaTable::get(double key) const {
  const Value* tv = table_value();
  if (tv == nullptr) return {};
  State* s = table_.root_->state;
  Value k;
  set_flt(&k, key);
  const Value* v = s->vm_.gc_.t_get(obj::gco2t(gc_value(tv)), k);
  if (v == nullptr) return {};
  try {
    return s->make_value(*v);
  } catch (...) {
    return {};
  }
}


bool LuaTable::set(std::string_view key, const LuaValue& v) {
  const Value* tv = table_value();
  if (tv == nullptr || !same_state(v)) return false;
  State* s = table_.root_->state;
  try {
    Value k;
    s->vm_.set_str(&k, key);
    // 键和值都必须先有根：`t_set` 可能扩容并触发 GC，而 C++ 局部 Value
    // 不在 VM 栈上，GC 看不见。
    LuaValue kr = s->make_value(k);
    Value val;
    if (!v.root_) set_nil(&val);
    else
      val = s->vm_.host_roots[static_cast<std::size_t>(v.root_->index)];
    LuaValue vr = s->make_value(val);
    // `make_value` 可能让 host_roots 扩容，之前的 tv 指针已失效。
    tv = table_value();
    if (tv == nullptr) return false;
    s->vm_.gc_.t_set(obj::gco2t(gc_value(tv)), k, val);
  } catch (...) {
    return false;
  }
  return true;
}

bool LuaTable::set(std::int64_t index, const LuaValue& v) {
  const Value* tv = table_value();
  if (tv == nullptr || !same_state(v)) return false;
  State* s = table_.root_->state;
  try {
    Value k;
    set_int(&k, index);
    Value val;
    if (!v.root_) set_nil(&val);
    else
      val = s->vm_.host_roots[static_cast<std::size_t>(v.root_->index)];
    // 数值键不会被回收；值仍要先有根（t_set 可能触发 GC）。
    LuaValue vr = s->make_value(val);
    tv = table_value();
    if (tv == nullptr) return false;
    s->vm_.gc_.t_set(obj::gco2t(gc_value(tv)), k, val);
  } catch (...) {
    return false;
  }
  return true;
}

bool LuaTable::set(std::string_view key, std::int64_t v) {
  return set(key, [&] {
    const Value* tv = table_value();
    if (tv == nullptr) return LuaValue{};
    State* s = table_.root_->state;
    Value val;
    set_int(&val, v);
    return s->make_value(val);
  }());
}

bool LuaTable::set(std::string_view key, double v) {
  const Value* tv = table_value();
  if (tv == nullptr) return false;
  State* s = table_.root_->state;
  try {
    Value val;
    set_flt(&val, v);
    return set(key, s->make_value(val));
  } catch (...) {
    return false;
  }
}

bool LuaTable::set(std::string_view key, bool v) {
  const Value* tv = table_value();
  if (tv == nullptr) return false;
  State* s = table_.root_->state;
  try {
    Value val;
    set_bool(&val, v);
    return set(key, s->make_value(val));
  } catch (...) {
    return false;
  }
}

bool LuaTable::set(std::string_view key, std::string_view v) {
  const Value* tv = table_value();
  if (tv == nullptr) return false;
  State* s = table_.root_->state;
  try {
    Value val;
    s->vm_.set_str(&val, v);
    return set(key, s->make_value(val));
  } catch (...) {
    return false;
  }
}

bool LuaTable::set(const LuaValue& key, const LuaValue& v) {
  const Value* tv = table_value();
  if (tv == nullptr || !same_state(key) || !same_state(v)) return false;
  State* s = table_.root_->state;
  try {
    Value val;
    if (!v.root_) set_nil(&val);
    else
      val = s->vm_.host_roots[static_cast<std::size_t>(v.root_->index)];
    Value k;
    if (!key.root_) set_nil(&k);
    else
      k = s->vm_.host_roots[static_cast<std::size_t>(key.root_->index)];
    // 两个句柄的根槽都可能因 make_value 扩容而移动；先各自生根再重取表指针。
    LuaValue kr = s->make_value(k);
    LuaValue vr = s->make_value(val);
    tv = table_value();
    if (tv == nullptr) return false;
    k = s->vm_.host_roots[static_cast<std::size_t>(kr.root_->index)];
    val = s->vm_.host_roots[static_cast<std::size_t>(vr.root_->index)];
    s->vm_.gc_.t_set(obj::gco2t(gc_value(tv)), k, val);
  } catch (...) {
    return false;
  }
  return true;
}

std::size_t LuaTable::length() const {
  const Value* tv = table_value();
  if (tv == nullptr) return 0;
  return static_cast<std::size_t>(
      table_.root_->state->vm_.gc_.t_len(obj::gco2t(gc_value(tv))));
}

std::vector<LuaValue> LuaTable::array() const {
  std::vector<LuaValue> out;
  const std::size_t n = length();
  out.reserve(n);
  for (std::size_t i = 0; i < n; i++)
    out.push_back(get(static_cast<std::int64_t>(i)));
  return out;
}

std::vector<std::pair<LuaValue, LuaValue>> LuaTable::entries() const {
  std::vector<std::pair<LuaValue, LuaValue>> out;
  const Value* tv = table_value();
  if (tv == nullptr) return out;
  State* s = table_.root_->state;
  Value k;
  set_nil(&k);
  Value nk, nv;
  try {
    for (;;) {
      tv = table_value();  // make_value 可能让 host_roots 扩容
      if (tv == nullptr) break;
      if (!s->vm_.gc_.t_next(obj::gco2t(gc_value(tv)), k, nk, nv)) break;
      out.emplace_back(s->make_value(nk), s->make_value(nv));
      k = nk;
    }
  } catch (...) {
    // OOM/异常时不返回半张表（半张表会被误读成"只有这些键"）。
    out.clear();
  }
  return out;
}

LuaValue LuaTable::value() const { return table_; }

LuaValue State::new_bool(bool v) {
  try {
    Value value;
    set_bool(&value, v);
    return make_value(value);
  } catch (...) {
    return {};
  }
}

LuaValue State::new_int(std::int64_t v) {
  try {
    Value value;
    set_int(&value, v);
    return make_value(value);
  } catch (...) {
    return {};
  }
}

LuaValue State::new_number(double v) {
  try {
    Value value;
    set_flt(&value, v);
    return make_value(value);
  } catch (...) {
    return {};
  }
}

LuaValue State::new_string(std::string_view v) {
  try {
    Value value;
    vm_.set_str(&value, v);
    return make_value(value);
  } catch (...) {
    return {};
  }
}

LuaTable State::new_table() {
  try {
    obj::Table* t = collector_.new_table(0, 0);
    Value value;
    set_gc(&value, reinterpret_cast<GCObject*>(t));
    LuaValue rooted = make_value(value);
    return rooted.as_table().value_or(LuaTable{});
  } catch (...) {
    return {};
  }
}

RunResult State::call(const LuaFunction& fn,
                             std::span<const CallArg> args) {
  RunResult rr;
  // 入口栈顶：**所有**失败路径都收回到这里（与 run_impl 同一条纪律）。
  const int entry_top = vm_.top();
  auto fail = [&](std::string_view msg) {
    rr.outcome = Outcome{};
    rr.outcome.ok = false;
    rr.outcome.message = std::string(msg);
    rr.values.clear();
    vm_.top() = entry_top;
    return rr;
  };

  // ---- 句柄有效性 ----
  // **先判存活令牌、再碰根槽**。State 析构之后 `host_roots` 已经跟着 VM 走了，
  // 任何"先解引用再判空"的写法都是 UAF（这条的判据是 asan 档，见 negctl 的
  // `lua-fn-no-liveness`）。
  if (!fn.fn_.root_ || fn.fn_.root_->alive.expired())
    return fail("LuaFunction is no longer valid (State has been destroyed)");
  if (fn.fn_.root_->state != this)
    return fail("LuaFunction belongs to a different State");
  const Value* fv = lua_value_of(fn.fn_.root_);
  if (fv == nullptr || tt::novariant(fv->tt) != tt::TFUNCTION)
    return fail("LuaFunction does not refer to a function");

  // ---- 重入（v1 只允许宿主顶层调用）----
  // 判据与 `bump_borrow_epoch_if_top` 是同一条：当前线程没有活的 CallInfo。
  // 用一个近似（比如看栈顶）会漏掉"在 extern 里但栈恰好是空的"这种形状。
  if (!vm_.cis().empty())
    return fail("State::call is not reentrant");

  // ---- 实参同源 ----
  // 跨 State 的句柄是**值通道**错误，不是 abort：宿主很可能只是拿错了句柄，
  // 而 abort 会让一次误用在产品里变成不可诊断的现场（决策见 docs/规范-宿主回调与extern上下文.md §3）。
  for (const CallArg& a : args) {
    const auto* v = std::get_if<LuaValue>(&a.value_);
    if (v == nullptr || !v->root_) continue;  // 标量 / nil
    if (v->root_->alive.expired() || v->root_->state != this)
      return fail("CallArg belongs to a different State");
  }

  const std::size_t oom0 = collector_.oom_count();
  const int narg = static_cast<int>(args.size());

  // ---- 函数先落槽、把 top 抬过去 ----
  // 之后每个实参的 intern/拷贝都可能分配并触发 GC（git:AGENTS.md §4.3：新建对象在
  // 挂上根之前不会遇到 GC）。所以函数必须**先**成为根，实参逐个 push。
  vm_.ensure(entry_top + 1);
  vm_.s(entry_top) = *fv;
  vm_.top() = entry_top + 1;

  try {
    for (const CallArg& a : args) {
      vm_.ensure(vm_.top() + 1);
      Value& slot = vm_.s(vm_.top());
      if (const auto* b = std::get_if<bool>(&a.value_)) {
        set_bool(&slot, *b);
      } else if (const auto* i = std::get_if<std::int64_t>(&a.value_)) {
        set_int(&slot, *i);
      } else if (const auto* d = std::get_if<double>(&a.value_)) {
        set_flt(&slot, *d);
      } else if (const auto* s = std::get_if<std::string_view>(&a.value_)) {
        // VM 当场 intern；string_view 只需活过这一次调用（调用方保证）。
        vm_.set_str(&slot, *s);
      } else {
        const LuaValue& lv = std::get<LuaValue>(a.value_);
        // 同源已在上一条循环里验过；这里再把一次空指针压成 nil。
        const Value* pv = lua_value_of(lv.root_);
        if (pv != nullptr) slot = *pv;
        else set_nil(&slot);
      }
      vm_.top() += 1;
    }
  } catch (const Raise& r) {
    // intern 的 OOM 等：同样只走值通道。`raw_unwind` 到不了这里（没有协程），
    // 真出现就原样上抛，别把 Yield 吞成一次"调用失败"。
    if (raw_unwind(r.reason)) {
      vm_.top() = entry_top;
      throw;
    }
    const Value e = vm_.s(static_cast<int>(r.err_value.raw()));
    rr.outcome = Outcome{};
    rr.outcome.ok = false;
    rr.outcome.over_memory = collector_.oom_count() != oom0;
    if (is_string(&e)) {
      rr.outcome.message = std::string(state::VM::string_view_of(e));
      rr.outcome.error_was_string = true;
    } else {
      rr.outcome.message = std::string(kNonStringError);
    }
    rr.values.clear();
    vm_.top() = entry_top;
    return rr;
  } catch (const std::bad_alloc&) {
    rr.outcome = Outcome{};
    rr.outcome.ok = false;
    rr.outcome.over_memory = true;
    rr.outcome.message = "not enough memory";
    rr.values.clear();
    vm_.top() = entry_top;
    return rr;
  }

  rr.outcome = call_pushed(entry_top, narg, &rr.values, oom0, entry_top);
  if (!rr.outcome.ok) rr.values.clear();
  return rr;
}

Idle State::idle() {
  return Idle{vm_.cis().size(), vm_.cur->thread.top};
}

}  // namespace lua::embed

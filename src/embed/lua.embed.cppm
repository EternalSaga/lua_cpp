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
#include <string>
#include <string_view>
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
/// **export import**：宿主的类型词汇表（`Borrowed<T>`、`Attrs`、
/// `TypeBuilder<T>`）就住在 lua.ffi 里。不导出的话宿主为了写一个
/// `Borrowed<Transform>` 还得自己去 import 内部模块，窄接口就白设了。
/// 它导不出 `state::VM`——那个在 lua.state 里，本模块只是 import。
export import lua.ffi;

export namespace lua::embed {

/// 一次宿主调用的结果。**只有值通道**：解释器的错误在这里是返回值，不是异常。
struct Outcome {
  bool ok = true;
  /// 失败消息。错误对象**不是字符串**时给 `kNonStringError`，**不去 tostring**：
  /// 那会调用用户的 `__tostring`，而"刚展开完一次错误"的位置再跑用户代码就是
  /// 二次错误。参考同规（`luaE_warnerror` 走 `lua_tostring`，对表返回 NULL）。
  std::string message;
  bool error_was_string = false;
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

/// 一个解释器实例。拥有收集器、VM、语法树暂存区。
class State {
 public:
  /// 装配顺序是承重的：Collector 先于 VM 构造、后于 VM 析构（`~VM` 要跑
  /// `__gc` 终结器，那时收集器必须还活着）。声明顺序即构造顺序，
  /// 析构反序 ⇒ `arena_`、`vm_` 都在 `collector_` 之前走。
  State();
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
  /// 把一个 C++ 函数接进全局表。签名支持的类型见 `lua.ffi`；**不支持的在
  /// 编译期就编不过**（判据：`tools/ffisigcheck.py`）。
  template <class R, class... A>
  void Extern(std::string_view name, R (*fn)(A...), ffi::Attrs attrs = {}) {
    ffi::Extern(vm_, name, fn, attrs);
  }

  /// 契约清单（JSON，字段见 `state::VM::contract_json`）。
  ///
  /// **为什么这是宿主必须能拿到的东西**：ADR-0008 说"宿主注册表是契约的唯一
  /// 真相源"，而"真相源"只有在**能被机器读**的时候才成立——否则离线调用点
  /// 校验器只能读一份手抄名单，而手抄名单一定会过期（AGENTS §4：推导值不落盘、
  /// 锚在常量上的判据一定会失效）。清单从注册表**当场生成**，没有第二条路可以
  /// 走，也就没有可以漂移的第二份真相。
  std::string dump_contract() const { return vm_.contract_json(); }

  /// 跑一段脚本（解析 → 加载 → 执行）。**不抛异常**：解析失败与运行期错误
  /// 都进 `Outcome`。
  Outcome run(std::string_view src, std::string_view chunkname);

  Idle idle();

  /// 错误对象不是字符串时的固定文案（导出给宿主，别各抄一遍）。
  static constexpr std::string_view kNonStringError =
      "error object is not a string";

 private:
  gc::RootTable roots_;
  gc::Collector collector_{roots_};
  state::VM vm_;
};

inline State::State() : vm_(collector_) {
  load::open(vm_);
  libs::open(vm_);
}

inline State::~State() = default;  // 声明顺序保证 vm_ 先于 collector_ 析构

inline Outcome State::run(std::string_view src, std::string_view chunkname) {
  Outcome out;
  ast::Arena arena;
  parse::Parser::Options opts;
  parse::Parser p(src, chunkname, arena, opts);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    // **加载期错误走返回值，不走异常**：语法错误发生的时候还没有 Lua 栈，
    // 压根没有可以展开的东西（ADR-0015 决策 11 的 B 通道）。
    out.ok = false;
    out.message = chunk.error().body;
    out.error_was_string = true;
    return out;
  }
  const int func = load::load_main(vm_, p.take_proto());
  auto r = vm_.try_call(func, 0, state::kMultRet);
  if (r) return out;
  const Value e = vm_.s(static_cast<int>(r.error().value.raw()));
  out.ok = false;
  if (is_string(&e)) {
    out.message = std::string(state::VM::string_view_of(e));
    out.error_was_string = true;
  } else {
    out.message = std::string(kNonStringError);
  }
  return out;
}

inline Idle State::idle() {
  return Idle{vm_.cis().size(), vm_.cur->thread.top};
}

}  // namespace lua::embed

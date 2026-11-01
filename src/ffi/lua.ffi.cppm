// lua.ffi —— 类型化 extern 的第一层（M7 第一刀）。
//
// 定位（ADR-0015）：类型身份来自 **C++ 类型本身**，FFI 不自带内置类型，也没有
// 自己的类型语言。注册一个函数就是把一个 C++ 函数指针按它的真实签名接进 Lua：
//
//   lua::ffi::Extern(vm, "add", &add);        // int64_t add(int64_t, int64_t)
//
// 调用点做的事就是「参数从槽 load → 一次间接 call → 结果写回 base」，与 ADR-0006
// 的零 marshaling 一致。本层**不碰 VM**：thunk 就是普通的 CFn，走现成的
// run_c/precall 路径，所以它不引入任何新的调用约定。
//
// 本刀只覆盖四种值（integer/number/boolean/string_view）。带类型身份的外部值
// （强类型标量、聚合体、借用句柄 + 纪元）是下一刀的事，见 ADR-0015 决策 2/4。
//
// **注册必须显式拿 VM**（不是全局 API）：ADR-0015 决策 6 —— 注册表挂在 VM 实例
// 上，模块里的 inline/static 变量在插件里会各有一份，插件注册的东西宿主看不见。
module;
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

export module lua.ffi;

import lua.core;
import lua.obj;
import lua.state;

export namespace lua::ffi {

namespace detail {

using VM = state::VM;

/// 注册时存进闭包的量：upvalues[0] = 裸函数指针（light userdata），
/// upvalues[1] = 名字（报错用）。名字也走 upvalue 而不是每次回溯调用点，
/// 是为了让错误消息不依赖 funcname 的启发式——那是可观测面里最不稳的一格。
inline constexpr std::size_t kUpFn = 0;
inline constexpr std::size_t kUpName = 1;

/// 错误消息的唯一构造点。形状照参考的 luaL_argerror：
/// `bad argument #N to 'name' (integer expected, got string)`。
/// `N` 是 **1-based 的"第几个参数"**——这不是数组下标，是给人看的编号，
/// 方言的 0-based 铁律不适用于文案里的序数。
inline std::string bad_arg_message(std::string_view want,
                                   const Value& got, int idx,
                                   std::string_view name) {
  std::string m = "bad argument #";
  m += std::to_string(idx + 1);
  m += " to '";
  m += name;
  m += "' (";
  m += want;
  m += " expected, got ";
  m += VM::typename_of(got.tt);
  m += ")";
  return m;
}

[[noreturn]] inline void bad_type(VM& vm, std::string m) {
  vm.error(std::move(m), 1);  // skip=1：位置取调用点（luaL_error level 1）
}

/// 参数槽 → C++ 值。每个特化都必须**先检查 tag 再读 payload**：读错的 tag
/// 等于读垃圾，而 asan 看不见（值本身还在内存里）。
template <class T>
struct Arg;

template <>
struct Arg<std::int64_t> {
  static std::int64_t get(VM& vm, int slot, int idx, std::string_view name) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VNUMINT) return v.payload.i;
    // 参考 luaL_checkinteger：浮点**当且仅当**是整值时才接受。
    if (v.tt == tt::VNUMFLT) {
      const double d = v.payload.n;
      const auto i = static_cast<std::int64_t>(d);
      if (static_cast<double>(i) == d) return i;
    }
    bad_type(vm, bad_arg_message("integer", v, idx, name));
  }
};

template <>
struct Arg<double> {
  static double get(VM& vm, int slot, int idx, std::string_view name) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VNUMFLT) return v.payload.n;
    if (v.tt == tt::VNUMINT) return static_cast<double>(v.payload.i);
    bad_type(vm, bad_arg_message("number", v, idx, name));
  }
};

template <>
struct Arg<bool> {
  static bool get(VM& vm, int slot, int idx, std::string_view name) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VTRUE) return true;
    if (v.tt == tt::VFALSE) return false;
    // **刻意严格**：不接 Lua 的"假值"惯例（0/"" 为真）。类型化 FFI 的整个
    // 卖点就是"声明了什么就只收什么"；放宽这一格等于把类型检查变成装饰。
    bad_type(vm, bad_arg_message("boolean", v, idx, name));
  }
};

template <>
struct Arg<std::string_view> {
  static std::string_view get(VM& vm, int slot, int idx, std::string_view name) {
    const Value& v = vm.s(slot);
    // 字节视图直指 interned 串：GC 非移动（ADR-0003），调用期内指针稳定 ⇒
    // 零拷贝。调用期之外它自然失效（借用纪元那一刀再管可存储的情形）。
    if (tt::novariant(v.tt) == tt::TSTRING) return VM::string_view_of(v);
    bad_type(vm, bad_arg_message("string", v, idx, name));
  }
};

/// 返回值的落点：结果写回 base（CFn 契约：base 同时是第一个实参的槽）。
/// 调用方必须**先把实参全部读出来**再调用，否则会踩掉实参。
template <class T>
struct Ret;

template <>
struct Ret<std::int64_t> {
  static int put(VM& vm, int slot, std::int64_t x) {
    set_int(&vm.s(slot), x);
    return 1;
  }
};
template <>
struct Ret<double> {
  static int put(VM& vm, int slot, double x) {
    set_flt(&vm.s(slot), x);
    return 1;
  }
};
template <>
struct Ret<bool> {
  static int put(VM& vm, int slot, bool x) {
    set_bool(&vm.s(slot), x);
    return 1;
  }
};
template <>
struct Ret<std::string_view> {
  static int put(VM& vm, int slot, std::string_view x) {
    // set_str 先 new_string（拷贝）再写槽 ⇒ 即使 x 指向 base 那个槽里的串
    // 也安全（拷贝发生在覆盖之前）。
    vm.set_str(&vm.s(slot), x);
    return 1;
  }
};

template <class T>
inline constexpr bool is_supported_v =
    std::is_same_v<std::decay_t<T>, std::int64_t> ||
    std::is_same_v<std::decay_t<T>, double> ||
    std::is_same_v<std::decay_t<T>, bool> ||
    std::is_same_v<std::decay_t<T>, std::string_view>;

}  // namespace detail

/// 一个 extern 的运行体。模板参数来自注册时那个 C++ 函数指针的真实签名，
/// 所以每条路径在编译期就定死了；运行期只剩 tag 检查与一次间接 call。
template <class R, class... A>
int extern_thunk(state::VM& vm, int base, int narg) {
  using detail::Arg;
  using detail::Ret;
  Value& self = vm.s(base - 1);
  auto* cl = state::cl_value(&self);
  auto fn = reinterpret_cast<R (*)(A...)>(cl->upvalues[detail::kUpFn].payload.p);
  const std::string_view name =
      state::VM::string_view_of(cl->upvalues[detail::kUpName]);

  if (narg != static_cast<int>(sizeof...(A))) {
    std::string m = "bad argument count to '";
    m += name;
    m += "' (";
    m += std::to_string(sizeof...(A));
    m += " expected, got ";
    m += std::to_string(narg);
    m += ")";
    vm.error(m, 1);
  }

  // 先把实参全部读出来再调用：结果写回 base 会覆盖第一个实参。
  auto args = [&]<std::size_t... I>(std::index_sequence<I...>) {
    return std::tuple<std::decay_t<A>...>{
        Arg<std::decay_t<A>>::get(vm, base + static_cast<int>(I),
                                  static_cast<int>(I), name)...};
  }(std::index_sequence_for<A...>{});

  if constexpr (std::is_void_v<R>) {
    std::apply(fn, args);
    return 0;
  } else {
    return Ret<std::decay_t<R>>::put(vm, base, std::apply(fn, args));
  }
}

/// 把一个 C++ 函数接进 Lua 的全局表。
///
/// 支持的签名（第一刀）：参数与返回值 ∈ {int64_t, double, bool, string_view}，
/// 返回值另可 void。其余在编译期被 static_assert 拦下——**不是"跑起来再说"**，
/// 因为类型表生成器要从同一份签名出发，签名里出现不支持的类型等于映射不闭合。
template <class R, class... A>
void Extern(state::VM& vm, std::string_view name, R (*fn)(A...)) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7 first cut)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7 first cut)");

  // **顺序是有讲究的**（AGENTS §4 的"新建对象在挂上根之前不会遇到 GC"）：
  //   1. 名字先写进栈槽（分配在前，且立刻有根）；
  //   2. 闭包创建后**立刻**写进下一个栈槽，中间不许有任何分配；
  //   3. t_set 可能触发哈希扩容/GC，此时 key 与闭包都在栈上。
  vm.ensure(vm.top() + 3);
  const int kslot = vm.top();
  vm.set_str(&vm.s(kslot), name);
  vm.top() = kslot + 1;

  Value ups[2];
  set_lightuserdata(&ups[0], reinterpret_cast<void*>(fn));
  ups[1] = vm.s(kslot);
  state::Closure* cl =
      vm.new_c_closure(&extern_thunk<R, A...>, std::span<const Value>(ups, 2));
  const int cslot = vm.top();
  state::set_closure(&vm.s(cslot), cl);
  vm.top() = cslot + 1;

  vm.gc_.t_set(vm.globals, vm.s(kslot), vm.s(cslot));
  vm.top() = kslot;
}

}  // namespace lua::ffi

// lua.ffi —— 类型化 extern（M7）。
//
// 定位（ADR-0015）：类型身份来自 **C++ 类型本身**，FFI 不自带内置类型，也没有
// 自己的类型语言。注册一个函数就是把一个 C++ 函数指针按它的真实签名接进 Lua：
//
//   enum class Entity : std::uint32_t {};
//   ffi::Scalar<Entity>(vm, "entity");            // 强类型标量：短名 entity
//   ffi::Extern(vm, "entity_value", &entity_value);  // int64_t(Entity)
//
// 调用点做的事就是「参数从槽 load → 一次间接 call → 结果写回 base」，与 ADR-0006
// 的零 marshaling 一致。本层**不碰 VM 的调用约定**：thunk 就是普通的 CFn，走现成
// 的 run_c/precall 路径。
//
// 本刀支持：integer / number / boolean / string_view，以及**强类型标量**
// （`enum class`；值存在 payload 里，类型身份存在 `Value::type_id`）。聚合体、
// 借用句柄 + epoch、类型表生成器是后面几刀，见 ADR-0015 决策 2/4/5。
//
// **注册必须显式拿 VM**（不是全局 API）：ADR-0015 决策 6 —— 注册表挂在 VM 实例
// 上，模块里的 inline/static 变量在插件里会各有一份，插件注册的东西宿主看不见。
module;
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>

export module lua.ffi;

import lua.core;
import lua.obj;
import lua.state;

export namespace lua::ffi {

/// 借用句柄（ADR-0008 §2 / ADR-0015 决策 4）：**C++ 拥有对象，脚本只是引用**。
/// 与 `Borrowed<T>` 在 C++ 侧的含义一致（活不过本次宿主调用），区别在于 Lua 没有
/// 类型系统能阻止你把它存下来——那一半由**epoch**在运行期补上。
template <class T>
struct Borrowed {
  T* p = nullptr;
};

namespace detail {

using VM = state::VM;

template <class T>
struct IsBorrowed : std::false_type {};
template <class T>
struct IsBorrowed<Borrowed<T>> : std::true_type {};
template <class T>
inline constexpr bool is_borrowed_v = IsBorrowed<std::decay_t<T>>::value;

/// 闭包的 upvalue 布局：0 = 裸函数指针（light userdata），1 = 名字（报错用），
/// 2..2+N-1 = 每个实参的类型 id，2+N = 返回值的类型 id（基础类型为 0）。
/// 名字走 upvalue 而不是回溯调用点：funcname 的启发式是可观测面里最不稳的一格。
inline constexpr std::size_t kUpFn = 0;
inline constexpr std::size_t kUpName = 1;
inline constexpr std::size_t kUpArgBase = 2;
/// 返回值 id 与属性位的下标依赖参数个数，见 `Extern` 里的 kUpRetId / kUpAttrs。

/// 错误消息的唯一构造点。形状照参考的 luaL_argerror：
/// `bad argument #N to 'name' (integer expected, got string)`。
/// `N` 是 **1-based 的"第几个参数"**——给人看的编号，不适用 0-based 铁律。
inline std::string bad_arg_message(VM& vm, std::string_view want,
                                   const Value& got, int idx,
                                   std::string_view name) {
  std::string m = "bad argument #";
  m += std::to_string(idx + 1);
  m += " to '";
  m += name;
  m += "' (";
  m += want;
  m += " expected, got ";
  m += vm.typename_of(got);
  m += ")";
  return m;
}

[[noreturn]] inline void bad_type(VM& vm, std::string m) {
  vm.error(std::move(m), 1);  // skip=1：位置取调用点（luaL_error level 1）
}

/// epoch 过期：**不是"类型不对"，是"这个引用已经死了"**。分开报是因为两者的
/// 修法完全不同——类型不对改调用，过期是"别把它存下来，每次重新取"。
[[noreturn]] inline void bad_stale(VM& vm, std::string_view want, int idx,
                                   std::string_view name) {
  std::string m = "bad argument #";
  m += std::to_string(idx + 1);
  m += " to '";
  m += name;
  m += "' (";
  m += want;
  m += " expected, got a stale borrow)";
  bad_type(vm, std::move(m));
}

/// 参数槽 → C++ 值。每个特化都必须**先检查 tag 再读 payload**：读错的 tag
/// 等于读垃圾，而 asan 看不见（值本身还在内存里）。
template <class T>
struct Arg;

/// 外部值（标量或聚合体）：tag 的**变体**必须与注册时的类别一致，且 type_id
/// 必须是注册时那一个。变体也要查：把 `Vec3` 传给要 `entity` 的参数，两者
/// 都是 TEXTERN + 一个整数 payload，只有 (变体, type_id) 能区分。
template <class T>
struct Arg {
  static T get(VM& vm, int slot, int idx, std::string_view name,
               std::uint32_t want) {
    const Value& v = vm.s(slot);
    if constexpr (std::is_enum_v<T>) {
      if (v.tt == tt::VEXTERN && v.type_id == want)
        return static_cast<T>(v.payload.i);
    } else {
      static_assert(std::is_trivially_copyable_v<T> &&
                        std::is_trivially_destructible_v<T> &&
                        sizeof(T) <= 16,
                    "外部聚合体必须 trivially copyable + destructible 且 <=16B"
                    "（ADR-0015 决策 3：门槛是类型性质，不是字节数）");
      T out{};
      if (v.tt == tt::VEXTERN_AGG && v.type_id == want) {
        std::memcpy(&out, v.payload.raw, sizeof(T));
        return out;
      }
    }
    bad_type(vm, bad_arg_message(vm, vm.extern_type_name(want), v, idx, name));
  }
};

template <class T>
struct Arg<Borrowed<T>> {
  static Borrowed<T> get(VM& vm, int slot, int idx, std::string_view name,
                         std::uint32_t want) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VEXTERN_BORROW && v.type_id == want) {
      // epoch 检查。摘掉它，"存下来下一帧再用"就变成读已释放的对象——
      // 而 asan 未必抓得到（宿主池子可能还活着），值也常常还是旧值。
      if (v.payload.raw[1] == vm.borrow_epoch)
        return Borrowed<T>{reinterpret_cast<T*>(v.payload.raw[0])};
      detail::bad_stale(vm, vm.extern_type_name(want), idx, name);
    }
    bad_type(vm, bad_arg_message(vm, vm.extern_type_name(want), v, idx, name));
  }
};

template <>
struct Arg<std::int64_t> {
  static std::int64_t get(VM& vm, int slot, int idx, std::string_view name,
                          std::uint32_t = 0) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VNUMINT) return v.payload.i;
    // 参考 luaL_checkinteger：浮点**当且仅当**是整值时才接受。
    if (v.tt == tt::VNUMFLT) {
      const double d = v.payload.n;
      const auto i = static_cast<std::int64_t>(d);
      if (static_cast<double>(i) == d) return i;
    }
    bad_type(vm, bad_arg_message(vm, "integer", v, idx, name));
  }
};

template <>
struct Arg<double> {
  static double get(VM& vm, int slot, int idx, std::string_view name,
                    std::uint32_t = 0) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VNUMFLT) return v.payload.n;
    if (v.tt == tt::VNUMINT) return static_cast<double>(v.payload.i);
    bad_type(vm, bad_arg_message(vm, "number", v, idx, name));
  }
};

template <>
struct Arg<bool> {
  static bool get(VM& vm, int slot, int idx, std::string_view name,
                  std::uint32_t = 0) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VTRUE) return true;
    if (v.tt == tt::VFALSE) return false;
    // **刻意严格**：不接 Lua 的"假值"惯例（0/"" 为真）。类型化 FFI 的整个
    // 卖点就是"声明了什么就只收什么"；放宽这一格等于把类型检查变成装饰。
    bad_type(vm, bad_arg_message(vm, "boolean", v, idx, name));
  }
};

template <>
struct Arg<std::string_view> {
  static std::string_view get(VM& vm, int slot, int idx, std::string_view name,
                              std::uint32_t = 0) {
    const Value& v = vm.s(slot);
    // 字节视图直指 interned 串：GC 非移动（ADR-0003），调用期内指针稳定 ⇒
    // 零拷贝。调用期之外它自然失效（借用 epoch 那一刀再管可存储的情形）。
    if (tt::novariant(v.tt) == tt::TSTRING) return VM::string_view_of(v);
    bad_type(vm, bad_arg_message(vm, "string", v, idx, name));
  }
};

/// 返回值的落点：结果写回 base（CFn 契约：base 同时是第一个实参的槽）。
/// 调用方必须**先把实参全部读出来**再调用，否则会踩掉实参。
template <class T>
struct Ret;

template <class T>
struct Ret {
  static int put(VM& vm, int slot, T x, std::uint32_t want) {
    if constexpr (std::is_enum_v<T>) {
      set_extern(&vm.s(slot), want, static_cast<std::int64_t>(x));
    } else {
      static_assert(std::is_trivially_copyable_v<T> &&
                        std::is_trivially_destructible_v<T> && sizeof(T) <= 16,
                    "外部聚合体必须 trivially copyable + destructible 且 <=16B");
      set_extern_agg(&vm.s(slot), want, &x, sizeof(T));
    }
    return 1;
  }
};
template <class T>
struct Ret<Borrowed<T>> {
  static int put(VM& vm, int slot, Borrowed<T> x, std::uint32_t want) {
    // 创建时的 epoch = **当前**epoch：它只在本次宿主调用内有效。
    set_extern_borrow(
        &vm.s(slot), want,
        static_cast<void*>(const_cast<std::remove_const_t<T>*>(x.p)),
        vm.borrow_epoch);
    return 1;
  }
};

template <>
struct Ret<std::int64_t> {
  static int put(VM& vm, int slot, std::int64_t x, std::uint32_t = 0) {
    set_int(&vm.s(slot), x);
    return 1;
  }
};
template <>
struct Ret<double> {
  static int put(VM& vm, int slot, double x, std::uint32_t = 0) {
    set_flt(&vm.s(slot), x);
    return 1;
  }
};
template <>
struct Ret<bool> {
  static int put(VM& vm, int slot, bool x, std::uint32_t = 0) {
    set_bool(&vm.s(slot), x);
    return 1;
  }
};
template <>
struct Ret<std::string_view> {
  static int put(VM& vm, int slot, std::string_view x, std::uint32_t = 0) {
    // set_str 先 new_string（拷贝）再写槽 ⇒ 即使 x 指向 base 那个槽里的串
    // 也安全（拷贝发生在覆盖之前）。
    vm.set_str(&vm.s(slot), x);
    return 1;
  }
};

/// 四个原始值：它们**不需要注册**，类型身份由 Lua 自己的 tag 承担。
template <class T>
inline constexpr bool is_primitive_v =
    std::is_same_v<std::decay_t<T>, std::int64_t> ||
    std::is_same_v<std::decay_t<T>, double> ||
    std::is_same_v<std::decay_t<T>, bool> ||
    std::is_same_v<std::decay_t<T>, std::string_view>;

// `if constexpr` 是必要的：`void` 也走这条（返回值可以是 void），而
// `sizeof(std::decay_t<void>)` 在模板实参里就会炸。
template <class T>
consteval bool supported_impl() {
  using D = std::decay_t<T>;
  if constexpr (std::is_void_v<D>) {
    return false;
  } else {
    return is_primitive_v<T> || std::is_enum_v<D> || is_borrowed_v<T> ||
           (std::is_trivially_copyable_v<D> &&
            std::is_trivially_destructible_v<D> && sizeof(D) <= 16);
  }
}

template <class T>
inline constexpr bool is_supported_v = supported_impl<T>();

/// 注册时解析类型 id。**未注册就当场炸**：签名里出现一个没注册的外部类型，
/// 静默退化成"任何外部值都能过"比编译不过更糟（那正是本仓反复强调的
/// "不可能失败的检查比没有检查更糟"）。
template <class T>
std::int64_t registered_id(VM& vm) {
  if constexpr (is_primitive_v<T>) {
    return 0;
  } else {
    const std::uint32_t id =
        vm.extern_type_id(std::type_index(typeid(std::decay_t<T>)));
    if (id == 0) {
      std::fprintf(stderr,
                   "lua.ffi: extern 签名里的类型未注册（typeid=%s）；"
                   "先调用 ffi::Scalar<T> 或 ffi::Aggregate<T>\n",
                   std::type_index(typeid(std::decay_t<T>)).name());
      std::abort();
    }
    return static_cast<std::int64_t>(id);
  }
}

}  // namespace detail

/// 注册一个**强类型标量**（`enum class`）。短名进 VM 的注册表，`type()` 返回它。
/// 为什么门槛是 enum 而不是"任意 <=16B"：`enum class` 是 C++ 侧唯一能保证
/// "没有构造器/析构器、布局就是整型"的强类型；聚合体要走另一条（ADR-0015
/// 决策 2 的"≤16B 平凡聚合"），它的逐字段语义还没到。
template <class T>
void Scalar(state::VM& vm, std::string_view name) {
  static_assert(std::is_enum_v<T>,
                "ffi::Scalar<T> 只接受 enum class（强类型标量）");
  const std::uint32_t id = vm.register_extern_type(name, /*scalar=*/true);
  vm.bind_extern_type(std::type_index(typeid(T)), id);
}

/// 注册一个**聚合体**（≤16B 平凡类型）：整块内联进 `Value::payload`，
/// 按值进出、零分配。门槛是**类型性质**而不是字节数（ADR-0015 决策 3）：
/// 一个 24B 但含 `std::string` 的结构体被拷进来是"GC 永不释放 + 与原对象别名"
/// 的双重灾难，而 12B 的 Vec3 完全无害。
///
/// 本刀刻意**不给字段访问**：没有字段表就不知道 `x` 在哪、是什么类型。
/// 聚合体目前是"不透明但可比较、可传递"的值。
/// 注册一个**可被借用**的宿主类型：脚本拿到的是 8 字节引用，对象生死由 C++
/// 决定（GC 不标记、不回收，ADR-0015 决策 2）。名字是**被借的那个类型**
/// （`type(t) == "Transform"`），不是"Transform&"。
template <class T>
void Borrowable(state::VM& vm, std::string_view name) {
  static_assert(std::is_class_v<std::remove_const_t<T>> ||
                    std::is_union_v<std::remove_const_t<T>>,
                "ffi::Borrowable<T> 的 T 是宿主拥有的对象类型");
  const std::uint32_t id = vm.register_extern_type(name, /*scalar=*/false);
  // 键是**包装类型**：Borrowed<Transform> 与 Borrowed<const Transform> 是两个
  // 不同的注册项，签名里出现哪个就查哪个。
  vm.bind_extern_type(std::type_index(typeid(Borrowed<T>)), id);
}

template <class T>
void Aggregate(state::VM& vm, std::string_view name) {
  static_assert(!std::is_enum_v<T>, "enum class 请用 ffi::Scalar 注册");
  static_assert(std::is_trivially_copyable_v<T>,
                "外部聚合体必须 trivially copyable（ADR-0015 决策 3）");
  static_assert(std::is_trivially_destructible_v<T>,
                "有析构器的类型不能按值拷进 VM：GC 不会替它跑析构");
  static_assert(sizeof(T) >= 1 && sizeof(T) <= 16,
                "外部聚合体必须放得进 Value 的 16B payload");
  static_assert(alignof(T) <= 16, "对齐超过 16 放不进 payload");
  const std::uint32_t id =
      vm.register_extern_type(name, /*scalar=*/false,
                              static_cast<std::uint32_t>(sizeof(T)));
  vm.bind_extern_type(std::type_index(typeid(T)), id);
}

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
        Arg<std::decay_t<A>>::get(
            vm, base + static_cast<int>(I), static_cast<int>(I), name,
            static_cast<std::uint32_t>(
                cl->upvalues[detail::kUpArgBase + I].payload.i))...};
  }(std::index_sequence_for<A...>{});

  constexpr std::size_t kUpRetId = detail::kUpArgBase + sizeof...(A);
  constexpr std::size_t kUpAttrs = kUpRetId + 1;
  const auto ret_id =
      static_cast<std::uint32_t>(cl->upvalues[kUpRetId].payload.i);

  // **顺序是承重的**（ADR-0015 契约 B）：调用 → 推 epoch → 写返回值。
  //  · 先推再调用：函数内部取的指针是在旧 epoch 下拿的，盖上新 epoch 等于给它
  //    发了不该有的通行证；
  //  · 先写再推：刚返回的句柄立刻过期，"既毁对象又返回新引用"的函数没法用；
  //  · 现在这个：调用期间对象状态已稳定，推 epoch 把**之前**发出去的全部作废，
  //    而**这次**的返回值盖新 epoch，当场可用。
  if constexpr (std::is_void_v<R>) {
    std::apply(fn, args);
    if (cl->upvalues[kUpAttrs].payload.i != 0) ++vm.borrow_epoch;
    return 0;
  } else {
    auto r = std::apply(fn, args);
    if (cl->upvalues[kUpAttrs].payload.i != 0) ++vm.borrow_epoch;
    return Ret<std::decay_t<R>>::put(vm, base, std::move(r), ret_id);
  }
}

/// 宿主函数的属性（ADR-0006 的属性系统）。
///
/// **只有一条**：`invalidates_borrows`。ADR-0006 里的 `pure` / `nothrow` /
/// `leaf` 刻意**不接受**——它们现在没有任何可观察行为（没有 JIT 就没人能验证
/// `pure`），接受进来就是装饰。按本仓的规矩"没有判据的机制不留"，属性一次
/// 只加一条有判据的。
struct Attrs {
  /// 本函数可能让已发出的借用失效（毁实体、池子压缩/搬移……）。
  /// FFI 在它返回后推进 epoch ⇒ 之前发出去的借用当场作废。
  /// **为什么由 FFI 推而不是宿主自己推**：extern 签名里刻意没有 VM（纯函数
  /// 拿不到解释器，才能标 pure、才能单独测）。信息放在声明里还多给一样东西：
  /// 它可以被静态检查（扫"函数体里有 destroy/erase/remove 却没标"的 extern），
  /// 而藏在函数体里的 `vm.bump()` 只能靠人眼。
  bool invalidates_borrows = false;
};

/// 把一个 C++ 函数接进 Lua 的全局表。
///
/// 支持的签名：参数与返回值 ∈ {int64_t, double, bool, string_view, enum class,
/// Borrowed<T>}，返回值另可 void。其余在编译期被 static_assert 拦下——**不是
/// "跑起来再说"**，因为类型表生成器要从同一份签名出发，签名里出现不支持的类型
/// 等于映射不闭合。
template <class R, class... A>
void Extern(state::VM& vm, std::string_view name, R (*fn)(A...),
            Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");

  constexpr std::size_t kUpRetId = detail::kUpArgBase + sizeof...(A);
  constexpr std::size_t kUpAttrs = kUpRetId + 1;
  constexpr std::size_t kUp = kUpAttrs + 1;

  // **顺序是有讲究的**（AGENTS §4 的"新建对象在挂上根之前不会遇到 GC"）：
  //   1. 名字先写进栈槽（分配在前，且立刻有根）；
  //   2. 闭包创建后**立刻**写进下一个栈槽，中间不许有任何分配；
  //   3. t_set 可能触发哈希扩容/GC，此时 key 与闭包都在栈上。
  vm.ensure(vm.top() + 3);
  const int kslot = vm.top();
  vm.set_str(&vm.s(kslot), name);
  vm.top() = kslot + 1;

  Value ups[kUp];
  set_lightuserdata(&ups[detail::kUpFn], reinterpret_cast<void*>(fn));
  ups[detail::kUpName] = vm.s(kslot);
  // 每个参数/返回值的类型 id 在**注册时**解析并缓存进 upvalue：
  // 运行期再做 type_index 查表就是一次哈希查找，白白摊在热路径上。
  auto put_arg_ids = [&]<std::size_t... I>(std::index_sequence<I...>) {
    ((set_int(&ups[detail::kUpArgBase + I],
              detail::registered_id<std::decay_t<A>>(vm))),
     ...);
  };
  put_arg_ids(std::index_sequence_for<A...>{});
  std::int64_t ret_id = 0;
  if constexpr (!std::is_void_v<R>) ret_id = detail::registered_id<R>(vm);
  set_int(&ups[kUpRetId], ret_id);
  set_int(&ups[kUpAttrs], attrs.invalidates_borrows ? 1 : 0);

  state::Closure* cl =
      vm.new_c_closure(&extern_thunk<R, A...>, std::span<const Value>(ups, kUp));
  const int cslot = vm.top();
  state::set_closure(&vm.s(cslot), cl);
  vm.top() = cslot + 1;

  vm.gc_.t_set(vm.globals, vm.s(kslot), vm.s(cslot));
  vm.top() = kslot;
}

}  // namespace lua::ffi

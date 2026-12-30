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
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>

export module lua.ffi;

import lua.core;
import lua.err;
import lua.obj;
import lua.state;

/// **可选的公共基类**：VM 拥有的对象建议继承它。虚析构让"通过基类释放"
/// 也是安全的；FFI 自己仍按精确的 `T` 调 `delete`（控制块里存 destroy<T>），
/// 所以基类不是正确性的前提，只是宿主侧的生命周期友好约定。
///
/// 注意：有虚析构 ⇒ 不再是 standard-layout ⇒ `TypeBuilder::Field` 的偏移
/// 算法不可用。这类对象用成员函数访问数据（`w:count()`/`w:inc()`），
/// 这正是"对象"与"平坦组件"的分界。
export namespace lua {
struct Object {
  virtual ~Object() = default;
};

/// 可选的 shared 装饰基类：`enable_shared_from_this` + 一个编译期标记。
/// `SharedType<T>` 不强制要求它（最小版对任何 class 都能用），但推荐继承：
/// 它让 C++ 侧能拿到 `shared_from_this()`，避免从裸指针再造第二个控制块。
template <class T>
struct SharedObject : std::enable_shared_from_this<T> {
  static constexpr bool lua_shared_object = true;
};
}  // namespace lua

export namespace lua::ffi {

template <class T, class E>
class Result;
/// 是不是 `Result<...>`（签名分派用）。
template <class T>
struct is_result : std::false_type {};
template <class T, class E>
struct is_result<Result<T, E>> : std::true_type {};
template <class T>
inline constexpr bool is_result_v = is_result<std::decay_t<T>>::value;

/// **声明可失败**的宿主函数返回值（ADR-0015 决策 11 的第 2 种失败）。
///
/// 映射：成功 → 一个返回值；失败 → **`(nil, code)` 两个返回值**。
///
/// 为什么是第二个返回值而不是 `last_error()` 那样的侧通道：侧通道必然带一个
/// "什么时候失效"的问题（粘住会读到上一次的、每次清就只能在刚失败后读），
/// 而那个问题在"值就是返回值"的设计里**根本不存在**——它的生命周期就是那个
/// Lua 变量的生命周期。附带好处：错误码不再是全局单槽，于是能嵌套、能在表里
/// 存、能跨帧带着走（宿主脚本第六个 chunk 的 A 组就是这些玩法）。
///
/// 为什么错误载荷**只能是枚举**：失败路径不许分配（异常源可能就是内存不足，
/// 而 `std::string` 要分配）。引擎要的是分支不是文案，文案由脚本按码查表。
///
/// `Result<void, E>` 成功返回 **`true`**，不是 0 个值。这条不是风格问题：
/// 返回 0 个值时 `if not f() then` 在**成功**时也成立（0 个值在条件里是 nil），
/// 那是能潜伏几个月、评审也看不出来的静默 bug。就是 `os.remove`/`io.close`
/// 的形状。
template <class T, class E>
class Result {
 public:
  static_assert(std::is_enum_v<E>,
                "ffi::Result 的错误载荷必须是枚举：失败路径不许分配（ADR-0015"
                " 决策 11）；要带详情就另注册一个 extern 去查文案");
  // 查 **T 不是 Result**（第一版写成查 E，于是"Result 套 Result"照样编过——
  // 是 ffisigcheck 的"必须编不过"那格抓的）。套一层的话失败要返回
  // (nil, code)，而 code 是个 Result，脚本没法同时知道"外层失败"和"内层结果"。
  static_assert(!is_result_v<T>, "Result 不能套 Result");

  using value_type = T;
  using error_type = E;

  static Result ok(T v) {
    Result r;
    r.ok_ = true;
    r.v_ = std::move(v);
    return r;
  }
  static Result fail(E c) {
    Result r;
    r.err_ = c;
    return r;
  }
  bool is_ok() const { return ok_; }
  const T& value() const { return v_; }
  T take() { return std::move(v_); }
  E error() const { return err_; }

 private:
  T v_{};
  E err_{};
  bool ok_ = false;
};

/// `Result<void, E>`：成功没有值可带，只带一个 `true`（见上面的理由）。
template <class E>
class Result<void, E> {
 public:
  static_assert(std::is_enum_v<E>,
                "ffi::Result 的错误载荷必须是枚举（ADR-0015 决策 11）");
  using value_type = void;
  using error_type = E;

  static Result ok() {
    Result r;
    r.ok_ = true;
    return r;
  }
  static Result fail(E c) {
    Result r;
    r.err_ = c;
    return r;
  }
  bool is_ok() const { return ok_; }
  E error() const { return err_; }

 private:
  E err_{};
  bool ok_ = false;
};

/// 借用句柄（ADR-0008 §2 / ADR-0015 决策 4）：**C++ 拥有对象，脚本只是引用**。
/// 与 `Borrowed<T>` 在 C++ 侧的含义一致（活不过本次宿主调用），区别在于 Lua 没有
/// 类型系统能阻止你把它存下来——那一半由**epoch**在运行期补上。
template <class T>
struct Borrowed {
  T* p = nullptr;
};

/// `ffi::Owned<T>`：**构造/返回**时用的 owning 包装（move-only）。
/// 宿主 `new T(...)` 后交给它；`Ret<Owned<T>>` 把指针交给 UData 控制块，
/// 失败路径（`new_udata` 抛）由 `~Owned` 负责 delete。
template <class T>
class Owned {
 public:
  explicit Owned(T* p = nullptr) : p_(p) {}
  Owned(const Owned&) = delete;
  Owned& operator=(const Owned&) = delete;
  Owned(Owned&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  Owned& operator=(Owned&& o) noexcept {
    if (this != &o) {
      delete p_;
      p_ = o.p_;
      o.p_ = nullptr;
    }
    return *this;
  }
  ~Owned() { delete p_; }
  T* release() {
    T* p = p_;
    p_ = nullptr;
    return p;
  }
  T* get() const { return p_; }

 private:
  T* p_;
};

/// 共主对象：宿主用 `std::shared_ptr<T>` 构造，`Ret<Shared<T>>` 把它复制进
/// UData 控制块；Lua 的 close/`__gc` 释放 Lua 那一份，C++ 还持有则对象继续活。
/// 推荐 `T : lua::SharedObject<T>`，但不是硬性要求。
template <class T>
class Shared {
 public:
  Shared() = default;
  explicit Shared(std::shared_ptr<T> p) : p_(std::move(p)) {}
  template <class... A>
  static Shared make(A&&... a) {
    return Shared(std::make_shared<T>(std::forward<A>(a)...));
  }
  T* get() const { return p_.get(); }
  const std::shared_ptr<T>& ptr() const { return p_; }

 private:
  std::shared_ptr<T> p_;
};

namespace detail {
struct SharedCtrl;
}

/// 共主对象的参数：`p` 给方法用，`owner` 让宿主可以**留住一份** shared_ptr，
/// `ctrl` 给 close 标记。Lua 的 `a = b` 共享同一个控制块（Lua 赋值不可拦截）；
/// 一个 box = 一个 Lua 引用，close 释放它。
template <class T>
struct SharedRef {
  T* p = nullptr;
  std::shared_ptr<T> owner;
  detail::SharedCtrl* ctrl = nullptr;
};

namespace detail {

// VM 拥有对象的控制块：放在 UData payload 里。`destroy` 存具体类型的删除器，
// 不依赖虚析构；`closed` 保证 `<close>` 与 `__gc` 都幂等。
struct OwnedCtrl {
  void* p = nullptr;
  void (*destroy)(void*) = nullptr;
  bool closed = false;
};
template <class T>
void destroy_owned(void* p) {
  delete static_cast<T*>(p);
}
void close_owned(OwnedCtrl* c) {
  if (c == nullptr || c->closed) return;
  c->closed = true;
  if (c->destroy != nullptr) c->destroy(c->p);
  c->p = nullptr;
}
OwnedCtrl* owned_ctrl(const Value& v) {
  return reinterpret_cast<OwnedCtrl*>(
      obj::getudatamem(obj::gco2u(v.payload.gc)));
}

// 共主对象的控制块。UData 的 payload 里**placement-new** 一个 SharedCtrl；
// `__close` 只 reset shared_ptr + 标 closed，`__gc` 才 destroy_at 这个对象
// （UData 的裸内存不会自动跑析构）。
struct SharedCtrl {
  std::shared_ptr<void> owner;
  void* p = nullptr;
  bool closed = false;
};
SharedCtrl* shared_ctrl(const Value& v) {
  return reinterpret_cast<SharedCtrl*>(
      obj::getudatamem(obj::gco2u(v.payload.gc)));
}
void close_shared(SharedCtrl* c) {
  if (c == nullptr || c->closed) return;
  c->closed = true;
  c->owner.reset();  // 释放 Lua 这一份；C++ 还持有则对象继续活
  c->p = nullptr;
}

/// 脚本侧看到的"拥有的对象"参数：对象指针 + 控制块（close 要后者）。
template <class T>
struct OwnedRef {
  T* p = nullptr;
  OwnedCtrl* ctrl = nullptr;
};

template <class T>
struct IsOwned : std::false_type {};
template <class T>
struct IsOwned<Owned<T>> : std::true_type {};
template <class T>
inline constexpr bool is_owned_v = IsOwned<std::decay_t<T>>::value;

template <class T>
struct IsOwnedRef : std::false_type {};
template <class T>
struct IsOwnedRef<OwnedRef<T>> : std::true_type {};
template <class T>
inline constexpr bool is_owned_ref_v = IsOwnedRef<std::decay_t<T>>::value;

template <class T>
struct IsShared : std::false_type {};
template <class T>
struct IsShared<Shared<T>> : std::true_type {};
template <class T>
inline constexpr bool is_shared_v = IsShared<std::decay_t<T>>::value;

template <class T>
struct IsSharedRef : std::false_type {};
template <class T>
struct IsSharedRef<SharedRef<T>> : std::true_type {};
template <class T>
inline constexpr bool is_shared_ref_v = IsSharedRef<std::decay_t<T>>::value;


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
std::string bad_arg_message(VM& vm, std::string_view want,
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

[[noreturn]] void bad_type(VM& vm, std::string m) {
  vm.error(std::move(m), 1);  // skip=1：位置取调用点（luaL_error level 1）
}

/// epoch 过期：**不是"类型不对"，是"这个引用已经死了"**。分开报是因为两者的
/// 修法完全不同——类型不对改调用，过期是"别把它存下来，每次重新取"。
[[noreturn]] void bad_stale(VM& vm, std::string_view want, int idx,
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

// 下面这些是 Arg<...> / put_result / extern_thunk 里**运行期**部分抽出来的
// 非模板函数：模板体会在探针插件里按 T 实例化，变异只重链 liblua_core.so 时
// 改不到探针里那份；把可变的运行期判定留在共享库里，模板只负责类型转换。

bool extern_scalar_tag_match(const Value& v, std::uint32_t want) {
  if (v.tt == tt::VEXTERN && v.type_id == want)
    return true;
  return false;
}

bool borrow_epoch_matches(VM& vm, const Value& v) {
  if (v.payload.raw[1] == vm.borrow_epoch)
    return true;
  return false;
}

bool owned_ctrl_is_open(const Value& v) {
  detail::OwnedCtrl* c = detail::owned_ctrl(v);
  if (!c->closed)
    return true;
  return false;
}

bool shared_ctrl_is_open(const Value& v) {
  detail::SharedCtrl* c = detail::shared_ctrl(v);
  if (!c->closed && c->p != nullptr)
    return true;
  return false;
}

std::int64_t arg_int64_get(VM& vm, int slot, int idx, std::string_view name) {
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
      if (extern_scalar_tag_match(v, want))
        return static_cast<T>(v.payload.i);
    } else if constexpr (sizeof(T) <= 16) {
      static_assert(std::is_trivially_copyable_v<T> &&
                        std::is_trivially_destructible_v<T>,
                    "外部聚合体必须 trivially copyable + destructible"
                    "（ADR-0015 决策 3：门槛是类型性质，不是字节数）");
      T out{};
      if (v.tt == tt::VEXTERN_AGG && v.type_id == want) {
        std::memcpy(&out, v.payload.raw, sizeof(T));
        return out;
      }
    } else {
      // >16B 的平凡类型走 boxed 值：Value 里是指向 UData 的指针，字节在
      // UData payload。这里只读、不分配（参数读出来就拷进 C++ 栈）。
      static_assert(std::is_trivially_copyable_v<T> &&
                        std::is_trivially_destructible_v<T>,
                    "boxed 值必须 trivially copyable + destructible"
                    "（非平凡类型的拷贝有析构器，那是 close 的语义）");
      if (v.tt == tt::VEXTERN_BOX && v.type_id == want) {
        const obj::Udata* u = obj::gco2u(v.payload.gc);
        if (u->len == sizeof(T)) {
          T out{};
          std::memcpy(&out, obj::getudatamem(const_cast<obj::Udata*>(u)),
                      sizeof(T));
          return out;
        }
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
      if (borrow_epoch_matches(vm, v))
        return Borrowed<T>{reinterpret_cast<T*>(v.payload.raw[0])};
      detail::bad_stale(vm, vm.extern_type_name(want), idx, name);
    }
    if (v.tt == tt::VEXTERN_OWNED && v.type_id == want) {
      // VM 拥有的对象：控制块活到 GC 回收；`close` 之后控制块还在，
      // 但 `closed` 标了 ⇒ 方法必须报错，而不是解引用已 delete 的指针。
      if (owned_ctrl_is_open(v))
        return Borrowed<T>{
            static_cast<T*>(detail::owned_ctrl(v)->p)};
      vm.error("attempt to use a closed '" +
                   std::string(vm.extern_type_name(want)) + "' object",
               /*skip=*/1);
    }
    if (v.tt == tt::VEXTERN_SHARED && v.type_id == want) {
      if (shared_ctrl_is_open(v))
        return Borrowed<T>{
            static_cast<T*>(detail::shared_ctrl(v)->p)};
      vm.error("attempt to use a closed '" +
                   std::string(vm.extern_type_name(want)) + "' object",
               /*skip=*/1);
    }
    bad_type(vm, bad_arg_message(vm, vm.extern_type_name(want), v, idx, name));
  }
};

/// VM 拥有的对象参数：`close(w)` 这类要控制块的操作。
template <class T>
struct Arg<detail::OwnedRef<T>> {
  static detail::OwnedRef<T> get(VM& vm, int slot, int idx,
                                 std::string_view name,
                                 std::uint32_t want) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VEXTERN_OWNED && v.type_id == want) {
      // 允许已关闭：`close` 本身必须幂等。`p` 在 closed 后是 nullptr；
      // 这个参数类型只给 Close 这类"要控制块"的函数用，普通方法走
      // `Arg<Borrowed<T>>`，那边会对 closed 报错。
      detail::OwnedCtrl* c = detail::owned_ctrl(v);
      return detail::OwnedRef<T>{
          c->closed ? nullptr : static_cast<T*>(c->p), c};
    }
    bad_type(vm, bad_arg_message(vm, vm.extern_type_name(want), v, idx, name));
  }
};

/// 共主对象的参数：除了 `p` 还给宿主一份 aliasing shared_ptr（宿主可以存下来
/// 与 Lua 共主）和控制块（close 用）。closed 时允许进入（close 幂等），
/// 但 p/owner 为空；普通方法走 `Arg<Borrowed<T>>`，那边会对 closed 报错。
template <class T>
struct Arg<SharedRef<T>> {
  static SharedRef<T> get(VM& vm, int slot, int idx, std::string_view name,
                          std::uint32_t want) {
    const Value& v = vm.s(slot);
    if (v.tt == tt::VEXTERN_SHARED && v.type_id == want) {
      detail::SharedCtrl* c = detail::shared_ctrl(v);
      if (c->closed || c->p == nullptr)
        return SharedRef<T>{nullptr, {}, c};
      return SharedRef<T>{static_cast<T*>(c->p),
                          std::shared_ptr<T>(c->owner,
                                             static_cast<T*>(c->p)),
                          c};
    }
    bad_type(vm, bad_arg_message(vm, vm.extern_type_name(want), v, idx, name));
  }
};

template <>
struct Arg<std::int64_t> {
  static std::int64_t get(VM& vm, int slot, int idx, std::string_view name,
                          std::uint32_t = 0) {
    return arg_int64_get(vm, slot, idx, name);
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
    } else if constexpr (sizeof(T) <= 16) {
      static_assert(std::is_trivially_copyable_v<T> &&
                        std::is_trivially_destructible_v<T>,
                    "外部聚合体必须 trivially copyable + destructible");
      set_extern_agg(&vm.s(slot), want, &x, sizeof(T));
    } else {
      // 计算出来的 >16B 值必须由 VM/GC 拥有：C++ 那边没有对象能借给
      // `Borrowed<T>`（宿主临时值在 extern 返回时就析构）。这里分配一个
      // UData、把结果拷进去，再写进结果槽——槽在调用帧内，写完即有根。
      static_assert(std::is_trivially_copyable_v<T> &&
                        std::is_trivially_destructible_v<T>,
                    "boxed 值必须 trivially copyable + destructible");
      obj::Udata* u = vm.gc_.new_udata(sizeof(T), 0);
      std::memcpy(obj::getudatamem(u), &x, sizeof(T));
      set_extern_box(&vm.s(slot), want, obj::obj2gco(u));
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

/// VM 拥有的对象：把宿主 `new` 出来的指针交给 UData 控制块。控制块带
/// destroy<T> 与 `closed`；UData 的元表有 `__gc`/`__close`（`ensure_meta`）。
template <class T>
struct Ret<Owned<T>> {
  static int put(VM& vm, int slot, Owned<T> x, std::uint32_t want) {
    obj::Udata* u = vm.gc_.new_udata(sizeof(detail::OwnedCtrl), 0);
    auto* c = reinterpret_cast<detail::OwnedCtrl*>(obj::getudatamem(u));
    c->p = x.release();  // 分配成功之后才交出所有权
    c->destroy = &detail::destroy_owned<T>;
    c->closed = false;
    vm.gc_.set_metatable(u, vm.extern_meta(want));
    set_extern_owned(&vm.s(slot), want, obj::obj2gco(u));
    return 1;
  }
};

/// 共主对象：把 shared_ptr 复制进 UData 控制块。**copy 不是 move**：宿主可能
/// 还持有自己的 shared_ptr，Lua 这份只是多一个引用。
template <class T>
struct Ret<Shared<T>> {
  static int put(VM& vm, int slot, Shared<T> x, std::uint32_t want) {
    obj::Udata* u = vm.gc_.new_udata(sizeof(detail::SharedCtrl), 0);
    auto* c = new (obj::getudatamem(u)) detail::SharedCtrl{};
    c->owner = std::shared_ptr<void>(x.ptr());
    c->p = x.get();
    c->closed = (x.get() == nullptr);
    vm.gc_.set_metatable(u, vm.extern_meta(want));
    set_extern_shared(&vm.s(slot), want, obj::obj2gco(u));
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
    // **普通引用不进 extern 签名。** 不加这条，`R(*)(C&, A...)` 按无上下文
    // 注册时第一个参数会被 decay 成 `C`，于是"宿主上下文"被当成一个**按值
    // 聚合体**放过去——编译过、注册过，运行期按值拷贝。宿主对象走
    // `Extern(name, ctx, fn)` 那条专门的路；那里 `C&` 是重载的一部分，不进
    // 这张类型表。
    if constexpr (std::is_reference_v<T>) {
      return false;
    } else if constexpr (detail::is_owned_v<T> || detail::is_owned_ref_v<T> ||
                         detail::is_shared_v<T> || detail::is_shared_ref_v<T>) {
      return true;  // owned/shared 的 owning 包装 / 带控制块的参数
    } else if constexpr (is_primitive_v<T> || std::is_enum_v<D> ||
                         is_borrowed_v<T>) {
      return true;
    } else if constexpr (is_result_v<D>) {
      // `Result<T,E>` 合法 ⟺ E 是枚举（Result 里已经 static_assert）且 T 本身
      // 是合法返回值（void 也算）。递归而不是放行一切：`Result<std::string,E>`
      // 必须在**编译期**就编不过，否则错误在运行期注册时才炸。
      return std::is_void_v<typename D::value_type> ||
             supported_impl<typename D::value_type>();  // 递归：同一个 constexpr 函数
    } else {
      // 最后这一支是**聚合体**（Vec3 那一类）。它必须把算术类型与指针**排除
      // 在外**：`int`/`float`/`char`/裸指针全都"平凡可复制且 ≤16B"，光看那三条
      // 它们会被当成合法聚合体放过编译期，然后到**运行期注册时**才炸
      // （实测：`Extern(vm, "f", [](int){...})` 编译过、启动时 abort，
      //  消息是 mangled 的 `typeid=i`）。而写 `int` 而不是 `int64_t` 恰是
      // 最容易犯的错——ADR-0015 说类型表生成器要从"签名闭合"出发，闭合判据
      // 漏掉一整类就不闭合了。
      // 注意 `bool` 在第一支就返回了，这里排除算术类型不会误伤它。
      // ≤16B 走内联聚合，>16B 走 boxed 值；两条都是"按值进出"，区别只在
      // payload 形态。门槛仍是类型性质，不是字节数（ADR-0015 决策 3）。
      return !std::is_arithmetic_v<D> && !std::is_pointer_v<D> &&
             !std::is_null_pointer_v<D> && !std::is_member_pointer_v<D> &&
             std::is_trivially_copyable_v<D> &&
             std::is_trivially_destructible_v<D>;
    }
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

/// 返回值要几个类型 id：普通值 1 个，`Result` 2 个（值类型 + 错误码类型）。
/// 注册期解析并缓存进 upvalue——运行期查 type_index 就是一次哈希，白摊在热路径。
struct RetIds {
  std::int64_t main = 0;  ///< 值类型 id（原始类型 / void ⇒ 0）
  std::int64_t err = 0;   ///< 错误码类型 id（非 Result ⇒ 0）
};

template <class R>
RetIds ret_ids(VM& vm) {
  if constexpr (std::is_void_v<R>) {
    return {};
  } else if constexpr (is_result_v<R>) {
    RetIds r;
    if constexpr (!std::is_void_v<typename R::value_type>)
      r.main = registered_id<typename R::value_type>(vm);
    r.err = registered_id<typename R::error_type>(vm);
    return r;
  } else {
    return RetIds{registered_id<R>(vm), 0};
  }
}

/// 类型的**机器可读标签**，与报错消息**同源**（ADR-0015 §10「诊断三件同源」：
/// 注册表 dump、离线调用点校验器、报错里的类型名读同一张表）。
/// 原始类型是编译期常量；外部类型走注册表短名——用的就是 `extern_type_name`，
/// 所以"清单里写的"与"报错里说的"不可能各说一套。哪天名字退化成兜底的那个
/// `"extern"`，dump 与报错会一起变差，校验工具当场就能抓到（它专门钉
/// "标签不许是 extern"）。
template <class T>
struct Label {
  static std::string of(VM& vm) {
    return std::string(vm.extern_type_name(
        static_cast<std::uint32_t>(registered_id<T>(vm))));
  }
};
/// 四个原始值：它们不进注册表，类型身份由 Lua 自己的 tag 承担，标签写死。
template <> struct Label<std::int64_t> {
  static std::string of(VM&) { return "int64"; }
};
template <> struct Label<double> {
  static std::string of(VM&) { return "double"; }
};
template <> struct Label<bool> {
  static std::string of(VM&) { return "bool"; }
};
template <> struct Label<std::string_view> {
  static std::string of(VM&) { return "string"; }
};
/// 借用的标签带尾随 `&`（`Transform&`）。**只在清单里出现**，不进报错消息
/// （那边借用与按值同名单）。校验器要靠它分辨"`transform_of` 交回的是借用
/// 还是一个可按值存表的 `Transform`"——两者的脚本用法完全不同。
std::string borrowed_type_label(VM& vm, std::int64_t id) {
  return std::string(vm.extern_type_name(
             static_cast<std::uint32_t>(id))) + "&";
}
template <class T>
struct Label<Borrowed<T>> {
  static std::string of(VM& vm) {
    // **`registered_id<Borrowed<T>>` 而不是 `<T>`**：`Borrowable<T>` 把类型绑在
    // `typeid(Borrowed<T>)` 上（lua.ffi.cppm 的 Borrowable），只可借用的类型
    // （Transform）在表里根本没有 `typeid(Transform)` 这一项。写成 `<T>` 的
    // 症状是启动期 abort "类型未注册"——第一版就是这么炸的。
    return borrowed_type_label(vm, registered_id<Borrowed<T>>(vm));
  }
};

/// 返回值拆成清单要的两样：成功类型列表 + 错误码类型名。
/// `Result<void,E>` 的 `returns` 是**空**而 `may_fail` 为真——它的成功形态是
/// 一个 `true`（见 `Result<void,E>` 的注释），校验器按"may_fail 且无返回值 ⇒
/// 成功给 true"读。
template <class R>
std::pair<std::vector<std::string>, std::string> ret_label(VM& vm) {
  std::vector<std::string> r;
  std::string err;
  using D = std::decay_t<R>;
  if constexpr (std::is_void_v<D>) {
    // 0 个返回值
  } else if constexpr (is_result_v<D>) {
    using V = typename D::value_type;
    if constexpr (!std::is_void_v<V>) r.push_back(Label<V>::of(vm));
    err = Label<typename D::error_type>::of(vm);
  } else {
    r.push_back(Label<R>::of(vm));
  }
  return {std::move(r), std::move(err)};
}

/// `Result` 的落点：成功 1 个值，失败 **2 个**（`nil` + 错误码）。
///
/// **`ensure(base + 2)` 是承重的**：`base` 是第一个实参所在槽，第二个结果写在
/// 实参之后，而调用方只保证过 `func + narg + 2`——narg=0 时 `base+1` 正好是
/// 那个"+2"给的，但**钩子路径**（run_c 里按参考落点重摆结果那段）会写到
/// `base + narg + n`，两处都得够。少一次 ensure 的症状不是崩，是踩掉栈顶之上
/// 那个还没被任何帧拥有的槽——通常没人立刻读它。
int put_result_fail(VM& vm, int slot, const RetIds& ids, std::int64_t err_code) {
  vm.ensure(slot + 2);
  set_nil(&vm.s(slot));
  set_extern(&vm.s(slot + 1), static_cast<std::uint32_t>(ids.err),
             static_cast<std::int64_t>(err_code));
  return 2;
}

int put_result_void_ok(VM& vm, int slot) {
  set_bool(&vm.s(slot), true);  // **不是 0 个值**，见 Result<void,E> 的注释
  return 1;
}

template <class T, class E>
int put_result(VM& vm, int slot, Result<T, E>&& r, const RetIds& ids) {
  if (!r.is_ok())
    return put_result_fail(vm, slot, ids,
                           static_cast<std::int64_t>(r.error()));
  if constexpr (std::is_void_v<T>) {
    return put_result_void_ok(vm, slot);
  } else {
    return Ret<T>::put(vm, slot, r.take(),
                       static_cast<std::uint32_t>(ids.main));
  }
}

}  // namespace detail

// ---------------------------------------------------------------------------
// 字段访问（ADR-0015 决策 8 的第一档：元方法）
// ---------------------------------------------------------------------------

using VM = state::VM;
using FieldInfo = state::VM::ExternField;
using ExternFieldCache = state::ExternFieldCache;

std::uint32_t field_bytes(VM& vm, const FieldInfo& f) {
  using K = FieldInfo::Kind;
  switch (f.kind) {
    case K::Integer: return 8;
    case K::Number:  return 8;
    case K::Float:   return 4;
    case K::Boolean: return 1;
    default:         return vm.extern_type_size(f.type_id);
  }
}

/// 取字段读写的**基址**。借用在这里做 epoch 检查——`t.x` 比 `pos_x(t)` 写得
/// 多得多，只在函数参数上检查等于漏掉大半。
/// 返回 const 指针：写路径自己 cast（借用才可写，聚合体在调用处已拒绝）。
///
/// **空借用必须在这里拦住**（写这一段之前它直接解引用 `nullptr` ⇒ SIGSEGV，
/// 259 条负对照没有一条照得到；是**写 FFI 文档**时探出来的，见
/// `docs/FFI-方言手册.md` §6.1）。`Borrowed<T>{nullptr}` 是宿主表达"这里没有
/// 对象"的**合法**方式，而它到了 Lua 侧不是 nil（实测 `of(99) == nil` 是 false、
/// `type(of(99))` 就是那个类型名），所以脚本没有任何理由预期 `.字段` 会崩。
///
/// **边界在哪**：本层只保证"FFI 不替宿主解引用空指针"。把空借用**当参数传给**
/// 宿主函数是**宿主的契约**（它自己返回过 nullptr 就知道会有；签名收
/// `Borrowed<T>` 就能 `if (!b)`）。在参数边界一律拒绝反而更糟——那会让"宿主
/// 函数自己判空"这条路彻底走不了。
const unsigned char* field_base(VM& vm, const Value& o,
                                       std::uint32_t off, const char* action,
                                       std::string_view fname) {
  if (o.tt == tt::VEXTERN_AGG)
    return reinterpret_cast<const unsigned char*>(&o.payload) + off;
  if (o.tt == tt::VEXTERN_BOX) {
    // boxed 值不可变（写路径在 `c_extern_newindex` 拒绝），但字段读可以。
    // UData 的 payload 是 memcpy 进去的字节，不保证按字段类型对齐，所以
    // 调用方仍然先 memcpy 到对齐临时量再解释（与聚合体同一条）。
    return reinterpret_cast<const unsigned char*>(
               obj::getudatamem(obj::gco2u(o.payload.gc))) +
           off;
  }
  if (o.tt == tt::VEXTERN_OWNED) {
    detail::OwnedCtrl* c = detail::owned_ctrl(o);
    if (c->closed)
      vm.error("attempt to " + std::string(action) + " field '" +
                   std::string(fname) + "' of a closed '" +
                   std::string(vm.extern_type_name(o.type_id)) + "' object",
               /*skip=*/1);
    return static_cast<const unsigned char*>(c->p) + off;
  }
  if (o.tt == tt::VEXTERN_SHARED) {
    detail::SharedCtrl* c = detail::shared_ctrl(o);
    if (c->closed || c->p == nullptr)
      vm.error("attempt to " + std::string(action) + " field '" +
                   std::string(fname) + "' of a closed '" +
                   std::string(vm.extern_type_name(o.type_id)) + "' object",
               /*skip=*/1);
    return static_cast<const unsigned char*>(c->p) + off;
  }
  if (o.tt == tt::VEXTERN_BORROW) {
    if (o.payload.raw[1] != vm.borrow_epoch)
      vm.error(std::string("attempt to ") + action + " a stale '" +
                   std::string(vm.extern_type_name(o.type_id)) + "' borrow",
               /*skip=*/1);
    if (o.payload.raw[0] == 0)
      // 文案带字段名：调用点只有 `b.x`，不带名字的话"哪个字段"要人猜。
      // skip=1 与相邻两条同：pos_prefix 数 CallInfo，栈顶是 __index/__newindex
      // 那个 **C 帧**（is_c ⇒ 返回空串），skip=1 才是触发元方法的 Lua 那一行。
      // 这一片以前全写 skip=2，于是 14 条字段错误**统统没有位置前缀**。
      vm.error(std::string("attempt to ") + action + " field '" +
                   std::string(fname) + "' of a null '" +
                   std::string(vm.extern_type_name(o.type_id)) +
                   "' borrow (the host returned no object)",
               /*skip=*/1);
    return reinterpret_cast<const unsigned char*>(
               static_cast<std::uintptr_t>(o.payload.raw[0])) +
           off;
  }
  vm.error(std::string("a '") + std::string(vm.typename_of(o)) +
               "' value has no fields",
           /*skip=*/1);
}

/// `t.<name>`：未知字段回 nil（与表一致，不报错）。
int c_extern_index(VM& vm, int base, int narg) {
  const Value o = vm.s(base);  // **先拷贝**：结果就写在 base
  if (narg < 2) {
    set_nil(&vm.s(base));
    return 1;
  }
  const Value& k = vm.s(base + 1);
  if (tt::novariant(k.tt) != tt::TSTRING) {
    set_nil(&vm.s(base));
    return 1;
  }
  const std::string_view name = VM::string_view_of(k);
  const FieldInfo* f = vm.find_extern_field(o.type_id, name);
  if (f == nullptr) {
    // 方法：`w:inc()` 编译成 `w.inc(w)`。这里返回**未绑定**的 C 函数，
    // 冒号调用把 w 当第一个实参传回去。字段优先于方法（数据名不该被行为
    // 静默遮住）。
    const Value* m = vm.find_extern_method(o.type_id, name);
    if (m != nullptr) {
      vm.s(base) = *m;
      return 1;
    }
    set_nil(&vm.s(base));
    return 1;
  }
  // 先 memcpy 到对齐的临时量再解释：字段在宿主结构里的对齐不保证满足
  // （packed / 位域边界），直接 reinterpret_cast 读是 UB。
  // >16B 的 boxed 字段（如宿主里的 glm::mat4）要更大的缓冲：小的走栈上
  // 16B，大的才分配；字段读是热路径，别为常见形状付一次堆分配。
  const std::uint32_t nbytes = field_bytes(vm, *f);
  unsigned char tmp[16] = {};
  std::vector<unsigned char> big;
  const unsigned char* src = tmp;
  if (nbytes <= sizeof(tmp)) {
    std::memcpy(tmp, field_base(vm, o, f->offset, "read", f->name), nbytes);
  } else {
    big.resize(nbytes);
    std::memcpy(big.data(), field_base(vm, o, f->offset, "read", f->name),
                nbytes);
    src = big.data();
  }
  using K = FieldInfo::Kind;
  switch (f->kind) {
    case K::Integer: {
      std::int64_t v;
      std::memcpy(&v, src, 8);
      set_int(&vm.s(base), v);
      break;
    }
    case K::Number: {
      double v;
      std::memcpy(&v, src, 8);
      set_flt(&vm.s(base), v);
      break;
    }
    case K::Float: {
      float v;
      std::memcpy(&v, src, 4);
      set_flt(&vm.s(base), static_cast<double>(v));
      break;
    }
    case K::Boolean:
      set_bool(&vm.s(base), src[0] != 0);
      break;
    default: {
      const std::uint32_t tid = f->type_id;
      if (vm.extern_type_boxed(tid)) {
        // 字段读出一个 boxed 值：分配 UData 拷贝。`new_udata` 之后立刻
        // 写进结果槽（已生根），中间只有 memcpy。
        obj::Udata* u = vm.gc_.new_udata(nbytes, 0);
        std::memcpy(obj::getudatamem(u), src, nbytes);
        set_extern_box(&vm.s(base), tid, obj::obj2gco(u));
      } else {
        set_extern_agg(&vm.s(base), tid, src, nbytes);
      }
      break;
    }
  }
  return 1;
}

/// 按值副本不可写。单独一个函数是为了让**负对照有唯一锚点**：这段 if 里的
/// 条件形状（`o.tt == tt::VEXTERN_AGG`）在文件里出现两次，直接改条件会命中
/// 两处或零处，而"删掉一处"等于测了半个变异。
[[noreturn]] void reject_copy_assign(VM& vm, std::string_view name,
                                            const Value& o) {
  vm.error("cannot assign to field '" + std::string(name) + "' of a '" +
               std::string(vm.typename_of(o)) +
               "' value (it is a copy; take a borrow or use set_*)",
           /*skip=*/1);
}

/// `t.<name> = v`：**只有借用可写**。按值副本改了没人看见——它可能躺在局部槽
/// 里（看得见），也可能刚从表字段拷出来（看不见），同一个表达式两种结果。
/// 这和 C++ 是同一条规则：`get_vec3().x = 5` 在 C++ 里也编译不过（prvalue
/// 不能当左值）。
int c_extern_newindex(VM& vm, int base, int narg) {
  const Value o = vm.s(base);
  if (narg < 3) vm.error("bad argument count to '__newindex'", /*skip=*/1);
  const Value& k = vm.s(base + 1);
  if (tt::novariant(k.tt) != tt::TSTRING)
    vm.error("external field name must be a string", /*skip=*/1);
  const std::string_view name = VM::string_view_of(k);
  const FieldInfo* f = vm.find_extern_field(o.type_id, name);
  if (f == nullptr)
    vm.error("cannot assign to undeclared field '" + std::string(name) +
                 "' of a '" + std::string(vm.typename_of(o)) + "' value",
             /*skip=*/1);
  if (o.tt == tt::VEXTERN_AGG) reject_copy_assign(vm, name, o);
  if (o.tt == tt::VEXTERN_BOX)
    vm.error("cannot assign to field '" + std::string(name) + "' of a '" +
                 std::string(vm.typename_of(o)) +
                 "' value (boxed values are immutable; return a new value)",
             /*skip=*/1);
  if (o.tt != tt::VEXTERN_BORROW && o.tt != tt::VEXTERN_OWNED &&
      o.tt != tt::VEXTERN_SHARED)
    vm.error("cannot assign to a '" + std::string(vm.typename_of(o)) +
                 "' value (it has no fields)",
             /*skip=*/1);
  if (o.tt == tt::VEXTERN_BORROW) {
    if (o.payload.raw[1] != vm.borrow_epoch)
      vm.error("attempt to write a stale '" +
                   std::string(vm.extern_type_name(o.type_id)) + "' borrow",
               /*skip=*/1);
  } else if (o.tt == tt::VEXTERN_OWNED) {
    if (detail::owned_ctrl(o)->closed)
      vm.error("attempt to write a field of a closed '" +
                   std::string(vm.extern_type_name(o.type_id)) + "' object",
               /*skip=*/1);
  } else if (detail::shared_ctrl(o)->closed ||
             detail::shared_ctrl(o)->p == nullptr) {
    vm.error("attempt to write a field of a closed '" +
                 std::string(vm.extern_type_name(o.type_id)) + "' object",
             /*skip=*/1);
  }

  const Value& v = vm.s(base + 2);
  const std::uint32_t nbytes = field_bytes(vm, *f);
  unsigned char tmp[16] = {};
  std::vector<unsigned char> big;
  const unsigned char* src = tmp;
  using K = FieldInfo::Kind;
  switch (f->kind) {
    case K::Integer:
      if (v.tt != tt::VNUMINT)
        vm.error("integer expected for field '" + std::string(name) + "'",
                 /*skip=*/1);
      std::memcpy(tmp, &v.payload.i, 8);
      break;
    case K::Number: {
      double d = 0.0;
      if (v.tt == tt::VNUMFLT) d = v.payload.n;
      else if (v.tt == tt::VNUMINT) d = static_cast<double>(v.payload.i);
      else vm.error("number expected for field '" + std::string(name) + "'",
                    /*skip=*/1);
      std::memcpy(tmp, &d, 8);
      break;
    }
    case K::Float: {
      double d = 0.0;
      if (v.tt == tt::VNUMFLT) d = v.payload.n;
      else if (v.tt == tt::VNUMINT) d = static_cast<double>(v.payload.i);
      else vm.error("number expected for field '" + std::string(name) + "'",
                    /*skip=*/1);
      // **float 字段会被舍入**：Lua 的 number 是 double。这是宿主布局的事实，
      // 不是方言的错，但脚本必须知道（`b.hp = 0.1` 存进去就不是 0.1）。
      const float f32 = static_cast<float>(d);
      std::memcpy(tmp, &f32, 4);
      break;
    }
    case K::Boolean:
      if (v.tt != tt::VTRUE && v.tt != tt::VFALSE)
        vm.error("boolean expected for field '" + std::string(name) + "'",
                 /*skip=*/1);
      tmp[0] = (v.tt == tt::VTRUE) ? 1 : 0;
      break;
    default: {
      if (!((v.tt == tt::VEXTERN_AGG || v.tt == tt::VEXTERN_BOX) &&
            v.type_id == f->type_id))
        vm.error("cannot store a '" + std::string(vm.typename_of(v)) +
                     "' into field '" + std::string(name) + "'",
                 /*skip=*/1);
      const std::uint32_t n = vm.extern_type_size(f->type_id);
      if (n <= sizeof(tmp)) {
        if (v.tt == tt::VEXTERN_AGG)
          std::memcpy(tmp, v.payload.raw, n);
        else
          std::memcpy(tmp,
                      obj::getudatamem(obj::gco2u(v.payload.gc)), n);
      } else {
        big.resize(n);
        // 聚合体不可能 >16B（Aggregate 的静态门槛），所以这里必是 boxed。
        std::memcpy(big.data(), obj::getudatamem(obj::gco2u(v.payload.gc)), n);
        src = big.data();
      }
      break;
    }
  }
  // 借用可写：直接落进宿主对象（这就是借用存在的理由）
  std::memcpy(const_cast<unsigned char*>(
                  field_base(vm, o, f->offset, "write", name)),
              src, nbytes);
  return 0;
}

// ---------------------------------------------------------------------------
// 字段访问的第二档：内联缓存
// ---------------------------------------------------------------------------
//
// 目标形状：同一个 `t.x` 访问点第二次执行时，不再走 `__index` C 调用和
// 字段名查找，而是在 VM 的 GETFIELD/GETTABUP/SETFIELD/SETTABUP 快路径里做：
//
//   类型 id 对得上 → 读/写宿主内存的固定偏移
//
// **键是常量**（这四条 opcode 的 C 域都是常量串），所以一个指令位置只需要
// 一种类型；换类型就覆盖缓存。GETTABLE/SETTABLE 的键是运行期值，暂不进这条
// 快路径（缓存还要多存一个键身份，收益也比成员访问小）。
//
// GETTABUP/SETTABUP 必须和 GETFIELD/SETFIELD 一起接：`local b = body_of(...)`
// 之后把访问包进闭包/函数，`b.hp` 就编译成 GETTABUP——只接 GETFIELD 会让
// "换到函数里"静默掉回慢路径（实测 12ns → 89ns）。
//
// 三条失败纪律：
//   ① 元表被脚本改过（`__index`/`__newindex` 不再是内建函数）→ 返回 false，
//      交给通用路径。直接按偏移读会跳过脚本自己写的 `__index`，那是语义错误，
//      不是优化。
//   ② 借用过期/空、owned/shared 已 close → 返回 false，让 `__index` 抛原有
//      的文案和位置（快路径里不复制 `skip=` 那套规则）。
//   ③ 字段是 >16B 的 boxed 值、或值类型不匹配 → 返回 false，通用路径负责
//      分配/报错。缓存只保存**能够无错误完成**的形状。

bool extern_meta_builtin(VM& vm, std::uint32_t id, bool write) {
  obj::Table* m = vm.extern_meta(id);
  // TmIndex = 0 / TmNewindex = 1（ltm.h 的 ORDER TM）。这里用 VM 的驻留名，
  // 不新建字符串；`tmname` 由 lts 装配期填好。
  obj::TString* key = vm.tmname[write ? 1 : 0];
  if (m == nullptr || key == nullptr) return false;
  const Value* cur = vm.gc_.t_getstr(m, key);
  if (cur == nullptr || cur->tt != tt::VLCF) return false;
  const void* want = write
                         ? reinterpret_cast<const void*>(&c_extern_newindex)
                         : reinterpret_cast<const void*>(&c_extern_index);
  return cur->payload.p == want;
}

/// 快路径能安全读取的对象：借用未过期且非空、owned/shared 未关闭。
/// 聚合体/boxed 值总是可读（boxed 值不是可写目标，但字段读可以）。
bool extern_readable(VM& vm, const Value& o) {
  switch (o.tt) {
    case tt::VEXTERN_AGG:
    case tt::VEXTERN_BOX: return true;
    case tt::VEXTERN_BORROW:
      return o.payload.raw[1] == vm.borrow_epoch && o.payload.raw[0] != 0;
    case tt::VEXTERN_OWNED: return !detail::owned_ctrl(o)->closed;
    case tt::VEXTERN_SHARED: {
      const detail::SharedCtrl* c = detail::shared_ctrl(o);
      return !c->closed && c->p != nullptr;
    }
    default: return false;
  }
}

/// 快路径能安全写入的对象：只有借用/owned/shared。按值副本与 boxed 值
/// 的赋值必须由通用路径拒绝（带各自的文案），不能在快路径里静默写。
bool extern_writable(VM& vm, const Value& o) {
  switch (o.tt) {
    case tt::VEXTERN_BORROW:
      return o.payload.raw[1] == vm.borrow_epoch && o.payload.raw[0] != 0;
    case tt::VEXTERN_OWNED: return !detail::owned_ctrl(o)->closed;
    case tt::VEXTERN_SHARED: {
      const detail::SharedCtrl* c = detail::shared_ctrl(o);
      return !c->closed && c->p != nullptr;
    }
    default: return false;
  }
}

const unsigned char* extern_field_ptr(const Value& o,
                                             std::uint32_t off) {
  switch (o.tt) {
    case tt::VEXTERN_AGG:
      return reinterpret_cast<const unsigned char*>(&o.payload) + off;
    case tt::VEXTERN_BOX:
      return reinterpret_cast<const unsigned char*>(
                 obj::getudatamem(obj::gco2u(o.payload.gc))) +
             off;
    case tt::VEXTERN_OWNED:
      return static_cast<const unsigned char*>(detail::owned_ctrl(o)->p) + off;
    case tt::VEXTERN_SHARED:
      return static_cast<const unsigned char*>(detail::shared_ctrl(o)->p) + off;
    case tt::VEXTERN_BORROW:
      return reinterpret_cast<const unsigned char*>(
                 static_cast<std::uintptr_t>(o.payload.raw[0])) +
             off;
    default: return nullptr;
  }
}

unsigned char* extern_field_ptr_mut(const Value& o,
                                           std::uint32_t off) {
  switch (o.tt) {
    case tt::VEXTERN_OWNED:
      return static_cast<unsigned char*>(detail::owned_ctrl(o)->p) + off;
    case tt::VEXTERN_SHARED:
      return static_cast<unsigned char*>(detail::shared_ctrl(o)->p) + off;
    case tt::VEXTERN_BORROW:
      return reinterpret_cast<unsigned char*>(
                 static_cast<std::uintptr_t>(o.payload.raw[0])) +
             off;
    default: return nullptr;
  }
}

/// 缓存/首访共用的读实现。调用方已保证对象可读、字段在缓存里。
bool extern_read_value(VM& vm, const Value& o,
                              const ExternFieldCache& c, Value& out) {
  if (c.nbytes == 0 || c.nbytes > 16) return false;
  const unsigned char* src = extern_field_ptr(o, c.offset);
  if (src == nullptr) return false;
  unsigned char tmp[16] = {};
  std::memcpy(tmp, src, c.nbytes);
  using K = FieldInfo::Kind;
  switch (c.kind) {
    case K::Integer: {
      std::int64_t v;
      std::memcpy(&v, tmp, 8);
      set_int(&out, v);
      break;
    }
    case K::Number: {
      double v;
      std::memcpy(&v, tmp, 8);
      set_flt(&out, v);
      break;
    }
    case K::Float: {
      float v;
      std::memcpy(&v, tmp, 4);
      set_flt(&out, static_cast<double>(v));
      break;
    }
    case K::Boolean: set_bool(&out, tmp[0] != 0); break;
    default:
      if (c.aux == 0 || vm.extern_type_boxed(c.aux)) return false;
      set_extern_agg(&out, c.aux, tmp, c.nbytes);
      break;
  }
  return true;
}

/// 缓存/首访共用的写实现。调用方已保证对象可写、字段在缓存里。
/// 值类型不匹配时返回 false，由通用路径给出原有报错。
bool extern_write_value(const Value& o, const ExternFieldCache& c,
                               const Value& v) {
  if (c.nbytes == 0 || c.nbytes > 16) return false;
  unsigned char tmp[16] = {};
  using K = FieldInfo::Kind;
  switch (c.kind) {
    case K::Integer:
      if (v.tt != tt::VNUMINT) return false;
      std::memcpy(tmp, &v.payload.i, 8);
      break;
    case K::Number: {
      double d = 0.0;
      if (v.tt == tt::VNUMFLT) d = v.payload.n;
      else if (v.tt == tt::VNUMINT) d = static_cast<double>(v.payload.i);
      else return false;
      std::memcpy(tmp, &d, 8);
      break;
    }
    case K::Float: {
      double d = 0.0;
      if (v.tt == tt::VNUMFLT) d = v.payload.n;
      else if (v.tt == tt::VNUMINT) d = static_cast<double>(v.payload.i);
      else return false;
      const float f32 = static_cast<float>(d);
      std::memcpy(tmp, &f32, 4);
      break;
    }
    case K::Boolean:
      if (v.tt != tt::VTRUE && v.tt != tt::VFALSE) return false;
      tmp[0] = (v.tt == tt::VTRUE) ? 1 : 0;
      break;
    default: {
      if (!((v.tt == tt::VEXTERN_AGG || v.tt == tt::VEXTERN_BOX) &&
            v.type_id == c.aux))
        return false;
      if (c.nbytes > 16) return false;
      if (v.tt == tt::VEXTERN_AGG)
        std::memcpy(tmp, v.payload.raw, c.nbytes);
      else
        std::memcpy(tmp, obj::getudatamem(obj::gco2u(v.payload.gc)),
                    c.nbytes);
      break;
    }
  }
  unsigned char* dst = extern_field_ptr_mut(o, c.offset);
  if (dst == nullptr) return false;
  std::memcpy(dst, tmp, c.nbytes);
  return true;
}

/// `GETFIELD` / `GETTABUP` 的快路径。返回 false 时**一条指令都还没有执行**，
/// 调用方继续走 `finishget`/`step`。
bool extern_fast_get(VM& vm, const state::RProto* p,
                            std::uint32_t site, const Value& o,
                            const Value& key, Value& out) {
  if (!state::is_extern_value(o)) return false;
  const std::uint32_t tid = o.type_id;
  // **元表检查必须在键类型检查之前**：脚本可能把 `__index` 换成自己的函数，
  // 那时 `t[1]` 也要走它。先按内建 `__index` 的语义返回 nil 是错的。
  if (!extern_meta_builtin(vm, tid, /*write=*/false)) return false;
  if (tt::novariant(key.tt) != tt::TSTRING) {
    // 内建 `c_extern_index` 对非字符串键返回 nil（不是报错）。
    set_nil(&out);
    return true;
  }
  if (!extern_readable(vm, o)) return false;

  ExternFieldCache* slot = vm.extern_cache_slot(p, site);
  if (slot != nullptr && slot->valid &&
      slot->revision == vm.extern_revision && slot->type_id == tid)
    return extern_read_value(vm, o, *slot, out);

  const std::string_view name = VM::string_view_of(key);
  const FieldInfo* f = vm.find_extern_field(tid, name);
  // 未知字段/方法名交回通用 `__index`：那里才处理"未知字段 = nil"和
  // "方法表返回未绑定函数"，也保留它们可能发生的分配与错误位置。快路径
  // 只负责**已知数据字段**。
  if (f == nullptr) return false;
  ExternFieldCache c;
  c.revision = vm.extern_revision;
  c.type_id = tid;
  c.offset = f->offset;
  c.aux = f->type_id;
  c.nbytes = field_bytes(vm, *f);
  c.kind = f->kind;
  // 大字段（boxed）要分配 UData；把分配留给通用路径。
  if (c.nbytes == 0 || c.nbytes > 16) return false;
  if (c.kind == FieldInfo::Extern && vm.extern_type_boxed(c.aux)) return false;
  if (!extern_read_value(vm, o, c, out)) return false;
  c.valid = true;
  if (slot != nullptr) *slot = c;
  return true;
}

/// `SETFIELD` / `SETTABUP` 的快路径。语义同 `extern_fast_get`：
/// false = 完全交回通用路径。
bool extern_fast_set(VM& vm, const state::RProto* p,
                            std::uint32_t site, const Value& o,
                            const Value& key, const Value& v) {
  if (!state::is_extern_value(o)) return false;
  if (tt::novariant(key.tt) != tt::TSTRING) return false;
  if (!extern_writable(vm, o)) return false;
  const std::uint32_t tid = o.type_id;
  if (!extern_meta_builtin(vm, tid, /*write=*/true)) return false;

  ExternFieldCache* slot = vm.extern_cache_slot(p, site);
  if (slot != nullptr && slot->valid &&
      slot->revision == vm.extern_revision && slot->type_id == tid)
    return extern_write_value(o, *slot, v);

  const std::string_view name = VM::string_view_of(key);
  const FieldInfo* f = vm.find_extern_field(tid, name);
  if (f == nullptr) return false;  // 通用路径报 "undeclared field"
  ExternFieldCache c;
  c.revision = vm.extern_revision;
  c.type_id = tid;
  c.offset = f->offset;
  c.aux = f->type_id;
  c.nbytes = field_bytes(vm, *f);
  c.kind = f->kind;
  if (c.nbytes == 0 || c.nbytes > 16) return false;
  if (c.kind == FieldInfo::Extern && vm.extern_type_boxed(c.aux)) return false;
  if (!extern_write_value(o, c, v)) return false;
  c.valid = true;
  if (slot != nullptr) *slot = c;
  return true;
}

/// `__gc` / `__close`：VM 拥有对象的终结器。同一个函数干两件事——
/// 确定性 close（`<close>`/`o:close()`）与 GC 兜底；`OwnedCtrl::closed`
/// 保证幂等。GC 传进来的是 UData（VUSERDATA），`<close>` 传进来的是
/// `VEXTERN_OWNED` 句柄；两者都能从 `gc_value` 拿到同一个控制块。
int owned_finalize(VM& vm, int base, int) {
  const Value& v = vm.s(base);
  if (v.is_collectable()) {
    GCObject* g = gc_value(&v);
    if (g != nullptr && g->tt == tt::VUSERDATA)
      detail::close_owned(reinterpret_cast<detail::OwnedCtrl*>(
          obj::getudatamem(obj::gco2u(g))));
  }
  return 0;
}

/// 共主对象的 `__gc` / `__close`。`__close` 只释放 Lua 这一份；
/// `__gc`（UData）在 close 之后还要 `destroy_at` 控制块——UData 的裸内存
/// 不会自动跑 shared_ptr 的析构器。
int shared_finalize(VM& vm, int base, int) {
  const Value& v = vm.s(base);
  if (!v.is_collectable()) return 0;
  GCObject* g = gc_value(&v);
  if (g == nullptr || g->tt != tt::VUSERDATA) return 0;
  auto* c = reinterpret_cast<detail::SharedCtrl*>(
      obj::getudatamem(obj::gco2u(g)));
  detail::close_shared(c);
  if (tt::novariant(v.tt) == tt::TUSERDATA) std::destroy_at(c);
  return 0;
}

/// 建该类型的共享元表并**立刻存进注册表**（存进去的那一刻起它才是根，
/// 之后才允许再分配——`set_str` 要 intern 两个名字）。
void ensure_meta(VM& vm, std::uint32_t id) {
  if (vm.extern_meta(id) != nullptr) return;
  obj::Table* t = vm.gc_.new_table(0, 2);
  vm.set_extern_meta(id, t);
  // 第一次建外部元表时安装字段访问快路径。没有外部类型时指针恒空，
  // VM 热路径只多一次判空；有类型之后由缓存决定是否命中。
  if (vm.extern_get_fn == nullptr) {
    vm.extern_get_fn = &extern_fast_get;
    vm.extern_set_fn = &extern_fast_set;
  }
  Value k, v;
  vm.set_str(&k, "__index");
  state::set_cfunction(&v, &c_extern_index);
  vm.gc_.t_set(t, k, v);
  vm.set_str(&k, "__newindex");
  state::set_cfunction(&v, &c_extern_newindex);
  vm.gc_.t_set(t, k, v);
  if (vm.extern_type_owned(id)) {
    vm.set_str(&k, "__gc");
    state::set_cfunction(&v, &owned_finalize);
    vm.gc_.t_set(t, k, v);
    vm.set_str(&k, "__close");
    state::set_cfunction(&v, &owned_finalize);
    vm.gc_.t_set(t, k, v);
  } else if (vm.extern_type_shared(id)) {
    vm.set_str(&k, "__gc");
    state::set_cfunction(&v, &shared_finalize);
    vm.gc_.t_set(t, k, v);
    vm.set_str(&k, "__close");
    state::set_cfunction(&v, &shared_finalize);
    vm.gc_.t_set(t, k, v);
  }
}

/// 从**成员指针**取成员名（编译期，零外部工具）。
///
/// 语料里那条缺口是"宿主结构体改名字段 ⇒ 脚本静默拿到 nil 字段"——根因是
/// 注册时**手抄**了一个字符串。把名字从成员指针推出来之后，名字与成员是同一个
/// 东西，改名字段连编译都过不去（老名字的成员指针不存在）。
///
/// 实现靠 `__PRETTY_FUNCTION__`：clang 给的是
///   `constexpr std::string_view member_name() [M = &glm::vec<3, float, ...>::x]`
/// ——取最后一个 `::` 之后、`]` 之前。**这是编译器特定文本**，所以下面有一条
/// 编译期自检（`member_name` 与 `member_name<&X::y>` 的结果必须与预期逐字相等），
/// 换编译器/换标准库实现时它在**编译期**响，而不是在运行期给出错误的名字。
template <auto M>
constexpr std::string_view member_name() {
  constexpr std::string_view p = __PRETTY_FUNCTION__;
  const auto close = p.rfind(']');
  const auto sep = p.rfind("::", close);
  if (close == std::string_view::npos || sep == std::string_view::npos) return {};
  return p.substr(sep + 2, close - sep - 2);
}

// **编译期自检**：`member_name` 依赖 `__PRETTY_FUNCTION__` 的文本形状，那是
// 编译器特定的。这里钉住两个普通成员；换编译器/换实现导致解析错时会**编不过**，
// 而不是在运行期把字段名注册成一段垃圾（那会安静得多）。
namespace detail {
struct MemberNameProbe {
  int x;
  float y;
};
static_assert(member_name<&MemberNameProbe::x>() == "x");
static_assert(member_name<&MemberNameProbe::y>() == "y");
}  // namespace detail

std::string_view default_field_name(std::string_view derived) {
  return derived;
}

/// 注册之后拿到的 builder：`.Field<&T::x>()` 声明可访问的字段。
/// **偏移由成员指针在编译期给出，名字也由成员指针推出来**——两样都不是手抄的。
/// 想给脚本换一个名字时用 `.FieldAs<&T::x>("health")`，那是**故意的改名**，
/// 与"手抄抄错"在代码上长得不一样。
template <class T>
class TypeBuilder {
 public:
  TypeBuilder(VM& vm, std::uint32_t id) : vm_(&vm), id_(id) {}

  /// 名字 = 成员名（推荐写法）。
  template <auto M>
  TypeBuilder& Field() {
    return Field(default_field_name(member_name<M>()), M);
  }

  /// 显式改名：脚本侧看到 `name`，但偏移仍来自成员指针。
  template <auto M>
  TypeBuilder& FieldAs(std::string_view name) {
    return Field(name, M);
  }

  template <class F>
  TypeBuilder& Field(std::string_view name, F T::*member) {
    static_assert(std::is_standard_layout_v<T>,
                  "字段偏移要求 standard layout（成员指针算偏移）");
    FieldInfo f;
    f.name = std::string(name);
    // 偏移：成员指针 → 字节偏移。**不能用 nullptr 当基址**——那是经典
    // offsetof 杂技，在 ubsan 下会报 "member access within null pointer"
    // （而我们的 asan 构建真的跑这段：注册发生在启动期）。放一块本地存储
    // 当基址，只算地址、从不读内容。
    alignas(T) unsigned char storage[sizeof(T)] = {};
    const T* base = reinterpret_cast<const T*>(storage);
    f.offset = static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(&(base->*member)) -
        reinterpret_cast<std::uintptr_t>(base));
    using D = std::decay_t<F>;
    if constexpr (std::is_same_v<D, std::int64_t>) {
      f.kind = FieldInfo::Integer;
    } else if constexpr (std::is_same_v<D, double>) {
      f.kind = FieldInfo::Number;
    } else if constexpr (std::is_same_v<D, float>) {
      f.kind = FieldInfo::Float;
    } else if constexpr (std::is_same_v<D, bool>) {
      f.kind = FieldInfo::Boolean;
    } else {
      static_assert(std::is_trivially_copyable_v<D> &&
                        std::is_trivially_destructible_v<D>,
                    "外部字段类型必须 trivially copyable + destructible"
                    "（≤16B 内联，>16B 走 boxed 值）");
      f.kind = FieldInfo::Extern;
      // 字段类型没注册 → 当场炸（registered_id 负责）。静默当成未知类型
      // 等于 `t.pos` 返回一个没有身份的值。
      f.type_id = static_cast<std::uint32_t>(detail::registered_id<D>(*vm_));
    }
    vm_->add_extern_field(id_, std::move(f));
    return *this;
  }

  TypeBuilder(const TypeBuilder&) = delete;
  TypeBuilder& operator=(const TypeBuilder&) = delete;
  TypeBuilder(TypeBuilder&&) = default;

 private:
  VM* vm_;
  std::uint32_t id_;
};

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
TypeBuilder<T> Borrowable(state::VM& vm, std::string_view name) {
  static_assert(std::is_class_v<std::remove_const_t<T>> ||
                    std::is_union_v<std::remove_const_t<T>>,
                "ffi::Borrowable<T> 的 T 是宿主拥有的对象类型");
  const std::uint32_t id = vm.register_extern_type(name, /*scalar=*/false);
  // 键是**包装类型**：Borrowed<Transform> 与 Borrowed<const Transform> 是两个
  // 不同的注册项，签名里出现哪个就查哪个。
  vm.bind_extern_type(std::type_index(typeid(Borrowed<T>)), id);
  ensure_meta(vm, id);
  return TypeBuilder<T>(vm, id);
}

template <class T>
TypeBuilder<T> Aggregate(state::VM& vm, std::string_view name) {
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
  ensure_meta(vm, id);
  return TypeBuilder<T>(vm, id);
}

/// 注册一个 **>16B 的平凡值类型**（`glm::mat4` 这一档）：按值进出，但值
/// 不在 `Value` 的 16B payload 里，而是**由 VM 持有一个 UData 拷贝**。
///
/// 为什么必须是 VM 拥有：`mul(a,b)` 的结果是宿主函数的临时值，extern 一返回
/// 就析构；返回 `Borrowed<T>` 指向它是当场悬垂。宿主 arena 只是把"谁拥有"
/// 换成宿主池子，仍然要解决"Lua 还引用着吗"——那就是 GC 的活。
///
/// **不可变**：Lua 的 `=` 不能挂深拷贝，`a = b` 共享同一个 UData 是安全的
/// 唯一前提。字段写入被拒绝；要改就返回新值（`mat4.with_column(...)`）。
template <class T>
TypeBuilder<T> Boxed(state::VM& vm, std::string_view name) {
  static_assert(!std::is_enum_v<T>, "enum class 请用 ffi::Scalar 注册");
  static_assert(std::is_trivially_copyable_v<T>,
                "boxed 值必须 trivially copyable（ADR-0015 决策 3）");
  static_assert(std::is_trivially_destructible_v<T>,
                "有析构器的类型不能按值拷：那是 close 的语义");
  static_assert(sizeof(T) > 16, "<=16B 用 ffi::Aggregate（内联、零分配）");
  const std::uint32_t id = vm.register_extern_type(
      name, /*scalar=*/false, static_cast<std::uint32_t>(sizeof(T)),
      /*boxed=*/true);
  vm.bind_extern_type(std::type_index(typeid(T)), id);
  ensure_meta(vm, id);
  return TypeBuilder<T>(vm, id);
}

/// 注册一个 **VM 拥有的对象类型**（`close` 档）：`T` 通常是宿主的普通类，
/// 建议继承 `lua::Object`（虚析构）；构造函数由宿主写成返回 `Owned<T>`
/// 的普通函数（`Widget.new` 之类）。
///
/// 生命周期：
/// - 返回 `Owned<T>` → FFI 分配 UData 控制块，`__gc` 兜底 `delete`；
/// - `o:close()` / `local o <close>` → 控制块 `closed=true` + delete；
/// - `close` 幂等；close 之后任何方法/字段访问报 "closed" 而不是 UAF。
///
/// **字段**：`T` 有虚基类时不是 standard-layout，`.Field` 会 static_assert；
/// 这类对象用成员函数访问数据（`w:count()`），这正是"对象"与平坦组件的分界。
template <class T>
TypeBuilder<T> OwnedType(state::VM& vm, std::string_view name) {
  static_assert(std::is_class_v<T>, "OwnedType 只接受 class/struct");
  static_assert(std::is_destructible_v<T>,
                "OwnedType 的对象必须可 delete（析构器可访问）");
  const std::uint32_t id = vm.register_extern_type(
      name, /*scalar=*/false, static_cast<std::uint32_t>(sizeof(T)),
      /*boxed=*/false, /*owned=*/true);
  // 方法用 Borrowed<T> 取 self；close 用 OwnedRef<T> 拿控制块；返回值用
  // Owned<T>。三者的 typeid 都绑到同一个 id。
  vm.bind_extern_type(std::type_index(typeid(Borrowed<T>)), id);
  vm.bind_extern_type(std::type_index(typeid(Owned<T>)), id);
  vm.bind_extern_type(std::type_index(typeid(detail::OwnedRef<T>)), id);
  ensure_meta(vm, id);
  return TypeBuilder<T>(vm, id);
}

/// 注册一个 **C++/Lua 共主**的对象类型（`shared` 档）：宿主用
/// `std::shared_ptr<T>` 构造并交给 `ffi::Shared<T>`；Lua 的句柄持有同一控制块
/// 的一份共享引用。`close`/`__gc` 只释放 Lua 这份，C++ 还持有则对象继续活。
///
/// 推荐 `T : lua::SharedObject<T>`（`shared_from_this` + 编译期标记），但不是
/// 硬性要求；**不要**从裸 `T*` 再造第二个 shared_ptr。
template <class T>
TypeBuilder<T> SharedType(state::VM& vm, std::string_view name) {
  static_assert(std::is_class_v<T>, "SharedType 只接受 class/struct");
  const std::uint32_t id = vm.register_extern_type(
      name, /*scalar=*/false, static_cast<std::uint32_t>(sizeof(T)),
      /*boxed=*/false, /*owned=*/false, /*shared=*/true);
  vm.bind_extern_type(std::type_index(typeid(Borrowed<T>)), id);
  vm.bind_extern_type(std::type_index(typeid(Shared<T>)), id);
  vm.bind_extern_type(std::type_index(typeid(SharedRef<T>)), id);
  ensure_meta(vm, id);
  return TypeBuilder<T>(vm, id);
}

/// 一个 extern 的运行体。模板参数来自注册时那个 C++ 函数指针的真实签名，
/// 所以每条路径在编译期就定死了；运行期只剩 tag 检查与一次间接 call。
/// 宿主抛出的外来异常 → 转成方言的 Raise。**不返回**。
///
/// 细节只往 stderr 写，**不进 Lua 消息**：这里可能正走在 bad_alloc 的路径上，
/// 而把 `what()` 拼进消息要分配。Lua 侧拿到的是注册期就 intern 好的固定串。
[[noreturn]] void host_failed(state::VM& vm, const Value& preinterned,
                                     std::string_view name) {
  try {
    throw;  // 取回当前异常只为打印；打印失败也不许再抛
  } catch (const std::exception& e) {
    std::fprintf(stderr, "lua.ffi: 宿主函数 '%.*s' 抛出 C++ 异常：%s\n",
                 static_cast<int>(name.size()), name.data(), e.what());
  } catch (...) {
    std::fprintf(stderr, "lua.ffi: 宿主函数 '%.*s' 抛出非 std::exception\n",
                 static_cast<int>(name.size()), name.data());
  }
  vm.raise_value(preinterned);
}

[[noreturn]] void on_raise_exception(state::VM& vm, const Value& preinterned,
                                     std::string_view name) {
  (void)vm;
  (void)preinterned;
  (void)name;
  throw;  // 方言自己的错误：原样走，不当宿主异常、也不推 epoch
}

[[noreturn]] void on_host_exception(state::VM& vm, const Value& preinterned,
                                    std::string_view name, bool invalidates,
                                    bool& bumped) {
  if (invalidates && !bumped) {  // 抛出路径的 epoch（负对照锚点）
    bumped = true;
    ++vm.borrow_epoch;
  }
  host_failed(vm, preinterned, name);
}

template <bool HasCtx, class R, class... A>
int extern_thunk(state::VM& vm, int base, int narg) {
  using detail::Arg;
  using detail::Ret;
  Value& self = vm.s(base - 1);
  auto* cl = state::cl_value(&self);
  // 带上下文的 extern：注册时把函数指针统一存成 `R(*)(void*, A...)`，
  // 运行期再把 context 插到实参最前面（见下面的 invoke）。
  // **这不是类型擦除**：模板参数仍来自真实签名，`C&` 在注册期就绑死了；
  // 这里只借 `void*` 过一个函数指针的宽度。
  using FnT = std::conditional_t<HasCtx, R (*)(void*, A...), R (*)(A...)>;
  auto fn = reinterpret_cast<FnT>(cl->upvalues[detail::kUpFn].payload.p);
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
  constexpr std::size_t kUpRetErr = kUpRetId + 1;
  constexpr std::size_t kUpAttrs = kUpRetErr + 1;
  constexpr std::size_t kUpHostErr = kUpAttrs + 1;
  constexpr std::size_t kUpCtx = kUpHostErr + 1;
  static_assert(!HasCtx || kUpCtx < 20,
                "upvalue 数超出注册期缓冲（Value ups[kUp]）");
  const detail::RetIds ids{
      cl->upvalues[kUpRetId].payload.i, cl->upvalues[kUpRetErr].payload.i};
  const bool invalidates = cl->upvalues[kUpAttrs].payload.i != 0;
  void* ctx = nullptr;
  if constexpr (HasCtx) ctx = cl->upvalues[kUpCtx].payload.p;

  // **顺序是承重的**（ADR-0015 契约 B）：调用 → 推 epoch → 写返回值。
  //  · 先推再调用：函数内部取的指针是在旧 epoch 下拿的，盖上新 epoch 等于给它
  //    发了不该有的通行证；
  //  · 先写再推：刚返回的句柄立刻过期，"既毁对象又返回新引用"的函数没法用；
  //  · 现在这个：调用期间对象状态已稳定，推 epoch 把**之前**发出去的全部作废，
  //    而**这次**的返回值盖新 epoch，当场可用。
  // ---- 宿主异常不许把 VM 弄脏（ADR-0015 决策 9）----
  // **实测**（2026-11-02，没有这道 catch 时）：宿主抛异常穿过 VM 的 C++ 帧，
  // 而调用帧存在 `std::vector` 里、**手工 push/pop（不是 RAII）**，于是异常
  // 穿出去之后帧数从 0 变 3、top 不回零、`<close>` 不跑、上值不关——
  // **而下一个 chunk 照样能跑**（脏帧的后续代价：每条报错的位置前缀取自
  // "最上面那帧"，于是指向别的函数；GC 沿帧扫栈，把死栈槽当根，对象永不
  // 回收，槽被复用时还会标到半写的 Value）。能跑但错，比崩难查一个量级。
  //
  // 两条设计约束：
  //  ① **不自己清理，转成 Raise 重新抛**。既有的保护边界会做全套收尾（关上值
  //     → 跑 `<close>` → 收回错误额外区 → top 收回函数槽）。手写清理会漏的，
  //     恰好就是实测脏掉的那几样。
  //  ② **抛出点不许分配**。异常源可能就是内存不足，而 intern 要分配
  //     （git:AGENTS.md §4.4 同族：报 OOM 的路径自己不许分配）。所以消息串在
  //     **注册期** intern 好放进 upvalue，这里只 push 现成的 Value。
  //     代价：这条消息没有 `文件:行: ` 前缀（拼前缀要分配）。位置由消息处理
  //     函数补——`xpcall(f, debug.traceback)` 拿到的回溯带位置。
  //
  // `catch (const Raise&)` 必须排在最前：宿主函数完全可以自己回调 Lua（拿全局
  // VM），那里报的错是方言的 Raise，**原样上抛**才是对的；转成"宿主异常"就把
  // 脚本自己的错误消息换掉了。
  bool bumped = false;
  const auto bump = [&] {
    if (invalidates && !bumped) {
      bumped = true;
      ++vm.borrow_epoch;
    }
  };
  // 调用点：带上下文的把 context 插在实参最前面。用 index_sequence 展开而不是
  // `std::tuple_cat`——后者会多一次元组拷贝；虽然这张签名表里都是平凡类型、
  // 优化得掉，但热路径没有理由多付一次。
  auto invoke = [&]() -> R {
    if constexpr (HasCtx) {
      return [&]<std::size_t... I>(std::index_sequence<I...>) -> R {
        return fn(ctx, std::get<I>(args)...);
      }(std::index_sequence_for<A...>{});
    } else {
      return std::apply(fn, args);
    }
  };
  try {
    if constexpr (std::is_void_v<R>) {
      invoke();
      bump();
      return 0;
    } else {
      auto r = invoke();
      // **顺序是承重的**（ADR-0015 契约 B）：调用 → 推 epoch → 写返回值。
      //  · 先推再调用：函数内部取的指针是在旧 epoch 下拿的，盖上新 epoch 等于
      //    给它发了不该有的通行证；
      //  · 先写再推：刚返回的句柄立刻过期，"既毁对象又返回新引用"的函数没法用；
      //  · 现在这个：调用期间对象状态已稳定，推 epoch 把**之前**发出去的全部
      //    作废，而**这次**的返回值盖新 epoch，当场可用。
      bump();
      if constexpr (is_result_v<R>) {
        return detail::put_result(vm, base, std::move(r), ids);
      } else {
        return Ret<std::decay_t<R>>::put(vm, base, std::move(r),
                                         static_cast<std::uint32_t>(ids.main));
      }
    }
  } catch (const Raise&) {
    on_raise_exception(vm, cl->upvalues[kUpHostErr], name);
  } catch (...) {
    // 抛异常**也算**毁掉了对象——而且"改了一半"比"改完了"更危险：借用还指向
    // 合法内存，里面是别人的组件。所以这里同样要推 epoch。
    on_host_exception(vm, cl->upvalues[kUpHostErr], name, invalidates,
                      bumped);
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

namespace detail {
// register_extern 的运行期收尾：模板体只算签名，这些可见行为留共享库。
void set_extern_attrs_upvalue(Value* ups, std::size_t idx, bool invalidates) {
  set_int(&ups[idx], invalidates ? 1 : 0);
}

void set_extern_ctx_upvalue(Value* ups, std::size_t idx, bool has_ctx,
                            void* context) {
  if (has_ctx) set_lightuserdata(&ups[idx], context);
}

void* extern_context_arg(void* context) {
  return static_cast<void*>(context);
}

void push_contract_param(state::VM::ContractFn& c, std::string label) {
  c.params.push_back(std::move(label));
}

void finish_contract(state::VM& vm, state::VM::ContractFn c, bool HasCtx,
                     bool add_ctx_param) {
  (void)add_ctx_param;
  c.has_context = HasCtx;
  vm.record_contract(std::move(c));
}

/// `register_extern` 的最终落表步骤单独留成非模板核心函数：模板体在探针
/// 插件/调用方 TU 里实例化，跨共享库边界做 negctl 变异时只剩这里能被
/// `liblua_core.so` 的变异版本替换（git:AGENTS.md §2「跨探针共享库边界的模板/常量」）。
void store_extern_fn(state::VM& vm, obj::Table* target, int kslot, int cslot) {
  vm.gc_.t_set(target, vm.s(kslot), vm.s(cslot));
}
}  // namespace detail

/// 把一个 C++ 函数接进 Lua 的全局表。
///
/// 支持的签名：参数与返回值 ∈ {int64_t, double, bool, string_view, enum class,
/// Borrowed<T>}，返回值另可 void。其余在编译期被 static_assert 拦下——**不是
/// "跑起来再说"**，因为类型表生成器要从同一份签名出发，签名里出现不支持的类型
/// 等于映射不闭合。
namespace detail {

/// 三个 `Extern` 重载共用的装配体。`HasCtx` 只影响两件事：多一个 upvalue
/// （宿主对象）与换一个 thunk；**脚本可见的签名、契约清单的 arity/params 一律
/// 不含上下文**（docs/规范-宿主回调与extern上下文.md §4.1）。
template <bool HasCtx, class R, class... A>
void register_extern(state::VM& vm, obj::Table* target, std::string_view name,
                     void* fnptr, void* context, Attrs attrs) {
  if (target == nullptr) {
    std::fprintf(stderr, "lua.ffi: ExternInto 的目标表为空\n");
    std::abort();
  }
  constexpr std::size_t kUpRetId = detail::kUpArgBase + sizeof...(A);
  constexpr std::size_t kUpRetErr = kUpRetId + 1;
  constexpr std::size_t kUpAttrs = kUpRetErr + 1;
  constexpr std::size_t kUpHostErr = kUpAttrs + 1;
  constexpr std::size_t kUpCtx = kUpHostErr + 1;
  constexpr std::size_t kUp = kUpCtx + (HasCtx ? 1 : 0);

  // **顺序是有讲究的**（git:AGENTS.md §4 的"新建对象在挂上根之前不会遇到 GC"）：
  //   1. 名字先写进栈槽（分配在前，且立刻有根）；
  //   2. 闭包创建后**立刻**写进下一个栈槽，中间不许有任何分配；
  //   3. t_set 可能触发哈希扩容/GC，此时 key 与闭包都在栈上。
  vm.ensure(vm.top() + 3);
  const int kslot = vm.top();
  vm.set_str(&vm.s(kslot), name);
  vm.top() = kslot + 1;

  Value ups[kUp];
  set_lightuserdata(&ups[detail::kUpFn], fnptr);
  ups[detail::kUpName] = vm.s(kslot);
  // 每个参数/返回值的类型 id 在**注册时**解析并缓存进 upvalue：
  // 运行期再做 type_index 查表就是一次哈希查找，白白摊在热路径上。
  auto put_arg_ids = [&]<std::size_t... I>(std::index_sequence<I...>) {
    ((set_int(&ups[detail::kUpArgBase + I],
              detail::registered_id<std::decay_t<A>>(vm))),
     ...);
  };
  put_arg_ids(std::index_sequence_for<A...>{});
  // 返回值的类型 id 在**注册期**解析并缓存（`Result` 要两个：值类型 + 错误码）。
  // 未注册的类型在这里当场炸，不留到第一次调用。
  const detail::RetIds ids = detail::ret_ids<R>(vm);
  set_int(&ups[kUpRetId], ids.main);
  set_int(&ups[kUpRetErr], ids.err);
  detail::set_extern_attrs_upvalue(ups, kUpAttrs, attrs.invalidates_borrows);
  // 宿主异常的消息**在注册期 intern**（运行期抛出点不许分配，见 host_failed）。
  // 这里可以随便分配：还在装配期，且栈上已有 kslot 当根。
  std::string msg = "error in host function '";
  msg += name;
  msg += "'";
  vm.set_str(&ups[kUpHostErr], msg);
  detail::set_extern_ctx_upvalue(ups, kUpCtx, HasCtx, context);

  state::Closure* cl =
      vm.new_c_closure(&extern_thunk<HasCtx, R, A...>,
                       std::span<const Value>(ups, kUp));
  const int cslot = vm.top();
  state::set_closure(&vm.s(cslot), cl);
  vm.top() = cslot + 1;

  detail::store_extern_fn(vm, target, kslot, cslot);
  vm.top() = kslot;

  // ---- 契约清单（ADR-0015 §10）----
  // 放在最后：上面那段"名字进栈当根 → 建闭包 → 立刻进槽 → t_set"是 GC 承重
  // 的顺序（git:AGENTS.md §4.3），中间插任何东西都要重新论证。这里只是往 C++ 的
  // vector 里塞字符串，不碰 GC，但**顺序上的干净**本身值得保住。
  {
    state::VM::ContractFn c;
    c.name = std::string(name);
    auto add_param = [&](auto id) {
      using T = typename decltype(id)::type;
      detail::push_contract_param(c, detail::Label<std::decay_t<T>>::of(vm));
    };
    (add_param(std::type_identity<A>{}), ...);
    auto [r, e] = detail::ret_label<R>(vm);
    c.returns = std::move(r);
    c.error = std::move(e);
    c.may_fail = is_result_v<std::decay_t<R>>;
    c.invalidates_borrows = attrs.invalidates_borrows;
    detail::finish_contract(vm, std::move(c), HasCtx, false);
  }
}

}  // namespace detail

// 无上下文（既有行为，一个字节都不变）
template <class R, class... A>
void Extern(state::VM& vm, std::string_view name, R (*fn)(A...),
            Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");
  detail::register_extern<false, R, A...>(
      vm, vm.globals, name, reinterpret_cast<void*>(fn), nullptr, attrs);
}

/// 带**强类型宿主上下文**的 extern（推荐形状）。
///
/// 脚本看到的是 `name(A...)`，宿主拿到的是 `fn(C&, A...)`；`C&` 在编译期
/// 绑进 thunk，**没有运行期"注册时是 A、调用时当 B"的路**。
/// `context` 必须活过 State（或至少活过所有调用）；v1 不提供 unregister。
///
/// 无捕获 lambda 也能直接传：`Extern("f", ctx, +[](C& c, double x) { ... })`。
/// 那个 `+` 不是装饰——lambda 闭包类型不是函数指针，模板推导不看用户定义转换。
template <class C, class R, class... A>
void Extern(state::VM& vm, std::string_view name, C& context,
            R (*fn)(C&, A...), Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");
  detail::register_extern<true, R, A...>(
      vm, vm.globals, name, reinterpret_cast<void*>(fn),
      detail::extern_context_arg(static_cast<void*>(&context)), attrs);
}

/// 带 `void*` 上下文的 extern：给 C 互操作 / 类型擦除场景留的门。
/// 强类型那一档能表达的东西**不要**走这里；`nullptr` 由宿主自己判。
template <class R, class... A>
void Extern(state::VM& vm, std::string_view name, void* context,
            R (*fn)(void*, A...), Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");
  detail::register_extern<true, R, A...>(
      vm, vm.globals, name, reinterpret_cast<void*>(fn), context, attrs);
}

/// 把 extern 挂进**指定表**（不写全局表）。供 native 插件把导出函数挂到
/// `import()` 返回的 `exports` 表，避免污染脚本可见的 `_G`。与上面的 `Extern`
/// 共享同一套 trampoline/类型检查/契约记录，只把最终 `t_set` 的目标参数化。
template <class R, class... A>
void ExternInto(state::VM& vm, obj::Table* target, std::string_view name,
                R (*fn)(A...), Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");
  detail::register_extern<false, R, A...>(
      vm, target, name, reinterpret_cast<void*>(fn), nullptr, attrs);
}

template <class C, class R, class... A>
void ExternInto(state::VM& vm, obj::Table* target, std::string_view name,
                C& context, R (*fn)(C&, A...), Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");
  detail::register_extern<true, R, A...>(
      vm, target, name, reinterpret_cast<void*>(fn),
      detail::extern_context_arg(static_cast<void*>(&context)), attrs);
}

template <class R, class... A>
void ExternInto(state::VM& vm, obj::Table* target, std::string_view name,
                void* context, R (*fn)(void*, A...), Attrs attrs = {}) {
  static_assert(((detail::is_supported_v<A>) && ...),
                "unsupported argument type in extern signature (M7)");
  static_assert(std::is_void_v<R> || detail::is_supported_v<R>,
                "unsupported return type in extern signature (M7)");
  detail::register_extern<true, R, A...>(
      vm, target, name, reinterpret_cast<void*>(fn), context, attrs);
}

// ---------------------------------------------------------------------------
// 成员函数：`w:inc()` 的形状
//
// 成员函数 = **第一个参数是显式 self 的自由函数**。这里不发明第二套调用约定，
// 只是把 `+[](Borrowed<T> self, A... a) { return self->f(a...); }` 自动生成，
// 并登记进**类型的方法表**（不是全局）。`__index` 查不到字段时返回这个未绑定
// 的 C 函数，Lua 的冒号调用把 w 当第一个实参传回来。
//
// **只支持从 `Borrowable<T>` 借用的对象**：值类型（Vec4）没有稳定地址，
// 值/借用混合的语义已经由类型名分开（`T` vs `TRef`）。
// ---------------------------------------------------------------------------
namespace detail {

template <class>
struct MemberClass;
template <class T, class R, class... A>
struct MemberClass<R (T::*)(A...)> { using type = T; };
template <class T, class R, class... A>
struct MemberClass<R (T::*)(A...) const> { using type = T; };
template <class T, class R, class... A>
struct MemberClass<R (T::*)(A...) noexcept> { using type = T; };
template <class T, class R, class... A>
struct MemberClass<R (T::*)(A...) const noexcept> { using type = T; };

template <class R, class... A>
void record_method_contract(VM& vm, std::uint32_t id,
                            std::string_view method_name, Attrs attrs) {
  VM::ContractMethod m;
  m.owner = std::string(vm.extern_type_name(id));
  m.name = std::string(method_name);
  m.params = {Label<std::decay_t<A>>::of(vm)...};
  auto [ret, err] = ret_label<R>(vm);
  m.returns = std::move(ret);
  m.error = std::move(err);
  m.may_fail = is_result_v<std::decay_t<R>>;
  m.invalidates_borrows = attrs.invalidates_borrows;
  vm.record_contract_method(std::move(m));
}

template <class T, auto M, class R, class... A>
void method_register(VM& vm, std::string_view tmp, std::string_view method_name,
                     Attrs attrs, R (T::*)(A...)) {
  Extern(vm, tmp,
         +[](Borrowed<T> self, A... a) -> R { return (self.p->*M)(a...); },
         attrs);
  vm.pop_contract();  // 临时全局名不进契约清单
  Value k;
  vm.set_str(&k, tmp);
  const Value* f = vm.gc_.t_get(vm.globals, k);
  if (f == nullptr) {
    std::fprintf(stderr, "lua.ffi: 成员函数注册失败（临时全局丢失）\n");
    std::abort();
  }
  Value fn = *f;  // 拷贝：下面的 t_set 可能触发扩容/GC
  const std::uint32_t id =
      vm.extern_type_id(std::type_index(typeid(Borrowed<T>)));
  vm.add_extern_method(id, method_name, fn);
  record_method_contract<R, A...>(vm, id, method_name, attrs);
  Value nilv;
  set_nil(&nilv);
  vm.gc_.t_set(vm.globals, k, nilv);
}
template <class T, auto M, class R, class... A>
void method_register(VM& vm, std::string_view tmp, std::string_view method_name,
                     Attrs attrs, R (T::*)(A...) const) {
  Extern(vm, tmp,
         +[](Borrowed<T> self, A... a) -> R { return (self.p->*M)(a...); },
         attrs);
  vm.pop_contract();  // 临时全局名不进契约清单
  Value k;
  vm.set_str(&k, tmp);
  const Value* f = vm.gc_.t_get(vm.globals, k);
  if (f == nullptr) {
    std::fprintf(stderr, "lua.ffi: 成员函数注册失败（临时全局丢失）\n");
    std::abort();
  }
  Value fn = *f;
  const std::uint32_t id =
      vm.extern_type_id(std::type_index(typeid(Borrowed<T>)));
  vm.add_extern_method(id, method_name, fn);
  record_method_contract<R, A...>(vm, id, method_name, attrs);
  Value nilv;
  set_nil(&nilv);
  vm.gc_.t_set(vm.globals, k, nilv);
}
template <class T, auto M, class R, class... A>
void method_register(VM& vm, std::string_view tmp, std::string_view method_name,
                     Attrs attrs, R (T::*)(A...) noexcept) {
  method_register<T, M>(vm, tmp, method_name, attrs,
                        static_cast<R (T::*)(A...)>(M));
}
template <class T, auto M, class R, class... A>
void method_register(VM& vm, std::string_view tmp, std::string_view method_name,
                     Attrs attrs, R (T::*)(A...) const noexcept) {
  method_register<T, M>(vm, tmp, method_name, attrs,
                        static_cast<R (T::*)(A...) const>(M));
}

}  // namespace detail

/// 把一个 C++ 成员函数登记成 Lua 方法。`T` 必须已经 `Borrowable<T>`。
///
/// 用法：`ffi::Method<&Widget::inc>(vm, "Widget", "inc");`
/// Lua：`w:inc()`。重载成员函数需要显式 `static_cast` 选一个签名。
template <auto M>
void Method(state::VM& vm, std::string_view type_name,
            std::string_view method_name, Attrs attrs = {}) {
  using T = typename detail::MemberClass<decltype(M)>::type;
  const std::uint32_t id = vm.extern_type_id(std::type_index(typeid(Borrowed<T>)));
  if (id == 0) {
    std::fprintf(stderr,
                 "lua.ffi: Method 的宿主类型 '%.*s' 未注册（先 Borrowable<T>）\n",
                 static_cast<int>(type_name.size()), type_name.data());
    std::abort();
  }
  static std::uint64_t seq = 0;
  std::string tmp = "__method_" + std::to_string(seq++);
  detail::method_register<T, M>(vm, tmp, method_name, attrs, M);
}

/// 给 VM 拥有的对象登记 `o:close()`：确定性释放 + 幂等。
/// `<close>` / `__gc` 走同一个控制块，重复调用 no-op。
template <class T>
void Close(state::VM& vm, std::string_view type_name,
           std::string_view method_name = "close") {
  const std::uint32_t id =
      vm.extern_type_id(std::type_index(typeid(Borrowed<T>)));
  if (id == 0) {
    std::fprintf(stderr,
                 "lua.ffi: Close 的宿主类型 '%.*s' 未注册（先 OwnedType<T>）\n",
                 static_cast<int>(type_name.size()), type_name.data());
    std::abort();
  }
  static std::uint64_t seq = 0;
  std::string tmp = "__close_" + std::to_string(seq++);
  if (vm.extern_type_shared(id)) {
    Extern(vm, tmp,
           +[](SharedRef<T> o) { detail::close_shared(o.ctrl); });
  } else {
    Extern(vm, tmp,
           +[](detail::OwnedRef<T> o) { detail::close_owned(o.ctrl); });
  }
  vm.pop_contract();  // 临时全局名不进口契约清单
  Value k;
  vm.set_str(&k, tmp);
  const Value* f = vm.gc_.t_get(vm.globals, k);
  if (f == nullptr) {
    std::fprintf(stderr, "lua.ffi: close 方法注册失败（临时全局丢失）\n");
    std::abort();
  }
  Value fn = *f;
  vm.add_extern_method(id, method_name, fn);
  state::VM::ContractMethod cm;
  cm.owner = std::string(vm.extern_type_name(id));
  cm.name = std::string(method_name);
  vm.record_contract_method(std::move(cm));
  Value nilv;
  set_nil(&nilv);
  vm.gc_.t_set(vm.globals, k, nilv);
}

}  // namespace lua::ffi

module;
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

export module lua.core;

// 宪法 1：一切数据索引 0-based。新类型在类型系统层面焊死这一点。
export namespace lua {

inline constexpr int version_major = 5;
inline constexpr int version_minor = 5;
inline constexpr const char* dialect = "cpp-0.1 (0-based dialect)";

namespace detail {
template <class D>
class IndexBase {
 public:
  constexpr explicit IndexBase(std::ptrdiff_t v = 0) : i_(v) {}
  constexpr std::ptrdiff_t raw() const { return i_; }
  static constexpr std::ptrdiff_t base() { return 0; }  // 方言宪法
  constexpr D operator+(std::ptrdiff_t d) const { return D{i_ + d}; }
  constexpr std::ptrdiff_t operator-(D o) const { return i_ - o.raw(); }
  constexpr D& operator++() {
    ++i_;
    return *static_cast<D*>(this);
  }
  // 成员 <=> 取派生类值参时，clang 22 不会为 == 合成可用的重写候选
  // （M0 构建实测：显式 == 与重写候选二义；只留成员 <=> 则 == 无候选）。
  // 正解：friend 非成员，按值收 D，经 ADL 查找，== 与 <=> 各写一份。
  friend constexpr bool operator==(D a, D b) { return a.i_ == b.i_; }
  friend constexpr std::strong_ordering operator<=>(D a, D b) {
    return a.i_ <=> b.i_;
  }

 protected:
  std::ptrdiff_t i_;
};
}  // namespace detail

/// 表序列下标 / 字符串字节位置 / C 栈槽：统一 0-based，无偏置修正。
class ArrayIndex : public detail::IndexBase<ArrayIndex> {
 public:
  using IndexBase::IndexBase;
};
class SlotIndex : public detail::IndexBase<SlotIndex> {
 public:
  using IndexBase::IndexBase;
};

template <class T>
concept ZeroBasedIndex = requires(T x, std::ptrdiff_t d) {
  { x.raw() } -> std::same_as<std::ptrdiff_t>;
  { T::base() } -> std::same_as<std::ptrdiff_t>;
  { x + d } -> std::same_as<T>;
  requires T::base() == 0;  // 任何非零基的索引类型都过不了编译
} && std::totally_ordered<T>;

static_assert(ZeroBasedIndex<ArrayIndex>);
static_assert(ZeroBasedIndex<SlotIndex>);

// ---------- 类型标签：忠实 lobject.h 的位布局 ----------
// bits 0-3 类型 / bits 4-5 variant / bit 6 collectable。
struct GCObject;  // 前向声明；完整定义见下（lobject.h CommonHeader）

namespace tt {
enum Base : std::uint8_t {  // lua.h
  TNIL = 0, TBOOLEAN = 1, TLIGHTUSERDATA = 2, TNUMBER = 3, TSTRING = 4,
  TTABLE = 5, TFUNCTION = 6, TUSERDATA = 7, TTHREAD = 8,
};
inline constexpr std::uint8_t ISCOLLECTABLE = 1 << 6;
constexpr std::uint8_t variant(std::uint8_t t, std::uint8_t v) {
  return static_cast<std::uint8_t>(t | (v << 4));
}
constexpr std::uint8_t ctb(std::uint8_t t) {  // mark a tag collectable
  return static_cast<std::uint8_t>(t | ISCOLLECTABLE);
}
constexpr std::uint8_t novariant(std::uint8_t t) { return t & 0x0F; }
constexpr std::uint8_t withvariant(std::uint8_t t) { return t & 0x3F; }

// 内部类型（lobject.h:22-23）：上值与 proto 不是值，但同样是可回收对象，
// 需要各自的 tt 让收集器分发（lgc.c getgclist/reallymarkobject 都按它 switch）。
inline constexpr std::uint8_t TUPVAL = 9;   // LUA_NUMTYPES
inline constexpr std::uint8_t TPROTO = 10;  // LUA_NUMTYPES + 1
// 对象头 tt（不含 collectable 位）
inline constexpr std::uint8_t VSHRSTR = variant(TSTRING, 0);
inline constexpr std::uint8_t VLNGSTR = variant(TSTRING, 1);
inline constexpr std::uint8_t VTABLE = variant(TTABLE, 0);
inline constexpr std::uint8_t VUSERDATA = variant(TUSERDATA, 0);
inline constexpr std::uint8_t VTHREAD = variant(TTHREAD, 0);
inline constexpr std::uint8_t VUPVAL = variant(TUPVAL, 0);
inline constexpr std::uint8_t VPROTO = variant(TPROTO, 0);
// 函数三变体（lobject.h:641-643）：轻 C 函数不建对象，但它的 tt 要占位
inline constexpr std::uint8_t VLCL = variant(TFUNCTION, 0);
inline constexpr std::uint8_t VLCF = variant(TFUNCTION, 1);
inline constexpr std::uint8_t VCCL = variant(TFUNCTION, 2);
// 值 tt
inline constexpr std::uint8_t VNIL = variant(TNIL, 0);
inline constexpr std::uint8_t VEMPTY = variant(TNIL, 1);  // 哈希空槽（lobject.h:186）
inline constexpr std::uint8_t TDEADKEY = 11;  // LUA_NUMTYPES+2：被清除的弱键
// 带类型身份的外部值（ADR-0015 决策 2）：payload 里放值，`Value::type_id` 指
// 向 VM 注册表里的名字。**不可回收**（不带 collectable 位），GC 不标记不扫描。
inline constexpr std::uint8_t TEXTERN = 12;  // LUA_NUMTYPES+3
// 变体区分"标量"与"聚合体"：**gc 认得 tt 常量但认不得 VM 的注册表**（依赖方向
// core←obj←gc←state），而"聚合体不能当表键"这条判据住在 gc，所以类别必须编码
// 进 tag 本身，不能只放在注册表里（ADR-0015 决策 2）。
inline constexpr std::uint8_t VEXTERN = variant(TEXTERN, 0);       ///< 强类型标量
inline constexpr std::uint8_t VEXTERN_AGG = variant(TEXTERN, 1);   ///< ≤16B 平凡聚合
/// 借用句柄（ADR-0015 决策 4）：payload.raw[0] = 裸指针，payload.raw[1] =
/// 创建时的**epoch**。类别必须编进 tag：gc 要在拿不到 VM 注册表的情况下
/// 拒绝它当表键，ffi 要在那里做 epoch 检查。
inline constexpr std::uint8_t VEXTERN_BORROW = variant(TEXTERN, 2);
/// VM 拥有的 **boxed 值**（>16B 的平凡外部类型，如 `glm::mat4`）。
/// payload 指向一个 `Udata`，字节在 UData 的 payload 里；**带 collectable 位**，
/// 所以 GC 会沿这个 Value 标记 UData。生命周期归 GC，不归宿主——这正是
/// `Borrowed<T>` 不能表达"计算结果"的原因（宿主临时值一返回就析构）。
///
/// **不可变**：Lua 的 `=` 不能挂深拷贝，共享同一个 box 是安全的唯一前提。
/// 字段写入因此必须拒绝；要改就返回一个新值。
inline constexpr std::uint8_t VEXTERN_BOX = ctb(variant(TEXTERN, 3));
/// VM **拥有的对象句柄**（`ffi::Owned<T>` / `close` 档）：payload 指向一个
/// UData 控制块（指针 + destroy + closed）。生命周期归 GC；`close()` 确定性
/// 销毁，`__gc` 兜底；控制块 idempotent。
///
/// 与 `VEXTERN_BOX` 的区别：BOX 是不可变值（`a = b` 共享是值语义的全部）；
/// OWNED 是可变的宿主对象，字段可写，`close` 之后所有别名一起失效。
/// OWNED/SHARED 用**独立 base type**，不挤 TEXTERN 的 2-bit variant（bits 4-5
/// 只有 0..3；`variant(TEXTERN,4)` 会溢出到 collectable 位，`ctb` 变成空操作，
/// 负对照也就变成等价变异）。base 值是 13/14，`novariant` 各自返回它们；
/// 所有"外部值"的 novariant 分支都要一起列上。
inline constexpr std::uint8_t TEXTERN_OWNED = 13;
inline constexpr std::uint8_t TEXTERN_SHARED = 14;
inline constexpr std::uint8_t VEXTERN_OWNED = ctb(variant(TEXTERN_OWNED, 0));
/// **C++/Lua 共主**的共享对象句柄（`ffi::SharedType<T>` / `ffi::Shared<T>`）：
/// payload 指向 UData 里的 `{shared_ptr<void>, p, closed}`。C++ 与 Lua 各持
/// 一份 shared_ptr；Lua 的 close/`__gc` 释放自己那份，C++ 还持有则对象继续活。
inline constexpr std::uint8_t VEXTERN_SHARED = ctb(variant(TEXTERN_SHARED, 0));
inline constexpr std::uint8_t VFALSE = variant(TBOOLEAN, 0);
inline constexpr std::uint8_t VTRUE = variant(TBOOLEAN, 1);
inline constexpr std::uint8_t VNUMINT = variant(TNUMBER, 0);
inline constexpr std::uint8_t VNUMFLT = variant(TNUMBER, 1);
}  // namespace tt

/// 所有可回收对象的公共头（lobject.h CommonHeader）。
/// 布局即 ABI：JIT 与 GC 都按此硬编码偏移（PLAN §7.2）。
struct GCObject {
  GCObject* next;
  std::uint8_t tt;      // 对象类型标签（不含 collectable 位）
  std::uint8_t marked;  // 颜色 + 分代年龄，见 color
};
static_assert(sizeof(GCObject) == 16, "GCObject 头即 ABI");  // 8+1+1+pad

// ---------- 颜色位：忠实 lgc.h 的 marked 字段布局 ----------
namespace color {
inline constexpr std::uint8_t WHITE0 = 1 << 3;
inline constexpr std::uint8_t WHITE1 = 1 << 4;
inline constexpr std::uint8_t BLACK = 1 << 5;
inline constexpr std::uint8_t FINALIZED = 1 << 6;
inline constexpr std::uint8_t WHITEBITS = WHITE0 | WHITE1;
inline constexpr std::uint8_t MASKCOLORS = BLACK | WHITEBITS;
// 分代年龄占 bits 0-2（M1 后续增量启用）
inline constexpr std::uint8_t AGEBITS = 7;
}  // namespace color

/// 值模型（ADR-0008，游戏脚本的硬需求）：16B payload 内联存放
/// float2/3/4、quaternion、颜色、引擎句柄、指针、GCObject*——
/// 跨界零拷贝、零装箱、零分配。>16B 结构体走引擎 arena + 借用句柄。
/// 代价（栈流量 ×2）与回滚条款见 ADR-0008 / 风险登记册。
struct alignas(16) Value {
  union Payload {
    GCObject* gc;
    void* p;
    std::int64_t i;
    double n;
    /// 16B 命名视图，**不是向量算术的机制**：全仓库零使用点 —— 聚合体按值
    /// 进出走的是 `raw[]` + memcpy（`ffi::Aggregate<T>`，M7 第三刀 `688f541`）。
    /// 这个成员的作用是让 union 恰好 16B、并把"为什么 16B"写在类型里。
    /// 16B payload 真正承重的是 `Borrowed<T>`（ptr + epoch，见 ADR-0008 订正）。
    /// 删它**不会**让 `Value` 变小（`raw[2]` 本来就是 16B）。
    float f4[4];
    std::uint64_t raw[2];
    constexpr Payload() : raw{0, 0} {}
  } payload;
  std::uint8_t tt = tt::VNIL;
  /// 只有 `tt == TEXTERN` 时有意义：VM 注册表里的类型 id（从 1 起，0 = 无）。
  /// 位置落在 `tt` 之后的 padding 里 —— `sizeof(Value)` 仍是 32，ABI 不变。
  std::uint32_t type_id = 0;

  bool is_collectable() const { return tt & tt::ISCOLLECTABLE; }
  GCObject* gc() const { return payload.gc; }
};
static_assert(sizeof(Value) == 32, "Value 尺寸即 ABI（JIT 接缝 + 内联结构体）");
static_assert(offsetof(Value, type_id) == 20,
              "type_id 必须落在 tt 之后的 padding 里；挪了它 Value 就长到 32 以外");
static_assert(std::is_trivially_copyable_v<Value>);

// ---------- 值的 set / 检查（lobject.h 宏的 inline 版）----------
inline void set_nil(Value* o) { o->tt = tt::VNIL; }
inline void set_bool(Value* o, bool b) {
  o->tt = b ? tt::VTRUE : tt::VFALSE;
}
inline void set_int(Value* o, std::int64_t v) {
  o->payload.i = v;
  o->tt = tt::VNUMINT;
}
inline void set_flt(Value* o, double v) {
  o->payload.n = v;
  o->tt = tt::VNUMFLT;
}
/// 存可回收对象：值 tt = ctb(对象 tt)，与对象头一致（righttt 不变式）。
inline void set_gc(Value* o, GCObject* x) {
  o->payload.gc = x;
  o->tt = tt::ctb(x->tt);
}
/// 借用句柄：指针 + 创建时的 epoch。**epoch 不是可选的装饰**——C++ 用类型系统
/// 禁止把借用存下来，Lua 没有类型系统，`cached = world.transform(e)` 一行就存了，
/// 下一次宿主调用就是悬垂。有了 epoch，它变成"解引用时报错"而不是"读垃圾"。
inline void set_extern_borrow(Value* o, std::uint32_t type_id, void* p,
                              std::uint32_t epoch) {
  o->payload.raw[0] = reinterpret_cast<std::uintptr_t>(p);
  o->payload.raw[1] = epoch;
  o->tt = tt::VEXTERN_BORROW;
  o->type_id = type_id;
}

/// 外部值（ADR-0015）：值放 payload，类型身份放 type_id。标量按 `payload.i` 存。
inline void set_extern(Value* o, std::uint32_t type_id, std::int64_t bits) {
  o->payload.i = bits;
  o->tt = tt::VEXTERN;
  o->type_id = type_id;
}
/// 聚合体（≤16B）整块内联进 payload。**必须先把 16 字节清零**再拷：结构体尾部
/// 的 padding 字节是未初始化的，而相等判据比的是整个 payload——不清零就会
/// "两个字段完全相同的值不相等"，且随栈上残留而抖动。
inline void set_extern_agg(Value* o, std::uint32_t type_id, const void* data,
                           std::size_t n) {
  o->payload.raw[0] = 0;
  o->payload.raw[1] = 0;
  std::memcpy(o->payload.raw, data, n);
  o->tt = tt::VEXTERN_AGG;
  o->type_id = type_id;
}

/// boxed 值（>16B 平凡外部类型）：payload 指向一个 UData，UData 的 payload
/// 里是 `sizeof(T)` 个字节。**带 collectable 位**，GC 沿 Value 标记 UData。
/// **不在这里分配**：调用方先 `new_udata`、填字节，再立刻写进一个已生根的槽。
inline void set_extern_box(Value* o, std::uint32_t type_id, GCObject* box) {
  o->payload.gc = box;
  o->tt = tt::VEXTERN_BOX;
  o->type_id = type_id;
}

/// 拥有的对象句柄：payload 指向 UData 控制块（见 `VEXTERN_OWNED`）。
inline void set_extern_owned(Value* o, std::uint32_t type_id,
                             GCObject* ctrl) {
  o->payload.gc = ctrl;
  o->tt = tt::VEXTERN_OWNED;
  o->type_id = type_id;
}

/// 共享对象句柄：payload 指向 UData 里的控制块（shared_ptr + p + closed）。
inline void set_extern_shared(Value* o, std::uint32_t type_id,
                              GCObject* ctrl) {
  o->payload.gc = ctrl;
  o->tt = tt::VEXTERN_SHARED;
  o->type_id = type_id;
}

/// 外部值的相等与哈希：**只有这一份实现**（gc 的表键与 vm 的 `==` 共用）。
/// 两处各写一遍迟早漂移，而漂移的后果是"能当键但 `==` 说不相等"。
inline bool extern_equal(const Value& a, const Value& b) {
  if (a.type_id != b.type_id) return false;
  if (a.tt == tt::VEXTERN_BORROW)
    return a.payload.raw[0] == b.payload.raw[0];  // 身份 = 地址（同帧内）
  if (a.tt == tt::VEXTERN_AGG)
    return a.payload.raw[0] == b.payload.raw[0] &&
           a.payload.raw[1] == b.payload.raw[1];
  // boxed 值是不可变对象：`a = b` 共享同一个 box，所以按身份比就等价于
  // "同一个值"。两个分别算出来的相同矩阵是**两个值**（`equals` 比内容）。
  if (a.tt == tt::VEXTERN_BOX || a.tt == tt::VEXTERN_OWNED ||
      a.tt == tt::VEXTERN_SHARED)
    return a.payload.raw[0] == b.payload.raw[0];
  return a.payload.i == b.payload.i;
}
inline std::uint64_t extern_hash(const Value& k) {
  if (k.tt == tt::VEXTERN_BORROW)
    return k.payload.raw[0] >> 4;  // 与 hashpointer 同形（低位对齐比特丢掉）
  if (k.tt == tt::VEXTERN_AGG)
    return (k.payload.raw[0] * 0x9E3779B97F4A7C15ull) ^
           ((k.payload.raw[1] + 0x9E3779B97F4A7C15ull) << 1);
  if (k.tt == tt::VEXTERN_BOX || k.tt == tt::VEXTERN_OWNED ||
      k.tt == tt::VEXTERN_SHARED)
    return k.payload.raw[0] >> 4;  // 身份 = UData 地址
  return static_cast<std::uint64_t>(k.payload.i) * 0x9E3779B97F4A7C15ull;
}

/// setuivalue（lobject.h）：轻 userdata **不带 collectable 位**（它是裸指针，
/// 收集器不认识它）。`debug.upvalueid` 是本仓第一个造它的地方——之前没有任何
/// 语言级 API 会产出轻 userdata，所以这条 setter 一直没建。
inline void set_lightuserdata(Value* o, void* p) {
  o->payload.p = p;
  o->tt = tt::variant(tt::TLIGHTUSERDATA, 0);
}
inline GCObject* gc_value(const Value* o) { return o->payload.gc; }
inline GCObject* gc_value_n(const Value* o) {  // gcvalueN：非回收物返回 null
  return o->is_collectable() ? o->payload.gc : nullptr;
}
inline bool is_nil(const Value* o) { return o->tt == tt::VNIL; }
/// tagisempty：VNIL 与 VEMPTY 都算空（lobject.h:204）
inline bool is_empty(const Value* o) { return tt::novariant(o->tt) == tt::TNIL; }
inline void set_empty(Value* o) { o->tt = tt::VEMPTY; }
inline bool is_table(const Value* o) {
  return o->tt == tt::ctb(tt::VTABLE);
}
inline bool is_string(const Value* o) {
  return tt::novariant(o->tt) == tt::TSTRING;
}
inline bool is_number(const Value* o) {
  return tt::novariant(o->tt) == tt::TNUMBER;
}
inline bool is_integer(const Value* o) { return o->tt == tt::VNUMINT; }
inline bool is_float(const Value* o) { return o->tt == tt::VNUMFLT; }
/// l_isfalse：nil 或 false
inline bool is_false(const Value* o) {
  return o->tt == tt::VNIL || o->tt == tt::VFALSE;
}
/// tointegerns（lvm.h，LUA_FLOORN2I=F2Ieq）：整数或整值浮点，无串强转
inline bool to_integer_ns(const Value* o, std::int64_t* p) {
  if (o->tt == tt::VNUMINT) {
    *p = o->payload.i;
    return true;
  }
  if (o->tt == tt::VNUMFLT) {
    const double n = o->payload.n;
    const double f = __builtin_floor(n);
    // lua_numbertointeger（llimits.h）：先判界再转，避免越界 cast UB。
    // 界 = [-2^63, 2^63)（-9223372036854775808.0 精确，上界 2^63 开区间）。
    if (n == f && n >= -9223372036854775808.0 && n < 9223372036854775808.0) {
      *p = static_cast<std::int64_t>(n);
      return true;
    }
  }
  return false;
}
/// tonumberns（lvm.h）：数（含 int→float），无串强转
inline bool to_number_ns(const Value* o, double* p) {
  if (o->tt == tt::VNUMFLT) {
    *p = o->payload.n;
    return true;
  }
  if (o->tt == tt::VNUMINT) {
    *p = static_cast<double>(o->payload.i);
    return true;
  }
  return false;
}

}  // namespace lua

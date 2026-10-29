module;
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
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

enum class Type : std::uint8_t {
  Nil, Boolean, Int, Float, Float4,  // Float4：非装箱数学类型（ADR-0008）
  String, Table, Function, UserData, Thread, LightUserData,
  Dead,  // 对齐 lobject.h，M1 补全
};

/// 值模型（ADR-0008，游戏脚本的硬需求）：16B payload 内联存放
/// float2/3/4、quaternion、颜色、引擎句柄、指针、GCObject*——
/// 跨界零拷贝、零装箱、零分配。>16B 结构体走引擎 arena + 借用句柄。
/// 代价（栈流量 ×2）与回滚条款见 ADR-0008 / 风险登记册。
struct alignas(16) Value {
  std::uint64_t payload[2] = {};
  Type tag = Type::Nil;
};
static_assert(sizeof(Value) == 32, "Value 尺寸即 ABI（JIT 接缝 + 内联结构体）");
static_assert(std::is_trivially_copyable_v<Value>);

}  // namespace lua

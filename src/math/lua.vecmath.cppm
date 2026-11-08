// lua.vecmath —— 向量数学的**显式函数**接口（ADR-0008 的收益侧）。
//
// ## 设计取舍（用户 2026-11-04 定的）
//
// **不重载运算符，一律显式函数**：`vec3.add(a, b)` 而不是 `a + b`。
// 两条理由：
//   1. 运算符要走元方法路径（查元表 → 分发 → 调用），显式函数是一次直接调用；
//   2. 运算符会**掩盖"这一步在跨界"**，对写游戏脚本的人的性能直觉有害。
//
// ## 值语义
//
// `glm::vec3` 是 12 字节、standard-layout、trivially copyable ⇒ 走 `VEXTERN_AGG`，
// **零分配、按值进出**（ADR-0008 决策 1）。于是 `a = b` 是**副本**——与表向量
// （`{x=,y=,z=}`，引用语义）相反。这是这条路的第一个卖点，也是第一个脚枪：
// 从表向量迁过来的代码里，`local v = a; v.x = 1` 不再改到 `a`。
//
// ## ★ mat4 这一片**故意不提供**
//
// `glm::mat4` 是 64 字节，塞不进 16B payload ⇒ 只能走 `Borrowed<T>`（引用语义）。
// 同一个库里混着"向量按值、矩阵按引用"，`a = b` 有两种含义。这个规矩要先定，
// 不是顺手能定的（ADR-0008 的订正里登记着）。`vec4`(16B)/`quat`(16B) 能进，
// 但它们等这条规矩定了一起上。
//
// ## 依赖：glm（本项目**第一个第三方依赖**，header-only）
//
// 加它不是"少写几行"，是把 vec3 的语义与公制定死。但**它不许进热路径的循环体**：
// 循环要在 Lua 里（PLAN §6 的"1+N 不是 2N"）—— 写成 `add_many(dst, a[], b[], n)`
// 之后量到的就是 glm，不是本项目的 VM。
module;
#include <glm/glm.hpp>
#include <glm/geometric.hpp>
#include <cstdint>
#include <string>
#include <string_view>

export module lua.vecmath;

import lua.core;
import lua.gc;
import lua.obj;
import lua.state;
import lua.ffi;

export namespace lua::vecmath {

// ---------- vec3：全部按值进出（12 字节，一次 movaps 都装得下） ----------
inline glm::vec3 make(double x, double y, double z) {
  return glm::vec3(static_cast<float>(x), static_cast<float>(y),
                   static_cast<float>(z));
}
inline glm::vec3 add(glm::vec3 a, glm::vec3 b) { return a + b; }
inline glm::vec3 sub(glm::vec3 a, glm::vec3 b) { return a - b; }
inline glm::vec3 mul(glm::vec3 a, double k) {
  return a * static_cast<float>(k);
}
inline double dot(glm::vec3 a, glm::vec3 b) { return glm::dot(a, b); }
inline glm::vec3 cross(glm::vec3 a, glm::vec3 b) { return glm::cross(a, b); }
inline double length(glm::vec3 v) { return glm::length(v); }
inline glm::vec3 normalize(glm::vec3 v) { return glm::normalize(v); }
inline glm::vec3 lerp(glm::vec3 a, glm::vec3 b, double t) {
  return glm::mix(a, b, static_cast<float>(t));
}
inline glm::vec3 vmin(glm::vec3 a, glm::vec3 b) { return glm::min(a, b); }
inline glm::vec3 vmax(glm::vec3 a, glm::vec3 b) { return glm::max(a, b); }
inline double dist(glm::vec3 a, glm::vec3 b) { return glm::distance(a, b); }
/// `a + b*k` —— 融合乘加。**为什么它比 `add(a, mul(b,k))` 重要得多**：
/// 实测量出来一次 FFI 调用约 24ns，而一次内联的浮点运算约 3ns，
/// 所以"少一次跨界"比"少几次浮点运算"值钱得多（PLAN §0.2 的实测）。
inline glm::vec3 madd(glm::vec3 a, glm::vec3 b, double k) {
  return a + b * static_cast<float>(k);
}

// ---------- vec4：和 vec3 一样是值（16B inline，`=` 是拷贝） ----------
inline glm::vec4 vec4_make(double x, double y, double z, double w) {
  return glm::vec4(static_cast<float>(x), static_cast<float>(y),
                   static_cast<float>(z), static_cast<float>(w));
}
inline glm::vec4 vec4_add(glm::vec4 a, glm::vec4 b) { return a + b; }
inline glm::vec4 vec4_sub(glm::vec4 a, glm::vec4 b) { return a - b; }
inline glm::vec4 vec4_mul(glm::vec4 a, double k) {
  return a * static_cast<float>(k);
}
inline double vec4_dot(glm::vec4 a, glm::vec4 b) { return glm::dot(a, b); }
inline double vec4_length(glm::vec4 v) { return glm::length(v); }
inline glm::vec4 vec4_normalize(glm::vec4 v) { return glm::normalize(v); }
inline bool vec4_equals(glm::vec4 a, glm::vec4 b) { return a == b; }

// ---------- mat4：>16B，走 boxed 值（VM/GC 拥有，`=` 共享不可变 box） ----------
//
// **不是 Borrowed**：`a * b` 的结果是宿主临时值，C++ 没有对象可以借。
// boxed 值由 GC 管生命周期，脚本可以存、可以跨宿主调用、可以再乘。
inline glm::mat4 mat4_identity() { return glm::mat4(1.0f); }
inline glm::mat4 mat4_from_cols(glm::vec4 c0, glm::vec4 c1, glm::vec4 c2,
                                glm::vec4 c3) {
  return glm::mat4(c0, c1, c2, c3);
}
inline glm::mat4 mat4_mul(glm::mat4 a, glm::mat4 b) { return a * b; }
inline glm::vec4 mat4_mul_vec(glm::mat4 m, glm::vec4 v) { return m * v; }
inline glm::mat4 mat4_transpose(glm::mat4 m) { return glm::transpose(m); }
inline glm::mat4 mat4_inverse(glm::mat4 m) { return glm::inverse(m); }
inline bool mat4_equals(glm::mat4 a, glm::mat4 b) { return a == b; }
/// 列主序：`m[col][row]`（与 glm 一致）。0-based 方言里 col/row 从 0 起。
inline double mat4_at(glm::mat4 m, std::int64_t col, std::int64_t row) {
  return static_cast<double>(m[static_cast<glm::length_t>(col)]
                              [static_cast<glm::length_t>(row)]);
}

namespace detail {

/// 把 `ffi::Extern` 注册进去的那个全局函数**搬进表**，再把全局摘干净。
///
/// `ffi::Extern` 只认 `vm.globals`（ADR-0015 决策 6：注册表挂 VM 实例上），
/// 没有"注册到指定表"的入口。这里走"先落全局（那一刻它就有根）→ 复制进表
/// → 把全局删掉"这条路：**中间任何一步都不会出现无根的值**。
inline void move_from_globals(state::VM& vm, obj::Table* lib,
                              std::string_view lua_name, std::string_view tmp) {
  Value k;
  vm.set_str(&k, tmp);
  const Value* f = vm.gc_.t_get(vm.globals, k);
  if (f == nullptr) return;  // 注册失败在上面已经报过，这里不制造第二个错误
  Value lk;
  vm.set_str(&lk, lua_name);
  vm.gc_.t_set(lib, lk, *f);
  Value nilv;
  set_nil(&nilv);
  vm.gc_.t_set(vm.globals, k, nilv);  // 不往全局命名空间里留东西
}

template <class R, class... A>
inline void reg_ns(state::VM& vm, obj::Table* lib, std::string_view ns,
                   std::string_view name, R (*fn)(A...)) {
  std::string tmp;
  tmp.reserve(ns.size() + 1 + name.size());
  tmp += ns;
  tmp += '.';
  tmp += name;
  ffi::Extern(vm, std::string_view(tmp), fn);
  move_from_globals(vm, lib, name, tmp);
}

template <class R, class... A>
inline void reg(state::VM& vm, obj::Table* lib, std::string_view name,
                R (*fn)(A...)) {
  reg_ns(vm, lib, "vec3", name, fn);
}

/// 建一个名字空间表并挂进全局。**GC 顺序**：`new_table` 后立刻上锚，
/// 中间任何一步（intern、t_set 建哈希）都可能分配。
inline obj::Table* make_lib(state::VM& vm, std::string_view name,
                            std::uint32_t hint) {
  obj::Table* lib = vm.gc_.new_table(0, hint);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  Value k, v;
  vm.set_str(&k, name);
  set_gc(&v, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, k, v);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
  return lib;
}

}  // namespace detail

inline void open_vec4(state::VM& vm) {
  // 16B、平凡 ⇒ 内联值，`=` 拷贝（与 vec3 同一档）。
  ffi::Aggregate<glm::vec4>(vm, "Vec4")
      .Field<&glm::vec4::x>()
      .Field<&glm::vec4::y>()
      .Field<&glm::vec4::z>()
      .Field<&glm::vec4::w>();

  obj::Table* lib = detail::make_lib(vm, "vec4", 10);
  detail::reg_ns(vm, lib, "vec4", "new", &vec4_make);
  detail::reg_ns(vm, lib, "vec4", "add", &vec4_add);
  detail::reg_ns(vm, lib, "vec4", "sub", &vec4_sub);
  detail::reg_ns(vm, lib, "vec4", "mul", &vec4_mul);
  detail::reg_ns(vm, lib, "vec4", "dot", &vec4_dot);
  detail::reg_ns(vm, lib, "vec4", "length", &vec4_length);
  detail::reg_ns(vm, lib, "vec4", "normalize", &vec4_normalize);
  detail::reg_ns(vm, lib, "vec4", "equals", &vec4_equals);
}

inline void open_mat4(state::VM& vm) {
  // 64B、平凡但放不进 16B payload ⇒ boxed 值，生命周期归 GC。
  ffi::Boxed<glm::mat4>(vm, "Mat4");

  obj::Table* lib = detail::make_lib(vm, "mat4", 10);
  detail::reg_ns(vm, lib, "mat4", "identity", &mat4_identity);
  detail::reg_ns(vm, lib, "mat4", "from_cols", &mat4_from_cols);
  detail::reg_ns(vm, lib, "mat4", "mul", &mat4_mul);
  detail::reg_ns(vm, lib, "mat4", "mul_vec", &mat4_mul_vec);
  detail::reg_ns(vm, lib, "mat4", "transpose", &mat4_transpose);
  detail::reg_ns(vm, lib, "mat4", "inverse", &mat4_inverse);
  detail::reg_ns(vm, lib, "mat4", "equals", &mat4_equals);
  detail::reg_ns(vm, lib, "mat4", "at", &mat4_at);
}

/// 在 `vm` 的全局表里装一个 `vec3` **名字空间表**（不是一堆全局函数）。
///
/// 为什么必须是一张表而不是 `vec3_add` 这种全局：本方言默认严格档，
/// 未声明的全局名是错误；而且往全局命名空间里塞十几个短名与"标准库"
/// 这个定位不相容。表只占一个全局名，进来之后再 `local v3 = vec3` 就行。
///
/// **GC 顺序照 `libs::open_string` 的范例**（AGENTS §4.3）：
/// `new_table` 之后立刻 `anchor_obj`，因为下面每一步（intern 名字、
/// `t_set` 建哈希）都可能分配。
inline void open(state::VM& vm) {
  // 1. 类型身份：`Vec3` 这个名字进注册表，字段表给 `.x/.y/.z`。
  //    12 字节、平凡可复制 ⇒ 按值进出、零分配（ADR-0008 决策 1）。
  ffi::Aggregate<glm::vec3>(vm, "Vec3")
      .Field<&glm::vec3::x>()
      .Field<&glm::vec3::y>()
      .Field<&glm::vec3::z>();

  // 2. 名字空间表。new_table 之后**立刻**上锚：下面每一步都可能分配。
  obj::Table* lib = vm.gc_.new_table(0, 14);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));

  detail::reg(vm, lib, "new", &make);
  detail::reg(vm, lib, "add", &add);
  detail::reg(vm, lib, "sub", &sub);
  detail::reg(vm, lib, "mul", &mul);
  detail::reg(vm, lib, "dot", &dot);
  detail::reg(vm, lib, "cross", &cross);
  detail::reg(vm, lib, "length", &length);
  detail::reg(vm, lib, "normalize", &normalize);
  detail::reg(vm, lib, "lerp", &lerp);
  detail::reg(vm, lib, "min", &vmin);
  detail::reg(vm, lib, "max", &vmax);
  detail::reg(vm, lib, "dist", &dist);
  detail::reg(vm, lib, "madd", &madd);

  // 3. 落进全局。**顺序**：先把 lib 存好（它才是根），再解锚。
  Value k, v;
  vm.set_str(&k, "vec3");
  set_gc(&v, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, k, v);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));

  open_vec4(vm);
  open_mat4(vm);
}

}  // namespace lua::vecmath

// lvm.c 的移植（M5a）：指令循环 + ldo.c 调用机制（precall/poscall/
// tailcall/execute）。
//
// 方言运行时差异（ADR-0001 落地，DIALECT.md 同步）：
//   * GETVARG（命名 vararg 索引 `...r`）：**0-based**——参考在 VM 里
//     硬编码 1-based（`func - nextra + n - 1`），方言 `r[0]` 即首个
//     额外实参（`func - nextra + n`）；
//   * 命名 vararg 表（VATAB）：数组部分 0-based（extras 落 [0,n)），
//     `t.n` 不变；
//   * 错误位置前缀行号 0-based（lua.state::pos_prefix）。
//
// 调用架构（spike S4/S5 形态）：execute 是单循环；Lua→Lua 调用压 CI
// 继续循环（原生栈 O(1) 递归）；C 函数经 run_c 同步执行，其再入
// VM::call 才用 C++ 递归（c_calls 限深）。Raise 只在循环边界转 pending
// 值；展开是显式状态机（M5a 无 __close → 逐层弹帧；到本循环入口帧
// 则重抛给 C 调用方——pcall 即 C 函数 try/catch）。
module;
#include <atomic>
#include <expected>
#include <optional>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <vector>

export module lua.vm;

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.ltm;
import lua.gc;
import lua.num;
import lua.proto;

export namespace lua::vm {

using state::CallInfo;
using state::CCont;
using state::CFn;
using state::Closure;
using state::Coroutine;
using state::CoStatus;
using state::kMaxCCalls;
using state::kMinStack;
using state::kMultRet;
using state::RProto;
using state::Thread;
using state::UpVal;
using state::VM;
using state::is_lclosure;
using state::is_cclosure;
using state::is_lcfunction;
using state::is_function;
using state::is_extern_value;
using state::cl_value;
using state::f_value;
using state::set_closure;
using proto::Instruction;

namespace P = proto;
namespace M = ltm;

// ---------- 字符串比较（l_strcmp，lvm.c:397；C locale strcoll==strcmp） ----------
// '\0' 分段比较：段内 strcmp；段等则越过 '\0' 续比剩余段。
inline int ts_strcmp(obj::TString* t1, obj::TString* t2) {
  std::string_view s1 = t1->view(), s2 = t2->view();
  for (;;) {
    const std::size_t zl1 = s1.find('\0') == std::string_view::npos
                                ? s1.size()
                                : s1.find('\0');
    const std::size_t zl2 = s2.find('\0') == std::string_view::npos
                                ? s2.size()
                                : s2.find('\0');
    const std::size_t n = std::min(zl1, zl2);
    if (const int seg = std::memcmp(s1.data(), s2.data(), n); seg != 0)
      return seg;
    if (zl1 != zl2) return zl1 < zl2 ? -1 : 1;  // 段互为前缀：短者小
    if (zl2 == s2.size()) return zl1 == s1.size() ? 0 : 1;  // s2 到头
    if (zl1 == s1.size()) return -1;                        // s1 到头
    s1 = s1.substr(zl1 + 1);                                // 越过 '\0'
    s2 = s2.substr(zl2 + 1);
  }
}

// ---------- 数值转换助手 ----------
enum F2Imode : int { kF2Ieq, kF2Ifloor, kF2Iceil };

inline bool flt_to_integer(double n, std::int64_t* p, int mode) {  // luaV_flttointeger
  const double f = std::floor(n);
  double fv = f;
  if (n != f) {
    if (mode == kF2Ieq) return false;
    if (mode == kF2Iceil) fv = f + 1;
  }
  if (!(fv >= -9223372036854775808.0 && fv < 9223372036854775808.0))
    return false;  // lua_numbertointeger 范围判
  *p = static_cast<std::int64_t>(fv);
  return true;
}
inline bool to_integer_mode(const Value* o, std::int64_t* p, int mode) {
  if (is_integer(o)) {
    *p = o->payload.i;
    return true;
  }
  if (is_float(o)) return flt_to_integer(o->payload.n, p, mode);
  return false;
}
/// tointeger（含串强转，lvm.h:62）：串先整体转数再按 mode 取整
inline bool str_to_num(VM& vm, const Value* o, Value& out) {
  (void)vm;
  if (is_number(o)) {
    out = *o;
    return true;
  }
  if (is_string(o)) {
    // **判据是"整串吃完"，不是"停在 NUL"**：参考 `luaO_str2num(s, result) ==
    // stlen + 1`（lvm.c:99），而那个 stlen 来自 `getlstr`（lobject.h:441），
    // 是 **Lua 串的全长**，不是 C 串长——所以等价于"尾指针必须等于 s + len"。
    // 写成 `*e == '\0'` 会把 "3\0" 当成合法数字（实测本侧 `"3\0" + 1` 得 4，
    // 参考报 "attempt to add a 'string' with a 'number'"）。
    const obj::TString* ts = obj::gco2ts(gc_value(o));
    const char* s = ts->data();
    const char* const end = s + ts->len();
    std::int64_t i = 0;
    double n = 0;
    if (const char* e = num::l_str2int(s, &i); e != nullptr && e == end) {
      set_int(&out, i);
      return true;
    }
    if (const char* e = num::l_str2d(s, &n); e != nullptr && e == end) {
      set_flt(&out, n);
      return true;
    }
  }
  return false;
}
inline bool to_integer_coerce(VM& vm, const Value* o, std::int64_t* p,
                              int mode) {
  Value v;
  if (is_string(o) && str_to_num(vm, o, v)) o = &v;
  return to_integer_mode(o, p, mode);
}
/// tonumber（含串强转，luaV_tonumber_）
inline bool to_number_coerce(const Value* o, double* p) {
  if (is_float(o)) {
    *p = o->payload.n;
    return true;
  }
  if (is_integer(o)) {
    *p = static_cast<double>(o->payload.i);
    return true;
  }
  if (is_string(o)) {
    // 整串吃完才算（同 str_to_num 的注释）：本函数对应 `luaV_tonumber_` →
    // `l_strton`（lvm.c:93-100），判据同样是 `luaO_str2num(...) == stlen + 1`
    const obj::TString* ts = obj::gco2ts(gc_value(o));
    const char* s = ts->data();
    const char* const end = s + ts->len();
    std::int64_t i = 0;
    double n = 0;
    if (const char* e = num::l_str2int(s, &i); e != nullptr && e == end) {
      *p = static_cast<double>(i);
      return true;
    }
    if (const char* e = num::l_str2d(s, &n); e != nullptr && e == end) {
      *p = n;
      return true;
    }
  }
  return false;
}

// ---------- 相等/比较（luaV_equalobj / lessthan / lessequal） ----------
inline bool equalobj(VM& vm, const Value* t1, const Value* t2, bool raw = false) {
  if (tt::novariant(t1->tt) != tt::novariant(t2->tt)) return false;
  if (t1->tt != t2->tt) {  // 同类型不同变体：int/float、短串/长串
    switch (tt::novariant(t1->tt)) {
      case tt::TNUMBER: {
        std::int64_t i = 0;
        const Value* pint = is_integer(t1) ? t1 : t2;
        const Value* pflt = is_integer(t1) ? t2 : t1;
        return flt_to_integer(pflt->payload.n, &i, kF2Ieq) &&
               pint->payload.i == i;
      }
      case tt::TSTRING:
        return obj::gco2ts(gc_value(t1))->view() ==
               obj::gco2ts(gc_value(t2))->view();
      default:
        return false;
    }
  }
  switch (t1->tt) {
    case tt::VNIL: case tt::VFALSE: case tt::VTRUE: return true;
    case tt::VNUMINT: return t1->payload.i == t2->payload.i;
    case tt::VNUMFLT: return t1->payload.n == t2->payload.n;
    case tt::ctb(tt::VSHRSTR):
      return gc_value(t1) == gc_value(t2) ||  // eqshrstr：interned 指针
             obj::gco2ts(gc_value(t1))->view() ==
                 obj::gco2ts(gc_value(t2))->view();
    case tt::ctb(tt::VLNGSTR):
      return obj::gco2ts(gc_value(t1))->view() ==
             obj::gco2ts(gc_value(t2))->view();
    case tt::VEXTERN:      // 外部值：payload + 类型身份（同 equalkey，同一实现）
    case tt::VEXTERN_AGG:
    case tt::VEXTERN_BOX:    // boxed 值：不可变对象，按身份（UData 地址）
    case tt::VEXTERN_OWNED:  // VM 拥有对象：同一个控制块 = 同一个对象
    case tt::VEXTERN_SHARED: // 共主对象：同一个控制块 = 同一个对象
      return extern_equal(*t1, *t2);
    case tt::ctb(tt::VTABLE): {
      if (gc_value(t1) == gc_value(t2)) return true;
      if (raw) return false;
      const Value* tm = M::gettm(vm, obj::gco2t(gc_value(t1))->metatable, M::TmEq);
      if (tm == nullptr)
        tm = M::gettm(vm, obj::gco2t(gc_value(t2))->metatable, M::TmEq);
      if (tm == nullptr) return false;
      // 同 callorder_tm：结果槽必须在**帧顶之上**。取早了一步，元方法交回的
      // 布尔就会写进调用者的活槽（events.lua:244 的 `assert(a == a ...)`：
      // `assert` 槽被上一句的 `__eq` 返回值盖掉）。
      M::raise_top(vm);
      const int res = vm.top();
      const std::uint8_t tag = M::call_tmres(vm, tm, t1, t2, res);
      // 同 callorder_tm：**nil 也是假**（l_isfalse）。参考 luaV_equalobj 用
      // `!l_isfalse(s2v(res))`；只判 VFALSE 会让 `__eq` 返回 nil 变成"相等"。
      const bool r = !is_false(&vm.s(res));
      (void)tag;
      vm.top() = res;
      return r;
    }
    default:  // 函数（轻 C/闭包）/线程/上值/userdata：指针同一
      return gc_value(t1) == gc_value(t2);
  }
}
inline bool rawequalobj(const Value* t1, const Value* t2) {
  // luaV_rawequalobj：无元方法路径（EQK 用）
  if (tt::novariant(t1->tt) != tt::novariant(t2->tt)) return false;
  if (t1->tt != t2->tt) {
    switch (tt::novariant(t1->tt)) {
      case tt::TNUMBER: {
        std::int64_t i = 0;
        const Value* pint = is_integer(t1) ? t1 : t2;
        const Value* pflt = is_integer(t1) ? t2 : t1;
        return flt_to_integer(pflt->payload.n, &i, kF2Ieq) &&
               pint->payload.i == i;
      }
      case tt::TSTRING:
        return obj::gco2ts(gc_value(t1))->view() ==
               obj::gco2ts(gc_value(t2))->view();
      default:
        return false;
    }
  }
  switch (tt::novariant(t1->tt)) {
    case tt::TNIL: case tt::TBOOLEAN: return true;
    case tt::TNUMBER:
      return is_integer(t1) ? t1->payload.i == t2->payload.i
                            : t1->payload.n == t2->payload.n;
    case tt::TSTRING:
      return obj::gco2ts(gc_value(t1))->view() ==
             obj::gco2ts(gc_value(t2))->view();
    case tt::TEXTERN:
    case tt::TEXTERN_OWNED:
    case tt::TEXTERN_SHARED:
      return extern_equal(*t1, *t2);
    default:
      return gc_value(t1) == gc_value(t2);
  }
}
// ---------- 数字比较（参考 LTnum/LEnum，lvm.c:499/519） ----------
// **整数不许转成 double 再比**：`-9223372036854775808` 与 `-9223372036854775807`
// 转成 double 是同一个数，`math.max(minint, minint+1)` 就会挑错那个（实测，
// mathdiff 抓到）。混合比较更绕：整数装不进 double 时，参考把**浮点**取整成
// 整数来比（LTintfloat 用 ceil、LEintfloat 用 floor，方向不同），取整失败
// （浮点超出所有整数）时才按符号给答案。
/// 参考 `l_intfitsf`（llimits.h）：整数能否**精确**表示为 double（|i| <= 2^53）
inline bool int_fits_double(std::int64_t i) {
  constexpr std::int64_t b = std::int64_t{1} << 53;
  return -b <= i && i <= b;
}
inline bool lt_intfloat(std::int64_t i, double f) {  // LTintfloat（lvm.c:432）
  if (int_fits_double(i)) return static_cast<double>(i) < f;
  std::int64_t fi = 0;  // i < f  <=>  i < ceil(f)
  if (flt_to_integer(f, &fi, kF2Iceil)) return i < fi;
  return f > 0;  // f 超出所有整数：只有它是正无穷这类时 i < f 才成立
}
inline bool le_intfloat(std::int64_t i, double f) {  // LEintfloat（lvm.c:449）
  if (int_fits_double(i)) return static_cast<double>(i) <= f;
  std::int64_t fi = 0;  // i <= f  <=>  i <= floor(f)
  if (flt_to_integer(f, &fi, kF2Ifloor)) return i <= fi;
  return f > 0;
}
inline bool lt_floatint(double f, std::int64_t i) {  // LTfloatint（lvm.c:465）
  if (int_fits_double(i)) return f < static_cast<double>(i);
  std::int64_t fi = 0;  // f < i  <=>  floor(f) < i
  if (flt_to_integer(f, &fi, kF2Ifloor)) return fi < i;
  return f < 0;
}
inline bool le_floatint(double f, std::int64_t i) {  // LEfloatint（lvm.c:482）
  if (int_fits_double(i)) return f <= static_cast<double>(i);
  std::int64_t fi = 0;  // f <= i  <=>  ceil(f) <= i
  if (flt_to_integer(f, &fi, kF2Iceil)) return fi <= i;
  return f < 0;
}
/// LTnum：两条都是数字时的 `<`（NaN 的任何比较都是 false，与 `luai_numlt` 同）
inline bool num_lt(const Value* l, const Value* r) {
  if (is_integer(l)) {
    const std::int64_t li = l->payload.i;
    return is_integer(r) ? li < r->payload.i : lt_intfloat(li, r->payload.n);
  }
  const double lf = l->payload.n;
  return is_integer(r) ? lt_floatint(lf, r->payload.i) : lf < r->payload.n;
}
/// LEnum：两条都是数字时的 `<=`
inline bool num_le(const Value* l, const Value* r) {
  if (is_integer(l)) {
    const std::int64_t li = l->payload.i;
    return is_integer(r) ? li <= r->payload.i : le_intfloat(li, r->payload.n);
  }
  const double lf = l->payload.n;
  return is_integer(r) ? le_floatint(lf, r->payload.i) : lf <= r->payload.n;
}
inline bool lessthan(VM& vm, const Value* l, const Value* r) {
  // **数字与串比较是错误**（参考 lessthanothers 直接 ordererror），不是"转成
  // 数字再比"：实测 max(1,"2") 报 attempt to compare number with string
  if (is_number(l) && is_number(r)) return num_lt(l, r);
  if (is_string(l) && is_string(r))
    return ts_strcmp(obj::gco2ts(gc_value(l)), obj::gco2ts(gc_value(r))) < 0;
  return M::callorder_tm(vm, l, r, M::TmLt);
}
inline bool lessequal(VM& vm, const Value* l, const Value* r) {
  if (is_number(l) && is_number(r)) return num_le(l, r);
  if (is_string(l) && is_string(r))
    return ts_strcmp(obj::gco2ts(gc_value(l)), obj::gco2ts(gc_value(r))) <= 0;
  return M::callorder_tm(vm, l, r, M::TmLe);
}

// ---------- tostring / concat（luaO_tostring / luaV_concat） ----------
inline void tostring_inplace(VM& vm, int slot) {
  Value& o = vm.s(slot);
  char buff[num::kN2SBuf];
  std::size_t len;
  if (is_integer(&o))
    len = num::int_tostr(o.payload.i, buff, sizeof(buff));
  else
    len = num::float_tostr(o.payload.n, buff, sizeof(buff));
  vm.set_str(&o, std::string_view(buff, len));
}

inline void concat(VM& vm, int total) {
  if (total == 1) return;
  do {
    const int top = vm.top();
    int n = 2;
    const int i1 = top - 2, i2 = top - 1;
    // isemptystr：短串且长度 0（参考 isemptystr，先判类型再取长）
    auto isemptystr = [&](int slot) {
      return is_string(&vm.s(slot)) &&
             obj::gco2ts(gc_value(&vm.s(slot)))->view().empty();
    };
    // tostring(slot)：串或数（数就地转串）；返回是否可串化
    auto tostring = [&](int slot) -> bool {
      Value& v = vm.s(slot);
      if (is_string(&v)) return true;
      if (is_number(&v)) {
        tostring_inplace(vm, slot);
        return true;
      }
      return false;
    };
    if (!(is_string(&vm.s(i1)) || is_number(&vm.s(i1))) || !tostring(i2)) {
      M::tryconcat_tm(vm);  // 结果写 p1=top-2；栈可能搬移（索引免疫）
      // **不许在这里再 `total -= 1; top -= 1`**：下面统一有一条
      // `total -= n - 1; vm.top() -= n - 1`（n 此时仍是 2），参考
      // lvm.c:728 就只在末尾减一次。多减一次会让长链在第一个元方法处
      // 提前收工（实测 `0.."a".."b"..c..d.."e".."f"..8.."g"` 只剩 "0a"）。
    } else if (isemptystr(i2)) {
      tostring(i1);  // 结果 = top-2（就地转串）
    } else if (isemptystr(i1)) {
      vm.s(i1) = vm.s(i2);
    } else {
      std::size_t tl = obj::gco2ts(gc_value(&vm.s(i2)))->view().size();
      for (n = 1; n < total && tostring(top - n - 1); n++) {
        const std::size_t l =
            obj::gco2ts(gc_value(&vm.s(top - n - 1)))->view().size();
        if (l >= std::numeric_limits<std::size_t>::max() - 64 - tl) {
          vm.top() = top - total;
          vm.error("string length overflow");
        }
        tl += l;
      }
      std::string acc;
      acc.reserve(tl);
      for (int j = n; j >= 1; j--)  // copy2buff 序：top-n .. top-1
        acc += obj::gco2ts(gc_value(&vm.s(top - j)))->view();
      Value res;
      vm.set_str(&res, acc);
      vm.s(top - n) = res;
    }
    total -= n - 1;
    vm.top() -= n - 1;
  } while (total > 1);
}

// ---------- 取长（luaV_objlen） ----------
inline void objlen(VM& vm, int ra, const Value* rb) {
  if (is_table(rb)) {
    auto* h = obj::gco2t(gc_value(rb));
    if (const Value* tm = M::gettm(vm, h->metatable, M::TmLen); tm != nullptr) {
      M::call_tmres(vm, tm, rb, rb, ra);
      return;
    }
    set_int(&vm.s(ra), static_cast<std::int64_t>(vm.gc_.t_len(h)));
    return;
  }
  if (is_string(rb)) {
    set_int(&vm.s(ra), static_cast<std::int64_t>(
                           obj::gco2ts(gc_value(rb))->view().size()));
    return;
  }
  const Value* tm = M::gettmbyobj(vm, rb, M::TmLen);
  if (tm == nullptr) M::typeerror(vm, rb, "get length of");
  M::call_tmres(vm, tm, rb, rb, ra);
}

// ---------- 库函数用的 lua_geti / lua_seti（OP_GETI / OP_SETI 同形） ----------
/// 为什么库函数要单独有一份：ltablib.c 全靠 lua_geti/lua_seti，**元方法是规格
/// 的一部分**——实测 `table.insert` 的移位会把 `__index` 的值**物化进表**、
/// `table.concat` 会读 `__index`、`table.remove` 的收尾写 nil 会撞 `__newindex`。
/// 第七批 ipairsaux 那条"C 函数够不到 GETI 路径"的将就，到这里收口成一个原语
/// （negctl 的 geti-no-metamethod 变异就钉在这一处，不散着复制）。
/// 调用方负责：slot 已在栈容量内且被 top 盖住（见 libs 的 Scratch）。
inline void geti(VM& vm, const Value& t0, std::int64_t i, int slot) {
  // **先拷**：下面那次 ensure 可能重分配栈，而 `t` 是**调用方栈槽的引用**
  // （库函数传的是 `vm.s(base)`/`arg_at(...)`）。本仓同一条纪律在 call_tm
  // （ltm.cppm:430/445 "先拷贝（同上）"）与 add_field 里都写明了。
  // 眼下所有调用者都已先 ensure 过同一区间（tablilib 的 Scratch 干的就是这件
  // 事），所以这行今天不改变行为；留着不抄是因为"靠调用方兜着的隐式契约"
  // 正是下一批写 io/os 库时最容易踩空的那种。
  const Value t = t0;
  Value key;
  set_int(&key, i);
  const Value* p = tt::novariant(t.tt) == tt::TTABLE
      ? vm.gc_.t_get(obj::gco2t(gc_value(&t)), key)
      : nullptr;
  vm.ensure(slot + 1);
  if (p != nullptr) {
    vm.s(slot) = *p;
    return;
  }
  // 落空（含"表里是 nil"）或压根不是表：交给 finishget，它管 __index 链，
  // 也对不可索引的值报 "attempt to index a X value"（实测 ipairs(3) 报错）。
  M::finishget(vm, &t, &key, slot);
}
/// lua_seti：键已存在就 raw 写，否则交给 finishset（__newindex 链；无元方法
/// 时它自己 rawset，含 rehash 与屏障）。
inline void seti(VM& vm, const Value& t, std::int64_t i, const Value& v) {
  Value key;
  set_int(&key, i);
  if (tt::novariant(t.tt) == tt::TTABLE &&
      vm.gc_.t_set_existing(obj::gco2t(gc_value(&t)), key, v))
    return;
  M::finishset(vm, &t, &key, &v);
}

// ---------- 数值 for（forprep/floatforloop，lvm.c:176-285） ----------
[[noreturn]] inline void forerror(VM& vm, const Value* o,
                                  std::string_view what) {
  vm.error(std::string("bad 'for' ") + std::string(what) +
           " (number expected, got " + vm.objtypename(*o) + ")");
}

inline bool forlimit(VM& vm, std::int64_t init, const Value* lim,
                     std::int64_t* p, std::int64_t step) {
  if (!to_integer_coerce(vm, lim, p, step < 0 ? kF2Iceil : kF2Ifloor)) {
    double flim = 0;
    if (!to_number_coerce(lim, &flim)) forerror(vm, lim, "limit");
    if (0 < flim) {
      if (step < 0) return true;
      *p = std::numeric_limits<std::int64_t>::max();
    } else {
      if (step > 0) return true;
      *p = std::numeric_limits<std::int64_t>::min();
    }
  }
  return step > 0 ? init > *p : init < *p;  // 不跑？
}

inline bool forprep(VM& vm, int ra) {  // 返回 true = 跳过循环
  Value& vinit = vm.s(ra);
  Value& vlim = vm.s(ra + 1);
  Value& vstep = vm.s(ra + 2);
  if (is_integer(&vinit) && is_integer(&vstep)) {
    const std::int64_t init = vinit.payload.i;
    const std::int64_t step = vstep.payload.i;
    if (step == 0) vm.error("'for' step is zero");
    std::int64_t limit = 0;
    if (forlimit(vm, init, &vlim, &limit, step)) return true;
    std::uint64_t count;
    if (step > 0) {
      count = static_cast<std::uint64_t>(limit) - static_cast<std::uint64_t>(init);
      if (step != 1) count /= static_cast<std::uint64_t>(step);
    } else {
      count = static_cast<std::uint64_t>(init) - static_cast<std::uint64_t>(limit);
      count /= static_cast<std::uint64_t>(-(step + 1)) + 1u;
    }
    set_int(&vm.s(ra), static_cast<std::int64_t>(count));
    set_int(&vm.s(ra + 1), step);
    set_int(&vm.s(ra + 2), init);
    return false;
  }
  double init = 0, limit = 0, step = 0;
  if (!to_number_coerce(&vlim, &limit)) forerror(vm, &vlim, "limit");
  if (!to_number_coerce(&vstep, &step)) forerror(vm, &vstep, "step");
  if (!to_number_coerce(&vinit, &init)) forerror(vm, &vinit, "initial value");
  if (step == 0) vm.error("'for' step is zero");
  if (0 < step ? limit < init : init < limit) return true;
  set_flt(&vm.s(ra), limit);
  set_flt(&vm.s(ra + 1), step);
  set_flt(&vm.s(ra + 2), init);
  return false;
}

inline bool floatforloop(VM& vm, int ra) {
  const double step = vm.s(ra + 1).payload.n;
  const double limit = vm.s(ra).payload.n;
  double idx = vm.s(ra + 2).payload.n;
  idx += step;
  if (0 < step ? idx <= limit : limit <= idx) {
    set_flt(&vm.s(ra + 2), idx);
    return true;
  }
  return false;
}

// ---------- vararg（luaT_adjustvarargs / getvarargs / getvararg） ----------
inline void adjustvarargs(VM& vm, CallInfo& ci, const P::Proto& p) {
  const int totalargs = vm.top() - ci.func - 1;
  const int nfix = p.numparams;
  const int nextra = totalargs - nfix;
  if (p.flag & P::kPfVaTab) {  // 命名 vararg 表（方言：数组 0-based）
    // **顺序**：先把 "n" intern 出来再建表。反过来（建表 → intern）就有一段
    // "表只活在 C++ 局部 `t` 里、而 intern 是一次可失败分配" 的窗口——紧急回收
    // 会把刚建的表 sweep 掉。参考没这个窗口：`luaA_createtable` 一建好就压在
    // 栈顶（createvarargtab 走的就是"在 top 建表再移回"）。
    Value nkey;
    vm.set_str(&nkey, "n");
    auto* t = vm.gc_.new_table(static_cast<std::uint32_t>(nextra), 1);
    Value nval;
    set_int(&nval, nextra);
    vm.gc_.t_set(t, nkey, nval);
    for (int i = 0; i < nextra; i++)  // 方言：extras 落 [0, n)
      vm.gc_.set_array(t, static_cast<std::uint32_t>(i), vm.s(ci.func + nfix + 1 + i));
    vm.s(ci.func + nfix + 1) =
        Value{};  // 占位（下面覆盖）——参考 createvarargtab 在 top 建表再移回
    set_gc(&vm.s(ci.func + nfix + 1), reinterpret_cast<GCObject*>(t));
  } else {  // VAHID：隐藏参数布局（buildhiddenargs）
    ci.nextraargs = nextra;
    vm.ensure(ci.top + nfix + 2);
    vm.s(vm.top()++) = vm.s(ci.func);  // 函数拷到顶
    for (int i = 1; i <= nfix; i++) {
      vm.s(vm.top()++) = vm.s(ci.func + i);
      set_nil(&vm.s(ci.func + i));
    }
    ci.func += totalargs + 1;
    ci.top += totalargs + 1;
    set_nil(&vm.s(ci.func + nfix + 1));  // vararg 参数槽置 nil
  }
}

inline int getnumargs(VM& vm, const CallInfo& ci, obj::Table* h) {
  if (h == nullptr) return ci.nextraargs;
  Value nkey;
  vm.set_str(&nkey, "n");
  const Value* n = vm.gc_.t_get(h, nkey);
  if (n == nullptr || !is_integer(n) ||
      static_cast<std::uint64_t>(n->payload.i) >
          static_cast<std::uint64_t>(std::numeric_limits<int>::max() / 2))
    vm.error("vararg table has no proper 'n'");
  return static_cast<int>(n->payload.i);
}

inline void getvarargs(VM& vm, CallInfo& ci, int where, int wanted,
                       int vatab) {
  obj::Table* h = vatab < 0 ? nullptr : obj::gco2t(gc_value(&vm.s(ci.func + vatab + 1)));
  const int nargs = getnumargs(vm, ci, h);
  int touse;
  if (wanted < 0) {
    touse = wanted = nargs;
    vm.ensure(where + nargs + 1);
    vm.top() = where + nargs;
  } else {
    touse = nargs > wanted ? wanted : nargs;
  }
  if (h == nullptr) {  // 隐藏参数：extras 在 func 之下
    for (int i = 0; i < touse; i++)
      vm.s(where + i) = vm.s(ci.func - nargs + i);
  } else {  // 方言：表数组部分 0-based
    for (int i = 0; i < touse; i++) {
      const Value key;
      Value k;
      set_int(&k, i);
      const Value* v = vm.gc_.t_get(h, k);
      vm.s(where + i) = v != nullptr ? *v : Value{};
      (void)key;
    }
  }
  for (; touse < wanted; touse++) set_nil(&vm.s(where + touse));
}

/// GETVARG（`...r[k]`）——**方言 0-based**（参考 1-based，lvm.c/ltm.c）
inline void getvararg(VM& vm, const CallInfo& ci, int ra, const Value* rc) {
  const int nextra = ci.nextraargs;
  std::int64_t n = 0;
  if (to_integer_ns(rc, &n)) {
    if (n >= 0 && n < nextra) {  // 方言：0 ≤ n < nextra
      vm.s(ra) = vm.s(ci.func - nextra + n);
      return;
    }
  } else if (is_string(rc)) {
    const auto s = obj::gco2ts(gc_value(rc))->view();
    if (s.size() == 1 && s[0] == 'n') {
      set_int(&vm.s(ra), nextra);
      return;
    }
  }
  set_nil(&vm.s(ra));
}

// ---------- 闭包创建（pushclosure） ----------
inline void pushclosure(VM& vm, const RProto& p, Closure& enccl, int base,
                        int ra) {
  Closure* ncl = vm.new_lua_closure(&p);
  set_closure(&vm.s(ra), ncl);
  const auto& uvs = p.src->upvalues;
  for (std::size_t i = 0; i < uvs.size(); i++) {
    ncl->upvals[i] = uvs[i].instack ? vm.find_upval(base + uvs[i].idx)
                                    : enccl.upvals[uvs[i].idx];
    // 参考 lfunc.c:56 每次把上值挂进闭包都上一道 objbarrier。新建的闭包
    // 通常是白的（屏障空转），但 `find_upval` 可能**复用**一个老的上值，
    // 而屏障判的是"父黑子白"，写错方向就是漏。
    vm.gc_.barrier_gc(reinterpret_cast<GCObject*>(ncl),
                      reinterpret_cast<GCObject*>(ncl->upvals[i]));
  }
}

// ---------- 调用机制（precall/poscall/moveresults/execute） ----------
inline void moveresults(VM& vm, int res, int nres, int wanted) {
  if (wanted == kMultRet) {
    const int first = vm.top() - nres;
    for (int i = 0; i < nres; i++) vm.s(res + i) = vm.s(first + i);
    vm.top() = res + nres;
    return;
  }
  if (wanted == 0) {
    vm.top() = res;
    return;
  }
  if (wanted == 1) {
    if (nres == 0)
      set_nil(&vm.s(res));
    else
      vm.s(res) = vm.s(vm.top() - nres);
    vm.top() = res + 1;
    return;
  }
  const int first = vm.top() - nres;
  const int n = nres < wanted ? nres : wanted;
  for (int i = 0; i < n; i++) vm.s(res + i) = vm.s(first + i);
  for (int i = n; i < wanted; i++) set_nil(&vm.s(res + i));
  vm.top() = res + wanted;
}

// ---------- 调试钩子（前向：调用机制要用，主体在 vmcall 之后）----------
namespace hook {
/// 事件号（lua.h 的 LUA_HOOK*）与掩码位（lua.h 的 LUA_MASK*）。放在前向块里
/// 是因为 precall 也要用，而它排在钩子主体之前。注意 **count 位不在掩码串里**：
/// makemask 是"串里有 c/r/l 或 count>0"四选一，unmakemask 只回写 c/r/l。
constexpr int kCall = 0, kRet = 1, kLine = 2, kCount = 3, kTailCall = 4;
constexpr int kMaskCall = 1 << 0, kMaskRet = 1 << 1, kMaskLine = 1 << 2,
              kMaskCount = 1 << 3;
inline void call_hook(VM& vm, int event, int line, int ftransfer, int ntransfer);
inline void hook_call(VM& vm, CallInfo& ci);
inline void trace_call(VM& vm, CallInfo& ci);
inline void rethook(VM& vm, std::size_t idx, int nres);
}  // namespace hook

inline void poscall(VM& vm, int nres) {
  // 参考 luaD_poscall（ldo.c:607）：RET 钩子在**把结果挪给调用者之前**发，
  // 因为它读的是被返回函数自己留在栈上的那串值（firstres = top - nres）。
  // 有 <close> 要关的帧不走这条：参考在 moveresults 里关完之后补发
  // （"if needed, call hook after '__close's"），本侧对应 finish_return
  // ——它正是"关完了才调 poscall"，所以这里无条件发就对了。
  if (vm.cur->thread.hookmask != 0)
    hook::rethook(vm, vm.cis().size() - 1, nres);
  CallInfo& ci = vm.cis().back();
  moveresults(vm, ci.func, nres, ci.nresults);
  vm.cis().pop_back();
}

/// 补做被"关闭本帧 tbc"推迟的 RETURN（参考 moveresults 里 CIST_CLSRET +
/// ci->u2.nres 的"just redo luaD_poscall"）。func 右移必须在关闭**之后**：
/// 关闭期间 __close 里报错要用本帧的 func 找函数名与调用位置。
inline void finish_return(VM& vm, CallInfo& ci) {
  const int ra = ci.ret_ra, n = ci.ret_n, np1 = ci.ret_np1;
  ci.close_level = -1;
  ci.ret_n = -1;
  if (np1) ci.func -= ci.nextraargs + np1;
  vm.top() = ra + n;
  poscall(vm, n);
}

inline void precall(VM& vm, int func, int nresults, int nccmt0 = 0) {
  for (int tries = 0;; tries++) {
    Value& fv = vm.s(func);
    if (is_lclosure(&fv)) {
      const RProto* p = cl_value(&fv)->p;
      const int narg = vm.top() - func - 1;
      const int fsize = p->src->maxstacksize;
      // 参考 checkstackp(fsize) 的判据是**栈顶之上还要 fsize 个槽**
      // （`stack_last - top <= fsize`），而 top 已经包含实参。以前这里写的
      // `func + 1 + fsize + 1` 少算了实参个数 ⇒ 本侧在 top 更高两格的地方
      // 才报溢出，栈溢出层级差一格（cstack.lua 的 final count 250045≠250044）。
      vm.ensure(func + narg + fsize + 2);
      // 先补齐缺失的实参。`vm.ensure` 可能报栈溢出，那时本帧**还不许上栈**，
      // 所以推帧必须排在它后面（原来"局部构造 → 补 nil → push_back"天然满足，
      // 改成就地构造要自己守住这个顺序）。
      for (int i = narg; i < p->src->numparams; i++) {
        vm.ensure(vm.top() + 1);
        set_nil(&vm.s(vm.top()++));
      }
      // **就地构造**：CallInfo 有 136 字节（含 `cont_errval` 那个 Value），
      // 原来"栈上默认构造 + push_back 拷贝"每进一次 Lua 函数就多搬一份。
      // 实测 `call` 格里 precall 占 26% 样本，其中 `construct_at<CallInfo>` 8.5%。
      vm.cis().emplace_back();
      CallInfo& ci = vm.cis().back();
      ci.func = func;
      ci.base = func + 1;
      ci.top = func + 1 + fsize;
      ci.nresults = nresults;
      ci.p = p;
      ci.code = p->src->code.data();   // 派生指针：与 p **必须同步**（见 CallInfo）
      ci.k = p->k.data();
      ci.nccmt = tries + nccmt0;
      // 参考在 lvm.c 的 startfunc 发 CALL 钩子（luaG_tracecall）。本侧的 execute
      // 循环没有"刚进帧"这个一次性时刻（yield/错误重入都从同一个循环头进），
      // 所以挂在推帧之后——两处等价：precall 每帧只走一次，且此时 func/base/top
      // 与参考的 startfunc 完全同形。
      hook::trace_call(vm, vm.cis().back());
      return;
    }
    if (is_cclosure(&fv) || is_lcfunction(&fv)) {
      // 就地构造（同 Lua 分支：省掉 136 字节的拷贝）。推帧与填字段之间不许
      // 有任何能报错的动作——填完之前这帧是半成品。
      vm.cis().emplace_back();
      CallInfo& ci = vm.cis().back();
      ci.func = func;
      ci.base = func + 1;
      ci.nresults = nresults;
      ci.is_c = true;
      ci.cf = is_cclosure(&fv) ? cl_value(&fv)->f : f_value(&fv);
      ci.nccmt = tries + nccmt0;
      // 参考 precallC（ldo.c:651）：C 函数的 CALL 钩子在**推帧之后**发，
      // ntransfer=实参数，ftransfer=1（"第一个实参"的 1-based 编号 ⇒ 方言 0）。
      // 钩子可能重入 VM（钩子函数里调 C 函数），所以这里之后不许再用 `fv`
      // 这类指向栈上的引用。
      if (vm.cur->thread.hookmask & hook::kMaskCall)
        hook::call_hook(vm, hook::kCall, -1, 0, vm.top() - func - 1);
      return;
    }
    // MAX_CCMT 的字段是 4 位（lstate.h：`0xfu << CIST_CCMT`）⇒ **上限 15**，
    // 不是 20。实测：15 层 __call 可调用，第 16 次穿透报
    // "'__call' chain too long"（本侧此前写 20，16..20 层两侧行为不同）。
    if (tries + nccmt0 >= 15) vm.error("'__call' chain too long");
    vm.tryfunc_fn(vm, func);                               // ltm __call
  }
}

/// C 函数体里**宿主侧**分配失败（`std::string`/`std::vector` 的普通堆，与
/// Collector 无关）的收口。参考里这类失败都走 Lua 分配器 ⇒ `luaD_throw` 报
/// `memerrmsg`（**没有位置前缀**）。本侧如果让它穿出去，就是 `std::terminate`
/// ——`string.pack("c" .. math.maxinteger, "")` 实测直接 abort（rc=-6），
/// 参考只是 `false not enough memory`。
/// 放在 run_c 这一层而不是逐个库函数：**每个薄壳都在算大小**（rep 的
/// total、pack 的 c 尺寸、concat、gsub 的缓冲），一处漏接就是一次 abort，
/// 而"漏了哪个"没法靠人眼守住。
[[noreturn]] inline void raise_no_memory(VM& vm) {
  // OOM 路径**不跑 msgh**（参考 luaM_error → luaD_throw(LUA_ERRMEM) 绕开
  // luaG_errormsg）；跑的话报错本身还要分配，是无限递归。
  if (vm.gc_.has_memerrmsg()) vm.raise_plain(vm.gc_.memerrmsg());
  vm.error_plain("not enough memory");
}

inline void run_c(VM& vm) {
  CallInfo& ci = vm.cis().back();
  const int base = ci.func + 1;
  const int narg = vm.top() - base;
  int n = 0;
  try {
    if (ci.cont != nullptr) {  // 被 yield 穿过的保护帧：跑续延而非原函数
      // 参考 finishpcallk：`L->errfunc = ci->u.c.old_errfunc`。保护帧挂起期间
      // errfunc 一直是它的 msgh（这样恢复后保护范围内再出错仍走同一个 msgh）。
      if (ci.old_errfunc != state::kErrfuncUnset) {
        vm.cur->thread.errfunc = ci.old_errfunc;
        ci.old_errfunc = state::kErrfuncUnset;
      }
      const CCont k = ci.cont;
      const bool err = ci.cont_err;
      vm.disarm_cont(ci);  // poscall 即将弹本帧，先清（避免悬标记）
      ci.cont_err = false;
      n = k(vm, base, narg, err);
    } else {
      n = ci.cf(vm, base, narg);
    }
  } catch (const std::bad_alloc&) {
    raise_no_memory(vm);
  } catch (const std::length_error&) {
    raise_no_memory(vm);
  }
  // **RET 钩子的射程**（波 2c）：参考的 C 函数把结果**压**在实参之上
  // （precallC 不抬 L->top ⇒ 返回时 top = 参数区之上 n 个），而本侧的 CFn
  // 契约是"结果写回 base"（base 同时是第一个实参的槽）。这个布局差会从
  // `ftransfer` 漏到可观测面：钩子里 `debug.getlocal(2, ftransfer)` 要读到的
  // 正是那串结果。所以装了 return 钩子时，按参考的落点把结果重摆一遍再发
  // 事件——moveresults 随后照样从 top-nres 搬回 func，值一个不少。
  // 没装 return 钩子这段**完全不跑**（零回归风险；代价是钩子开着时多一次
  // n 个值的拷贝，反向拷贝是因为 dst > base 可能重叠）。
  if (vm.cur->thread.hookmask & hook::kMaskRet) {
    const int dst = base + narg;
    vm.ensure(dst + n);
    for (int i = n - 1; i >= 0; i--) vm.s(dst + i) = vm.s(base + i);
    vm.top() = dst + n;
  } else {
    vm.top() = base + n;
  }
  poscall(vm, n);
}

/// 跑本 `entry` 之上的 CI 链。**返回非空 = "raw_unwind 那一族（yield /
/// `co.close()` 关自己 / 预算硬中止）逃出了本循环"**：帧还活着、不许跑错误
/// 展开，要交给最近的协程边界。
///
/// **为什么是返回值而不是异常**（2026-11-04，实测）：以前这里"接住再重抛"，
/// 于是协程每次 yield 要走**两趟**找处理器。改成值通道之后
/// `coroutine.resume`+`yield` 一次往返 **856µs → 251µs（3.4x，6 万次）**，
/// `error()`+pcall 接住也顺带省 22%（同一条路上少一趟）。
/// 指令条数两侧逐字不变（`tools/perf/instr_audit.py`），省的是纯机制开销。
///
/// `[[nodiscard]]` 是**机制而不是提醒**：忘记传播 = 让出之后继续跑字节码，
/// 那是静默的栈损坏，不是会响的错。所以让编译器拦下它。
/// 值通道 → 异常通道的转换点。**单独成函数且 noinline**：`vmcall` 会被内联进
/// `step` 的 OP_TAILCALL，而 `vararg` 格（大量尾调用）实测因为这里在调用者里
/// 物化了一个 `Error` 局部 + 一个抛出点，整体慢 6.8%（21 轮）。挪出来之后
/// 热路径只剩"一个不返回的 call"，异常表归 helper。
[[gnu::noinline]] [[noreturn]] inline void rethrow_escape(const Error& e) {
  throw Raise{e.value, e.deopt};
}
[[nodiscard]] inline Expected<void> execute(VM& vm, std::size_t entry);  // 前向

inline int vmcall(VM& vm, int func, int narg, int nresults, int nccmt0 = 0) {
  vm.ensure(func + narg + 2);
  vm.top() = func + narg + 1;
  const std::size_t entry = vm.cis().size();
  precall(vm, func, nresults, nccmt0);
  // **本函数是库与宿主的边界**（`VM::call_fn` 的落点），所以值通道到此转回
  // 异常：我们的调用者是**任意的 C++ 帧**（`table.sort` 的内部、宿主写的 FFI
  // 回调），它们只认异常这一种语言。协程边界不是——`resume_into` 就在本文件，
  // 它直接吃 `execute` 的返回值，那一趟异常因此整个省掉。
  if (auto r = execute(vm, entry); !r) rethrow_escape(r.error());
  return vm.top() - func;
}

// ---------- 调试钩子（M6 波 2c）----------
// 参考把这套机制切成三块，本侧对应关系：
//   * ldebug.c 的 lua_sethook/settraps    → set_hooks（库层 debug.sethook 调它）
//   * ldo.c 的 luaD_hook/hookcall/rethook → call_hook/hook_call/rethook
//   * ldebug.c 的 luaG_tracecall/traceexec → trace_call/trace_exec
// 与参考的**结构差**：参考的钩子处理器是宿主 C 函数指针（L->hook），Lua 侧
// debug.sethook 注册的是固定桩 ldblib.c 的 hookf，它再去 registry._HOOKKEY
// 查真正的 Lua 函数。本侧没有宿主 API，所以 L->hook 这一层直接省掉，
// **_HOOKKEY 仍是唯一的存储**（弱键表 ⇒ "钩子函数被谁引用"这个 GC 事实两侧一致）。
namespace hook {

/// hooknames（ldblib.c:327）。"tail call" 中间是空格，不是下划线。
inline std::string_view event_name(int event) {
  switch (event) {
    case kCall: return "call";
    case kRet: return "return";
    case kLine: return "line";
    case kCount: return "count";
    default: return "tail call";
  }
}

/// luaP_isIT（lopcodes.c:120）：**用 top 当"参数个数"的指令**。这些指令的
/// top 是语义量，抬到帧顶会把它踩掉（参考 ldebug.c:957 就为此分了两支）。
inline bool uses_top(Instruction i) {
  switch (P::get_op(i)) {
    case P::OP_SETLIST: return P::get_vb(i) == 0;
    case P::OP_VARARGPREP: return true;  // 恒真：它自己就要读 top
    case P::OP_CALL:
    case P::OP_TAILCALL:
    case P::OP_RETURN: return P::get_b(i) == 0;
    default: return false;
  }
}

/// 本线程的 Lua 钩子函数（hookf 开头那三行：registry._HOOKKEY[本线程]）。
/// 返回 nullptr = 这一项不是函数（没装过、已关、或线程值被回收后弱表项消失）。
/// **每次事件都查表**不是浪费：参考也是每事件查一次，而"表项在两次事件之间被
/// 改掉"是可观察的（debug.setmetatable 能换掉 _HOOKKEY 的元表 ⇒ 弱性变强）。
inline const Value* find_hook(VM& vm) {
  if (vm.registry == nullptr) return nullptr;
  Value k;
  vm.set_str(&k, "_HOOKKEY");
  const Value* tab = vm.gc_.t_get(vm.registry, k);
  if (tab == nullptr || !is_table(tab)) return nullptr;
  Value key;
  state::set_thread(&key, vm.cur);
  const Value* f = vm.gc_.t_get(obj::gco2t(gc_value(tab)), key);
  if (f == nullptr || !is_function(f)) return nullptr;
  return f;
}

/// luaD_hook（ldo.c:443）：发一次钩子事件。
/// 三处"抬栈顶"是承重的，别当冗余删：
///   1. `top = ci.top`——钩子能在**任意**指令边界进来，那时 top 只覆盖到参数区，
///      活动寄存器全在 top 之上；不抬的话下面任何一次分配触发的标记路径就
///      扫不到它们（本仓 GC 的第一号 bug 形状，见 execute 头部注释）。
///      参考用 `!uses_top(i)` 躲开"top 是语义量"的那几条指令。
///   2. `ensure(top + MINSTACK)` + 抬 ci.top——钩子函数自己要至少 20 个槽。
///   3. 收尾把 top/ci.top 还原——钩子跑完，本帧回到原来的形状。
/// **钩子里 yield 不可达**：参考的 hookf 用 lua_call（= luaD_callnoyield）调
/// 钩子函数，所以 `coroutine.yield` 在钩子里报 "attempt to yield across a
/// C-call boundary"（实测），`coroutine.isyieldable()` 返回 false。本侧用
/// NoYieldGuard 对齐同一机制，因此 ldo.c/ldebug.c 里那套 CIST_HOOKYIELD
/// （钩子里 yield 后 resume 要回退一条指令）在本侧**没有对应程序**。
inline void call_hook(VM& vm, int event, int line, int ftransfer,
                      int ntransfer) {
  Thread& th = vm.cur->thread;
  if (th.hookmask == 0 || !th.allowhook) return;  // 参考：if (hook && L->allowhook)
  CallInfo& ci = vm.cis().back();
  const int saved_top = th.top;
  const int saved_ci_top = ci.top;
  th.ftransfer = ftransfer;
  th.ntransfer = ntransfer;
  if (!ci.is_c && th.top < ci.top) th.top = ci.top;  // protect entire activation register
  vm.ensure(th.top + kMinStack);
  if (ci.top < th.top + kMinStack) ci.top = th.top + kMinStack;
  // **查表排在抬 top 之后**（参考同序：luaD_hook 先存/抬 top，再调 hookf 去查表）。
  // intern("_HOOKKEY") 是一次可失败分配，而紧急回收挂在**任何**一次分配上、不受
  // 安全点约定保护；先查后抬的话，那一刻活动寄存器还全在 top 之上。
  const Value* fn = find_hook(vm);
  if (fn == nullptr) {  // 表里没有本线程的函数 ⇒ 静默什么都不做（同 hookf），
    ci.top = saved_ci_top;   // 但 top/ci.top 的还原参考也照样走（luaD_hook 尾部）
    th.top = saved_top;
    return;
  }
  const Value f = *fn;  // 先拷出来：下面 intern 事件名会触发 GC，可能改表
  // 钩子函数与两个实参压栈。顺序要求：**函数值先上栈（top 覆盖到它）之后
  // 才允许第二次分配**，否则它只活在 C++ 局部 `f` 里，intern 触发的 GC 会
  // 把它收掉——参考把函数放在栈槽里天然没这个问题。
  const int slot = th.top;
  vm.ensure(slot + 3);
  vm.s(slot) = f;
  th.top = slot + 1;
  vm.set_str(&vm.s(slot + 1), event_name(event));  // 1st 参：事件名
  th.top = slot + 2;
  // 2nd 参：行号。**没有行号时交回 nil 而不是 0**（hookf 的
  // `if (ar->currentline >= 0)`），而 call/ret/count 三种事件传的都是 -1。
  if (line >= 0) set_int(&vm.s(slot + 2), line);
  else set_nil(&vm.s(slot + 2));
  th.top = slot + 3;
  VM::NoYieldGuard nog{vm};  // 见上面"钩子里 yield 不可达"
  th.allowhook = false;      // cannot call hooks inside a hook
  ci.hooked = true;
  vmcall(vm, slot, 2, 0);  // 钩子的返回值一律丢弃（lua_call(L, 2, 0)）
  th.allowhook = true;
  ci.top = saved_ci_top;
  th.top = saved_top;
  ci.hooked = false;
}

/// luaD_hookcall（ldo.c:478）：Lua 帧的 CALL / TAILCALL 事件。
/// `pc++ / pc--` 那对不是笔误：钩子里 `debug.getinfo(2,"l")` 看到的是
/// **第一条指令之后**的位置（参考"hooks assume 'pc' is already incremented"），
/// 而 CALL 事件的行号是 -1 ⇒ 交回 nil。
inline void hook_call(VM& vm, CallInfo& ci) {
  Thread& th = vm.cur->thread;
  th.oldpc = 0;  // 新函数：给行钩子一个"换行了"的起点
  if ((th.hookmask & kMaskCall) == 0) return;
  const int event = ci.tail ? kTailCall : kCall;
  ci.pc++;
  // 参考这里写死 ftransfer=1，那是"第一个实参"的 **1-based** 编号；方言里
  // 同一个槽的编号是 0（DIALECT：`debug.getlocal` 的变量索引 0-based，而
  // ftransfer 就是这套编号里的一个索引）。
  call_hook(vm, event, -1, 0, ci.p->src->numparams);
  ci.pc--;
}

/// rethook（ldo.c:496）：RET 事件，外加**无条件**给调用者设 oldpc。
/// 后半句即使 return 钩子关着也要做——行钩子拿 oldpc 判"行变过没有"，漏了它，
/// 函数返回后的第一条指令会被当成换行（多一次 line 事件）。
/// `idx` 是**正在返回的帧**在 cis 里的下标（此时还没弹栈，调用者是 idx-1）。
inline void rethook(VM& vm, std::size_t idx, int nres) {
  Thread& th = vm.cur->thread;
  CallInfo& ci = vm.cis()[idx];
  if (th.hookmask & kMaskRet) {
    const int firstres = th.top - nres;  // 结果区（调用方给它的落点）
    int delta = 0;                       // vararg 函数的"虚 func"修正
    if (!ci.is_c && (ci.p->src->flag & P::kPfVaHid) != 0)
      delta = ci.nextraargs + ci.p->src->numparams + 1;
    ci.func += delta;
    // `firstres - ci.func` 是参考的 1-based 局部变量编号（base = func+1 是
    // 第 1 号）；方言同一槽的编号是 0-based ⇒ **减 1**。
    call_hook(vm, kRet, -1, firstres - ci.func - 1, nres);
    ci.func -= delta;
  }
  if (idx > 0) {
    const CallInfo& prev = vm.cis()[idx - 1];
    if (!prev.is_c) th.oldpc = static_cast<int>(prev.pc) - 1;  // pcRel
  }
}

/// luaG_tracecall（ldebug.c:910）：进入一个 Lua 帧时装 trap，必要时发 CALL 钩子。
/// 两条"先不响"的路要分清：
///   * `ci.pc != 0`：不是刚进来（参考判 savedpc == p->code）。
///   * **变参函数**：trap 照装，但 CALL 钩子推迟到 OP_VARARGPREP——因为
///     adjustvarargs 会**移动 func/base**，在它之前发钩子，钩子看到的帧是歪的。
inline void trace_call(VM& vm, CallInfo& ci) {
  Thread& th = vm.cur->thread;
  // 参考 startfunc 的 `trap = L->hookmask`。多出来的 `budget_armed` 是预算进场
  // 的地方：预算**不新增逐指令检查点**，它复用这个已经存在的闸门（AGENTS §4
  // "机制要挂在已经付过钱的地方"）。没开预算时这里与参考逐字同形。
  ci.trap = th.hookmask != 0 || vm.budget_armed;
  if (!ci.trap || ci.pc != 0) return;
  if (P::is_vararg(*ci.p->src)) return;
  hook_call(vm, ci);
}

/// luaG_traceexec（ldebug.c:935）：每条指令前的行/计数钩子。
/// 返回**要执行的指令下标**。钩子会把 ci.pc 前移一位（参考的 savedpc 同款
/// 口径），这样钩子里 `debug.getinfo(2,"l")` 看到的才是正在执行的那条指令。
inline std::size_t trace_exec(VM& vm, CallInfo& ci) {
  Thread& th = vm.cur->thread;
  const int mask = th.hookmask;
  const std::size_t k = ci.pc;  // 即将执行的指令（参考的 pcRel(pc, p)）
  // **变参函数的第 0 条（VARARGPREP）不走这里**：参考的 luaG_tracecall 对它
  // `return 0`——注意那是把**局部** trap 归零，`ci->u.l.trap` 仍是 1，所以
  // CALL 钩子改由 OP_VARARGPREP 自己补发（见 step 里那条指令）。本侧只有一份
  // trap 标志，不补这一档的话，行钩子会抢在 CALL 钩子前面多发一次（实测：
  // 参考是 `line 42, call, line 40, …`，本侧第一版多出 `line 40, call` 在前）。
  if (k == 0 && P::is_vararg(*ci.p->src)) return k;
  // 预算与钩子**共用这个逐指令入口，但两个条件各自独立**。下面那个早退是
  // 参考的优化（只剩 call/ret 钩子 ⇒ 本帧不必逐指令停），加上 `!vm.budget_armed`
  // 之前它写成只看 mask——那样只开预算的脚本会在第一帧之后悄悄不再计数，
  // 而"预算没生效"在输出上与"预算很大"完全一样（预算 100 条指令的脚本照样跑完）。
  if (!vm.budget_armed && (mask & (kMaskLine | kMaskCount)) == 0) {
    ci.trap = false;  // 只剩 call/ret 钩子：本帧不必再逐指令停
    return k;
  }
  ci.pc = static_cast<std::uint32_t>(k + 1);  // savepc
  // **必须在 savepc 之后**：错误位置要指向"耗尽时正要执行的那条指令"，
  // 与参考给行号错误的口径一致（宿主拿到的位置才有诊断价值）。
  if (vm.budget_armed && --vm.budget < 0) vm.budget_trip();  // 不返回
  const bool counthook = (mask & kMaskCount) != 0 && --th.hookcount == 0;
  if (counthook) th.hookcount = th.basehookcount;  // resethookcount
  else if ((mask & kMaskLine) == 0) return k;
  if (!uses_top(ci.code[k])) vm.top() = ci.top;
  if (counthook) call_hook(vm, kCount, -1, 0, 0);
  if (mask & kMaskLine) {
    const P::Proto& p = *ci.p->src;
    // oldpc 可能是**别的函数的**下标（钩子里报错后从别的帧回来），越界就当 0
    // 用——参考的注释说得很清楚："A wrong but valid oldpc at most causes an
    // extra call to a line hook"。
    const int oldpc = th.oldpc < static_cast<int>(p.code.size()) ? th.oldpc : 0;
    if (static_cast<int>(k) <= oldpc ||  // 往回跳（循环体）⇒ 算换行
        P::changed_line(p, oldpc, static_cast<int>(k)))
      call_hook(vm, kLine, P::get_func_line(p, static_cast<int>(k)), 0, 0);
    th.oldpc = static_cast<int>(k);
  }
  return k;
}

/// lua_sethook（ldebug.c:133）+ settraps（ldebug.c:116）。
/// 参考的 `func == NULL || mask == 0` 那一支把函数与掩码一起清零，本侧没有
/// 函数指针字段 ⇒ 只看 mask。`count` 在关钩子时也归 0（否则 gethook 会报出
/// 一个"关着的钩子"的旧计数）。
/// **settraps 是承重的**：钩子是"在跑的过程中"装的，已经站在栈上的那些 Lua
/// 帧的 trap 还是 false，不沿 CI 链补一遍，本层剩下的代码一条行事件都不会发
/// （官方 db.lua:27 `debug.sethook(f,"l"); load(s)()` 那类形状测不到它，
/// 因为它装钩子时栈上只有刚进来的那一帧）。
inline void set_hooks(VM& vm, Thread& th, int mask, int count) {
  (void)vm;
  if (mask == 0) count = 0;
  th.hookmask = mask;
  th.basehookcount = count;
  th.hookcount = count;
  if (mask == 0) return;
  for (CallInfo& c : th.cis)
    if (!c.is_c) c.trap = true;
}

/// makemask（ldblib.c:341）：串掩码 → 位掩码。`count > 0` 才置 count 位，
/// 而串里认不出的字母**不报错**（实测 `debug.sethook(f, "x")` 静默无效）。
inline int make_mask(std::string_view smask, int count) {
  int mask = 0;
  if (smask.find('c') != std::string_view::npos) mask |= kMaskCall;
  if (smask.find('r') != std::string_view::npos) mask |= kMaskRet;
  if (smask.find('l') != std::string_view::npos) mask |= kMaskLine;
  if (count > 0) mask |= kMaskCount;
  return mask;
}

/// unmakemask（ldblib.c:352）：位掩码 → 串掩码。**顺序固定 c,r,l**，
/// 且 count 位不占字符（所以 `sethook(f,"",4)` 之后 gethook 给的是空串）。
inline std::string mask_string(int mask) {
  std::string s;
  if (mask & kMaskCall) s += 'c';
  if (mask & kMaskRet) s += 'r';
  if (mask & kMaskLine) s += 'l';
  return s;
}

}  // namespace hook

// ---------- 指令分发（luaV_execute 的 step） ----------
/// **Ctrl-C 的安全点**。只在**控制流转移处**调用（与参考 `updatetrap` 同规）。
///
/// 参考的 `laction` 在处理器里 `lua_sethook(..., MASKCOUNT, 1)`，然后由
/// `updatetrap(ci)` 在 `OP_JMP`/`dojump`/`OP_FORLOOP`/`OP_CALL` 等处把
/// `ci->u.l.trap` 刷进局部 `trap`，`vmfetch` 每条指令查那个局部。
/// **它并不是"真正的异步中断"**——信号处理器只翻一个位，解释器在安全点发现它；
/// 这是唯一可行的形状，因为响应中断要跑 `__close`/元方法/报错，而那些都要求
/// "Lua 栈对得上某个完整的程序点"，信号可能落在 `OP_ADD` 做了一半的时候。
///
/// 覆盖完备性：任何**循环**都必然经过 `OP_FORLOOP`/`OP_TFORLOOP`/`OP_JMP`
/// 之一（循环 = 回边），任何**递归**都必然经过 `OP_CALL`/`OP_TAILCALL`。
/// 所以"每条指令查"与"转移处查"覆盖的是同一个可中断集合，区别只在普通指令上
/// 省掉那次原子读（消融实测 4-5 条机器指令/字节码）。
///
/// **别再挪回循环头**：那条路径每条字节码都要付，而中断是只有 Ctrl-C 才会
/// 变真的东西。
inline void check_interrupt(VM& vm) {
  if (vm.interrupt_requested.load(std::memory_order_relaxed)) {
    vm.interrupt_requested.store(false, std::memory_order_relaxed);
    // `error()` 走普通错误展开 ⇒ **能被 pcall 接住**（参考同规：`lstop` 用
    // 的是 `luaL_error`）。接住之后脚本照常跑，下一次 Ctrl-C 再中断一次——
    // 这与指令预算刻意不同（那个接住就是永久挂死）。
    vm.error("interrupted!", 1);
  }
}

/// 帧切换哨兵：`step` 把 `pc` 设成它，`execute` 的内层循环据此回到外层
/// 状态机（C 帧、待处理错误、yield/close 重入）。**不能用 0 或 -1 之外的
/// 真下标**：`pc` 在帧内是 uint32 下标，0xFFFFFFFF 永远不可能是合法指令位。
inline constexpr std::uint32_t kFrameChanged = 0xFFFFFFFFu;

/// 执行一条指令。`pc` 是**寄存器里的下一条指令**（参考的 `pc` 局部变量），
/// 只有"要报错/要被外部读到"的时刻才写回 `ci.pc`（参考的 savepc 同款）。
/// 帧切换（CALL/TAILCALL/RETURN*）把 `pc` 设成 `kFrameChanged` 并立刻返回，
/// 由 `execute` 外层重新取帧——**绝不能在这里 pop 之后碰 `ci`**。
inline void step(VM& vm, CallInfo& ci, Instruction i, std::uint32_t& pc,
                 const Instruction* code, const Value* k) {
  const int op = P::get_op(i);
  const int a = P::get_a(i);
  const int b = P::get_b(i);
  const int c = P::get_c(i);
  const int bx = P::get_bx(i);
  const int sbx = P::get_sbx(i);
  const int ra = ci.base + a;
  /// 闭包对象**只在用到的分支里取**：`cl_value(&vm.s(ci.func))` 是两次依赖加载
  /// （栈槽 → GCObject*），而整个分发只有 3 个 case 要它（GETUPVAL/SETUPVAL/
  /// CLOSURE）。以前写在函数头 = 每条指令都付一次，MOVE/LOADI 也付。
  auto closure = [&]() { return cl_value(&vm.s(ci.func)); };
  auto upval_value = [&](int idx) -> Value {
    const UpVal* uv = closure()->upvals[idx];
    return state::uv_ref(uv);  // 开态按 owner 线程栈解析（协程安全）
  };
  /// 同一件事但交回**槽引用**。为什么要有第二份：报错路径的 varinfo 是按
  /// **身份**（地址）比对上值的，传副本进去它就报不出 "(upvalue '_ENV')"。
  /// 只在"拿到引用后立刻用完、中间不扩栈"的地方用（OP_GETTABUP 是范例）。
  auto upval_ref = [&](int idx) -> Value& {
    return state::uv_ref(closure()->upvals[static_cast<std::size_t>(idx)]);
  };
  auto docondjump = [&](bool cond) {
    if (cond != static_cast<bool>(P::get_k(i)))
      pc++;  // 跳过伴随 JMP（不写 ci.pc：这条路上没有能报错的调用）
    else {
      pc += P::get_sj(code[pc]) + 1;
      ci.pc = pc;  // 回边可能被中断，错误位置要指向跳转后的指令
      check_interrupt(vm);  // 条件跳转的"跳了"那一支是回边的候选
    }
  };
  // 原始算术：int/int → int；number/number → float；否则落到伴随 MMBIN。
  // 两条路各有一个 `*_arith_fast`：op 在调用点是编译期常量，走 fast 就能折成
  // 一条算术指令；fast 说"这格有边界"才付一次 `*_arith_rt` 的调用（要报错的
  // 形状全在那边）。**`ci.pc++` 的位置照抄参考**（arith_opi 先 pc++ 再算），
  // 报错位置才指对。
  auto op_arith = [&](int luaop) {
    const Value* v1 = &vm.s(ci.base + b);
    const Value* v2 = &vm.s(ci.base + c);
    if (is_integer(v1) && is_integer(v2)) {
      pc++;
      std::int64_t r = 0;
      if (M::int_arith_fast(luaop, v1->payload.i, v2->payload.i, &r))
        set_int(&vm.s(ra), r);
      else {
        ci.pc = pc;  // 报错位置 = 跳过 MMBIN 之后（参考 savepc）
        set_int(&vm.s(ra), M::int_arith_rt(vm, luaop, v1->payload.i, v2->payload.i));
      }
    } else {
      double n1 = 0, n2 = 0;
      if (to_number_ns(v1, &n1) && to_number_ns(v2, &n2)) {
        pc++;
        double rf = 0;
        if (M::num_arith_fast(luaop, n1, n2, &rf))
          set_flt(&vm.s(ra), rf);
        else {
          ci.pc = pc;
          set_flt(&vm.s(ra), M::num_arith_rt(vm, luaop, n1, n2));
        }
      }
    }
  };
  auto op_arithK = [&](int luaop) {
    const Value* v1 = &vm.s(ci.base + b);
    const Value* v2 = &k[c];  // KC(i) = k + GETARG_C
    if (is_integer(v1) && is_integer(v2)) {
      pc++;
      std::int64_t r = 0;
      if (M::int_arith_fast(luaop, v1->payload.i, v2->payload.i, &r))
        set_int(&vm.s(ra), r);
      else {
        ci.pc = pc;  // 报错位置 = 跳过 MMBIN 之后（参考 savepc）
        set_int(&vm.s(ra), M::int_arith_rt(vm, luaop, v1->payload.i, v2->payload.i));
      }
    } else {
      double n1 = 0, n2 = 0;
      if (to_number_ns(v1, &n1) && to_number_ns(v2, &n2)) {
        pc++;
        double rf = 0;
        if (M::num_arith_fast(luaop, n1, n2, &rf))
          set_flt(&vm.s(ra), rf);
        else {
          ci.pc = pc;
          set_flt(&vm.s(ra), M::num_arith_rt(vm, luaop, n1, n2));
        }
      }
    }
  };
  auto op_arithf = [&](int luaop) {  // 仅 float（DIV/POW）
    double n1 = 0, n2 = 0;
    if (to_number_ns(&vm.s(ci.base + b), &n1) && to_number_ns(&vm.s(ci.base + c), &n2)) {
      pc++;
      double rf = 0;
      if (M::num_arith_fast(luaop, n1, n2, &rf))
        set_flt(&vm.s(ra), rf);
      else {
        ci.pc = pc;
        set_flt(&vm.s(ra), M::num_arith_rt(vm, luaop, n1, n2));
      }
    }
  };
  auto op_arithfK = [&](int luaop) {
    double n1 = 0, n2 = 0;
    if (to_number_ns(&vm.s(ci.base + b), &n1) && to_number_ns(&k[c], &n2)) {
      pc++;
      double rf = 0;
      if (M::num_arith_fast(luaop, n1, n2, &rf))
        set_flt(&vm.s(ra), rf);
      else {
        ci.pc = pc;
        set_flt(&vm.s(ra), M::num_arith_rt(vm, luaop, n1, n2));
      }
    }
  };
  auto op_bitwise = [&](int luaop) {
    std::int64_t i1 = 0, i2 = 0;
    if (to_integer_ns(&vm.s(ci.base + b), &i1) &&
        to_integer_ns(&vm.s(ci.base + c), &i2)) {
      pc++;
      std::int64_t r = 0;
      if (M::int_arith_fast(luaop, i1, i2, &r))
        set_int(&vm.s(ra), r);
      else {
        ci.pc = pc;  // 报错位置 = 跳过 MMBIN 之后（参考 savepc）
        set_int(&vm.s(ra), M::int_arith_rt(vm, luaop, i1, i2));
      }
    }
  };
  auto op_bitwiseK = [&](int luaop) {
    std::int64_t i1 = 0;
    if (to_integer_ns(&vm.s(ci.base + b), &i1)) {
      pc++;
      std::int64_t r = 0;
      if (M::int_arith_fast(luaop, i1, k[c].payload.i, &r))
        set_int(&vm.s(ra), r);
      else {
        ci.pc = pc;  // 报错位置 = 跳过 MMBIN 之后（参考 savepc）
        set_int(&vm.s(ra), M::int_arith_rt(vm, luaop, i1, k[c].payload.i));
      }
    }
  };
  auto op_order = [&](bool (*raw)(VM&, const Value*, const Value*), int tm) {
    const Value* v1 = &vm.s(ra);
    const Value* v2 = &vm.s(ci.base + b);
    bool cond;
    if (is_integer(v1) && is_integer(v2))
      cond = tm == M::TmLt ? v1->payload.i < v2->payload.i
                           : v1->payload.i <= v2->payload.i;
    else if (is_number(v1) && is_number(v2))
      cond = raw(vm, v1, v2);
    else
      cond = raw(vm, v1, v2);  // 串/TM 路径在 raw 内
    docondjump(cond);
  };
  auto op_orderI = [&](bool gt) {  // LTI/LEI/GTI/GEI：ra vs sB
    const std::int64_t im = P::get_sbc(i);
    const Value* v1 = &vm.s(ra);
    bool cond;
    if (is_integer(v1)) {
      const std::int64_t x = v1->payload.i;
      cond = gt ? (P::get_op(i) == P::OP_GTI ? x > im : x >= im)
                : (P::get_op(i) == P::OP_LTI ? x < im : x <= im);
    } else if (is_float(v1)) {
      const double x = v1->payload.n, fim = static_cast<double>(im);
      cond = P::get_op(i) == P::OP_LTI   ? x < fim
             : P::get_op(i) == P::OP_LEI ? x <= fim
             : P::get_op(i) == P::OP_GTI ? x > fim
                                         : x >= fim;
    } else {
      const bool isf = P::get_c(i);  // 常量侧是否浮点（codegen 置）
      const bool flip = gt;
      cond = M::callorderi_tm(vm, v1, im, flip ? 1 : 0, isf,
                              P::get_op(i) == P::OP_LTI || P::get_op(i) == P::OP_GTI
                                  ? M::TmLt
                                  : M::TmLe);
    }
    docondjump(cond);
  };

  switch (op) {
    case P::OP_MOVE: vm.s(ra) = vm.s(ci.base + b); return;
    case P::OP_LOADI: set_int(&vm.s(ra), sbx); return;
    case P::OP_LOADF: set_flt(&vm.s(ra), static_cast<double>(sbx)); return;
    case P::OP_LOADK: vm.s(ra) = k[bx]; return;
    case P::OP_LOADKX:
      vm.s(ra) = k[P::get_ax(code[pc])];
      pc++;
      return;
    case P::OP_LOADFALSE: set_bool(&vm.s(ra), false); return;
    case P::OP_LFALSESKIP:
      set_bool(&vm.s(ra), false);
      pc++;
      return;
    case P::OP_LOADTRUE: set_bool(&vm.s(ra), true); return;
    case P::OP_LOADNIL:
      for (int j = 0; j <= b; j++) set_nil(&vm.s(ra + j));
      return;
    case P::OP_GETUPVAL: vm.s(ra) = upval_value(b); return;
    case P::OP_SETUPVAL: {
      UpVal* uv = closure()->upvals[b];
      const Value val = vm.s(ra);
      state::uv_ref(uv) = val;  // 开态写 owner 线程栈；闭态写 uv->value
      // 参考 lvm.c:1303 的 `luaC_barrier(L, uv, s2v(ra))`：黑上值收白值时把
      // 它拉回灰。分代下这是**承重**的——gengc.lua:96-105 的"协程闭包写新
      // 表进上值，随后一次 minor 不能把它收掉"就靠这条；缺了只有分代档
      // 能看见（值比对和增量档都绿）。
      if (val.is_collectable())
        vm.gc_.barrier_gc(reinterpret_cast<GCObject*>(uv),
                          reinterpret_cast<GCObject*>(gc_value(&val)));
      return;
    }
    case P::OP_GETTABUP: {
      // **上值槽的引用**而不是副本：_ENV 是 nil 时参考报
      // "attempt to index a nil value (upvalue '_ENV')"，传副本就退化成无名
      // （波 3 实测：load(f,"c","bt",nil) 之后取全局就是这个形状）。
      Value& upv = upval_ref(b);
      const Value key = k[c];
      if (is_table(&upv)) {
        if (const Value* v =
                vm.gc_.t_get(obj::gco2t(gc_value(&upv)), key);
            v != nullptr) {
          vm.s(ra) = *v;
          return;
        }
      }
      // 被闭包捕获的外部值（`local b = body_of(...)` 之后 `b.hp`）编译成
      // GETTABUP，不是 GETFIELD；两条都要接内联缓存，否则"用闭包/函数包一层"
      // 就把快路径绕过去了（实测 12ns → 89ns 的差别）。
      if (vm.extern_get_fn != nullptr && is_extern_value(upv) &&
          vm.extern_get_fn(vm, ci.p, pc - 1, upv, key, vm.s(ra)))
        return;
      M::finishget(vm, &upv, &key, ra);
      return;
    }
    case P::OP_GETTABLE: {
      const int rb = ci.base + b;
      const Value* key = &vm.s(ci.base + c);
      if (is_integer(key)) {  // fastgeti
        if (is_table(&vm.s(rb))) {
          const std::int64_t kk = key->payload.i;
          auto* h = obj::gco2t(gc_value(&vm.s(rb)));
          if (kk >= 0 && static_cast<std::uint64_t>(kk) < h->asize) {
            const Value& s = h->array[kk];
            // **tagisempty 而不是 is_nil**：弱值表清除数组条目写的是 VEMPTY
            // （gc.cppm 的 clear_by_values 照抄 lgc.c:818），这里判错就会
            // "条目收掉了还读得到"。第八批的 weakdiff 抓到的——同判据的六处在
            // gc.cppm，这第七处在 VM 的 GETTABLE 快路径上。
            if (!is_empty(&s)) { vm.s(ra) = s; return; }
          }
        }
      }
      if (is_table(&vm.s(rb))) {
        if (const Value* v =
                vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(rb))), *key);
            v != nullptr) {
          vm.s(ra) = *v;
          return;
        }
      }
      M::finishget(vm, &vm.s(rb), key, ra);
      return;
    }
    case P::OP_GETI: {
      const int rb = ci.base + b;
      Value key;
      set_int(&key, c);
      if (is_table(&vm.s(rb))) {
        if (const Value* v = vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(rb))), key);
            v != nullptr) {
          vm.s(ra) = *v;
          return;
        }
      }
      M::finishget(vm, &vm.s(rb), &key, ra);  // 传栈槽：varinfo 可追变量名
      return;
    }
    case P::OP_GETFIELD: {
      const int rb = ci.base + b;
      const Value key = k[c];
      if (is_table(&vm.s(rb))) {
        if (const Value* v =
                vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(rb))), key);
            v != nullptr) {
          vm.s(ra) = *v;
          return;
        }
      }
      // 外部字段访问的内联缓存（lua.ffi 安装；没有外部类型时恒 nullptr）。
      // false = 完全交回通用路径，错误文案与位置仍由 __index 负责。
      if (vm.extern_get_fn != nullptr && is_extern_value(vm.s(rb)) &&
          vm.extern_get_fn(vm, ci.p, pc - 1, vm.s(rb), key, vm.s(ra)))
        return;
      M::finishget(vm, &vm.s(rb), &key, ra);
      return;
    }
    case P::OP_SETTABUP: {
      // **用引用而不是副本**：报错路径的 varinfo 按**地址**认上值（getupvalname
      // 拿 o 和 uv_ref(uv) 比身份）。传副本进来身份比对必失败，退到"寄存器"
      // 分支又不成立 ⇒ 消息里没有 "(upvalue 'a')"。errors.lua:169 一类的
      // `a.x = 1`（a 是 nil 上值）实测丢名字。
      Value& upv = upval_ref(a);
      const Value key = k[b];  // KB = k + GETARG_B（lvm.c:1112，非 Bx）
      const Value* val = P::get_k(i) ? &k[c] : &vm.s(ci.base + c);
      if (is_table(&upv) &&
          vm.gc_.t_set_existing(obj::gco2t(gc_value(&upv)), key, *val))
        return;
      if (vm.extern_set_fn != nullptr && is_extern_value(upv) &&
          vm.extern_set_fn(vm, ci.p, pc - 1, upv, key, *val))
        return;
      M::finishset(vm, &upv, &key, val);
      return;
    }
    case P::OP_SETTABLE: {
      const int rb = ci.base + b;
      const Value* key = &vm.s(rb);
      const Value* val = P::get_k(i) ? &k[c] : &vm.s(ci.base + c);
      if (is_table(&vm.s(ra)) &&
          vm.gc_.t_set_existing(obj::gco2t(gc_value(&vm.s(ra))), *key, *val))
        return;  // 键已存在：覆盖（pset HOK）
      M::finishset(vm, &vm.s(ra), key, val);  // 新键/非表：查 __newindex
      return;
    }
    case P::OP_SETI: {
      const Value* val = P::get_k(i) ? &k[c] : &vm.s(ci.base + c);
      Value key;
      set_int(&key, b);
      if (is_table(&vm.s(ra)) &&
          vm.gc_.t_set_existing(obj::gco2t(gc_value(&vm.s(ra))), key, *val))
        return;
      M::finishset(vm, &vm.s(ra), &key, val);
      return;
    }
    case P::OP_SETFIELD: {
      const Value key = k[b];
      const Value* val = P::get_k(i) ? &k[c] : &vm.s(ci.base + c);
      if (is_table(&vm.s(ra)) &&
          vm.gc_.t_set_existing(obj::gco2t(gc_value(&vm.s(ra))), key, *val))
        return;
      // 外部字段写：只处理"能无错误完成"的形状；其余交回通用 __newindex，
      // 由它报 "cannot assign to ..." / 类型不匹配等原有文案。
      if (vm.extern_set_fn != nullptr && is_extern_value(vm.s(ra)) &&
          vm.extern_set_fn(vm, ci.p, pc - 1, vm.s(ra), key, *val))
        return;
      M::finishset(vm, &vm.s(ra), &key, val);
      return;
    }
    case P::OP_NEWTABLE: {
      unsigned hb = P::get_vb(i);
      unsigned asz = P::get_vc(i);
      if (hb > 0) hb = 1u << (hb - 1);
      // **EXTRAARG 是无条件消费的**，`k` 只说"高位非零"：`luaK_settablesize`
      // 每次都写 `*(inst+1) = EXTRAARG`（本文件 code 侧），参考 lvm.c:1425 的
      // `pc++` 也在 `if (TESTARG_k(i))` **外面**。本侧以前只在 k 时跳 ⇒ k=0 时
      // EXTRAARG 被当成一条真指令取指分发，落到下面那个"永不执行"的空 case。
      // 代价有两层：① 每个表构造白跑一次分发；② **计数钩子多数一条指令**——
      // `local t = {1,2,3}` 两侧指令数就差 1/11（tools/perf/instr_audit.py 实测
      // newtable 格 +9.08%，是它抓出来的第一条语义偏差）。
      // 对照：**SETLIST 的 EXTRAARG 是条件发射**（lcode.c:1903 的 else 分支），
      // 所以那边按 k 跳是对的，两条不许一起改。
      if (P::get_k(i)) asz += P::get_ax(code[pc]) * (P::kMaxArgVC + 1);
      pc++;  // 跳过 EXTRAARG（无条件，与参考同形）
      ci.pc = pc;  // new_table 可能 OOM 报错
      auto* t = vm.gc_.new_table(asz, hb);
      set_gc(&vm.s(ra), reinterpret_cast<GCObject*>(t));
      vm.top() = ra + 1;
      // **lvm.c:1431 的 checkGC 在 OP_NEWTABLE，不在 OP_SETLIST**（以前放错了
      // 一格）。少了它，`repeat u = {} until finish` 这种"靠分配推进 GC、
      // 等 __gc 置位"的循环永远等不到终结器（实测 gc.lua/db.lua 直接挂死；
      // 参考 292 次分配就结束）。
      vm.gc_.check_gc();
      return;
    }
    case P::OP_SELF: {
      const int rb = ci.base + b;
      const Value key = k[c];
      vm.s(ra + 1) = vm.s(rb);
      if (is_table(&vm.s(rb))) {
        if (const Value* v =
                vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(rb))), key);
            v != nullptr) {
          vm.s(ra) = *v;
          return;
        }
      }
      M::finishget(vm, &vm.s(rb), &key, ra);
      return;
    }
    case P::OP_ADD: op_arith(M::OpAdd); return;
    case P::OP_SUB: op_arith(M::OpSub); return;
    case P::OP_MUL: op_arith(M::OpMul); return;
    case P::OP_MOD: op_arith(M::OpMod); return;
    case P::OP_POW: op_arithf(M::OpPow); return;
    case P::OP_DIV: op_arithf(M::OpDiv); return;
    case P::OP_IDIV: op_arith(M::OpIdiv); return;
    case P::OP_BAND: op_bitwise(M::OpBand); return;
    case P::OP_BOR: op_bitwise(M::OpBor); return;
    case P::OP_BXOR: op_bitwise(M::OpBxor); return;
    case P::OP_SHL: op_bitwise(M::OpShl); return;
    case P::OP_SHR: op_bitwise(M::OpShr); return;
    case P::OP_ADDI: {  // op_arithI
      const std::int64_t imm = P::get_scc(i);
      const Value* v1 = &vm.s(ci.base + b);
      if (is_integer(v1)) {
        pc++;
        ci.pc = pc;
        set_int(&vm.s(ra), M::int_arith_rt(vm, M::OpAdd, v1->payload.i, imm));
      } else if (is_float(v1)) {
        pc++;
        ci.pc = pc;
        set_flt(&vm.s(ra), M::num_arith_rt(vm, M::OpAdd, v1->payload.n,
                                           static_cast<double>(imm)));
      }
      return;
    }
    case P::OP_ADDK: op_arithK(M::OpAdd); return;
    case P::OP_SUBK: op_arithK(M::OpSub); return;
    case P::OP_MULK: op_arithK(M::OpMul); return;
    case P::OP_MODK: op_arithK(M::OpMod); return;
    case P::OP_POWK: op_arithfK(M::OpPow); return;
    case P::OP_DIVK: op_arithfK(M::OpDiv); return;
    case P::OP_IDIVK: op_arithK(M::OpIdiv); return;
    case P::OP_BANDK: op_bitwiseK(M::OpBand); return;
    case P::OP_BORK: op_bitwiseK(M::OpBor); return;
    case P::OP_BXORK: op_bitwiseK(M::OpBxor); return;
    case P::OP_SHLI: {  // 1 << rb
      std::int64_t ib = 0;
      if (to_integer_ns(&vm.s(ci.base + b), &ib)) {
        pc++;
        set_int(&vm.s(ra), M::shiftl(P::get_scc(i), ib));
      }
      return;
    }
    case P::OP_SHRI: {  // rb >> 1
      std::int64_t ib = 0;
      if (to_integer_ns(&vm.s(ci.base + b), &ib)) {
        pc++;
        set_int(&vm.s(ra), M::shiftl(ib, -static_cast<std::int64_t>(P::get_scc(i))));
      }
      return;
    }
    case P::OP_UNM: {
      const Value* rb = &vm.s(ci.base + b);
      if (is_integer(rb)) {
        set_int(&vm.s(ra), -rb->payload.i);
        return;
      }
      if (is_float(rb)) {
        set_flt(&vm.s(ra), -rb->payload.n);
        return;
      }
      M::trybin_tm(vm, rb, rb, ra, M::TmUnm);
      return;
    }
    case P::OP_BNOT: {
      const Value* rb = &vm.s(ci.base + b);
      std::int64_t ib = 0;
      if (to_integer_ns(rb, &ib)) {
        set_int(&vm.s(ra), ~ib);
        return;
      }
      M::trybin_tm(vm, rb, rb, ra, M::TmBnot);
      return;
    }
    case P::OP_NOT: set_bool(&vm.s(ra), is_false(&vm.s(ci.base + b))); return;
    case P::OP_LEN: objlen(vm, ra, &vm.s(ci.base + b)); return;
    case P::OP_CONCAT:
      vm.top() = ra + b;
      concat(vm, b);
      vm.gc_.check_gc();  // lvm.c:1637：拼出来的串已在栈上，可以扫了
      return;
    case P::OP_CLOSE:
      vm.close_upvals(ra);
      ci.close_level = ra;  // 同上：__close 里 yield 后重入本帧续关（关完
      M::close_tbc(vm, ra, nullptr);  // 正常关闭：__close(obj) 1 参）
      ci.close_level = -1;  // 继续执行下一条指令即可，无需补做什么
      return;
    case P::OP_TBC:
      M::register_tbc(vm, ra);  // luaF_newtbcupval
      return;
    case P::OP_JMP:
      pc += P::get_sj(i);
      ci.pc = pc;
      check_interrupt(vm);
      return;
    case P::OP_EQ: docondjump(equalobj(vm, &vm.s(ra), &vm.s(ci.base + b))); return;
    case P::OP_LT: op_order(lessthan, M::TmLt); return;
    case P::OP_LE: op_order(lessequal, M::TmLe); return;
    case P::OP_EQK: docondjump(rawequalobj(&vm.s(ra), &k[b])); return;  // KB=k[b]
    case P::OP_EQI: {
      const std::int64_t im = P::get_sbc(i);
      const Value* v = &vm.s(ra);
      bool cond;
      if (is_integer(v))
        cond = v->payload.i == im;
      else if (is_float(v))
        cond = v->payload.n == static_cast<double>(im);
      else
        cond = false;
      docondjump(cond);
      return;
    }
    case P::OP_LTI: op_orderI(false); return;
    case P::OP_LEI: op_orderI(false); return;
    case P::OP_GTI: op_orderI(true); return;
    case P::OP_GEI: op_orderI(true); return;
    case P::OP_TEST: docondjump(!is_false(&vm.s(ra))); return;
    case P::OP_TESTSET: {
      const Value* rb = &vm.s(ci.base + b);
      if (is_false(rb) == static_cast<bool>(P::get_k(i)))
        pc++;
      else {
        vm.s(ra) = *rb;
        pc += P::get_sj(code[pc]) + 1;
        ci.pc = pc;
        check_interrupt(vm);
      }
      return;
    }
    case P::OP_CALL: {
      if (b != 0) vm.top() = ra + b;  // else 前一条指令置 top（MULTRET）
      precall(vm, ra, c - 1);
      check_interrupt(vm);  // 递归里没有回边，只有 CALL —— 参考同规
      pc = kFrameChanged;   // 回外层跑被调帧（C 帧也要走 run_c）
      return;
    }
    case P::OP_TAILCALL: {
      check_interrupt(vm);  // 尾递归 = 没有回边的循环，只有 TAILCALL
      int nb = b;
      const int nparams1 = c;
      const int delta = nparams1 ? ci.nextraargs + nparams1 : 0;
      if (nb != 0)
        vm.top() = ra + nb;
      else
        nb = vm.top() - ra;
      if (P::get_k(i)) vm.close_upvals(ci.base);  // TESTARG_k
      for (int tries = 0;; tries++) {
        Value& fv = vm.s(ra);
        if (is_lclosure(&fv)) {
          const RProto* p = cl_value(&fv)->p;
          const int fsize = p->src->maxstacksize;
          const int nfix = p->src->numparams;
          vm.ensure(ci.func + 1 + fsize + 2);
          ci.func -= delta;
          for (int j = 0; j < nb; j++) vm.s(ci.func + j) = vm.s(ra + j);
          const int func = ci.func;
          for (; nb <= nfix; nb++) set_nil(&vm.s(func + nb));
          ci.base = func + 1;
          ci.top = func + 1 + fsize;
          ci.p = p;
          ci.code = p->src->code.data();  // 复用帧：派生指针跟着 p 一起换
          ci.k = p->k.data();
          ci.pc = 0;
          // **不许改 nresults**：尾调用复用本帧，`nresults` 是**调用方要几个
          // 结果**（参考 luaD_pretailcall 的 Lua 分支从头到尾没碰 ci->nresults）。
          // 改成 kMultRet 会让 poscall 走"全收"分支 ⇒ 少返回值时不再补 nil，
          // 调用方的槽里留着上一个表达式的旧值（实测
          // `local a,b,c = t(3)` 得 1 2 1，参考 1 2 nil；vararg.lua:101 与
          // locals.lua:389 同一根因）。
          ci.is_c = false;
          ci.cf = nullptr;
          ci.nextraargs = 0;
          // 参考 `ci->callstatus |= CIST_TAIL`（luaD_pretailcall 的 Lua 分支，
          // ldo.c:695，全参考**只有这一处**置它）。复用帧就地改写，所以
          // `=` 与 `|=` 等价；新帧由 CallInfo 的默认成员初值给 false。
          ci.tail = true;
          vm.top() = func + nb;
          // 参考：luaD_pretailcall 返回 -1 之后 `goto startfunc` ⇒ 尾调用的
          // 事件是 **tail call** 而不是 call（luaG_tracecall 读 CIST_TAIL 分流）。
          hook::trace_call(vm, ci);
          pc = kFrameChanged;  // 同一 CallInfo、新的 proto：回外层重新取 code/k/pc
          return;
        }
        if (is_cclosure(&fv) || is_lcfunction(&fv)) {
          // 参考 precallC：尾调用 C 函数**同样推 CI**（只有 Lua 被调用者复用
          // 本帧）。省掉这个 CI 会让 ci.func 与真实帧不符——yield 穿过 pcall
          // 后续延的落点、poscall 的结果位全错（M5c-2 由 p06b 抓出）。
          // nccmt 传 tries：luaD_pretailcall 的 status 是**就地累加**的，本环
          // 穿透了几个 __call，新 C 帧就记几个（老帧的计数不带过来——上面那个
          // Lua 分支更绝，参考连 status 都不用，复用帧保留原计数）。
          const int n = vmcall(vm, ra, nb - 1, kMultRet, tries);
          ci.func -= delta;  // 恢复 'func'（vararg 的虚 func）
          poscall(vm, n);    // 收尾调用方：结果移到 caller 的 func
          pc = kFrameChanged;  // 本帧已被 poscall 弹掉
          return;
        }
        if (tries >= 15) vm.error("'__call' chain too long");  // MAX_CCMT 4 位
        vm.tryfunc_fn(vm, ra);
        nb++;
      }
    }
    case P::OP_RETURN: {
      int n = b - 1;
      const int nparams1 = c;
      if (n < 0) n = vm.top() - ra;
      if (P::get_k(i)) {  // 需关上值 + 跑本帧 <close> 的 __close（CLOSEKTOP）
        if (vm.top() < ci.top) vm.top() = ci.top;
        vm.close_upvals(ci.base);
        // 先立"卡在关闭中"再关：__close 里 yield 展开后，重入本帧能续关
        // 并补做这个 return（参考 moveresults 的 CIST_CLSRET + u2.nres）
        ci.close_level = ci.base;
        ci.ret_ra = ra;
        ci.ret_n = n;
        ci.ret_np1 = nparams1;
        M::close_tbc(vm, ci.base, nullptr);
        finish_return(vm, ci);
        pc = kFrameChanged;
        return;
      }
      if (nparams1) ci.func -= ci.nextraargs + nparams1;  // 虚 func
      vm.top() = ra + n;
      poscall(vm, n);
      pc = kFrameChanged;
      return;
    }
    case P::OP_RETURN0: {
      if (vm.cur->thread.hookmask != 0) {  // 参考 lvm.c:1209：有钩子就走慢路
        vm.top() = ra;                     // 快路不推 poscall ⇒ RET 钩子发不出
        poscall(vm, 0);                    // "no hurry..."：结果由 moveresults 摆
        pc = kFrameChanged;
        return;
      }
      int nres = ci.nresults;  // kMultRet(-1)：循环 nres>0 不补位 = 返 0 值
      const int func = ci.func;
      vm.cis().pop_back();
      vm.top() = func;
      for (; nres > 0; nres--) {
        set_nil(&vm.s(vm.top()));
        vm.top()++;
      }
      pc = kFrameChanged;
      return;
    }
    case P::OP_RETURN1: {
      if (vm.cur->thread.hookmask != 0) {  // 同上（参考 lvm.c:1224）
        vm.top() = ra + 1;
        poscall(vm, 1);
        pc = kFrameChanged;
        return;
      }
      int nres = ci.nresults;  // kMultRet(-1)：返 1 值（补位循环 nres>1 不跑）
      const int func = ci.func;
      const Value v = vm.s(ra);
      vm.cis().pop_back();
      if (nres == 0) {
        vm.top() = func;
        pc = kFrameChanged;
        return;
      }
      vm.s(func) = v;
      vm.top() = func + 1;
      for (; nres > 1; nres--) {
        set_nil(&vm.s(vm.top()));
        vm.top()++;
      }
      pc = kFrameChanged;
      return;
    }
    case P::OP_FORLOOP: {
      if (is_integer(&vm.s(ra + 1))) {
        auto count = static_cast<std::uint64_t>(vm.s(ra).payload.i);
        if (count > 0) {
          const std::int64_t step = vm.s(ra + 1).payload.i;
          const std::int64_t idx = vm.s(ra + 2).payload.i;
          set_int(&vm.s(ra), static_cast<std::int64_t>(count - 1));
          set_int(&vm.s(ra + 2), static_cast<std::int64_t>(
                                     static_cast<std::uint64_t>(idx) +
                                     static_cast<std::uint64_t>(step)));
          pc -= bx;
        }
      } else if (floatforloop(vm, ra)) {
        pc -= bx;
      }
      ci.pc = pc;  // 回边：中断/报错的位置必须指向跳转后的指令
      check_interrupt(vm);  // 参考：FORLOOP 结尾 updatetrap「allows a signal to break the loop」
      return;
    }
    case P::OP_FORPREP:
      // forprep 可能报错（'for' 初值不是数字），位置 = 本条指令
      if (forprep(vm, ra)) pc += bx + 1;
      return;
    case P::OP_TFORPREP: {
      // ra: 迭代器 ra+1: 状态 ra+2: 控制 ra+3:  closing——交换控制/closing
      const Value temp = vm.s(ra + 3);
      vm.s(ra + 3) = vm.s(ra + 2);
      vm.s(ra + 2) = temp;
      M::register_tbc(vm, ra + 2);  // closing 变量登记 tbc（非 nil 时）
      pc += bx;  // 到 TFORCALL
      const Instruction ni = code[pc++];
      ci.pc = pc;  // 迭代器调用可能报错/yield
      // fallthrough: l_tforcall
      {
        const int na = P::get_a(ni);
        const int nbase = ci.base + na;
        vm.s(nbase + 5) = vm.s(nbase + 3);
        vm.s(nbase + 4) = vm.s(nbase + 1);
        vm.s(nbase + 3) = vm.s(nbase);
        vm.top() = nbase + 3 + 3;
        precall(vm, nbase + 3, P::get_c(ni));
        // 迭代器调用（可含 C）。让出必须从这里抛出去，否则 `step` 会当
        // "迭代器正常返回"接着跑后面的 TFORLOOP —— 静默错。
        if (auto r = execute(vm, vm.cis().size() - 1); !r)
          rethrow_escape(r.error());
        // 到 TFORLOOP
        const Instruction li = code[pc++];
        if (!is_nil(&vm.s(nbase + 3))) {  // 参考只判 nil
          pc -= P::get_bx(li);
          ci.pc = pc;
          check_interrupt(vm);  // 融合块里也有回边
        }
      }
      return;
    }
    case P::OP_TFORCALL: {
      vm.s(ra + 5) = vm.s(ra + 3);
      vm.s(ra + 4) = vm.s(ra + 1);
      vm.s(ra + 3) = vm.s(ra);
      vm.top() = ra + 3 + 3;
      ci.pc = pc;  // 迭代器调用可能报错/yield
      precall(vm, ra + 3, c);
      if (auto r = execute(vm, vm.cis().size() - 1); !r)  // 同上：OP_TFORCALL
        rethrow_escape(r.error());
      const Instruction li = code[pc++];
      if (!is_nil(&vm.s(ra + 3))) {
        pc -= P::get_bx(li);
        ci.pc = pc;
        check_interrupt(vm);  // 泛型 for 的后续迭代走这里（TFORPREP 是融合首轮）
      }
      return;
    }
    case P::OP_TFORLOOP:
      if (!is_nil(&vm.s(ra + 3))) {
        pc -= bx;
        ci.pc = pc;
        check_interrupt(vm);
      }
      return;
    case P::OP_SETLIST: {
      unsigned n = P::get_vb(i);
      unsigned last = P::get_vc(i);
      auto* h = obj::gco2t(gc_value(&vm.s(ra)));
      if (n == 0)
        n = static_cast<unsigned>(vm.top() - ra) - 1;
      else
        vm.top() = ci.top;
      last += n;
      if (P::get_k(i)) {
        last += P::get_ax(code[pc]) * (P::kMaxArgVC + 1);
        pc++;
      }
      ci.pc = pc;  // table_resize 可能分配失败
      if (last > h->asize) vm.gc_.table_resize(h, last, h->nsize);
      for (; n > 0; n--) {
        const Value val = vm.s(ra + n);
        vm.gc_.set_array(h, last - 1, val);
        last--;
      }
      return;  // 参考的 OP_SETLIST **没有** checkGC（那处在 NEWTABLE）
    }
    case P::OP_CLOSURE: {
      const RProto* sub = ci.p->p[bx];
      pushclosure(vm, *sub, *closure(), ci.base, ra);
      // 参考的 checkGC(L, c) 宏在推进 GC **之前**做 L->top = (c)：新建的闭包
      // 此刻只存在于 ra 槽，而 ra 可能还在 top 之上（活区外），不抬 top 就等于
      // "标一个还没人引用的对象"→ 直接扫掉。漏掉这一步实测让 V35 的 __close
      // 闭包凭空消失。只抬不降：本侧 top 还是原子阶段清死切片的界。
      if (vm.top() < ra + 1) vm.top() = ra + 1;
      vm.gc_.check_gc();  // lvm.c:1939
      return;
    }
    case P::OP_VARARG: {
      const int n = c - 1;
      const int vatab = P::get_k(i) ? b : -1;
      getvarargs(vm, ci, ra, n, vatab);
      return;
    }
    case P::OP_GETVARG:
      getvararg(vm, ci, ra, &vm.s(ci.base + c));
      return;
    case P::OP_VARARGPREP:
      ci.pc = pc;  // adjustvarargs 可能报错
      adjustvarargs(vm, ci, *ci.p->src);
      // 参考 lvm.c:1962：变参函数的 CALL 钩子在**调整好变参之后**补发
      // （trace_call 对变参函数提前返回，就是为了让到这里），发完把 oldpc
      // 设成 1 ⇒ 下一条指令被行钩子当成"换行了"。
      if (ci.trap) {
        hook::hook_call(vm, ci);
        vm.cur->thread.oldpc = 1;
      }
      ci.base = ci.func + 1;  // updatebase
      return;
    case P::OP_MMBIN: {
      const Instruction pi = code[pc - 2];
      const int result = ci.base + P::get_a(pi);
      M::trybin_tm(vm, &vm.s(ra), &vm.s(ci.base + b), result, c);
      return;
    }
    case P::OP_MMBINI: {
      const Instruction pi = code[pc - 2];
      const int result = ci.base + P::get_a(pi);
      M::trybini_tm(vm, &vm.s(ra), P::get_sbc(i), P::get_k(i), result, c);
      return;
    }
    case P::OP_MMBINK: {
      const Instruction pi = code[pc - 2];
      const int result = ci.base + P::get_a(pi);
      M::trybinassoc_tm(vm, &vm.s(ra), &k[b], P::get_k(i), result, c);  // KB=k[b]
      return;
    }
    case P::OP_ERRNNIL: {
      if (!is_nil(&vm.s(ra))) {
        // luaG_errnnil：kname(cl->p, bx-1)——常量是串则取名，否则 "?"
        std::string name = "?";
        // 冷路径（这是"全局已定义"的报错分支），要常量表**长度**就直接回源头拿：
        // ci.k 只是 data()，不带 size。
        if (bx > 0 && bx - 1 < static_cast<int>(ci.p->k.size()) &&
            is_string(&k[bx - 1]))
          name = std::string(vm.string_view_of(k[bx - 1]));
        vm.error("global '" + name + "' already defined");
      }
      return;
    }
    case P::OP_EXTRAARG:
      return;  // 永不执行（消费方跳过）
    default:
      vm.error(std::string("unknown opcode ") + std::to_string(op));
  }
}


/// `goto *label`（labels-as-values）是 GCC/Clang 扩展。MSVC 没有，走
/// execute 的 do_step 回退（语义不变，只是少了热分发这截）。
#if defined(__GNUC__) || defined(__clang__)
#define LUA_HAS_COMPUTED_GOTO 1
#else
#define LUA_HAS_COMPUTED_GOTO 0
#endif

#if LUA_HAS_COMPUTED_GOTO
/// 哪些 opcode 走 run_hot 的 computed-goto 热循环。表要和 run_hot 里的
/// dispatch 表保持一致；不一致的后果是"热 opcode 走了 step"（慢）或
/// "冷 opcode 进了热循环又立刻退出"（多一次函数调用），都不会错语义。
inline constexpr bool kHotOp[P::kNumOpcodes] = {
  true , true , true , true , false,  // MOVE, LOADI, LOADF, LOADK, LOADKX
  true , false, true , true , true ,  // LOADFALSE, LFALSESKIP, LOADTRUE, LOADNIL, GETUPVAL
  false, true , true , true , true ,  // SETUPVAL, GETTABUP, GETTABLE, GETI, GETFIELD
  true , false, false, true , false,  // SETTABUP, SETTABLE, SETI, SETFIELD, NEWTABLE
  false, true , true , true , true ,  // SELF, ADDI, ADDK, SUBK, MULK
  false, false, false, false, false,  // MODK, POWK, DIVK, IDIVK, BANDK
  false, false, false, false, true ,  // BORK, BXORK, SHLI, SHRI, ADD
  true , true , false, false, false,  // SUB, MUL, MOD, POW, DIV
  false, false, false, false, false,  // IDIV, BAND, BOR, BXOR, SHL
  false, false, false, false, false,  // SHR, MMBIN, MMBINI, MMBINK, UNM
  false, false, false, false, false,  // BNOT, NOT, LEN, CONCAT, CLOSE
  false, true , false, false, false,  // TBC, JMP, EQ, LT, LE
  false, false, false, false, false,  // EQK, EQI, LTI, LEI, GTI
  false, false, false, true , false,  // GEI, TEST, TESTSET, CALL, TAILCALL
  false, true , true , true , false,  // RETURN, RETURN0, RETURN1, FORLOOP, FORPREP
  false, false, false, false, false,  // TFORPREP, TFORCALL, TFORLOOP, SETLIST, CLOSURE
  false, false, false, false, false,  // VARARG, GETVARG, ERRNNIL, VARARGPREP, EXTRAARG
};

/// 热路径分发的出口。`Cold` 时 `pc` 是**指令下标**（不是下一条），
/// execute 的 do_step 用它重新取指、交给 step；`FrameChanged` 时帧已经
/// 切走（CALL/RETURN），execute 回外层重新取帧。
struct HotExit {
  std::uint32_t pc;
  /// `Cold` = 这条指令没执行（慢路径/元方法），`pc` 是**指令下标**，
  /// 交回 execute 的 do_step 用 step 跑；
  /// `FrameChanged` = 帧已切换（CALL/RETURN），回外层重新取帧。
  enum Kind : std::uint8_t { Cold, FrameChanged } kind;
};

// 热 opcode 的算术快路径。`pc++` 跳过伴随的 MMBIN，位置照抄 step 的
// op_arith（参考 arith_opi 先 pc++ 再算）；快路径失败就交回 step，
// 由它走 *_rt/元方法/报错。
#define HOT_ARITH(label, luaop)                                               \
  L_##label : {                                                               \
    const int ra = base + P::get_a(i);                                        \
    const Value* v1 = &st[base + P::get_b(i)];                                \
    const Value* v2 = &st[base + P::get_c(i)];                                \
    if (is_integer(v1) && is_integer(v2)) {                                   \
      std::int64_t r = 0;                                                     \
      if (M::int_arith_fast(luaop, v1->payload.i, v2->payload.i, &r)) {       \
        pc++;                                                                 \
        ci.pc = pc;                                                           \
        set_int(&st[ra], r);                                                  \
        goto dispatch;                                                        \
      }                                                                       \
      return {pc - 1, HotExit::Cold};                                      \
    }                                                                         \
    double n1 = 0, n2 = 0;                                                    \
    if (to_number_ns(v1, &n1) && to_number_ns(v2, &n2)) {                     \
      double rf = 0;                                                          \
      if (M::num_arith_fast(luaop, n1, n2, &rf)) {                            \
        pc++;                                                                 \
        ci.pc = pc;                                                           \
        set_flt(&st[ra], rf);                                                 \
        goto dispatch;                                                        \
      }                                                                       \
    }                                                                         \
    return {pc - 1, HotExit::Cold};                                        \
  }

#define HOT_ARITH_K(label, luaop)                                             \
  L_##label : {                                                               \
    const int ra = base + P::get_a(i);                                        \
    const Value* v1 = &st[base + P::get_b(i)];                                \
    const Value* v2 = &k[P::get_c(i)];                                        \
    if (is_integer(v1) && is_integer(v2)) {                                   \
      std::int64_t r = 0;                                                     \
      if (M::int_arith_fast(luaop, v1->payload.i, v2->payload.i, &r)) {       \
        pc++;                                                                 \
        ci.pc = pc;                                                           \
        set_int(&st[ra], r);                                                  \
        goto dispatch;                                                        \
      }                                                                       \
      return {pc - 1, HotExit::Cold};                                      \
    }                                                                         \
    double n1 = 0, n2 = 0;                                                    \
    if (to_number_ns(v1, &n1) && to_number_ns(v2, &n2)) {                     \
      double rf = 0;                                                          \
      if (M::num_arith_fast(luaop, n1, n2, &rf)) {                            \
        pc++;                                                                 \
        ci.pc = pc;                                                           \
        set_flt(&st[ra], rf);                                                 \
        goto dispatch;                                                        \
      }                                                                       \
    }                                                                         \
    return {pc - 1, HotExit::Cold};                                        \
  }

/// GC 压力/不变式自检的一步（`--gc-stress` / `--inv-check`）。**推进前必须
/// 把 top 抬到本帧顶**：参考只在 checkGC 落点扫栈，那些点上 L->top 天然覆盖
/// 全部活局部变量；任意指令边界不成立（见 execute 里的长注释）。
inline void stress_step(VM& vm, CallInfo& ci) {
  const int saved = vm.top();
  const int frame_top = ci.top;
  struct Restore {
    VM& v;
    int saved;
    ~Restore() { v.top() = saved; }
  } restore{vm, saved};
  if (saved < frame_top) vm.top() = frame_top;
  vm.gc_.inv_check();
  if (vm.gc_.stress()) vm.gc_.step();
}

/// 热 GETFIELD/GETTABUP 的键查找：短串走指针比较的 t_getstr，其余走
/// 通用 t_get。**noinline**：让 run_hot 的代码保持小（spectral 这类
/// 不用 GETFIELD 的负载对 run_hot 的布局/icache 很敏感）。
[[gnu::noinline]] inline const Value* getfield_hot(VM& vm, obj::Table* t,
                                                   const Value& key) {
  if (tt::novariant(key.tt) == tt::VSHRSTR)
    return vm.gc_.t_getstr(t, obj::gco2ts(gc_value(&key)));
  return vm.gc_.t_get(t, key);
}

/// 热 opcode 的 computed-goto 分发（GCC/Clang 的 labels-as-values 扩展）。
///
/// **只放热路径**：冷 opcode 返回 `Cold`，由 execute 的 do_step 交给 `step`
/// 跑一条，然后重新进入这里。这样这个函数的活跃值少，`pc`/`st`/`base` 才能
/// 留在寄存器里——上一轮实测 `step` 太大，clang 把 pc 溢出到栈上，循环携带链
/// 变成一次 store→load 转发（每指令约 5 周期）。
///
/// `st` 是栈数据指针的缓存：热 opcode 不扩栈（t_get/算术都不分配），所以
/// 在 `run_hot` 的生命周期内稳定；`stress` 块里的终结器可能扩栈，块后刷新。
/// `base` 是帧基址：帧内只有 VARARGPREP/TAILCALL 会改它，两者都是冷路径
/// （返回 `Cold`，execute 重进时重新读 ci.base）。
///
/// **热分支是 step 对应 case 的复制**：改一边必须改另一边。差分网（vmdiff/
/// m8diff/clidiff/dbgdiff）和 negctl 的 `hot-add-becomes-sub` 钉住"热路径真的
/// 在跑、且语义与 step 一致"。
inline HotExit run_hot(VM& vm, CallInfo& ci, std::uint32_t pc,
                       const Instruction* code, const Value* k, bool stress) {
  Instruction i;
  int base = ci.base;  // 帧基址；VARARGPREP 是冷路径，重进时重读
  Value* st = vm.cur->thread.stack.data();
  // 按 OpCode 枚举顺序；没实现的一律 L_slow（交给 step）。
  static const void* const tab[P::kNumOpcodes] = {
    &&L_move,          // MOVE
    &&L_loadi,         // LOADI
    &&L_loadf,         // LOADF
    &&L_loadk,         // LOADK
    &&L_slow,          // LOADKX
    &&L_loadfalse,     // LOADFALSE
    &&L_slow,          // LFALSESKIP
    &&L_loadtrue,      // LOADTRUE
    &&L_loadnil,       // LOADNIL
    &&L_getupval,      // GETUPVAL
    &&L_slow,          // SETUPVAL
    &&L_gettabup,      // GETTABUP
    &&L_gettable,      // GETTABLE
    &&L_geti,          // GETI
    &&L_getfield,      // GETFIELD
    &&L_settabup,      // SETTABUP
    &&L_slow,          // SETTABLE
    &&L_slow,          // SETI
    &&L_setfield,      // SETFIELD
    &&L_slow,          // NEWTABLE
    &&L_slow,          // SELF
    &&L_addi,          // ADDI
    &&L_addk,          // ADDK
    &&L_subk,          // SUBK
    &&L_mulk,          // MULK
    &&L_slow,          // MODK
    &&L_slow,          // POWK
    &&L_slow,          // DIVK
    &&L_slow,          // IDIVK
    &&L_slow,          // BANDK
    &&L_slow,          // BORK
    &&L_slow,          // BXORK
    &&L_slow,          // SHLI
    &&L_slow,          // SHRI
    &&L_add,           // ADD
    &&L_sub,           // SUB
    &&L_mul,           // MUL
    &&L_slow,          // MOD
    &&L_slow,          // POW
    &&L_slow,          // DIV
    &&L_slow,          // IDIV
    &&L_slow,          // BAND
    &&L_slow,          // BOR
    &&L_slow,          // BXOR
    &&L_slow,          // SHL
    &&L_slow,          // SHR
    &&L_slow,          // MMBIN
    &&L_slow,          // MMBINI
    &&L_slow,          // MMBINK
    &&L_slow,          // UNM
    &&L_slow,          // BNOT
    &&L_slow,          // NOT
    &&L_slow,          // LEN
    &&L_slow,          // CONCAT
    &&L_slow,          // CLOSE
    &&L_slow,          // TBC
    &&L_jmp,           // JMP
    &&L_slow,          // EQ
    &&L_slow,          // LT
    &&L_slow,          // LE
    &&L_slow,          // EQK
    &&L_slow,          // EQI
    &&L_slow,          // LTI
    &&L_slow,          // LEI
    &&L_slow,          // GTI
    &&L_slow,          // GEI
    &&L_slow,          // TEST
    &&L_slow,          // TESTSET
    &&L_call,          // CALL
    &&L_slow,          // TAILCALL
    &&L_slow,          // RETURN
    &&L_return0,          // RETURN0
    &&L_return1,          // RETURN1
    &&L_forloop,       // FORLOOP
    &&L_slow,          // FORPREP
    &&L_slow,          // TFORPREP
    &&L_slow,          // TFORCALL
    &&L_slow,          // TFORLOOP
    &&L_slow,          // SETLIST
    &&L_slow,          // CLOSURE
    &&L_slow,          // VARARG
    &&L_slow,          // GETVARG
    &&L_slow,          // ERRNNIL
    &&L_slow,          // VARARGPREP
    &&L_slow,          // EXTRAARG
  };
 dispatch:
  if (stress) [[unlikely]] {
    stress_step(vm, ci);
    st = vm.cur->thread.stack.data();  // 终结器可能扩栈
  }
  i = code[pc];
  pc = pc + 1;
  ci.pc = pc;
  goto *tab[P::get_op(i)];

 L_move:
  st[base + P::get_a(i)] = st[base + P::get_b(i)];
  goto dispatch;
 L_loadi:
  set_int(&st[base + P::get_a(i)], P::get_sbx(i));
  goto dispatch;
 L_loadf:
  set_flt(&st[base + P::get_a(i)], static_cast<double>(P::get_sbx(i)));
  goto dispatch;
 L_loadk:
  st[base + P::get_a(i)] = k[P::get_bx(i)];
  goto dispatch;
 L_loadfalse:
  set_bool(&st[base + P::get_a(i)], false);
  goto dispatch;
 L_loadtrue:
  set_bool(&st[base + P::get_a(i)], true);
  goto dispatch;
 L_loadnil:
  for (int j = 0; j <= P::get_b(i); j++)
    set_nil(&st[base + P::get_a(i) + j]);
  goto dispatch;
 L_geti: {
  const int rb = base + P::get_b(i);
  Value key;
  set_int(&key, P::get_c(i));
  if (is_table(&st[rb])) {
    if (const Value* v =
            vm.gc_.t_get(obj::gco2t(gc_value(&st[rb])), key);
        v != nullptr) {
      st[base + P::get_a(i)] = *v;
      goto dispatch;
    }
  }
  return {pc - 1, HotExit::Cold};
 }
 L_gettable: {
  const int rb = base + P::get_b(i);
  const Value* key = &st[base + P::get_c(i)];
  if (is_integer(key)) {  // fastgeti
    if (is_table(&st[rb])) {
      const std::int64_t kk = key->payload.i;
      auto* h = obj::gco2t(gc_value(&st[rb]));
      if (kk >= 0 && static_cast<std::uint64_t>(kk) < h->asize) {
        const Value& s = h->array[kk];
        if (!is_empty(&s)) {
          st[base + P::get_a(i)] = s;
          goto dispatch;
        }
      }
    }
  }
  if (is_table(&st[rb])) {
    if (const Value* v =
            vm.gc_.t_get(obj::gco2t(gc_value(&st[rb])), *key);
        v != nullptr) {
      st[base + P::get_a(i)] = *v;
      goto dispatch;
    }
  }
  return {pc - 1, HotExit::Cold};
 }
 HOT_ARITH(add, M::OpAdd)
 HOT_ARITH(sub, M::OpSub)
 HOT_ARITH(mul, M::OpMul)
 L_jmp:
  pc += P::get_sj(i);
  ci.pc = pc;
  check_interrupt(vm);
  goto dispatch;
 L_forloop: {
  const int ra = base + P::get_a(i);
  if (is_integer(&st[ra + 1])) {
    auto count = static_cast<std::uint64_t>(st[ra].payload.i);
    if (count > 0) {
      const std::int64_t step = st[ra + 1].payload.i;
      const std::int64_t idx = st[ra + 2].payload.i;
      set_int(&st[ra], static_cast<std::int64_t>(count - 1));
      set_int(&st[ra + 2],
              static_cast<std::int64_t>(static_cast<std::uint64_t>(idx) +
                                        static_cast<std::uint64_t>(step)));
      pc -= P::get_bx(i);
    }
  } else {
    return {pc - 1, HotExit::Cold};  // floatforloop 在 step
  }
  ci.pc = pc;
  check_interrupt(vm);
  goto dispatch;
 }
 L_addi: {  // op_arithI
  const int ra = base + P::get_a(i);
  const Value* v1 = &st[base + P::get_b(i)];
  const std::int64_t imm = P::get_scc(i);
  if (is_integer(v1)) {
    std::int64_t r = 0;
    if (M::int_arith_fast(M::OpAdd, v1->payload.i, imm, &r)) {
      pc++;
      ci.pc = pc;
      set_int(&st[ra], r);
      goto dispatch;
    }
    return {pc - 1, HotExit::Cold};
  }
  if (is_float(v1)) {
    double rf = 0;
    if (M::num_arith_fast(M::OpAdd, v1->payload.n,
                          static_cast<double>(imm), &rf)) {
      pc++;
      ci.pc = pc;
      set_flt(&st[ra], rf);
      goto dispatch;
    }
  }
  return {pc - 1, HotExit::Cold};
 }
 HOT_ARITH_K(addk, M::OpAdd)
 HOT_ARITH_K(subk, M::OpSub)
 HOT_ARITH_K(mulk, M::OpMul)
 L_call: {
  const int ra = base + P::get_a(i);
  if (P::get_b(i) != 0) vm.top() = ra + P::get_b(i);
  precall(vm, ra, P::get_c(i) - 1);
  check_interrupt(vm);  // 递归里没有回边，只有 CALL —— 参考同规
  return {pc, HotExit::FrameChanged};
 }
 L_return0: {
  if (vm.cur->thread.hookmask != 0)
    return {pc - 1, HotExit::Cold};  // 有钩子：poscall 要发 RET 事件
  int nres = ci.nresults;
  const int func = ci.func;
  vm.cis().pop_back();
  vm.top() = func;
  for (; nres > 0; nres--) {
    set_nil(&vm.s(vm.top()));
    vm.top()++;
  }
  return {pc, HotExit::FrameChanged};
 }
 L_return1: {
  if (vm.cur->thread.hookmask != 0) return {pc - 1, HotExit::Cold};
  int nres = ci.nresults;
  const int func = ci.func;
  const Value v = vm.s(base + P::get_a(i));
  vm.cis().pop_back();
  if (nres == 0) {
    vm.top() = func;
    return {pc, HotExit::FrameChanged};
  }
  vm.s(func) = v;
  vm.top() = func + 1;
  for (; nres > 1; nres--) {
    set_nil(&vm.s(vm.top()));
    vm.top()++;
  }
  return {pc, HotExit::FrameChanged};
 }
 L_getupval: {
  // 读上值：`closure->upvals[b]`，开态解析到 owner 栈。nbody 的 `bodies`/
  // `math` 都是上值，这条在真实代码里很热。
  const UpVal* uv = cl_value(&st[base - 1])->upvals[P::get_b(i)];
  st[base + P::get_a(i)] = state::uv_ref(uv);
  goto dispatch;
 }
 L_gettabup: {
  // 全局访问（`_ENV` 是普通表）走短串快路径：这是真实脚本里最高频的
  // 表查找形状。缺席/元方法/非表交给 step 的 finishget。
  const int ra = base + P::get_a(i);
  const UpVal* uv = cl_value(&st[base - 1])->upvals[P::get_b(i)];
  const Value& upv = state::uv_ref(uv);
  const Value key = k[P::get_c(i)];
  if (is_table(&upv)) {
    const Value* v =
        getfield_hot(vm, obj::gco2t(gc_value(&upv)), key);
    if (v != nullptr) {
      st[ra] = *v;
      goto dispatch;
    }
  }
  if (vm.extern_get_fn != nullptr && is_extern_value(upv) &&
      vm.extern_get_fn(vm, ci.p, pc - 1, upv, key, st[ra]))
    goto dispatch;
  return {pc - 1, HotExit::Cold};  // finishget 在 step
 }
 L_getfield: {
  const int rb = base + P::get_b(i);
  const Value key = k[P::get_c(i)];
  if (is_table(&st[rb])) {
    const Value* v =
        getfield_hot(vm, obj::gco2t(gc_value(&st[rb])), key);
    if (v != nullptr) {
      st[base + P::get_a(i)] = *v;
      goto dispatch;
    }
  }
  // 外部值的字段读：命中内联缓存就只剩一次类型 id/元表检查 + 固定偏移读。
  // false = 交回 step 的 finishget（元方法/报错/boxed 分配都在那边）。
  if (vm.extern_get_fn != nullptr && is_extern_value(st[rb]) &&
      vm.extern_get_fn(vm, ci.p, pc - 1, st[rb], key,
                       st[base + P::get_a(i)]))
    goto dispatch;
  return {pc - 1, HotExit::Cold};  // finishget（元方法/报错）在 step
 }
 L_settabup: {
  Value& upv =
      state::uv_ref(cl_value(&st[base - 1])->upvals[P::get_a(i)]);
  const Value key = k[P::get_b(i)];
  const Value* val = P::get_k(i) ? &k[P::get_c(i)] : &st[base + P::get_c(i)];
  if (is_table(&upv)) {
    if (vm.gc_.t_set_existing(obj::gco2t(gc_value(&upv)), key, *val))
      goto dispatch;
  } else if (vm.extern_set_fn != nullptr && is_extern_value(upv) &&
             vm.extern_set_fn(vm, ci.p, pc - 1, upv, key, *val)) {
    goto dispatch;
  }
  return {pc - 1, HotExit::Cold};  // 新键/__newindex/报错在 step
 }
 L_setfield: {
  const int ra = base + P::get_a(i);
  const Value key = k[P::get_b(i)];
  const Value* val = P::get_k(i) ? &k[P::get_c(i)] : &st[base + P::get_c(i)];
  if (is_table(&st[ra])) {
    if (vm.gc_.t_set_existing(obj::gco2t(gc_value(&st[ra])), key, *val))
      goto dispatch;
  } else if (vm.extern_set_fn != nullptr && is_extern_value(st[ra]) &&
             vm.extern_set_fn(vm, ci.p, pc - 1, st[ra], key, *val)) {
    goto dispatch;
  }
  return {pc - 1, HotExit::Cold};  // 新键/__newindex/报错在 step
 }
 L_slow:
  // 冷 opcode：交回 execute 用 step 跑。**返回指令下标（pc-1）**，让 execute
  // 的 do_step 用同一条路径取指；step 因此只有一个调用点，才能像原来一样
  // 内联进 execute（多一个调用点 clang 就把 lambda 全部 outline，nbody/trees
  // 实测慢 15–50%）。
  return {pc - 1, HotExit::Cold};
}
#undef HOT_ARITH
#undef HOT_ARITH_K
#endif  // LUA_HAS_COMPUTED_GOTO

/// 预算耗尽之后，"把错误交回脚本"这件事**本身就是逃逸**。
///
/// 为什么必须拦：`pcall` 接住预算错误之后脚本会继续跑，而预算已经耗尽 ⇒
/// 下一条指令再抛 ⇒ 再被接住。`while true do pcall(f) end` 于是变成
/// **每次只执行一条指令的永久挂死**——比不限预算更糟，因为它看起来像活着。
/// 一条能被接住的资源上限等于没有上限。
///
/// 查的是 VM 上的**粘滞标志**而不是异常的 reason：错误值可能已经被 `__close`
/// 换过一手（`close_at_boundary` 的循环就是干这个的），reason 传不到投递点，
/// 而"本次入口已耗尽"这个事实与错误对象是什么无关。
inline void retrip_if_budget(VM& vm, int errslot) {
  if (!vm.budget_tripped) return;
  throw Raise{SlotIndex{errslot}, DeoptReason::Budget};
}

/// pcall 收口的关闭阶段：关掉被弹掉帧里剩余的 <close>（错误值作 __close 的
/// 第 2 参），再把最终错误落到续延的结果位、标记走错误路径。/// `__close` 里 yield 时状态**全在 CI 上**（close_level + cont_errval），重入
/// 本帧从数据续关——close_tbc 的 C++ 循环会随 yield 一起解退，参考侧则是
/// lfunc.c 的 closecont 续延（M5c-2 Stage 3）。
inline void close_at_boundary(VM& vm, CallInfo& ci) {
  const int b = ci.func + 1;  // 被保护调用的 func 槽 = 续延的结果位
  Value errval = ci.cont_errval;
  for (;;) {
    try {
      M::close_tbc(vm, ci.close_level, &errval);
      break;
    } catch (const Raise& r) {
      if (raw_unwind(r.reason)) throw;  // yield：close_level 仍 >= 0，待重入
      errval = vm.s(static_cast<int>(r.err_value.raw()));  // __close 另报错
    }
  }
  ci.close_level = -1;
  vm.top() = b + 1;
  vm.ensure(b + 1);
  vm.s(b) = errval;
  ci.cont_err = true;
}

/// luaV_finishOp（lvm.c）：resume 之后把**被打断的那条指令**补完。
///
/// 为什么必须有：Lua 帧里 yield 出去的元方法，返回值没人搬（`call_tmres` 的
/// C++ 帧随 yield 解退），比较类也没人跳。只有"结果要落寄存器 / 要决定跳转"
/// 的那几族需要补；普通 CALL 由 poscall 收尾，所以列不进表。
inline void finish_op(VM& vm, CallInfo& ci, std::size_t k) {
  const Instruction inst = ci.code[k];
  const int ra = ci.base + proto::get_a(inst);
  switch (proto::get_op(inst)) {
    case P::OP_MMBIN:
    case P::OP_MMBINI:
    case P::OP_MMBINK: {
      // 结果寄存器在**前一条**（OP_ADD 那族）的 A 域；元方法结果在栈顶。
      const int res = ci.base + proto::get_a(ci.code[k - 1]);
      vm.s(res) = vm.s(vm.top() - 1);
      vm.top() -= 1;
      return;
    }
    case P::OP_UNM:
    case P::OP_BNOT:
    case P::OP_LEN:
    case P::OP_GETTABUP:
    case P::OP_GETTABLE:
    case P::OP_GETI:
    case P::OP_GETFIELD:
    case P::OP_SELF:
      vm.s(ra) = vm.s(vm.top() - 1);
      vm.top() -= 1;
      return;
    case P::OP_LT:
    case P::OP_LE:
    case P::OP_LTI:
    case P::OP_LEI:
    case P::OP_GTI:
    case P::OP_GEI:
    case P::OP_EQ: {
      // 参考 `int res = !l_isfalse(s2v(L->top - 1));`：nil 也是假。
      const bool res = !is_false(&vm.s(vm.top() - 1));
      vm.top() -= 1;
      if (res != static_cast<bool>(proto::get_k(inst))) ci.pc++;
      return;
    }
    case P::OP_CONCAT: {
      // 结果槽 = 被打断时那个操作数窗口的顶（tryconcat_tm **没有抬顶**），
      // 于是剩余操作数个数 = 结果槽 − 起始槽 − 1（参考 luaV_finishOp）。
      const int res = vm.top() - 1;
      const int total = res - 1 - (ci.base + proto::get_a(inst));
      vm.s(res - 2) = vm.s(res);  // 元方法结果摆到左操作数位
      vm.top() = res - 1;
      concat(vm, total);  // 继续拼剩下的（还可能再 yield）
      return;
    }
    default:
      return;  // 其余（CALL 等）由 poscall / 既有续延收尾
  }
}

[[nodiscard]] inline Expected<void> execute(VM& vm, std::size_t entry) {
  while (vm.cis().size() > entry) {
    if (vm.pending().has_value()) {
      // 参考 findpcall + precover（ldo.c:886/957）：在本循环范围内找
      // "被 yield 穿过的保护帧"。这类帧的 C++ try/catch 已随 yield 解退，
      // 保护点只剩 CI 上挂的续延，故错误必须在它这里收口——否则协程会被
      // 一个本该被 pcall 吃掉的错误打死。
      const std::size_t sz = vm.cis().size();
      std::size_t prot = sz;
      // O(1) 快路：本线程没有"被 yield 穿过的保护帧"就不扫 CI 链——否则
      // 深递归的逐帧弹栈 × 全链扫描 = O(n²)（V15 实测 208 秒）。
      if (vm.cur->thread.n_cont != 0) {
        for (std::size_t i = sz; i-- > entry;) {
          if (vm.cis()[i].cont != nullptr) { prot = i; break; }
        }
      }
      if (prot != sz) {
        const Value e = vm.s(vm.pending()->value_slot);  // 先拷：下面要覆写栈
        vm.pending().reset();
        // 错误被挂起中的保护帧接住了：快照作废（线程还活着）
        vm.clear_unwind();
        while (vm.cis().size() > prot + 1) vm.cis().pop_back();
        // 被弹掉的帧里**未关的 <close> 必须在此处关**（对齐 try_call 边界的
        // closeprotected；参考 finishpcallk 的 close 循环）。tbclist 是
        // per-thread 的，不关就留下指向已失效帧的悬槽，之后外层帧 close_tbc
        // 会读到垃圾——实测段错误（q01/q02 漏关、q03 崩）。
        CallInfo& prot_ci = vm.cis()[prot];
        prot_ci.close_level = prot_ci.func + 1;  // 待关下界 = 结果位
        prot_ci.cont_errval = e;
        try {
          close_at_boundary(vm, prot_ci);
        } catch (const Raise& r) {
          // __close 里 yield：close_level/cont_errval 已备好，恢复后重入本
          // 帧续关（见 ci.is_c 分支）；yield 本身原样上抛给 resume
          if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});
          prot_ci.close_level = -1;
          vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                         r.reason};
          continue;
        }
        continue;  // 回循环头走 ci.is_c → run_c → 续延以 err=true 收尾
      }
      // —— 值驱动展开状态机（M5a：无 __close → 逐层弹帧）——
      if (vm.cis().size() == entry + 1) {
        const Raise r{SlotIndex{vm.pending()->value_slot}, vm.pending()->reason};
        vm.pending().reset();
        vm.record_unwind_frame(vm.cis().back());
        vm.cis().pop_back();
        throw r;  // 重抛给本循环的 C 调用方（pcall/宿主边界）
      }
      // 弹掉之前留快照：协程错死时 debug.traceback 还要看得到这条栈
      vm.record_unwind_frame(vm.cis().back());
      vm.cis().pop_back();
      continue;
    }
    CallInfo& ci = vm.cis().back();
    if (ci.is_c) {
      if (ci.cont != nullptr && ci.close_level >= 0) {
        // 收口阶段被 __close 里的 yield 打断过：内层的 __close 帧跑完弹栈
        // 后回到这里，先续关剩下的，再让 run_c 跑续延收尾
        try {
          close_at_boundary(vm, ci);
        } catch (const Raise& r) {
          if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});  // 又一个 yield：继续等重入
          ci.close_level = -1;
          vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                         r.reason};
          continue;
        }
      }
      try {
        run_c(vm);
      } catch (const Raise& r) {
        if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});  // 协程 yield：原样上抛
        vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                       r.reason};
      }
      continue;
    }
    // **两个"重入本帧"的检查折成一次分支**。它们都是"-1 = 没有、>= 0 = 要处理"
    // 的整数，以前各带一个每指令分支。债-P4 称量：这两个一起摘掉省 47 条机器
    // 指令/字节码（该还的账的 46%），是循环头里最大的一块 —— 而且**不需要新增
    // 任何置位点**，只是把两次判断折成一次。语义逐条不变：close_level 那一支
    // 结尾本来就 continue，永远走不到 yield_pc 那一支，合在外层不影响顺序。
    if (ci.close_level >= 0 || ci.yield_pc >= 0) [[unlikely]] {
    if (ci.close_level >= 0) {  // M5c-2 Stage 3：重入卡在关闭中的帧
      // 内层的 __close 帧跑完弹栈后，控制权回到本帧。此时 close_tbc 的 C++
      // 循环已经没了，但 tbclist 还在，所以从数据续关即可。
      try {
        M::close_tbc(vm, ci.close_level, nullptr);
      } catch (const Raise& r) {
        if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});  // 又一个 __close 里 yield：继续上抛
        // 报错：本帧即将被弹掉，剩余 tbc 交给展开状态机按 level 续关
        ci.close_level = -1;
        ci.ret_n = -1;
        vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                       r.reason};
        continue;
      }
      if (ci.ret_n >= 0) {
        // 补做被推迟的 return（本帧随之弹栈）。**必须在 try 里**：RET 钩子就在
        // poscall 里发，钩子报错要走本循环的 pending 状态机（逐层弹帧 + 关 tbc），
        // 直接漏出去会跳过整套展开。
        try {
          finish_return(vm, ci);
        } catch (const Raise& r) {
          if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});
          vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                         r.reason};
        }
      } else {
        ci.close_level = -1;    // OP_CLOSE：接着执行下一条指令
      }
      continue;
    }
    // 钩子的逐指令入口（参考 lvm.c:1191 的 vmfetch）。trace_exec 可能推 CI、
    // 跑 Lua 代码、报错，所以它必须在 try 里；它把 ci.pc 前移一位（钩子里
    // getinfo 要看到"正在执行"的那条），所以取指用返回的下标，之后再落 pc。
    // resume 回到本帧：先把上次被打断的指令补完（参考 unroll → luaV_finishOp）。
    // 不补的后果：元方法交回的值留在栈顶没人搬，比较类也不跳 —— coroutine.lua
    // 的 "yields inside metamethods" 整段。
    if (ci.yield_pc >= 0) {
      const int yk = ci.yield_pc;
      ci.yield_pc = -1;
      try {
        finish_op(vm, ci, static_cast<std::size_t>(yk));
      } catch (const Raise& r) {
        if (r.reason == DeoptReason::Yield) ci.yield_pc = yk;  // 又让出：下次再补
        if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});
        vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                       r.reason};
      }
      continue;
    }
    }  // 合并分支收尾
    // ---- Lua 帧的内层分发循环 ----
    // 参考 luaV_execute 的 `for(;;) { vmfetch(); vmdispatch... }`：一个 Lua 帧
    // 连续跑，只有帧切换（CALL/TAILCALL/RETURN*）才回外层状态机。三个缓存都是
    // **帧常量**（尾调用会换 proto，所以它也走帧切换）：
    //   * `code`/`kt`：推帧时算好的派生指针，不再每指令走 ci → p → src → data；
    //   * `pc`：下一条指令，**寄存器里**（参考的 `pc` 局部变量）。`ci.pc` 只在
    //     step 里"会报错/会被外部读"的时刻写回（参考的 savepc），取指不再读内存
    //     ——原来的 store→load 转发在循环携带链上，每指令 ~5 周期。
    // 每指令仍付一次 `ci.trap` 检查（钩子能在任意指令边界进来，参考同款）。
    const Instruction* code = ci.code;
    const Value* kt = ci.k;
    std::uint32_t pc = ci.pc;
    std::size_t k = 0;  // 当前指令下标（catch 里算 yield_pc）
    // GC 压力/不变式自检（M5b-2a 的 `--gc-stress` / `--inv-check`）：每个
    // 指令边界推进一步/自检一次，与参考 checkGC 的落点同构。
    //
    // **为什么可以缓存在局部**：正常构建里 `stress` 恒 false，每指令只付一次
    // test+branch；urgent 只由 set_stress/set_inv_check（驱动开跑前设）和
    // collectgarbage("stop"/"restart" 改变，后者是 C 函数调用 ⇒ 本帧的 CALL
    // 边界会回外层重新进入本循环并重读。唯一偏差是"元方法里调 collectgarbage
    // 改 stop 状态"——那是调试模式内部的时序，不是语言语义；旧行为立刻停/启，
    // 新行为到下一个帧边界才生效。
    //
    // 但**必须先把 top 抬到本帧顶**再推进：参考只在 checkGC 落点扫栈，那几个
    // 点上 L->top 天然覆盖全部活局部变量（编译器把局部排在槽位低端、临时值排
    // 在高端）。任意指令边界不成立——`local x = 0 for i=1,5 do x = x+1 end`
    // 全程没有一次调用，top 一直停在参数区，x 就在 top 之上，traversethread
    // 清死切片会把它清成 nil（实测）。参考遇到同样的问题（hook 能在任意指令
    // 中间进来）的解法就是 ldo.c:455 的
    //   L->top.p = ci->top.p;  /* protect entire activation register */
    // 本处照抄，扫完还原。
    //
    // 自检放在 step 之前：不变式管的是"mutator 刚写完"那一刻，在这里观测最
    // 贴近语义。**但实测这条顺序不承重**（摘掉元表屏障后，自检在 step 前/后
    // 分别是"响/响"和"不响/不响"，随形状不随顺序）——别把它当成网能响的
    // 理由，真正的理由是白对象是否还躺在被扫的槽里，见 negctl.py 的注释。
    bool stress = vm.gc_.urgent();
    try {
      for (;;) {
        k = pc;
        if (ci.trap) [[unlikely]] {
          if (stress) stress_step(vm, ci);  // 有钩子时 run_hot 不接管
          ci.pc = pc;  // trace_exec 以 ci.pc 为"即将执行的那条"
          pc = static_cast<std::uint32_t>(hook::trace_exec(vm, ci));
          code = ci.code;
          kt = ci.k;
          k = pc;
        }
        if (ci.trap) [[unlikely]] {
          // 行/计数钩子还在：逐条走 step（run_hot 不查 trap，不能连跑）
          goto do_step;
        }
#if LUA_HAS_COMPUTED_GOTO
        if (kHotOp[P::get_op(code[pc])]) {
          HotExit e = run_hot(vm, ci, pc, code, kt, stress);
          pc = e.pc;
          if (e.kind == HotExit::FrameChanged) break;
          if (e.kind == HotExit::Cold) goto do_step;  // pc = 指令下标
        } else
#endif
        {
          goto do_step;
        }
      do_step:
        // **step 的唯一调用点**（冷 opcode 与钩子路径共用）。多一个调用点
        // clang 就会把 step 里的 lambda 全部 outline，实测 nbody +33%。
        {
          k = pc;
          const Instruction i = code[pc];
          pc = pc + 1;
          ci.pc = pc;
          step(vm, ci, i, pc, code, kt);
          if (pc == kFrameChanged) break;
        }
      }
    } catch (const Raise& r) {
      // 记住被打断的指令（参考 savedpc-1）：元方法 yield 出去时，本帧的
      // C++ 栈解退，resume 后靠这个下标补做 finish_op。
      if (r.reason == DeoptReason::Yield) ci.yield_pc = static_cast<int>(k);
      if (raw_unwind(r.reason)) return std::unexpected(Error{r.err_value, r.reason});  // 协程 yield：原样上抛
      vm.pending() = state::PendingErr{static_cast<int>(r.err_value.raw()),
                                     r.reason};
    }
  }
  return {};
}

// ---------- base 桩库（M6 正式 base 库落地后迁入 lua.lib） ----------
// pcall/error 必须在 VM 侧而非各驱动各自注册：M5c-2 的"可 yield 穿过的保护
// 调用"要把续延挂在 CallInfo 上，驱动里的副本碰不到 VM 内部状态。
// ---------- luaL_check* 的名字解析（lauxlib.c 的 argerror 那半） ----------
// 住在 lua.vm 而不是 lua.libs：参考的 luaL_argerror 在 lauxlib，位于**所有库
// 之下**；本侧 base 库（pcall/error）在 lua.vm，够不到 libs 里的 helper。
// 类型检查那半边（check_type/check_int/…）留在 libs，靠 using 拿 argerr。
/// findfield（lauxlib.c:41）：在表 t 里（连同向下 level-1 层）搜值 obj，
/// 命中就把点号名写进 out。参考用 lua_next 逐对走、lua_rawequal 比值，
/// 命中即拼 `外层名.内层名`。
///
/// **顺序是哈希序**：同一个函数挂在两个名字下（别名）时，答案取决于遍历顺序。
/// 参考遍历 loaded、本侧也遍历 loaded，键集相同才谈得上同序——还取决于建表
/// 历史（大小与碰撞链），所以别名场景不保证逐字节复现，namediff 刻意不放
/// 别名用例。库函数（`string.rep` 这类）不受影响：一层就命中。
inline bool find_field(VM& vm, const Value& obj, obj::Table* t, int level,
                       std::string& out) {
  if (level == 0 || t == nullptr) return false;
  Value key{};  // lua_pushnil：从第一个键开始
  Value nk, nv;
  while (vm.gc_.t_next(t, key, nk, nv)) {
    key = nk;  // 游标留一份（nk/nv 每轮被覆写）
    if (tt::novariant(nk.tt) != tt::TSTRING) continue;  // 忽略非字符串键
    // 全程不分配（t_next/equalobj/string_view_of 都不 intern），所以不会
    // 中途推进 GC 把 nv 里的白对象收掉。
    if (equalobj(vm, &obj, &nv, /*raw=*/true)) {
      out = std::string(vm.string_view_of(nk));
      return true;
    }
    if (tt::novariant(nv.tt) == tt::TTABLE) {
      std::string sub;
      if (find_field(vm, obj, obj::gco2t(gc_value(&nv)), level - 1, sub)) {
        out = std::string(vm.string_view_of(nk)) + "." + sub;
        return true;
      }
    }
  }
  return false;
}

/// pushglobalfuncname（lauxlib.c:74）：字节码回溯拿不到名字时（调用者是 C 帧，
/// 典型是 `pcall(table.insert, ...)`），改到 **loaded 表**里搜当前函数对象，
/// 拼出点号名，并剥掉参考特判的 `"_G."` 前缀（`pcall(print,...)` → `'print'`）。
inline bool pushglobalfuncname(VM& vm, const Value& f, std::string& out) {
  if (vm.loaded == nullptr) return false;
  if (!find_field(vm, f, vm.loaded, 2, out)) return false;
  if (out.rfind("_G.", 0) == 0) out = out.substr(3);
  return true;
}
/// 上面那条的"当前帧"便捷式（argerr 那族用）。
inline bool pushglobalfuncname(VM& vm, std::string& out) {
  if (vm.cis().empty()) return false;
  return pushglobalfuncname(vm, vm.s(vm.cis().back().func), out);
}

/// luaL_argerror（lauxlib.c:169）的对应物。
///
/// **名字是调用点推出来的，不是注册名**：参考走 lua_getinfo("n") →
/// getfuncname（回溯调用者的字节码），拿不到再 pushglobalfuncname（在 loaded
/// 里搜），最后才是 `"?"`。所以 `string.rep(...)` 报 `'rep'`、
/// `pcall(string.rep, ...)` 报 `'string.rep'`、`local q = string.rep; q(...)`
/// 报 `'q'`。实测矩阵钉在 tests/unit/vm_test.cpp 与 tools/reftable/namediff.py。
///
/// 三条文案规则（都是实测）：
///   * `arg <= extraargs`（穿过 `__call` 转发多出的实参）→ `bad extra argument #N`；
///   * namewhat == "method"（冒号调用）→ 参数号减一（self 不计数）；减到 0
///     说明错在 self 本身 → `calling 'X' on bad self (<what>)`；
///   * 完全没有帧（宿主直接调 C 函数）→ `bad argument #N (<what>)`，**没有 to 'X'**。
///
/// **没有名字参数**（参考的 luaL_checkinteger 也一样）：名字既然是推出来的，
/// 再传一个"传了却不生效"的名字进来，就是留给下一个人的陷阱。
[[noreturn]] inline void argerr(VM& vm, int arg, std::string_view what) {
  if (vm.cis().empty())  // 参考：!lua_getstack(L, 0, &ar)
    vm.error("bad argument #" + std::to_string(arg) + " (" + std::string(what) + ")",
             /*skip=*/1);
  const int extraargs = vm.cis().back().nccmt;
  const std::string* code_name = nullptr;
  const char* kind = ltm::getfuncname(vm, &code_name);
  std::string_view argword = "argument";
  if (arg <= extraargs) {
    argword = "extra argument";
  } else {
    arg -= extraargs;
    if (kind != nullptr && std::string_view(kind) == "method") {
      arg--;  // self 不计数
      if (arg == 0)
        vm.error(std::string("calling '") +
                     (code_name != nullptr ? *code_name : std::string("?")) +
                     "' on bad self (" + std::string(what) + ")",
                 /*skip=*/1);
    }
  }
  std::string name;
  if (kind != nullptr && code_name != nullptr)
    name = *code_name;
  else if (!pushglobalfuncname(vm, name))
    name = "?";
  vm.error("bad " + std::string(argword) + " #" + std::to_string(arg) + " to '" +
               name + "' (" + std::string(what) + ")",
           /*skip=*/1);
}
[[noreturn]] inline void err_expected(VM& vm, int arg) {
  argerr(vm, arg, "value expected");
}
/// 第 k 个实参（1 基）的值，**缺席时给 nil 而不是去读那个槽**。
/// 为什么必须这样：C 函数拿到的 `base + narg` 之上是上一个调用留下的垃圾，
/// 读它等于拿悬垂指针当值（实测：`rawset()` 曾报 "table expected, got string"，
/// 那个 string 就是同一条栈上更早一次调用的残留）。参考侧不会踩到，因为
/// `lua_type(L, k)` 对缺席返回 LUA_TNONE。
inline const Value& arg_at(VM& vm, int base, int narg, int k) {
  static const Value kAbsent{};  // 全零 = nil，不含 GC 指针
  return k <= narg ? vm.s(base + k - 1) : kAbsent;
}
/// "got <X>" 的 X：缺席就是 "no value"（参考 LUA_TNONE 的名字）。
/// **这条只做后两档**（轻 userdata 特判 + 类型名），因为它手上只有标签。
/// 需要 `__name` 的调用点走下面收 Value 的重载。
inline std::string got_text(std::uint8_t tt, bool present) {
  if (!present) return "no value";
  // **轻 userdata 只有这里说 "light userdata"**（lauxlib.c:202）。`type()` 说的是
  // "userdata"——它走 luaL_typename，没有这条特判。两条文案同源不同规，别合并。
  if (tt::novariant(tt) == tt::TLIGHTUSERDATA) return "light userdata";
  return std::string(VM::typename_of(tt));
}
/// 完整版 = `luaL_typeerror`（lauxlib.c:197-208）的三条规则，**顺序不能换**：
///   ① `__name` 是字符串就用它；② 轻 userdata 说 "light userdata"；③ 其余用类型名。
/// ① 用的是 `luaL_getmetafield`（→ `lua_getmetatable`），它连**按类型共享的元表**
/// 都查，所以 `debug.setmetatable(1, {__name = "Num"})` 之后数字也叫 Num。这与
/// `luaT_objtypename`（只看表与全 userdata，见 `VM::objtypename`）**是两个函数**，
/// 别互相"顺手统一"。判据：官方 errors.lua 的 "named objects (field '__name')" 块。
inline std::string got_text(VM& vm, const Value& v, bool present) {
  if (!present) return "no value";
  if (obj::Table* mt = vm.metatable_of(v)) {
    // 每次报错 intern 一枚 "__name"：参考同一路（luaS_new），且报错路径不是
    // OOM 路径（AGENTS §4.4 禁的是**报 OOM 时**再分配）。
    Value k;
    vm.set_str(&k, "__name");
    if (const Value* n = vm.gc_.t_get(mt, k); n != nullptr && is_string(n))
      return std::string(VM::string_view_of(*n));
  }
  return got_text(v.tt, true);
}

/// 参数类型错误（参考 luaL_typeerror："<want> expected, got <type>"）。
/// 放在 namespace vm 而非某个库内：base 与 co 两边都要用。
/// **它只填括号里那段文案，名字仍由上面那个 argerr 从调用点推**——本函数此前
/// 自己拼整条消息并写死 'coroutine.resume' 这类限定名（通用机制没落地时的局部
/// 止血），第七批拆掉。`present` 是"这个实参到底给了没有"：缺席要说
/// "got no value"，而且**绝不能**去读那个槽（上一个调用的垃圾；实测
/// `coroutine.resume()` 曾报 "thread expected, got string"）。
[[noreturn]] inline void argerr(VM& vm, int arg, std::string_view want,
                                std::uint8_t got, bool present = true) {
  argerr(vm, arg, std::string(want) + " expected, got " + got_text(got, present));
}

namespace base {

/// pcall 收尾（参考 finishpcall）：在结果前插 ok 位。err=true 时"结果"就是
/// 那一个错误值 → (false, err)。inline 路径与 yield 续延路径共用。
inline int c_pcall_cont(VM& vm, int base, int, bool err) {
  const int n = vm.top() - base;
  vm.ensure(base + n + 1);
  for (int i = n; i > 0; i--) vm.s(base + i) = vm.s(base + i - 1);
  set_bool(&vm.s(base), !err);
  return 1 + n;
}

/// pcall(f, ...) → ok, ...（参考 luaB_pcall + finishpcall）
inline int c_pcall(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);  // 参考 luaB_pcall 的 luaL_checkany(L, 1)
  // deque 端插不失效**引用**（标准保证，迭代器才失效），故 self 跨 call 有效
  CallInfo* self = &vm.cis().back();
  bool failed = false;
  int eslot = 0;
  try {
    auto r = vm.try_call(base, narg - 1, kMultRet, self);
    if (!r) {
      failed = true;
      eslot = static_cast<int>(r.error().value.raw());
    }
  } catch (const Raise& e) {
    // **只有 Yield 该走这条路。** 上一版的注释写着"只有 Yield 到这（try_call
    // 已改为原样上抛）"——那句是**错的**，而错得很安静：try_call 对
    // `raw_unwind` 的全部取值都原样上抛，而 `raw_unwind` 含 **CoClose**
    // （`coroutine.close()` 关自己，lua.err.cppm:27）。于是关自己之后
    // `self->cont_err` 写在一条**已经被清掉的 CI 链**上——`std::deque::clear()`
    // 是连节点一起 free 的，asan 实测 heap-use-after-free。
    //
    // 语义上也不该挂续延：CoClose 意味着本协程已结束、整条 CI 链作废
    // （`c_close` 刚把 `n_cont` 归零），这个 Raise 要一路穿到 `resume_into`
    // 的 CoClose 分支去收尾。参考同形：`luaD_throwbaselevel` 直接跳到 base
    // level，中间那些 `luaD_pcall` 的帧状态它一个都不读。
    if (e.reason != DeoptReason::Yield) throw;
    // 链空 = 上面那句推理断了（今天唯一的"清当前线程 CI 链"就是关自己，
    // 而它抛的是 CoClose）。**这里 abort 而不是继续写**：RelWithDebInfo 两个
    // 构建都没有 assert，继续写就是一次没人看得见的释放后使用（AGENTS §4.2）。
    if (vm.cis().empty()) state::ci_chain_lost("pcall");
    // 本帧的 C++ 保护随展开消失，保护点改由 CI 链承担：挂上续延，
    // resume 后 execute 重入本帧时由 run_c 收尾（M5c-2）。
    // 这里恒填 false：yield 本身不是错误。若打断的是**收口关闭**（本帧
    // close_level >= 0），重入时 close_at_boundary 会把 cont_err 改回 true，
    // 续延仍以错误收尾——不需要在此处预判（实测：删掉此处判定 V82 仍过）。
    self->cont_err = false;
    vm.arm_cont(*self, &c_pcall_cont);
    throw;
  }
  if (failed) {
    const Value e = vm.s(eslot);  // 先拷：eslot 可能就等于 base
    // 预算耗尽的错误不许交回脚本（见 retrip_if_budget）。**必须在读走 e 之后**：
    // 抛出去的错误值要还是原来那个，宿主才看得见"是哪条语句烧完的"。
    retrip_if_budget(vm, eslot);
    vm.ensure(base + 2);
    set_bool(&vm.s(base), false);
    vm.s(base + 1) = e;
    return 2;
  }
  return c_pcall_cont(vm, base, 0, false);
}

/// error(msg [, level])：字符串且 level>0 才加位置前缀；非串值原样抛出
/// （参考 luaB_error：luaL_where(level) .. msg → lua_error）
inline int c_error(VM& vm, int base, int narg) {
  // **不能直接读 vm.s(base)**：`error()` 一个参数都没有，那个槽是上一个调用
  // 留下的垃圾（实测本侧曾把垃圾串当错误对象抛出去，把后面的输出都冲掉了）。
  // 参考的 lua_settop(L, 1) 让"缺席"变成 nil，再由 luaG_errormsg 换成
  // "<no error object>"（实测 `error()` 与 `error(nil)` 都得到那句）。
  const Value v = arg_at(vm, base, narg, 1);
  std::int64_t level = 1;
  if (narg >= 2) {
    const Value& lv = vm.s(base + 1);
    if (is_integer(&lv))
      level = lv.payload.i;
    else if (is_float(&lv))
      level = static_cast<std::int64_t>(lv.payload.n);
  }
  // **level 是帧层级，不是布尔**（参考 luaB_error → luaL_where(L, level)：
  // level 1 = 调用 error 的那一帧，2 = 它的调用者……）。本侧此前把 level 当
  // 布尔用、恒取 1 ⇒ `error('a', 3)` 报的是 error 语句自己那一行。
  // errors.lua:472-475 的 XX=0..3 四格钉的就是这条（期望分别是 false/1/2/3）。
  if (is_string(&v) && level > 0)
    vm.error(std::string(vm.string_view_of(v)), static_cast<int>(level));
  vm.raise_value(v);
}

/// luaL_checkstring 的强转语义：数字先变成它的字符串形式再比选项，所以
/// collectgarbage(1) 是 "invalid option '1'" 而不是类型错误（实测）。
/// 浮点这里参考用 %.14g（luaL_tolstring），本侧复用 tostring 的 %.15g——
/// 差异只出现在"拿一个浮点当 GC 选项"这种必然报错的消息里，记在案不追。
inline std::string option_name(VM& vm, const Value& v) {
  if (is_string(&v)) return std::string(vm.string_view_of(v));
  char buf[64];
  std::size_t n = 0;
  if (is_integer(&v))
    n = num::int_tostr(v.payload.i, buf, sizeof(buf));
  else if (is_float(&v))
    n = num::float_tostr(v.payload.n, buf, sizeof(buf));
  else
    return {};
  return std::string(buf, n);
}

/// collectgarbage([opt [, arg]])（参考 luaB_collectgarbage + lapi.c lua_gc）。
/// 九个选项里只缺 "param"——它读写 gcparams 表（分代调参），随 M5b-2b 补。
/// 与参考的已知差异：**count 的绝对值对不上**。参考统计的是它自己那套分配器
/// 的总字节，本侧只统计走 Collector 的对象（VM 的 vector/deque 不在内）。
/// 所以差分语料只断言它的"量级与单调性"（回收后变小、分配后变大），
/// 不逐字节比。
inline int c_collectgarbage(VM& vm, int base, int narg) {
  // 顺序即 lua_gc 的选项码（参考用 opts[]/optsnum[] 两张表对出来）
  static constexpr std::string_view opts[] = {
      "stop", "restart", "collect", "count", "step",
      "isrunning", "generational", "incremental", "param"};
  constexpr int kStop = 0, kRestart = 1, kCollect = 2, kCount = 3, kStep = 4,
                kIsRunning = 5, kGen = 6, kInc = 7, kParam = 8;
  // 参考 lua_gc 开头：`g->gcstp & (GCSTPGC|GCSTPCLS)` ⇒ 返回 -1，而
  // luaB_collectgarbage 的 `checkvalres(res)` 只是 `break` ⇒ **整条调用不
  // 返回值**。所以 `collectgarbage()` 在 `__gc` 里是 nil（gc.lua:698-705
  // 用它判"回收器不可重入"）。注意只认**内部停步**：用户
  // `collectgarbage"stop"` 之后 `"count"` 仍然有值。
  if (vm.gc_.internal_stop()) return 0;
  const Value o = vm.s(base);
  // luaL_optstring：nil 或缺席都取默认值，只有"给了但不是串也不是数"才错
  std::string name = "collect";
  if (narg >= 1 && !is_nil(&o)) {
    if (!is_string(&o) && !is_number(&o))
      argerr(vm, 1, "string", o.tt);
    name = option_name(vm, o);
  }
  int i = 0;
  while (i < static_cast<int>(std::size(opts)) && opts[i] != name) i++;
  if (i == static_cast<int>(std::size(opts)))
    vm.error("bad argument #1 to 'collectgarbage' (invalid option '" + name +
                 "')",
             /*skip=*/1);
  gc::Collector& g = vm.gc_;
  switch (i) {
    case kStop: g.stop(); break;
    case kRestart: g.restart(); break;
    case kCollect: g.full_gc(); break;
    case kCount: {
      // lua_gc 分两次给 KB 与余下的字节，luaB 再合成一个浮点。除数是 2^10，
      // 所以 (tb>>10) + (tb&0x3ff)/1024 与 tb/1024.0 逐位相同。
      set_flt(&vm.s(base), static_cast<double>(g.total_bytes()) / 1024.0);
      return 1;
    }
    case kStep: {
      std::int64_t n = 0;
      if (narg >= 2) {
        const Value& a = vm.s(base + 1);
        if (is_integer(&a))
          n = a.payload.i;
        else if (is_float(&a))
          n = static_cast<std::int64_t>(a.payload.n);
      }
      set_bool(&vm.s(base), g.step_bytes(n));
      return 1;
    }
    case kIsRunning:
      set_bool(&vm.s(base), g.running());
      return 1;
    case kGen:
    case kInc: {
      // 返回的是**切换前**的模式（pushmode 用 lua_gc 的返回值）
      const bool was_gen = g.kind() != gc::Kind::Inc;
      g.set_generational(i == kGen);
      vm.set_str(&vm.s(base), was_gen ? "generational" : "incremental");
      return 1;
    }
    case kParam: {
      // collectgarbage("param", name[, value])（lbaselib.c:236-247 +
      // lapi.c:1235-1243）。name 走 luaL_checkoption 且 def==NULL，所以缺席报
      // "string expected, got no value"；**数字会被转成串**，实测 param(1) 报
      // invalid option '1'。value 走 luaL_optinteger，缺席/nil 记 -1，而
      // lapi.c:1240 只在 value >= 0 时写——所以 -1 语义上是"纯读"。
      static constexpr std::string_view params[] = {
          "minormul", "majorminor", "minormajor", "pause", "stepmul", "stepsize"};
      if (narg < 2)
        vm.error("bad argument #2 to 'collectgarbage' "
                 "(string expected, got no value)",
                 /*skip=*/1);
      const Value& nm = vm.s(base + 1);
      if (!is_string(&nm) && !is_number(&nm))
        argerr(vm, 2, "string", nm.tt);
      const std::string pname = option_name(vm, nm);
      int j = 0;
      while (j < static_cast<int>(std::size(params)) && params[j] != pname) j++;
      if (j == static_cast<int>(std::size(params)))
        vm.error("bad argument #2 to 'collectgarbage' (invalid option '" +
                     pname + "')",
                 /*skip=*/1);
      std::int64_t v = -1;  // luaL_optinteger 的默认值
      if (narg >= 3) {
        const Value& a = vm.s(base + 2);
        if (is_integer(&a))
          v = a.payload.i;
        else if (is_float(&a))
          v = static_cast<std::int64_t>(a.payload.n);
        else if (!is_nil(&a))
          vm.error("bad argument #3 to 'collectgarbage' (number expected, got " +
                       std::string(VM::typename_of(a.tt)) + ")",
                   /*skip=*/1);
      }
      set_int(&vm.s(base), g.set_gc_param(j, v));
      return 1;
    }
  }
  set_int(&vm.s(base), 0);  // stop/restart/collect：lua_pushinteger(res=0)
  return 1;
}

}  // namespace base

// ---------- 协程（M5c-1：swap-free，切 cur 指针；yield 不跨 C 边界） ----------
namespace co {

/// coroutine.create(f) → thread
inline int c_create(VM& vm, int base, int narg) {
  if (narg < 1 || !state::is_function(&vm.s(base)))
    argerr(vm, 1, "function", arg_at(vm, base, narg, 1).tt, narg >= 1);
  Coroutine* c = vm.new_coroutine();
  c->body = vm.s(base);
  c->status = state::CoStatus::Suspend;
  state::set_thread(&vm.s(base), c);
  return 1;
}

/// coroutine.wrap(f) → 可调用的"自动 resume"函数（C 闭包，上值 0 = 协程）
inline int c_wrap(VM& vm, int base, int narg);

/// coroutine.yield(...)：把参数作为交回 resume 的值，抛 Yield 挂起。
/// 参数在 [base, base+narg)，top=base+narg。yield CI 留在 cis 上供下次
/// resume 收尾；**尾调用形态（return yield(x)）不推 CI**，故实参基址记在
/// 协程里（参考用 ci->u2.nyield + 续延，等价）。
inline int c_yield(VM& vm, int base, int) {
  if (vm.cur == vm.main_co)
    // **skip=0**：参考是 lua_yieldk（ldo.c:1019）里的 luaG_runerror，而
    // luaG_runerror 只在 `isLua(ci)` 时加位置前缀——此刻 ci 是 coroutine.yield
    // 这个 **C 帧**，所以参考打的是**没有前缀**的一句（实测）。本侧此前
    // skip=1 取调用点，多出一段 "x.lua:3: "。
    vm.error("attempt to yield from outside a coroutine", /*skip=*/0);
  // 参考的判据是 yieldable(co) = nCcalls 高 16 位为 0；`__gc` 走
  // luaD_callnoyield，所以协程里的 `__gc` 内 yield 报的是这条
  // （实测："attempt to yield across a C-call boundary"），
  // 而 main 里 yield 报的是上面那条。两条消息不同，别合。
  if (vm.cur->thread.n_noyield > 0)
    // **skip=0 同理**：这句也是 lua_yieldk 里的 luaG_runerror，判据是
    // `isLua(L->ci)`，而 ci 是 coroutine.yield 自己的 **C 帧** ⇒ 参考永远
    // 不加位置前缀（实测：钩子里 yield 打的是光的一句）。本侧此前 skip=1
    // 取调用点，调用点是 Lua 帧时就多出一段 "vm:156: "。
    vm.error("attempt to yield across a C-call boundary", /*skip=*/0);
  vm.cur->yield_base = base;
  throw Raise{SlotIndex{base}, DeoptReason::Yield};
}

/// `NoSpace` = auxresume 的 checkstack 失败（lcorolib.c:41-45）：**协程自己
/// 没有报错**（status 仍是 OK/YIELD），所以 wrap 的失败路径**不许**跑
/// `lua_closethread`。把它塞进 `Errored` 会让 wrap 多跑一次 tbc 关闭。
enum class Kind : std::uint8_t { Returned, Yielded, Errored, NoSpace };

/// 不可 resume 的判定（参考 lua_resume 开头，ldo.c:972-979）。空 = 可 resume。
inline std::string_view resumable_err(const Coroutine* c) {
  if (c->status == state::CoStatus::Running)
    return "cannot resume non-suspended coroutine";
  if (c->status == state::CoStatus::Dead) return "cannot resume dead coroutine";
  return {};
}

/// 跑协程直到 yield / 返回 / 出错（参考 auxresume + lua_resume）。值写到
/// 调用者栈 resbase..（不含 ok 位）。切 cur 指针，main 的栈在协程运行期不动。
inline std::pair<Kind, int> resume_into(VM& vm, Coroutine* c,
                                        const std::vector<Value>& args,
                                        int resbase) {
  Coroutine* caller = vm.cur;
  const bool first = !c->started;
  c->started = true;
  c->status = state::CoStatus::Running;
  vm.cur = c;
  vm.clear_unwind();  // 上一轮残留（若有）不能带进这次运行
  std::vector<Value> out;
  Kind kind;
  // **两条通道都要接**（`esc` 把二者归一，下面那串 if 不必写两遍）：
  //   * 续跑：`execute` 直接把 raw_unwind 那一族当数据交回 → 全程不抛；
  //   * 首跑：`callk` → `call_fn` → `vmcall`，而 vmcall 是库/宿主的边界，
  //     它把值通道转回了异常 → 仍走 catch。
  // ⇒ **首跑比续跑多付一趟展开**。没给首跑也开值通道，是因为那要在 VM 上再
  // 加一个"可让出且交回 Expected"的入口（`callk` 的函数指针也得换签名），
  // 而首跑每个协程只有一次。留作现账，不是漏改。
  std::optional<Error> esc;
  try {
    if (first) {  // 首跑：co 栈空，body 在槽 0，cis 基 = 0
      c->entry = 0;
      vm.top() = 0;
      vm.push(c->body);
      for (const auto& a : args) vm.push(a);
      // 协程本体**可让出**（参考 lua_resume → ccall(..., nny=0)）。`call`
      // 现在自带 NoYieldGuard，这里必须用 callk，否则协程里第一次 yield 就报
      // "attempt to yield across a C-call boundary"。
      vm.callk(0, static_cast<int>(args.size()), kMultRet);
    } else {  // 从 yield 续：实参作 yield 的返回值，收尾 yield 调用再续跑
      VM::CCallGuard g{vm};  // 续跑是嵌套 C 级入口（参考 lua_resume 的 nCcalls++）
      vm.top() = c->yield_base;
      for (const auto& a : args) vm.push(a);
      poscall(vm, static_cast<int>(args.size()));
      if (auto r = execute(vm, c->entry); !r) esc = r.error();
    }
    if (!esc) {
      kind = Kind::Returned;
      for (int i = 0; i < vm.top(); i++) out.push_back(vm.s(i));
    }
  } catch (const Raise& r) {
    esc = Error{r.err_value, r.reason};
  }
  if (esc) {
    const Raise r{esc->value, esc->deopt};
    if (r.reason == DeoptReason::Yield) {
      kind = Kind::Yielded;
      vm.clear_unwind();  // 线程还活着：展开快照作废
      // 值在 yield 实参处（Raise 携带）；不能用 cis.back().func——尾调用不推 CI
      const int b = static_cast<int>(r.err_value.raw());
      for (int i = b; i < vm.top(); i++) out.push_back(vm.s(i));
    } else if (r.reason == DeoptReason::CoClose) {
      vm.clear_unwind();
      // 协程内 close() 关自己（参考 luaD_throwbaselevel）：协程已结束，结果
      // 由 c_close 记在协程对象上——成功则 0 结果，__close 报错则以该错误结束
      if (c->errored) {
        kind = Kind::Errored;
        out.push_back(c->err);
      } else {
        kind = Kind::Returned;
      }
    } else {
      kind = Kind::Errored;
      out.push_back(vm.s(static_cast<int>(r.err_value.raw())));
      // 记下来供 coroutine.close 返回原错误（参考 status 透传，实测 k02）
      c->errored = true;
      c->err = out.back();
      // **错死的协程保留错误栈**：参考的错误展开只 longjmp、不弹 CI 链，
      // 所以 db.lua:843-848 的 `debug.traceback(co)` 还能看到 error 与它
      // 上面那串 f 帧。本侧把展开时记下的快照装回 cis（折叠口径同
      // luaL_traceback：头 10 + 尾 11）。
      vm.install_dead_frames();
    }
  }
  c->status = (kind == Kind::Yielded) ? state::CoStatus::Suspend
                                      : state::CoStatus::Dead;
  if (kind == Kind::Returned) {
    c->errored = false;  // 正常返回死亡：close 应返回 (true)
    c->err = Value{};
    vm.clear_unwind();
  }
  vm.cur = caller;  // 切回调用者
  // auxresume 的**结果侧 checkstack**（lcorolib.c:41-45）：调用者的栈放不下
  // `nres + 1`（那个 +1 是 luaB_coresume 要插的 ok 位）⇒ 参考**一个值都不搬**，
  // 改报 "too many results to resume"。
  //
  // 缺这一格时错的**性质**会变，不只是文案：本侧会把近一百万个值真的写进
  // 调用者栈，栈越限后从"协程结果太多"变成顶层不可捕获的 `stack overflow`
  // ——官方 coroutine.lua:835 那节（`if not _soft`）在全门下的现场就是这里。
  // 参考在 `lua_checkstack` 失败时连 `lua_xmove` 都不做，所以它的栈**从来没
  // 有**长到越限，也就永远不会走到 `luaD_growstack` 那句 luaG_runerror。
  //
  // 判据面是 negctl 的 `resume-cap` 探针。它**不钉 n**：绝对阈值两侧本来就差
  // 1~20（一个程序占几格栈是实现细节，AGENTS §7 的 C 栈 +3 同族），钉 n 会
  // 造出一条"一改帧布局就假红"的格子。探针改成把**调用者的栈基抬深**
  // （60 万个实参）再交回 50 万个值，两侧各有 10 万格余量。
  if (resbase + static_cast<int>(out.size()) + 1 > state::kMaxStack)
    return {Kind::NoSpace, 0};  // 消息由调用方写（resume 与 wrap 的包装不同）
  vm.ensure(resbase + static_cast<int>(out.size()));
  for (std::size_t i = 0; i < out.size(); i++) vm.s(resbase + i) = out[i];
  return {kind, static_cast<int>(out.size())};
}

/// coroutine.resume(co, ...) → ok, ...。参考 resume 从不抛错：dead/active
/// 等一律返回 (false, msg)（luaB_coresume 的 r<0 分支）。
inline int c_resume(VM& vm, int base, int narg) {
  auto fail = [&](std::string_view msg) {
    vm.ensure(base + 2);
    set_bool(&vm.s(base), false);
    vm.set_str(&vm.s(base + 1), msg);
    return 2;
  };
  if (narg < 1 || !state::is_thread(&vm.s(base)))
    argerr(vm, 1, "thread", arg_at(vm, base, narg, 1).tt, narg >= 1);
  Coroutine* c = state::co_value(&vm.s(base));
  if (auto e = resumable_err(c); !e.empty()) return fail(e);
  std::vector<Value> args;
  for (int i = 1; i < narg; i++) args.push_back(vm.s(base + i));
  const auto [kind, n] = resume_into(vm, c, args, base + 1);
  if (kind == Kind::NoSpace) return fail("too many results to resume");
  // 预算耗尽不许被 resume 接住（同 c_pcall / c_xpcall_finish 那两处的道理）。
  // **协程是这条逃逸最自然的入口**：`while true do resume(loop_co) end` ——
  // 每次 resume 只推进一点，错误被 resume 的 ok 位吃掉，脚本永远活着。
  if (kind == Kind::Errored) retrip_if_budget(vm, base + 1);
  set_bool(&vm.s(base), kind != Kind::Errored);
  return 1 + n;
}

/// lua_closethread → luaE_resetthread（lstate.c:315）的"错死协程"那一半：
/// 把 tbc 关到不剩、清 CI/上值/续延，最终错误值交回。
///
/// 参考的 **auxwrap 在协程错死时**会调它（lcorolib.c:135 的
/// `if (stat != LUA_OK && stat != LUA_YIELD) lua_closethread(co, L)`）——
/// 而 `coroutine.resume` 不会。所以"协程里 error 之后 <close> 还要跑"
/// 这条**只对 wrap 成立**（locals.lua:1031-1051 的现场：pcall(co) 之后
/// x 必须已经变 true）。漏了它，__close 永远不跑，且没有别的路径会补。
inline Value reset_dead_thread(VM& vm, Coroutine* c) {
  Value errval = c->err;
  bool failed = c->errored;
  // **cis()/top() 都是 `vm.cur` 的**：c_close 里先 `vm.cur = c` 再清。
  // 不切的话这里清的是**调用者**（main）的 CI 链——实测直接把调用者清空。
  Coroutine* caller = vm.cur;
  vm.cur = c;
  // 参考 resetCI：CI 链作废；errfunc/msgh 也是（见 c_close 的同一段注释）。
  vm.cis().clear();
  vm.pending().reset();
  c->thread.errfunc = -1;
  c->thread.msgh_depth = 0;
  c->thread.n_cont = 0;
  for (;;) {
    try {
      M::close_tbc(vm, 0, failed ? &errval : nullptr);
      break;
    } catch (const Raise& r) {
      if (r.reason == DeoptReason::CoClose) {  // __close 里 close 了自己
        failed = c->errored;
        errval = c->err;
        break;
      }
      failed = true;
      errval = vm.s(static_cast<int>(r.err_value.raw()));
    }
  }
  vm.cis().clear();
  vm.tbclist().clear();
  vm.openupvals().clear();
  vm.pending().reset();
  vm.top() = 0;
  c->status = state::CoStatus::Dead;
  c->started = true;
  c->errored = false;  // resetCI 把 status 写回 OK
  c->err = Value{};
  vm.cur = caller;
  return failed ? errval : Value{};
}

/// wrap 产物的实现（参考 luaB_auxwrap）：出错则先把协程内的 tbc 变量关掉
/// （lua_closethread，见 reset_dead_thread），再给错误值加调用点位置后 raise。
inline int c_wrap_call(VM& vm, int base, int narg) {
  Coroutine* c = state::co_value(&state::cl_value(&vm.s(base - 1))->upvalues[0]);
  if (auto e = resumable_err(c); !e.empty()) vm.error(std::string(e), 1);
  std::vector<Value> args;
  for (int i = 0; i < narg; i++) args.push_back(vm.s(base + i));
  const auto [kind, n] = resume_into(vm, c, args, base);
  if (kind == Kind::NoSpace)
    // 参考 auxwrap 对 auxresume 的两种失败**走同一段收尾**，但
    // `lua_closethread` 只在 `stat != LUA_OK && stat != LUA_YIELD` 时跑。
    // checkstack 失败时协程状态是 OK/YIELD ⇒ 不关 tbc，只加位置前缀后抛出
    // （luaL_where + lua_error）。所以这一格必须在 Errored 分支**之前**。
    vm.error("too many results to resume", /*skip=*/1);
  if (kind == Kind::Errored) {
    // lua_closethread：**先关 tbc**——__close 自己报错时最终错误换成它的
    // （参考 closeprotected 的 `for (;;)`，与 c_close 同一套）。
    const Value e = reset_dead_thread(vm, c);
    // 预算耗尽：错误照抛，但**不走 msgh**（理由见 `VM::raise_budget`——msgh 是
    // 脚本给的函数，配额之外跑它就等于再送一段可无限的指令）。
    // 这一格不显眼而**必须**：`coroutine.wrap` 是脚本能造出的、把错误重抛一遍
    // 的唯一入口，漏掉它，`xpcall(f, 死循环 msgh)` 套在 wrap 上就绕过了预算。
    if (vm.budget_tripped) vm.raise_value_budget(e);
    if (is_string(&e))
      vm.error(std::string(vm.string_view_of(e)), /*skip=*/1);
    vm.raise_value(e);
  }
  return n;  // wrap 不返回 ok 位（值已写在 [base..]）
}

/// 关闭协程剩余的 <close> 变量并置为 dead。
/// 参考 luaB_close（lcorolib.c:176）+ lua_closethread → luaE_resetthread
/// （lstate.c:329）：重置 CI 链 → YIELD 视同 OK → closeprotected(全栈) →
/// 错误值落栈底。状态语义（实测 k01–k14 逐一钉住）：
///   未启动 / 已 yield → 关 tbc（__close 收 1 参），成功 → (true)
///   正常返回死亡      → (true)
///   因错误死亡        → (false, 原错误值)：status 透传，tbclist 已空也照返
///   normal（它 resume 了我）→ raise "cannot close a normal coroutine"
///   关自己            → **不返回**：协程就此结束（0 结果，或 __close 的错误）
///   关 main（当前）   → raise "cannot close main thread"
inline int c_close(VM& vm, int base, int narg) {
  Coroutine* c = vm.cur;  // 无参 = 关当前线程（参考 getoptco）
  if (narg >= 1) {
    if (!state::is_thread(&vm.s(base)))
      argerr(vm, 1, "thread", vm.s(base).tt);
    c = state::co_value(&vm.s(base));
  }
  const bool self = (c == vm.cur);
  if (self) {
    if (c == vm.main_co) vm.error("cannot close main thread", 1);
  } else if (c->status == state::CoStatus::Running) {
    vm.error("cannot close a normal coroutine", 1);
  }

  const bool was_errored = c->errored;
  Value errval = c->err;  // 错死的协程：close 返回它的原错误
  Coroutine* caller = self ? nullptr : vm.cur;
  if (!self) {
    vm.cur = c;
    c->status = state::CoStatus::Running;  // __close 里可查 status(running())
  }
  // 参考 resetCI：清 CI 链（挂起帧逻辑作废）。**不动 top**——待关变量就在
  // top 之下，call_close 的 raise_top/push 必须落在它们之上，否则踩掉后一个
  // 变量（M5c-2 Stage 1 在 pcall 收口处踩过同一个坑）。
  vm.cis().clear();
  vm.pending().reset();
  // **参考 resetCI 也清 `L->errfunc`**（lstate.c:158 的注释："stack unwind
  // can throw away the error function"）。不清的话，协程里一个**挂起中的
  // xpcall** 留下的 msgh 会被 close 时的 __close 错误误用——coroutine.lua:560
  // 专测这个形状（`local x = 134` 覆盖 msgh 槽，期望 close 返回 134）。
  c->thread.errfunc = -1;
  c->thread.msgh_depth = 0;
  c->thread.n_cont = 0;  // 续延随帧一起作废
  bool failed = was_errored;
  // **关到一个不剩为止**（参考 luaE_resetthread → luaD_closeprotected 的
  // `for (;;)`）：`__close` 自己报错时，用它作**新的**错误对象继续关剩下的，
  // 直到某个 __close 正常返回。`close_tbc` 是"先弹出再调用"，所以报错时
  // 剩下的清单还在，循环天然可续。
  // 静默吞掉这个循环的后果（实测 coroutine.lua:228）：两个 <close>，内层报
  // 111、外层应当收到 111 再报 200 ⇒ 最终错误是 200；只关一层就返回 111。
  for (;;) {
    try {
      // 错死的协程按参考把原错误透传给 __close（2 参形式）；其余正常关闭（1 参）
      M::close_tbc(vm, 0, failed ? &errval : nullptr);
      break;
    } catch (const Raise& r) {
      // **`CoClose` 不是新错误**：`__close` 里 `coroutine.close(co)` 关自己时，
      // 参考走 lua_closethread → luaD_throwbaselevel，直接跳到本协程的 base
      // level——外层这次 close 的 closeprotected 被整个跳过。内层 c_close 已经
      // 把 status/errored/err 落定，外层只按它收尾。
      // 当错误处理的后果（实测 cc1）：`errval` 从槽 0 取到的是栈底的 __close
      // **函数本身**，于是 main 拿到 `(false, <function>)`，而参考是 `true`。
      if (r.reason == DeoptReason::CoClose) {
        failed = c->errored;
        errval = c->err;
        break;
      }
      failed = true;
      errval = vm.s(static_cast<int>(r.err_value.raw()));
    }
  }
  // 协程已死：栈、上值、tbc、续延全部作废
  vm.cis().clear();
  vm.tbclist().clear();
  vm.openupvals().clear();
  vm.pending().reset();
  vm.top() = 0;
  c->status = state::CoStatus::Dead;
  c->started = true;
  c->errored = failed;
  c->err = failed ? errval : Value{};

  if (self) throw Raise{SlotIndex{0}, DeoptReason::CoClose};  // 不返回

  vm.cur = caller;
  // **一次 close 消费掉"错死"状态**：参考 lua_closethread → luaE_resetthread
  // → resetCI 把 `L->status = LUA_OK` 写回去了。所以错死的协程第一次 close
  // 返回 `(false, 原错误)`，**第二次开始返回 `(true)`**（coroutine.lua:196
  // 的 "after closing, no more errors" 专测这一格）。本侧此前把 errored 留着
  // 不清，第二次 close 还是 `(false, 100)`。
  c->errored = false;
  c->err = Value{};
  vm.ensure(base + 2);
  if (failed) {
    set_bool(&vm.s(base), false);
    vm.s(base + 1) = errval;
    return 2;
  }
  set_bool(&vm.s(base), true);
  return 1;
}

/// coroutine.running() → co, ismain
inline int c_running(VM& vm, int base, int) {
  vm.ensure(base + 2);
  state::set_thread(&vm.s(base), vm.cur);
  set_bool(&vm.s(base + 1), vm.cur == vm.main_co);
  return 2;
}

/// coroutine.status(co) → "running"|"suspended"|"normal"|"dead"
inline int c_status(VM& vm, int base, int narg) {
  // 参考是 luaL_checktype(L, 1, LUA_TTHREAD) ⇒ `coroutine.status()` 报
  // "thread expected, got no value"（实测），所以这里**要**看 narg
  if (narg < 1 || !state::is_thread(&vm.s(base)))
    argerr(vm, 1, "thread", arg_at(vm, base, narg, 1).tt, narg >= 1);
  Coroutine* c = state::co_value(&vm.s(base));
  std::string_view s;
  if (c == vm.cur) s = "running";
  else switch (c->status) {
    case state::CoStatus::Running: s = "normal"; break;
    case state::CoStatus::Suspend: s = "suspended"; break;
    case state::CoStatus::Dead: s = "dead"; break;
  }
  vm.set_str(&vm.s(base), s);
  return 1;
}

inline int c_isyieldable(VM& vm, int base, int narg) {
  // 参考 lcorolib.c:163 luaB_yieldable：getoptco = 无参取当前线程，有参必须是
  // thread（否则 "bad argument #1 to 'coroutine.isyieldable' (thread expected,
  // got X)"），然后答 yieldable(co)。
  // yieldable = (nCcalls & 0xffff0000) == 0（lstate.h:104），只有
  // luaD_callnoyield（ldo.c:786 的 nyci）会置那 16 位。主 chunk 是经
  // lua_pcall 进来的，所以 main 全程背着一个不可 yield 的帧；协程经
  // luaB_resume → luaD_call（可 yield）启动，那 16 位恒 0。
  // 实测 13 个数据点（fresh / suspended / dead / error-dead / self-arg /
  // main-from-co / nested-self …）全部落在 "main→false，任何协程→true"。
  // **别把它读成"我在不在协程里"**：那只是同一机制在当前可达宿主形态下的投影，
  // 换成用 lua_call 跑主 chunk 的宿主，main 就该是 true。
  state::Coroutine* co = vm.cur;
  if (narg >= 1) {
    if (!state::is_thread(&vm.s(base)))
      argerr(vm, 1, "thread", vm.s(base).tt);
    co = state::co_value(&vm.s(base));
  }
  // M5c-1 的精确性论证仍成立：resume 只在纯 Lua 链上被命中。
  // M5b-3 补上另一半：`__gc` 走 callnoyield，所以**协程里的 `__gc` 内**
  // isyieldable 也是 false（参考实测）。判据同 yieldable(co)：
  // "不是 main" 且 "当前没有不可 yield 帧"。
  bool y = co != vm.main_co;
  if (y && co == vm.cur) y = co->thread.n_noyield == 0;
  set_bool(&vm.s(base), y);
  return 1;
}

inline int c_wrap(VM& vm, int base, int narg) {
  if (narg < 1 || !state::is_function(&vm.s(base)))
    argerr(vm, 1, "function", arg_at(vm, base, narg, 1).tt, narg >= 1);
  Coroutine* c = vm.new_coroutine();
  // **锚**：`new_c_closure` 是又一次可失败分配，而它一旦走进紧急回收，此刻
  // 只活在 C++ 局部里的 `c` 会被 sweep 掉——参考不给它设锚是因为
  // `lua_newthread` 的返回值**本来就压在建程栈上**（栈即根）。
  // 这里不抬 top 而是用锚：C 帧的 `CallInfo::top` 没赋值，抬不得。
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(c));
  c->body = vm.s(base);
  c->status = state::CoStatus::Suspend;
  Value nil{};  // 先占一个上值槽，下面填协程（C 闭包按值持上值）
  Closure* cl = vm.new_c_closure(&c_wrap_call, std::span<const Value>(&nil, 1));
  state::set_thread(&cl->upvalues[0], c);
  state::set_closure(&vm.s(base), cl);  // 写进栈槽：cl 挂上根，c 随它可达
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(c));
  return 1;
}

}  // namespace co

// ---------- 终结器：__gc（M5b-3，参考 GCTM，lgc.c:968） ----------
namespace fin {

/// **luaC_checkfinalizer** 里"判新元表带不带 `__gc`"的那一半。gc 认不得元方法
/// 名表（依赖方向），所以整条判据做成钩子；命中才把对象迁进 finobj。
/// 参考用 `gfasttm(g, mt, TM_GC)`——那是个带失效协议的缓存，语义上等价于
/// 直接查字段，本侧没有缓存（少一处"改了元表忘了失效"的可观测偏差）。
inline void check_finalizer(gc::Collector& c, GCObject* o, obj::Table* mt) {
  VM* vm = static_cast<VM*>(c.ctx());
  if (vm == nullptr || vm->tmname[ltm::TmGc] == nullptr) return;
  Value k;
  set_gc(&k, reinterpret_cast<GCObject*>(vm->tmname[ltm::TmGc]));
  if (c.t_get(mt, k) == nullptr) return;  // notm
  c.check_finalizer(o);
}

/// GCTM 的对应物。四条规格全部来自参考，且每条都有实测依据：
///   * **0 结果**：`dothecall` 是 `luaD_callnoyield(L, L->top.p - 2, 0)`，
///     `__gc` 的返回值一律丢弃；
///   * **不许 yield**：走的是 callnoyield（见 `Thread::n_noyield`）；
///   * **报错只发警告**然后继续回收（luaE_warnerror："error in __gc (<msg>)"），
///     **绝不**把错误抛回收流程——那会让一次 `collectgarbage()` 因为某个对象的
///     终结器写错而整个失败；
///   * **期间不推 GC 步**（参考 `gcstp |= GCSTPGC`）：否则 `__gc` 里一次分配
///     就能在回收中途再插一轮回收。
inline void call_gc(gc::Collector& c, GCObject* o) {
  VM* vm = static_cast<VM*>(c.ctx());
  if (vm == nullptr) return;  // VM 已销毁（关闭期不跑 __gc，见 PLAN 的已知偏差）
  Value v;
  set_gc(&v, o);
  const Value* tm = ltm::gettmbyobj(*vm, &v, ltm::TmGc);
  if (tm == nullptr) return;  // 元表可能被换掉了，参考同判（notm 就跳过）
  const Value f = *tm;  // 先拷：下面 push 可能搬栈
  const int func = vm->top();
  vm->ensure(func + 2);
  vm->s(func) = f;
  vm->s(func + 1) = v;
  vm->top() = func + 2;
  // 停步 + 不许 yield，两个都必须在展开里还原
  const bool was_stopped = c.stopped();
  c.stop(true);
  c.set_internal_stop(true);  // 参考 gcstp 的 GCSTPGC 位（collectgarbage 可见）
  struct Step_guard {
    gc::Collector& c;
    bool old;
    ~Step_guard() { c.stop(old); c.set_internal_stop(false); }
  } step_guard{c, was_stopped};
  state::VM::NoYieldGuard no_yield{*vm};
  // 参考 lgc.c:983：GCTM 调终结器之前给**调用者帧**置 CIST_FIN，
  // `funcnamefromcall` 据此把这次调用报成 `metamethod`/`__gc`
  // （`debug.getinfo(1)` 在 `__gc` 里的 namewhat 就是它）。按**下标**存，
  // 因为终结器自己的帧会压在后面，按 back() 清会清错帧。
  const std::size_t caller_idx =
      vm->cis().empty() ? static_cast<std::size_t>(-1) : vm->cis().size() - 1;
  struct Fin_guard {
    state::VM* vm;
    std::size_t idx;
    ~Fin_guard() {
      if (idx != static_cast<std::size_t>(-1) && idx < vm->cis().size())
        vm->cis()[idx].fin = false;
    }
  } fin_guard{vm, caller_idx};
  if (caller_idx != static_cast<std::size_t>(-1))
    vm->cis()[caller_idx].fin = true;
  std::string err;
  bool failed = false;
  try {
    auto r = vm->try_call(func, 1, 0);
    if (!r) {
      failed = true;
      const Value e = vm->s(static_cast<int>(r.error().value.raw()));
      err = is_string(&e) ? std::string(vm->string_view_of(e))
                          : std::string("error object is not a string");
    }
  } catch (const Raise& e) {  // 连 Yield 都不该漏出来（n_noyield 已挡住）
    failed = true;
    const Value ev = vm->s(static_cast<int>(e.err_value.raw()));
    err = is_string(&ev) ? std::string(vm->string_view_of(ev))
                         : std::string("error object is not a string");
  }
  vm->top() = func;
  if (failed && vm->warn_fn != nullptr)
    vm->warn_fn(*vm, "error in __gc (" + err + ")", /*tocont=*/false);
}

}  // namespace fin

/// 注册 base 桩（pcall/error）到 globals（M6 迁入正式 base 库）
inline void register_base_stub(VM& vm) {
  auto reg = [&](std::string_view n, CFn f) {
    Value k, v;
    vm.set_str(&k, n);
    state::set_cfunction(&v, f);
    vm.gc_.t_set(vm.globals, k, v);
  };
  reg("pcall", base::c_pcall);
  reg("error", base::c_error);
  reg("collectgarbage", base::c_collectgarbage);  // M5b-2a：GC 的差分入口
}

/// 注册协程库到 globals（M6 正式 base 库落地后迁移）
inline void register_coroutine_lib(VM& vm) {
  // 注册成 **coroutine 表**（与参考一致：官方套件写的是 coroutine.create）。
  // 之前只挂扁平全局名，官方文件第一行 coroutine.running() 就撞墙。
  // 扁平名仍要保留的话走 libs::alias_flat，由测试驱动自己加，不塞进 VM。
  obj::Table* lib = vm.gc_.new_table();
  // 锚点：lib 在挂进 globals 之前只活在 C++ 局部里，而中间每个 reg() 都 intern
  // 一个名字（可失败分配）。同 ltm::init 的理由，见那里的注释。
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  auto reg = [&](std::string_view n, CFn f) {
    Value k, v;
    vm.set_str(&k, n);
    state::set_cfunction(&v, f);
    vm.gc_.t_set(lib, k, v);
    vm.gc_.stress_only_point();  // 证明 lib 那条锚承重
  };
  reg("create", co::c_create);
  reg("close", co::c_close);
  reg("resume", co::c_resume);
  reg("running", co::c_running);
  reg("status", co::c_status);
  reg("wrap", co::c_wrap);
  reg("yield", co::c_yield);
  reg("isyieldable", co::c_isyieldable);
  Value gk, gv;
  vm.set_str(&gk, "coroutine");
  set_gc(&gv, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, gk, gv);  // globals 是根
  vm.gc_.t_set(vm.loaded, gk, gv);   // loaded 登记（参考 luaL_requiref）
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

// ---------- 装配 ----------
inline void setup(VM& vm) {
  // vmcall 多了个默认参数（尾调用要传 __call 穿透计数），函数指针类型对不上，
  // 用无捕获 lambda 包一层（与 tryfunc_fn 同一套办法）。
  vm.call_fn = [](VM& v, int f, int a, int r) { return vmcall(v, f, a, r); };
  vm.tryfunc_fn = [](VM& v, int f) { M::tryfunc_tm(v, f); };
  vm.closeprotected_fn = [](VM& v, int b, int e) { return M::closeprotected(v, b, e); };
  // 终结器（M5b-3）：`__gc` 的调用与"新元表带不带 __gc"的判据都注入给收集器。
  // 无捕获 lambda → 函数指针，与 Ext 同一套办法（gc 认不得 VM）。
  vm.gc_.set_callgc_fn(&fin::call_gc);
  vm.gc_.set_checkfinalizer_fn(&fin::check_finalizer);
  // GC 扩展点（M5b-2a）：闭包/上值/协程/proto 的字段访问器 + VM 侧根枚举。
  // 必须在任何分配之前装好——没装钩子的对象进了 allgc，收集器既标不了也放不掉。
  state::install_gc_hooks(vm.gc_);
  vm.gc_.set_extern_name_fn(
      [&vm](std::uint32_t id) { return std::string(vm.extern_type_name(id)); });
  vm.gc_.set_error_fn([](gc::Collector& c, const char* msg) {
    // error_fn 只从 VM 路径触发（Collector 由 VM 驱动）；VM 从 Collector 的
    // 显式 ctx 找回——同一线程可以有多台 VM。
    if (VM* vm = static_cast<VM*>(c.ctx()); vm != nullptr) {
      if (std::strcmp(msg, "not enough memory") == 0) {
        // OOM 路径**绝不能再分配**。error_plain 会 intern 消息串，而 intern
        // 又要 reallocate——此刻内存已经不够，于是 raise_oom → error_plain →
        // new_string → reallocate → raise_oom，无限递归直到栈溢出
        // （asan 实测 stack-overflow，是 --max-mem 压出来的，见缺口 ④）。
        // 参考的解法是 luaS_init 预 intern G->memerrmsg；本侧照做。
        if (c.has_memerrmsg()) vm->raise_value(c.memerrmsg());
        vm->error_plain(msg);  // 兜底：Collector 独立使用时
      }
      vm->error(msg);
    }
    throw Raise{SlotIndex{0}, DeoptReason::Error};
  });
  // OOM 消息必须在"还可能 OOM 之前"备好——参考 luaS_init 的 G->memerrmsg。
  vm.gc_.init_memerrmsg();
  // `errerr`（"error in error handling"）同样发生在"错误处理自己没栈了"的时刻，
  // 消息串必须提前备好——那条路径不许分配（见 init_errerrmsg 的注释）。
  vm.gc_.init_errerrmsg();
  vm.gc_.init_mode_name();  // 弱表判据要在标记期读 "__mode"，同样必须提前备好
  // 锚点表同理，而且更严格：**建表本身就是一次可失败分配**，若把它推迟到
  // 第一次 anchor_obj，那次紧急回收恰好发生在"正要被锚的对象还没进表"的时刻
  // ——自己把自己收掉。装配期没有对象只活在 C++ 局部里，是唯一的建表时机。
  vm.gc_.init_anchor_table();
  M::init(vm);
  if (vm.globals == nullptr) vm.globals = vm.gc_.new_table();
  // loaded 与 globals 同一时刻建：两者都是"装配期就要有"的根，晚一步就会遇到
  // "intern 一个字符串触发 GC，而库表只活在 C++ 局部里"的窗口（见
  // register_coroutine_lib 的锚点注释）。
  if (vm.loaded == nullptr) vm.loaded = vm.gc_.new_table();
  register_base_stub(vm);
  register_coroutine_lib(vm);
  // main 也是协程对象：状态恒 Running（status(main) 非当前时 → "normal"，
  // 参考 auxstatus 里 lua_status(main)==LUA_OK 且有帧 → COS_NORM）
  vm.main_co->status = state::CoStatus::Running;
  vm.main_co->started = true;
}

}  // namespace lua::vm

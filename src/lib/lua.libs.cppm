// lua.libs —— base 库（M6 第一批：不回调 Lua 的那些函数）
//
// 定位（PLAN §4 M6 行）：标准库是**面向差分测试的薄壳**，生产路径走宿主 FFI，
// 所以默认档是"够用即可"，不追性能与完备。但**语义规格不许将就**：可观察行为
// 按 lbaselib.c 逐函数照抄，索引按 DIALECT.md 翻成 0-based。
//
// 本批刻意**不含需要"从 C 里调 Lua 函数"的函数**（tostring/print 的 __tostring、
// pairs 的 __pairs、xpcall 的 msgh、warn、tonumber 的带基数形式）：那要先在
// lua.ltm 补一个"按名字查元方法"的入口（参考的 __tostring/__pairs 不是 fast
// event，走 luaL_getmetafield）。tostring/print 本批先给**无元方法**版本，
// 差一条 __tostring 记在下面 open() 的注释里，不留隐蔽缺口。
module;
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <optional>
#include <span>
#include <vector>

export module lua.libs;

import lua.core;
import lua.err;
import lua.obj;
import lua.num;
import lua.str;
import lua.gc;
import lua.state;
import lua.ltm;
import lua.vm;

export namespace lua::libs {

using state::CFn;
using state::VM;

// ---------- luaL_check* 族（lauxlib.c） ----------
// 消息形状逐字照抄：bad argument #N to 'f' (<what>)
[[noreturn]] inline void argerr(VM& vm, std::string_view fname, int arg,
                                std::string_view what) {
  vm.error("bad argument #" + std::to_string(arg) + " to '" + std::string(fname) +
               "' (" + std::string(what) + ")",
           /*skip=*/1);
}
[[noreturn]] inline void err_expected(VM& vm, std::string_view f, int arg) {
  argerr(vm, f, arg, "value expected");
}
/// luaL_checktype："<T> expected, got <U>"
inline void check_type(VM& vm, const Value& v, std::uint8_t want,
                       std::string_view f, int arg) {
  if (tt::novariant(v.tt) != want)
    argerr(vm, f, arg,
           std::string(VM::typename_of(want)) + " expected, got " +
               std::string(VM::typename_of(v.tt)));
}
/// luaL_checkinteger（lauxlib.c）的对应物。参考这条路是
/// `lua_tointegerx` → `tointeger`（lvm.h:62，**含串强转**）→
/// `luaV_tointegerns(..., LUA_FLOORN2I = F2Ieq)`，所以有两件事容易搞错：
///   * **数字串会转**：`string.rep("x", "3")` 在参考里是 "xxx"，不是错误；
///   * **非整浮点不是截断，是报错**：`string.rep("x", 2.5)` 报
///     "number has no integer representation"（`interror`，lauxlib.c:196）。
/// 本侧此前写成"浮点截断 + 拒收数字串"，两条都是与参考的行为偏差
/// （实测：`string.sub("hello", 2.7)` 参考报错、本侧返回 "llo"）。
/// 差分锚点：vmdiff 的 numcoerce 模板 + tests/unit/vm_test.cpp 的 V105。
inline std::int64_t check_int(VM& vm, const Value& v, std::string_view f,
                              int arg) {
  std::int64_t r = 0;
  if (lua::vm::to_integer_coerce(vm, &v, &r, lua::vm::kF2Ieq)) return r;
  // 参考 `interror`（lauxlib.c）判的是 **`lua_isnumber`**，而它对数字串也真：
  // 所以 "3.5" 走的是 "number has no integer representation"，只有压根不是数
  // （"x" / nil / 表）才是 "number expected, got <类型>"。本侧此前拿
  // `is_number(&v)`（看的是**存储类型**）判，数字串就分错到了后者——实测
  // `string.rep("x","3.5")` 参考报前者、本侧曾报后者（mathdiff 抓到）。
  double ignored = 0;
  if (lua::vm::to_number_coerce(&v, &ignored))
    argerr(vm, f, arg, "number has no integer representation");
  argerr(vm, f, arg, "number expected, got " + std::string(VM::typename_of(v.tt)));
}
/// luaL_optinteger：nil 与**缺席**都取默认值（luaL_opt 的判据）
inline std::int64_t opt_int(VM& vm, const Value* v, bool present,
                            std::string_view f, int arg, std::int64_t def) {
  if (!present || is_nil(v)) return def;
  return check_int(vm, *v, f, arg);
}

inline void set_str(VM& vm, Value* o, std::string_view s) {
  vm.set_str(o, s);
}

// ---------- type / next / 长度 ----------

/// type(v)（luaB_type）：**零实参是错误**（luaL_checkany → "value expected"），
/// 不是"取到 nil"。
inline int c_type(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "type", 1);
  set_str(vm, &vm.s(base), VM::typename_of(vm.s(base).tt));
  return 1;
}

/// next(t [, k])（luaB_next）。键是**值**不是位置，所以 0-based 不改动它。
inline int c_next(VM& vm, int base, int narg) {
  check_type(vm, vm.s(base), tt::TTABLE, "next", 1);
  Value key{};  // lua_settop(L,2)：缺第二参就是 nil
  if (narg >= 2) key = vm.s(base + 1);
  Value nk, nv;
  if (vm.gc_.t_next(obj::gco2t(gc_value(&vm.s(base))), key, nk, nv)) {
    vm.s(base) = nk;
    vm.ensure(base + 2);
    vm.s(base + 1) = nv;
    return 2;
  }
  set_nil(&vm.s(base));
  return 1;
}

/// rawlen(t|s)（luaB_rawlen）：只接受表与串。
inline int c_rawlen(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "rawlen", 1);
  const Value& v = vm.s(base);
  std::int64_t n;
  if (tt::novariant(v.tt) == tt::TTABLE)
    n = static_cast<std::int64_t>(vm.gc_.t_len(obj::gco2t(gc_value(&v))));
  else if (tt::novariant(v.tt) == tt::TSTRING)
    n = static_cast<std::int64_t>(obj::gco2ts(gc_value(&v))->len());
  else
    argerr(vm, "rawlen", 1, "table or string expected, got " +
                                std::string(VM::typename_of(v.tt)));
  set_int(&vm.s(base), n);
  return 1;
}

// ---------- rawget / rawset / rawequal / getmetatable / setmetatable ----------

inline int c_rawget(VM& vm, int base, int narg) {
  check_type(vm, vm.s(base), tt::TTABLE, "rawget", 1);
  if (narg < 2) err_expected(vm, "rawget", 2);
  const Value* p = vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(base))), vm.s(base + 1));
  if (p != nullptr)
    vm.s(base) = *p;
  else
    set_nil(&vm.s(base));
  return 1;
}

/// rawset(t, k, v) → t（luaB_rawset：settop(3) + rawset 后返回栈顶，即 t）
inline int c_rawset(VM& vm, int base, int narg) {
  check_type(vm, vm.s(base), tt::TTABLE, "rawset", 1);
  if (narg < 2) err_expected(vm, "rawset", 2);
  if (narg < 3) err_expected(vm, "rawset", 3);
  vm.gc_.t_set(obj::gco2t(gc_value(&vm.s(base))), vm.s(base + 1), vm.s(base + 2));
  return 1;  // base 槽仍是 t
}

inline int c_rawequal(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "rawequal", 1);
  if (narg < 2) err_expected(vm, "rawequal", 2);
  // equalobj 的 raw 形：不走 __eq，但保留 int/float 数值相等。
  // 写全 lua::vm::——形参名 vm 遮蔽了同名命名空间。
  set_bool(&vm.s(base), lua::vm::equalobj(vm, &vm.s(base), &vm.s(base + 1), true));
  return 1;
}

inline int c_getmetatable(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "getmetatable", 1);
  obj::Table* mt = vm.metatable_of(vm.s(base));
  if (mt == nullptr) {
    set_nil(&vm.s(base));
    return 1;
  }
  // __metatable 存在则用它替换返回值（保护元表）。它是**普通字段**，不是
  // fast event，所以直接查表，不走 ltm 的事件表。
  Value k;
  set_str(vm, &k, "__metatable");
  if (const Value* p = vm.gc_.t_get(mt, k); p != nullptr)
    vm.s(base) = *p;  // 栈是根，不需要写屏障
  else
    set_gc(&vm.s(base), reinterpret_cast<GCObject*>(mt));
  return 1;
}

/// setmetatable(t, mt) → t（luaB_setmetatable）
inline int c_setmetatable(VM& vm, int base, int narg) {
  check_type(vm, vm.s(base), tt::TTABLE, "setmetatable", 1);
  const Value mtv = narg >= 2 ? vm.s(base + 1) : Value{};
  if (narg >= 2 && !is_nil(&mtv) && tt::novariant(mtv.tt) != tt::TTABLE)
    argerr(vm, "setmetatable", 2, "nil or table expected, got " +
                                      std::string(VM::typename_of(mtv.tt)));
  obj::Table* t = obj::gco2t(gc_value(&vm.s(base)));
  // 保护元表：已有元表上带 __metatable 字段就不许换（luaL_getmetafield 查
  // 的是**旧**元表，所以要先判空）
  Value k;
  set_str(vm, &k, "__metatable");
  if (t->metatable != nullptr && vm.gc_.t_get(t->metatable, k) != nullptr)
    vm.error("cannot change a protected metatable", /*skip=*/1);
  vm.gc_.set_metatable(t, is_nil(&mtv) ? nullptr : obj::gco2t(gc_value(&mtv)));
  return 1;  // 返回 t
}

// ---------- 按名字查元方法（luaL_getmetafield / luaL_callmeta） ----------
// 为什么不在 lua.ltm 里做：参考的 __tostring/__pairs/__name/__metatable **不是
// fast event**（ltm.h 的事件表里没有它们，是 luaL_getmetafield 按名字查普通字段），
// 本侧 ltm 的 25 项事件表与之一致。所以这里直接查元表的普通字段，不动事件表。
// 已知简化：lua_getmetatable 遇到"保护元表"（带 __metatable 字段）时会把
// __metatable 的值当元表返回，本侧拿的是真元表。影响面是"给保护了元表的对象
// 调 tostring"这种组合，官方套件没有；记进 M6 待办。
/// glibc "%p" 的形状：小写、带 0x、不补前导零。vmdiff 的归一化正则
/// `0x[0-9a-f]+` 按这个形状写。
inline std::string hex_ptr(const void* p) {
  static constexpr char kHex[] = "0123456789abcdef";
  const auto v = static_cast<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(p));
  std::string out = "0x";
  bool started = false;
  for (int sh = static_cast<int>(8 * sizeof(v) - 4); sh >= 0; sh -= 4) {
    const auto nib = static_cast<std::uint8_t>((v >> sh) & 0xFu);
    if (nib != 0) started = true;
    if (started || sh == 0) out += kHex[nib];
  }
  return out;
}

inline const Value* metafield(VM& vm, const Value& o, std::string_view name) {
  obj::Table* mt = vm.metatable_of(o);
  if (mt == nullptr) return nullptr;
  Value k;
  set_str(vm, &k, name);
  return vm.gc_.t_get(mt, k);
}

/// 从 C 里调一个函数值（1 参 1 结果）。栈纪律：在**当前 top 之上**搭
/// <f, arg>，调完把结果取走、top 复位——不碰调用方的槽位区。
inline Value call1(VM& vm, const Value& f, const Value& a) {
  const int func = vm.top();
  vm.ensure(func + 2);
  vm.s(func) = f;
  vm.s(func + 1) = a;
  vm.top() = func + 2;
  vm.call(func, 1, 1);
  const Value r = vm.s(func);
  vm.top() = func;
  return r;
}

/// luaL_callmeta：有元方法则调用它（1 参，nres 结果，写到 out[0..nres)）。
/// 参考只判"是不是 nil"，非函数的元方法照调——错误消息因此是 "attempt to call
/// a X value"，本侧由 vm.call 自然给出，不另写。
/// **不支持 yield 穿过元方法**（参考的 __pairs 用 lua_callk + pairscont 做到）：
/// 本侧 C 函数要接住 yield 得往 CallInfo 上挂续延，见文件头 TODO。
inline bool call_metafield(VM& vm, const Value& o, std::string_view name,
                           int nres, Value* out) {
  const Value* f = metafield(vm, o, name);
  if (f == nullptr || is_nil(f)) return false;
  const int func = vm.top();
  vm.ensure(func + 2);
  vm.s(func) = *f;
  vm.s(func + 1) = o;
  vm.top() = func + 2;
  vm.call(func, 1, nres);
  for (int i = 0; i < nres; i++) out[i] = vm.s(func + i);
  vm.top() = func;
  return true;
}
inline bool call_metafield(VM& vm, const Value& o, std::string_view name,
                           Value& one) {
  return call_metafield(vm, o, name, 1, &one);
}

// ---------- pairs / ipairs（DIALECT.md §1：ipairs 迭代 0,1,…） ----------

/// pairs(t)（luaB_pairs）。**返回 4 个值**：迭代器、状态、初值、待关对象
/// （参考第 4 个恒 nil，是给 `<close>` 用的）。有 `__pairs` 则调它拿 4 个值。
inline int c_pairs(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "pairs", 1);
  const Value t = vm.s(base);
  Value r[4];
  vm.ensure(base + 4);
  if (call_metafield(vm, t, "__pairs", 4, r)) {
    for (int i = 0; i < 4; i++) vm.s(base + i) = r[i];
    return 4;
  }
  state::set_cfunction(&vm.s(base), &c_next);
  vm.s(base + 1) = t;
  set_nil(&vm.s(base + 2));
  set_nil(&vm.s(base + 3));
  return 4;
}

/// ipairsaux：i = i + 1；返回 (i, t[i])，t[i] 为 nil 时只返回 i。
/// 方言：初值是 **-1**（参考是 0），于是第一次取到的下标是 0。
/// 非表实参：参考走 lua_geti（会过 __index），本侧 C 函数够不到 VM 的 GETI
/// 元表路径，退化为"取不到值 ⇒ 只返回下标 ⇒ 循环立刻结束"。将就，记在 open()
/// 的 TODO 里（官方套件没有依赖 ipairs 走 __index 的用例）。
inline int c_ipairsaux(VM& vm, int base, int narg) {
  if (narg < 2) err_expected(vm, "for iterator", 2);
  // **先把表拷出来**：CFn 的契约是结果写回 base，而 base 正是第一个实参
  // （表）所在的槽。先写回下标再回头读 base，读到的是刚写进去的整数
  // （实测 ipairs 循环里 v 恒 nil）。
  const Value t = vm.s(base);
  const std::int64_t i = check_int(vm, vm.s(base + 1), "for iterator", 2) + 1;
  if (tt::novariant(t.tt) != tt::TTABLE) {
    set_nil(&vm.s(base));
    return 1;
  }
  Value key;
  set_int(&key, i);
  const Value* p = vm.gc_.t_get(obj::gco2t(gc_value(&t)), key);
  if (p != nullptr && !is_nil(p)) {
    vm.ensure(base + 2);
    set_int(&vm.s(base), i);
    vm.s(base + 1) = *p;
    return 2;
  }
  // **返回 nil，不是下标。** 参考 `return (lua_geti(L,1,i) == LUA_TNIL) ? 1 : 2`
  // 里的 `1` 指的是"栈顶那 1 个值"，而 lua_geti 已经把取到的值压上去了——所以
  // 取不到时返回的是那个 **nil**，泛型 for 靠它判停。照字面理解成"返回下标"会
  // 让下标恒真：实测死循环，且循环体第二个变量恒 nil。
  set_nil(&vm.s(base));
  return 1;
}

inline int c_ipairs(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "ipairs", 1);
  const Value t = vm.s(base);
  vm.ensure(base + 3);
  state::set_cfunction(&vm.s(base), &c_ipairsaux);
  vm.s(base + 1) = t;
  set_int(&vm.s(base + 2), -1);  // 方言：初值 -1 ⇒ 首个下标 0
  return 3;
}

// ---------- select（DIALECT.md §1：整数形式 0-based） ----------
/// 参考是 start = i - 1，方言是 start = i，其余分支逐字照抄：
/// start<0 报 index out of range；start 超过实参数**夹取并返回 0 个值**；
/// 负数 -k 取末尾 k 个（不随 0-based 变）。
/// 另一个照抄的细节：'#' 判定只看**首字符**，所以 select("#xyz", …) 也返回计数。
inline int c_select(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "select", 1);
  const Value v0 = vm.s(base);
  const int n_va = narg - 1;  // 去掉选择子本身
  if (is_string(&v0) && !obj::gco2ts(gc_value(&v0))->view().empty() &&
      *obj::gco2ts(gc_value(&v0))->view().data() == '#') {
    set_int(&vm.s(base), n_va);
    return 1;
  }
  const std::int64_t k = check_int(vm, v0, "select", 1);
  const std::int64_t start = k < 0 ? n_va + k : k;
  if (start < 0) argerr(vm, "select", 1, "index out of range");
  const std::int64_t from = start > n_va ? n_va : start;
  const int out = static_cast<int>(n_va - from);
  for (int i = 0; i < out; i++) vm.s(base + i) = vm.s(base + 1 + from + i);
  return out;
}

// ---------- assert ----------
/// assert(c, ...)：条件为真**返回全部实参**（不是返回 true）；为假时取第 2 参
/// 当错误值原样抛（非串不加位置前缀），没有第 2 参才用 "assertion failed!"，
/// 多余实参丢弃。
inline int c_assert(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "assert", 1);
  if (!is_false(&vm.s(base)) && !is_nil(&vm.s(base))) return narg;  // 真：原样返回
  if (narg >= 2) {
    const Value msg = vm.s(base + 1);
    if (is_string(&msg))
      vm.error(std::string(vm.string_view_of(msg)), /*skip=*/1);
    vm.raise_value(msg);
  }
  vm.error("assertion failed!", /*skip=*/1);
}

// ---------- tostring / print ----------
/// luaL_tolstring 的对应物，返回**值**（不是 string）：`__tostring` 的返回值
/// 原样交回，但只接受串或数字（数字转串），其余报错——判据是 lua_isstring，
/// 见下面注释。参考 5.5 的 luaL_tolstring 里**没有重入保护**（那是更早版本的
/// buffer 形态才有的，别照记忆加）。
/// 数字走 M2c 钉过的 num::int_tostr/float_tostr——**不许另写一套**，否则
/// vmdiff 逐字节比会假失败（PLAN §4 M6 红线）。其余类型是 "kind: 0xADDR"，
/// kind 可被 `__name` 元字段替换（luaL_tolstring 的 default 分支），地址由
/// harness 归一化。
inline Value tostring_value(VM& vm, const Value& v) {
  Value r;
  if (call_metafield(vm, v, "__tostring", r)) {
    // 参考这里判的是 **lua_isstring**——它不是宏而是 lapi.c 的函数，
    // `(t == LUA_TSTRING || t == LUA_TNUMBER)`，因为末尾的 lua_tolstring 能把
    // 数字转串。实测（5.5.1）：__tostring 返回 42 → tostring 得 "42"；返回
    // true/nil/表 → 报 '__tostring' must return a string。
    // 只看 is_string 会把"返回数字"这种合法用法误判成错误。
    if (is_string(&r)) return r;
    if (is_number(&r)) {
      char nb[num::kN2SBuf];
      const std::size_t n = is_integer(&r)
              ? num::int_tostr(r.payload.i, nb, sizeof(nb))
              : num::float_tostr(r.payload.n, nb, sizeof(nb));
      Value out;
      set_str(vm, &out, std::string_view(nb, n));
      return out;
    }
    vm.error("'__tostring' must return a string", /*skip=*/1);
  }
  char buf[num::kN2SBuf];
  std::string s;
  switch (tt::novariant(v.tt)) {
    case tt::TNIL: s = "nil"; break;
    case tt::TBOOLEAN: s = is_false(&v) ? "false" : "true"; break;
    case tt::TNUMBER:
      s = is_integer(&v)
              ? std::string(buf, num::int_tostr(v.payload.i, buf, sizeof(buf)))
              : std::string(buf, num::float_tostr(v.payload.n, buf, sizeof(buf)));
      break;
    case tt::TSTRING: s = std::string(obj::gco2ts(gc_value(&v))->view()); break;
    default: {
      // "%s: %p"：glibc 的 %p 自带 0x 前缀，与 vmdiff 的归一化正则同形
      const Value* nm = metafield(vm, v, "__name");
      std::string kind =
          (nm != nullptr && is_string(nm))
              ? std::string(obj::gco2ts(gc_value(nm))->view())
              : std::string(VM::typename_of(v.tt));
      s = kind + ": " + hex_ptr(v.payload.p);
      break;
    }
  }
  Value out;
  set_str(vm, &out, s);
  return out;
}

inline int c_tostring(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "tostring", 1);
  vm.s(base) = tostring_value(vm, vm.s(base));
  return 1;  // 多余实参忽略（参考 return 1）
}

/// print(...)（luaB_print）：每个参数转串，tab 分隔，结尾换行。
inline int c_print(VM& vm, int base, int narg) {
  for (int i = 0; i < narg; i++) {
    if (i > 0) std::fputs("\t", stdout);
    const Value s = tostring_value(vm, vm.s(base + i));
    const std::string_view sv = obj::gco2ts(gc_value(&s))->view();
    std::fwrite(sv.data(), 1, sv.size(), stdout);
  }
  std::fputc('\n', stdout);
  std::fflush(stdout);  // 差分 harness 靠管道读，块缓冲会把顺序打乱
  return 0;
}

// ---------- xpcall ----------
/// xpcall(f, msgh, ...)（luaB_xpcall）：出错时把错误值交给 msgh，返回
/// (false, msgh 的返回值)；成功时和 pcall 一样在结果前插 true。
/// 两处已知简化（记在 open() 的 TODO）：
///   * **yield 不穿 xpcall**：参考用 lua_pcallk + finishpcall 续延做到，本侧
///     需要往 CallInfo 上挂续延并把 msgh 一起存进去，随 M6 后段补；
///   * msgh 自己报错会直接抛出（参考把它也纳入保护，返回 false + 新错误）。
inline int c_xpcall(VM& vm, int base, int narg) {
  if (narg < 2) err_expected(vm, "xpcall", 2);
  const Value msgh = vm.s(base + 1);
  if (tt::novariant(msgh.tt) != tt::TFUNCTION)
    argerr(vm, "xpcall", 2,
           "function expected, got " + std::string(VM::typename_of(msgh.tt)));
  // 参考用 lua_rotate 排 <f, msgh, true, f, args>；本侧把实参整体下移一格盖掉
  // msgh（已拷走），凑成 vm.call 要的 <f, args...> 连续布局。
  const int nargs = narg - 2;
  for (int i = 0; i < nargs; i++) vm.s(base + 1 + i) = vm.s(base + 2 + i);
  state::CallInfo* self = &vm.cis().back();
  auto r = vm.try_call(base, nargs, state::kMultRet, self);
  if (!r) {
    const Value e = vm.s(static_cast<int>(r.error().value.raw()));
    const Value handled = call1(vm, msgh, e);
    vm.ensure(base + 2);
    set_bool(&vm.s(base), false);
    vm.s(base + 1) = handled;
    return 2;
  }
  // 成功路径与 pcall 完全相同（插 ok 位），直接复用 VM 侧那份收尾
  return lua::vm::base::c_pcall_cont(vm, base, 0, false);
}

// ============================================================
// string 库（M6 第四批）
//
// 两条红线（PLAN §4「M6 开工前的定位」）：
//   1. **字节语义，不引任何 Unicode 库**。`#s`/`sub`/`byte`/`find` 全按字节，
//      `upper`/`lower` 是 ASCII-only 逐字节 toupper/tolower。换成 Unicode
//      感知会改 strdiff 逐字节比的东西。
//   2. 数字格式化一律走 M2c 钉过的 `num::int_tostr`/`float_tostr`，
//      另写一套会让 vmdiff 假失败。
// 位置站点全部经 `str::posrelat0`/`str::getendpos0`（ADR-0009 清单），
// 匹配器内部用**索引**而不是参考的 char*，同一套换算、少一类悬垂风险。
// 已知未做（记在 open_string 的 TODO，不留隐蔽缺口）：
//   string.pack / packsize / unpack（二进制打包，官方只有 strings.lua 用）。
// ============================================================
namespace strlib {

using str::getendpos0;
using str::posrelat0;

inline void check_str(VM& vm, const Value& v, std::string_view f, int arg) {
  if (!is_string(&v))
    argerr(vm, f, arg,
           "string expected, got " + std::string(VM::typename_of(v.tt)));
}
/// luaL_checkstring 的强转语义：**数字会被转成串**（"5" .. 的那套），
/// 其余类型才报错。
inline std::string_view to_str(VM& vm, const Value& v, std::string_view f,
                               int arg) {
  if (is_string(&v)) return obj::gco2ts(gc_value(&v))->view();
  if (is_integer(&v) || is_float(&v)) {
    char nb[num::kN2SBuf];
    const std::size_t n = is_integer(&v)
        ? num::int_tostr(v.payload.i, nb, sizeof(nb))
        : num::float_tostr(v.payload.n, nb, sizeof(nb));
    return std::string(nb, n);  // 数字情形返回临时串（调用方只用一次）
  }
  argerr(vm, f, arg, "string expected, got " + std::string(VM::typename_of(v.tt)));
}
/// 需要**稳定字节指针**的场合用这个：数字情形先 intern 成真串。
inline std::string_view to_str_keep(VM& vm, const Value& v, std::string_view f,
                                    int arg) {
  if (is_string(&v)) return obj::gco2ts(gc_value(&v))->view();
  if (is_integer(&v) || is_float(&v)) {
    char nb[num::kN2SBuf];
    const std::size_t n = is_integer(&v)
        ? num::int_tostr(v.payload.i, nb, sizeof(nb))
        : num::float_tostr(v.payload.n, nb, sizeof(nb));
    Value out;
    set_str(vm, &out, std::string_view(nb, n));
    vm.push(out);  // 栈是根：串不能被人收掉
    return obj::gco2ts(gc_value(&out))->view();
  }
  argerr(vm, f, arg, "string expected, got " + std::string(VM::typename_of(v.tt)));
}

// ---------- 简单函数 ----------

/// string.len（str_len:88）
inline int c_len(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "string.len", 1);
  const std::string_view s = to_str_keep(vm, vm.s(base), "string.len", 1);
  set_int(&vm.s(base), static_cast<std::int64_t>(s.size()));
  return 1;
}

/// string.reverse（str_reverse:112）：逐字节交换，NUL 安全（显式长度）。
inline int c_reverse(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "string.reverse", 1);
  const std::string_view s = to_str_keep(vm, vm.s(base), "string.reverse", 1);
  std::string r(s.rbegin(), s.rend());
  set_str(vm, &vm.s(base), r);
  return 1;
}

/// string.upper / string.lower（str_upper/lower:124-133）：**ASCII-only**。
/// 参考用 `ltolower/ltoupper`（lctype.h），那只对 A-Z/a-z 起作用；
/// 换成 std::toupper 会吃 locale，换成 Unicode 会改 `#s`——都不许。
template <bool upper>
inline int c_case(VM& vm, int base, int narg, std::string_view f) {
  if (narg < 1) err_expected(vm, f, 1);
  const std::string_view s = to_str_keep(vm, vm.s(base), f, 1);
  std::string r(s);
  for (char& c : r) {
    if constexpr (upper) {
      if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    } else {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
  }
  set_str(vm, &vm.s(base), r);
  return 1;
}
inline int c_upper(VM& vm, int base, int narg) {
  return c_case<true>(vm, base, narg, "string.upper");
}
inline int c_lower(VM& vm, int base, int narg) {
  return c_case<false>(vm, base, narg, "string.lower");
}

/// string.rep(s, n [, sep])（str_rep:136）。参考的两条规格都容易漏：
///   * **n <= 0 直接返回空串**（5.4 起是 `if (l_unlikely(n <= 0))`，
///     不是"循环 0 次"——差别在 sep：n==0 时连分隔符都不出现）；
///   * 溢出检查 `n > (MAX_SIZE - l) / l` → "resulting string too large"。
inline int c_rep(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "string.rep", 1);
  const std::string_view s = to_str_keep(vm, vm.s(base), "string.rep", 1);
  const std::int64_t n =
      narg >= 2 ? check_int(vm, vm.s(base + 1), "string.rep", 2) : 0;
  std::string_view sep;
  if (narg >= 3)
    sep = to_str_keep(vm, vm.s(base + 2), "string.rep", 3);
  if (n <= 0) {
    set_str(vm, &vm.s(base), "");
    return 1;
  }
  const std::size_t l = s.size(), sl = sep.size();
  constexpr std::size_t kMaxSize = ~static_cast<std::size_t>(0);
  if (static_cast<std::size_t>(n) > (kMaxSize - l) / (l + sl))
    vm.error("resulting string too large", /*skip=*/1);
  std::string r;
  r.reserve(l * static_cast<std::size_t>(n));
  for (std::int64_t i = 0; i < n; i++) {
    if (i > 0) r.append(sep);
    r.append(s);
  }
  set_str(vm, &vm.s(base), r);
  return 1;
}

/// string.char(...)（str_char:158）：每个实参必须落在 0..255，
/// 否则报 **"value out of range"**（参考 `luaL_argcheck(L, (uchar)c == c, i,
/// "value out of range")`）。**不是 "value expected"**——我第一版凭记忆写错，
/// 差分一跑就露：`string.char(256)` 参考报 out of range。
inline int c_char(VM& vm, int base, int narg) {
  std::string r;
  r.reserve(static_cast<std::size_t>(narg));
  for (int i = 0; i < narg; i++) {
    const std::int64_t c = check_int(vm, vm.s(base + i), "string.char", i + 1);
    if (c < 0 || c > 255)
      argerr(vm, "string.char", i + 1, "value out of range");
    r += static_cast<char>(c);
  }
  set_str(vm, &vm.s(base), r);
  return 1;
}

/// string.byte(s [, i [, j]])（str_byte:170）：0-based 闭区间，
/// 空区间 = **0 个返回值**（不是返回 nil！）。换算器与 sub 共用。
inline int c_strbyte(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "string.byte", 1);
  const std::string_view s = to_str_keep(vm, vm.s(base), "string.byte", 1);
  const std::int64_t i =
      narg >= 2 ? check_int(vm, vm.s(base + 1), "string.byte", 2) : 0;
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end =
      getendpos0(narg >= 3 ? check_int(vm, vm.s(base + 2), "string.byte", 3) : i,
                 s.size());
  if (start > end) return 0;  // 空区间：无值
  const std::int64_t n = end - start + 1;
  vm.ensure(base + static_cast<int>(n));
  for (std::int64_t k = 0; k < n; k++)
    set_int(&vm.s(base + k),
            static_cast<unsigned char>(s[static_cast<std::size_t>(start + k)]));
  return static_cast<int>(n);
}

/// string.sub(s, i [, j])（str_sub:88）：0-based **闭**区间。
inline int c_strsub(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "string.sub", 1);
  const std::string_view s = to_str_keep(vm, vm.s(base), "string.sub", 1);
  const std::int64_t i =
      narg >= 2 ? check_int(vm, vm.s(base + 1), "string.sub", 2) : 0;
  const std::int64_t j =
      narg >= 3 ? check_int(vm, vm.s(base + 2), "string.sub", 3) : -1;
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end = getendpos0(j, s.size());
  if (start > end) {
    set_str(vm, &vm.s(base), "");
    return 1;
  }
  set_str(vm, &vm.s(base),
          s.substr(static_cast<std::size_t>(start),
                   static_cast<std::size_t>(end - start + 1)));
  return 1;
}

// ---------- 模式匹配器胶水（str_find_aux / gmatch / str_gsub） ----------
//
// 匹配器本体在 lua.str（lstrlib.c 照抄 + ADR-0009 的两个出口站点）。这一层
// 只做三件事：参数换算、把结果写回栈槽、把匹配器的私有异常转成 VM 错误。
//
// **根纪律（这一层的存在理由，别绕）**：CFn 的契约是"结果写回 base"，而
// base 正是参数串所在的槽——那个槽就是参数串的根。所以
//   1. 参数一律 `arg_str` **拷成 std::string**：之后随便写 base 都不影响
//      匹配器读的字节（薄壳档不追性能，PLAN §4 M6 定位）；
//   2. 新 intern 出来的结果串**立刻写进槽位并抬 top**（`emit_str`）：新串在
//      挂上根之前不是安全的，而每 intern 一条都是一次可失败分配——紧帽下
//      紧急回收一进来就把还没挂根的对象扫掉（PLAN §6 缺口 ② 的同一形状，
//      `coroutine.wrap` 那个 bug 就是这么抓到的）。值比对测试对这种 UAF 天生
//      失明，判据是 asan + `--max-mem`（PLAN §4 GC 结论 2）。
//   3. 要在匹配中途调 Lua 的（gsub 的函数/表替换），实参直接搭在 top 之上，
//      用栈当根集，不收集到 C++ 局部里。

/// 匹配器私有异常 → VM 错误。转换点只有这一处（ADR-0005 注记里 CodegenError
/// 那条裁决的同款）。skip=1：参考这些 luaL_error 都在库函数自己的栈帧里，
/// `luaL_where(L, 1)` 报的是调用点。
template <class F>
inline void match_guard(VM& vm, F&& body) {
  try {
    body();
  } catch (const str::MatchError& e) {
    vm.error(str::match_err_message(e), /*skip=*/1);
  }
}

/// lua_tolstring 对数字那一手：`int_tostr`/`float_tostr`（M2c 钉过的那对，
/// **不许另写一套**，PLAN §4 红线）。三个入口（`arg_str`/`str_arg_value`/
/// `to_str_keep`）共用这一份，免得哪天只改对一处。
inline std::string num_as_text(const Value& v) {
  char nb[num::kN2SBuf];
  const std::size_t n =
      is_integer(&v) ? num::int_tostr(v.payload.i, nb, sizeof(nb))
                     : num::float_tostr(v.payload.n, nb, sizeof(nb));
  return std::string(nb, n);
}

/// luaL_checklstring 的对应物（数字按 lua_tolstring 转串），返回**拥有**的副本。
/// 为什么拷：见上面根纪律第 1 条。
inline std::string arg_str(VM& vm, const Value& v, std::string_view f, int arg) {
  if (is_string(&v)) return std::string(obj::gco2ts(gc_value(&v))->view());
  if (is_number(&v)) return num_as_text(v);
  argerr(vm, f, arg,
         "string expected, got " + std::string(VM::typename_of(v.tt)));
}

/// luaL_checklstring 但返回**串值**（数字参数转成真串）。gmatch 要的是值
/// 而不是视图：那两个参数得存进闭包上值，迭代期靠它们当根。
inline Value str_arg_value(VM& vm, const Value& v, std::string_view f, int arg) {
  if (is_string(&v)) return v;
  if (is_number(&v)) {
    const std::string t = num_as_text(v);
    Value out;
    set_str(vm, &out, t);
    return out;
  }
  argerr(vm, f, arg,
         "string expected, got " + std::string(VM::typename_of(v.tt)));
}

/// 上锚的 RAII：中途 Raise（OOM 展开）也不把对象永久钉在锚点表里。
class ScopedAnchor {
 public:
  ScopedAnchor(gc::Collector& c, const Value& v) : c_(c), o_(gc_value(&v)) {
    c_.anchor_obj(o_);
  }
  ScopedAnchor(const ScopedAnchor&) = delete;
  ScopedAnchor& operator=(const ScopedAnchor&) = delete;
  ~ScopedAnchor() { c_.unanchor_obj(o_); }

 private:
  gc::Collector& c_;
  GCObject* o_;
};

/// 写结果串并立刻让 top 盖住它（根纪律第 2 条）。
inline void emit_str(VM& vm, int slot, std::string_view text) {
  Value v;
  set_str(vm, &v, text);  // 到写进槽位之间没有第二次 Collector 分配
  vm.ensure(slot + 1);
  vm.s(slot) = v;
  if (vm.top() < slot + 1) vm.top() = slot + 1;
}
inline void emit_int(VM& vm, int slot, std::int64_t n) {
  vm.ensure(slot + 1);
  set_int(&vm.s(slot), n);
  if (vm.top() < slot + 1) vm.top() = slot + 1;
}
/// 捕获值 → 槽位：位置捕获是**整数**（0-based 偏移，站点 #718 已在
/// one_capture 里换算过），其余是子串。
inline void emit_str_or_int(VM& vm, int slot, const str::CapVal& c,
                            std::string_view src) {
  if (c.is_position)
    emit_int(vm, slot, c.off);
  else
    emit_str(vm, slot, src.substr(c.off, static_cast<std::size_t>(c.len)));
}

/// str_find_aux（lstrlib.c:807）：find=true 是 string.find（返回
/// start, end, captures...），false 是 string.match（只返回捕获）。
/// 方言：区间**半开** [start, end)（DIALECT §2）、init 0-based、位置捕获 0-based。
template <bool find>
inline int c_find_aux(VM& vm, int base, int narg) {
  const std::string_view f = find ? "string.find" : "string.match";
  if (narg < 1) err_expected(vm, f, 1);
  if (narg < 2) err_expected(vm, f, 2);
  const std::string s = arg_str(vm, vm.s(base), f, 1);
  const std::string p = arg_str(vm, vm.s(base + 1), f, 2);
  const std::int64_t init = str::posrelat0(
      opt_int(vm, &vm.s(base + 2), narg >= 3, f, 3, 0), s.size());
  // plain：参考是 lua_toboolean(L, 4)——只有 nil 与 false 算假，缺省也算假
  const bool plain =
      find && narg >= 4 && !is_false(&vm.s(base + 3)) && !is_nil(&vm.s(base + 3));
  if (init > static_cast<std::int64_t>(s.size())) {
    set_nil(&vm.s(base));  // luaL_pushfail："start after string's end"
    return 1;
  }
  int out = base;    // 下一个结果槽
  bool found = false;
  match_guard(vm, [&] {
    if (find && (plain || str::nospecials(p))) {
      // 普通子串路径（str_find_aux:816）。**没找到不回落**到匹配器——参考的
      // if/else 结构如此：说了 plain 就只许 plain。
      if (const auto hit = str::find_plain(s, p, init)) {
        found = true;
        emit_int(vm, out++, hit->first);   // Dialect: pos-site #796（去 +1）
        emit_int(vm, out++, hit->second);  //          pos-site #797（原样）
      }
      return;
    }
    str::MatchState ms;
    const bool anchor = str::prep(ms, s, p, /*strip_anchor=*/true);
    str::MatchRange r{};
    if (!str::search(ms, anchor, init, r)) return;
    found = true;
    const char* const s0 = s.data();
    if (find) {
      emit_int(vm, out++, r.start);  // Dialect: pos-site #814（去 +1）
      emit_int(vm, out++, r.end);    // Dialect: pos-site #815（半开端点，原样）
    }
    // find 传 push_captures(NULL, 0)，match 传整个匹配 ⇒ nlevels 差一档
    const int n = str::n_levels(ms, /*has_subject=*/!find);
    for (int i = 0; i < n; i++)
      emit_str_or_int(vm, out++,
                      str::one_capture(ms, i, s0 + r.start, s0 + r.end),
                      std::string_view(s));
  });
  if (!found) {
    set_nil(&vm.s(base));  // luaL_pushfail（str_find_aux:834）
    return 1;
  }
  return out - base;
}

/// gmatch_aux（lstrlib.c:891）。
/// **状态存哪儿**：参考是 3 个上值（s、p、一个 GMatchState userdata）。本侧
/// 还没有 UData（M5b-2 只预留了归属位），于是把那两个偏移直接存进 **C 闭包
/// 自己的上值槽**：`Closure::upvalues` 是逐条被标记路径扫的 `vector<Value>`，
/// 写整数不需要屏障，而且除了这个闭包没人碰得到它——与"闭包独占的 userdata"
/// 同形。上值 [0]=s [1]=p [2]=游标 [3]=上次匹配的尾端（-1 = 参考的 NULL）。
inline int c_gmatch_aux(VM& vm, int base, int narg) {
  state::Closure* cl = state::cl_value(&vm.s(base - 1));
  const std::string_view s = obj::gco2ts(gc_value(&cl->upvalues[0]))->view();
  const std::string_view p = obj::gco2ts(gc_value(&cl->upvalues[1]))->view();
  std::int64_t src = cl->upvalues[2].payload.i;
  const std::int64_t lastmatch = cl->upvalues[3].payload.i;
  str::MatchState ms;
  str::prep(ms, s, p, /*strip_anchor=*/false);  // **gmatch 不剥锚**（照抄 :868）
  int out = base;
  std::int64_t new_src = -1;
  match_guard(vm, [&] {
    for (; src <= static_cast<std::int64_t>(s.size()); src++) {
      ms.reprep();
      // **ms.pat.data() 而不是 p.data()**：prep 可能剥过锚 '^'（差一格）
      const char* e = str::match(ms, s.data() + src, ms.pat.data());
      if (e == nullptr) continue;
      const std::int64_t end = e - s.data();
      // 空匹配不许在同一个位置重复命中（参考 `e != gm->lastmatch`）。
      // 少了这条，`"-"` 这类模式在同一个位置无限命中。
      if (end == lastmatch) continue;
      new_src = end;
      const int n = str::n_levels(ms, /*has_subject=*/true);
      for (int i = 0; i < n; i++)
        emit_str_or_int(vm, out++,
                        str::one_capture(ms, i, s.data() + src, e), s);
      return;
    }
  });
  if (new_src < 0) return 0;  // 没找到：**0 个值**，不是 nil
  set_int(&cl->upvalues[2], new_src);
  set_int(&cl->upvalues[3], new_src);  // gm->src = gm->lastmatch = e
  return out - base;
}

/// string.gmatch(s, pattern [, init])（gmatch，lstrlib.c:862）
inline int c_gmatch(VM& vm, int base, int narg) {
  const std::string_view f = "string.gmatch";
  if (narg < 1) err_expected(vm, f, 1);
  if (narg < 2) err_expected(vm, f, 2);
  // 参数转成**真串值**存进上值：参考靠 `lua_settop(L, 2)` 让那两个参数留在
  // 闭包里，迭代期它们就是根。
  const Value s = str_arg_value(vm, vm.s(base), f, 1);
  const ScopedAnchor a_s(vm.gc_, s);  // **立刻**上锚：下面 str_arg_value(p)
  const std::int64_t ls =             // 又是一次可失败分配
      static_cast<std::int64_t>(obj::gco2ts(gc_value(&s))->len());
  const std::int64_t init =
      str::posrelat0(opt_int(vm, &vm.s(base + 2), narg >= 3, f, 3, 0), ls);
  const Value p = str_arg_value(vm, vm.s(base + 1), f, 2);
  const ScopedAnchor a_p(vm.gc_, p);
  // 参考：init 超过串尾时把游标放到 ls + 1，让 `src <= src_end` 一次都不进
  const std::int64_t src = init > ls ? ls + 1 : init;
  Value ups[4];
  ups[0] = s;
  ups[1] = p;
  set_int(&ups[2], src);
  set_int(&ups[3], -1);
  // 锚还没解：`new_c_closure` 是可失败分配，而 s/p 此刻只活在 C++ 局部里
  // （缺口 ② 的同一形状，coroutine.wrap 那个 bug 就是这么修的）
  state::Closure* cl =
      vm.new_c_closure(&c_gmatch_aux, std::span<const Value>(ups, 4));
  state::set_closure(&vm.s(base), cl);
  return 1;
}

/// string.gsub(s, pattern, repl [, n])（str_gsub，lstrlib.c:946）
inline int c_gsub(VM& vm, int base, int narg) {
  const std::string_view f = "string.gsub";
  if (narg < 1) err_expected(vm, f, 1);
  if (narg < 2) err_expected(vm, f, 2);
  const std::string s = arg_str(vm, vm.s(base), f, 1);
  const std::string p = arg_str(vm, vm.s(base + 1), f, 2);
  // 替换者：string / number / function / table，其余报错。
  // **注意第 3 参缺席不是 "value expected"**：参考取 `tr = lua_type(L, 3)`
  // 再 luaL_argexpected，报的是 "(string/function/table expected, got no value)"。
  const Value repl = narg >= 3 ? vm.s(base + 2) : Value{};
  const std::uint8_t tr = tt::novariant(repl.tt);
  const bool is_str = tr == tt::TSTRING, is_num = tr == tt::TNUMBER;
  const bool is_fn = tr == tt::TFUNCTION, is_tab = tr == tt::TTABLE;
  if (!is_str && !is_num && !is_fn && !is_tab)
    argerr(vm, f, 3,
           "string/function/table expected, got " +
               std::string(narg >= 3 ? VM::typename_of(repl.tt)
                                     : std::string_view("no value")));
  const std::int64_t max_s =
      opt_int(vm, &vm.s(base + 3), narg >= 4, f, 4,
              static_cast<std::int64_t>(s.size()) + 1);
  const std::string repl_str =
      (is_str || is_num) ? arg_str(vm, repl, f, 3) : std::string();

  std::string buf;
  std::int64_t src = 0;      // 已抄写到 s 的哪个偏移
  std::int64_t lastmatch = -1;  // 上次匹配的尾端（参考的 lastmatch 指针）
  std::int64_t n = 0;
  bool changed = false;

  /// add_value（lstrlib.c:915）：把这次匹配的替换内容并进 buf，返回
  /// "原文有没有被改动"（函数/表给出 nil 或 false ⇒ 保留原文 ⇒ 没改）。
  const auto add_value = [&](const str::MatchState& ms, std::int64_t s_off,
                             std::int64_t e_off) -> bool {
    const char* const s0 = s.data();
    const std::int64_t len = e_off - s_off;
    if (is_str || is_num) {  // add_s（lstrlib.c:881）
      str::add_s(buf, ms, s0 + s_off, s0 + e_off, repl_str,
                 [&](std::int64_t pos) {  // 位置捕获：参考是 luaL_addvalue 一个整数
                   char nb[num::kN2SBuf];
                   num::int_tostr(pos, nb, sizeof(nb));
                   buf += nb;
                 });
      return true;  // 参考 default 分支恒 return 1（"something changed"）
    }
    Value rep;
    if (is_fn) {  // 调函数：捕获全部当实参（实参搭在 top 之上，栈就是根集）
      const int func = vm.top();
      const int lv = str::n_levels(ms, /*has_subject=*/true);
      vm.ensure(func + lv + 2);
      vm.s(func) = repl;
      vm.top() = func + 1;
      for (int i = 0; i < lv; i++) {
        const str::CapVal c =
            str::one_capture(ms, i, s0 + s_off, s0 + e_off);
        if (c.is_position)
          emit_int(vm, func + 1 + i, c.off);
        else
          emit_str(vm, func + 1 + i,
                   std::string_view(s).substr(c.off, static_cast<std::size_t>(c.len)));
      }
      vm.call(func, lv, 1);
      rep = vm.s(func);
      vm.top() = func;
    } else {  // 查表：lua_gettable ⇒ **走 __index**，所以用 finishget
      const str::CapVal c = str::one_capture(ms, 0, s0 + s_off, s0 + e_off);
      const int slot = vm.top();
      vm.ensure(slot + 3);
      vm.s(slot) = repl;  // 表（arg 槽里的根，拷一份进被 top 盖住的槽）
      if (c.is_position)
        set_int(&vm.s(slot + 1), c.off);
      else
        set_str(vm, &vm.s(slot + 1),
                std::string_view(s).substr(c.off, static_cast<std::size_t>(c.len)));
      vm.top() = slot + 2;
      // luaV_gettable 的形状：**先 raw get，缺席才走 __index**（finishget 是
      // "raw 未命中之后"那半条路，直接调它会把已有字段读成 nil——实测表替换
      // 整条不生效，gsub 返回原串）。与 OP_GETTABLE 的指令实现同序。
      if (const Value* v = vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(slot))),
                                        vm.s(slot + 1));
          v != nullptr) {
        rep = *v;
      } else {
        ltm::finishget(vm, &vm.s(slot), &vm.s(slot + 1), slot + 2);
        rep = vm.s(slot + 2);
      }
      vm.top() = slot;
    }
    if (is_false(&rep) || is_nil(&rep)) {  // nil/false ⇒ 保留原文，不算改动
      buf.append(s0 + s_off, static_cast<std::size_t>(len));
      return false;
    }
    if (!is_string(&rep) && !is_number(&rep))  // lua_isstring 的判据
      vm.error("invalid replacement value (a " +
                   std::string(VM::typename_of(rep.tt)) + ")",
               /*skip=*/1);
    if (is_string(&rep))
      buf.append(vm.string_view_of(rep).data(),
                 vm.string_view_of(rep).size());
    else {
      char nb[num::kN2SBuf];
      const std::size_t k = is_integer(&rep)
                                ? num::int_tostr(rep.payload.i, nb, sizeof(nb))
                                : num::float_tostr(rep.payload.n, nb, sizeof(nb));
      buf.append(nb, k);
    }
    return true;
  };

  str::MatchState ms;
  const bool anchor = str::prep(ms, s, p, /*strip_anchor=*/true);
  match_guard(vm, [&] {
    while (n < max_s) {
      ms.reprep();
      // 同 gmatch：**ms.pat.data()**，锚剥掉之后模式起点已经平移
      const char* e = str::match(ms, s.data() + src, ms.pat.data());
      const std::int64_t end = e != nullptr ? e - s.data() : -1;
      if (e != nullptr && end != lastmatch) {
        n++;
        changed = add_value(ms, src, end) || changed;
        src = lastmatch = end;
      } else if (src < static_cast<std::int64_t>(s.size())) {
        buf += s[src++];  // 没匹配上：跳过一个字符
      } else {
        break;  // 主语抄完
      }
      if (anchor) break;  // 锚定只试一次
    }
  });
  // 没改动就返回**原串**（参考 `if (!changed) lua_pushvalue(L, 1)`）；
  // 改过则先把**没再匹配的尾巴**并进缓冲（参考 pushresult 前那句
  // `luaL_addlstring(&b, src, ms.src_end - src)`——漏了它，`gsub` 带 maxn
  // 时结果会被截断在最后一次替换处，实测 "heLL" vs "heLLo world, hello lua"）。
  if (changed) {
    buf.append(s.data() + src, s.size() - static_cast<std::size_t>(src));
    emit_str(vm, base, buf);
  }
  else if (is_string(&vm.s(base))) {
    /* 原串还在 base 槽，什么都不做 */
  } else
    emit_str(vm, base, std::string_view(s));  // 数字主语：返回它转出来的串
  emit_int(vm, base + 1, n);
  return 2;
}

// string.format 与 string.pack/packsize/unpack **尚未做**：前者要拼 C 格式串
// 再 snprintf（两侧同一个 glibc，拼出来相同就逐字节相同），后者是二进制打包
// （官方只有 strings.lua 用）。各自要配一张差分网才敢下手。

}  // namespace strlib

// ---------- 装配 ----------
/// 测试驱动专用：把某个库表的字段**复制**成扁平全局名。
/// 存在的唯一理由：vmdiff 的语料（vmgen 生成）与参考侧 runner（vmref.lua 里
/// `create = coroutine.create` 那几行）都用扁平名，两侧靠它对齐。
/// **VM 自己不提供扁平名**——参考没有，塞进 VM 只会让"官方文件能不能跑"失真。
inline void alias_flat(VM& vm, std::string_view libname,
                       std::initializer_list<std::string_view> names) {
  Value gk;
  set_str(vm, &gk, libname);
  const Value* libv = vm.gc_.t_get(vm.globals, gk);
  if (libv == nullptr || tt::novariant(libv->tt) != tt::TTABLE) return;
  obj::Table* lib = obj::gco2t(gc_value(libv));
  for (std::string_view n : names) {
    Value k;
    set_str(vm, &k, n);
    const Value* p = vm.gc_.t_get(lib, k);
    if (p == nullptr) continue;
    Value gv;
    set_str(vm, &gv, n);
    vm.gc_.t_set(vm.globals, gv, *p);
  }
}

/// string 库表（M6 第四批的八个 + 第五批的匹配器四个：find/match/gmatch/gsub）。
/// 两件事一起做，缺一都会变成隐蔽缺口：
///   1. 注册成 **string 表**（官方套件写的是 `string.find`）；
///   2. 把字符串元表的 `__index` 从 ltm::init 的空占位换成这张表——
///      否则 `"abc":upper()` 静默返回 nil（M5a 那条 TODO 到此还掉）。
/// 元表本身是根（mark_roots_vm 扫 vm.mt），表挂上去之前先上锚：
/// 中间每个 reg() 都 intern 一个键（缺口 ② 的同一套纪律）。
inline void open_string(VM& vm) {
  obj::Table* lib = vm.gc_.new_table(0, 12);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  auto reg = [&](std::string_view n, CFn f) {
    Value k, v;
    set_str(vm, &k, n);
    state::set_cfunction(&v, f);
    vm.gc_.t_set(lib, k, v);
    vm.gc_.stress_only_point();  // 证明 lib 那条锚承重
  };
  reg("len", &strlib::c_len);
  reg("reverse", &strlib::c_reverse);
  reg("upper", &strlib::c_upper);
  reg("lower", &strlib::c_lower);
  reg("rep", &strlib::c_rep);
  reg("byte", &strlib::c_strbyte);
  reg("sub", &strlib::c_strsub);
  reg("char", &strlib::c_char);
  reg("find", &strlib::c_find_aux<true>);   // M6 第五批：模式匹配器
  reg("match", &strlib::c_find_aux<false>);
  reg("gmatch", &strlib::c_gmatch);
  reg("gsub", &strlib::c_gsub);
  Value gk, gv;
  vm.set_str(&gk, "string");
  set_gc(&gv, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, gk, gv);
  // 字符串元表的 __index 换成这张表（ltm::init 里那个空表就是给这一刻留的）
  if (obj::Table* sm = vm.mt[tt::TSTRING]; sm != nullptr) {
    Value k;
    set_str(vm, &k, "__index");
    vm.gc_.t_set(sm, k, gv);
  }
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

// ============================================================
// ---- math 库（M6 第六批：lmathlib.c 照抄）----
//
// 定位同前：薄壳。但**结果类型是规格**——`math.fmod(7,3)` 是整数 1、
// `math.max(3,3.0)` 返回**第一个**最大值（整数 3）、`math.min({})` 单参数时
// **不比较也不报错**（实测，见 tools/reftable/mathgen.py 的锚点）。这几条
// 都不是"顺手写对"能靠住的，逐函数照抄 + 差分网钉。
//
// 唯一刻意偏离参考的地方是**随机数引擎**（AGENTS §7 已把后果钉到官方
// math.lua 的 853-877 行）：`nextrand`/`setseed` 换成本侧的，而 `I2d`（高位
// 取小数）与 `project`（梅森数掩码 + 拒绝）**逐字照抄参考**——它们决定分布
// 性质，官方那组逐位统计检验吃的就是这两支。
// ============================================================
namespace mathlib {

// 写结果进槽位并抬 top 的那对工具在 strlib（根纪律，见本文件头的注释），
// math 库同样需要：每个 emit_* 都是一次"新对象挂上根之前"的窗口。
using strlib::emit_int;
using strlib::emit_str;

/// luaL_checknumber（**含串强转**）。缺席实参报 "got no value"：参考
/// luaL_typeerror 走 lua_type 的 LUA_TNONE 分支（实测 `math.fmod(1)` →
/// "bad argument #2 to 'math.fmod' (number expected, got no value)"）。
inline double check_num(VM& vm, int base, int narg, int k, std::string_view f) {
  if (k > narg) argerr(vm, f, k, "number expected, got no value");
  const Value* v = &vm.s(base + k - 1);
  double d = 0;
  if (vm::to_number_coerce(v, &d)) return d;
  argerr(vm, f, k, "number expected, got " + std::string(VM::typename_of(v->tt)));
}
/// luaL_checkinteger 的"按槽位 + 缺席即 no value"版（check_int 只管值）
inline std::int64_t check_int_at(VM& vm, int base, int narg, int k,
                                 std::string_view f) {
  if (k > narg) argerr(vm, f, k, "number expected, got no value");
  return check_int(vm, vm.s(base + k - 1), f, k);
}
/// pushnumint（lmathlib.c:663）：浮点结果能整进整数就压整数，否则压浮点
inline void push_numint(VM& vm, int slot, double d) {
  std::int64_t i = 0;
  if (vm::flt_to_integer(d, &i, vm::kF2Ieq))
    emit_int(vm, slot, i);
  else {
    vm.ensure(slot + 1);
    set_flt(&vm.s(slot), d);
    if (vm.top() < slot + 1) vm.top() = slot + 1;
  }
}

// ---------- 随机数（引擎见 lua.state 的 rng_s0/rng_s1 注释） ----------

/// 本侧的 nextrand：splitmix64 一条 lane + xorshift64 一条 lane 相加。
/// **刻意不用 std::mt19937_64 + std::uniform_int_distribution**：后者是
/// quality-of-implementation，libstdc++ 与 libc++ 会给不同数——跨编译器不
/// 可复现的测试等于没有测试。这里全是无符号整数运算（C++ 规定回绕），逐位
/// 由本文件决定。
inline std::uint64_t rng_next(VM& vm) {
  vm.rng_s0 += 0x9E3779B97F4A7C15ull;
  std::uint64_t z = vm.rng_s0;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  z ^= z >> 31;
  vm.rng_s1 ^= vm.rng_s1 << 13;
  vm.rng_s1 ^= vm.rng_s1 >> 7;
  vm.rng_s1 ^= vm.rng_s1 << 17;
  return z + vm.rng_s1;
}
/// I2d（lmathlib.c:378，double 路径）：取高 53 位缩放到 [0,1)。参考要绕
/// "无符号转浮点"的老编译器坑，本侧直接转（hi < 2^53，double 精确表示）。
inline double rng_unit(std::uint64_t x) {
  return static_cast<double>(x >> 11) * (0.5 / 4503599627370496.0);  // 2^-53
}
/// project（lmathlib.c:570）**逐字照抄**：把 64 位随机数投到 [0,n]——先摊开
/// 1 位得到不小于 n 的最小梅森数，掩码后落在 (n, lim] 就拒绝重取。无偏。
inline std::uint64_t rng_project(VM& vm, std::uint64_t ran, std::uint64_t n) {
  std::uint64_t lim = n;
  for (int sh = 1; (lim & (lim + 1)) != 0; sh *= 2) lim |= (lim >> sh);
  while ((ran &= lim) > n) ran = rng_next(vm);
  return ran;
}
inline void rng_set_seed(VM& vm, std::uint64_t s1, std::uint64_t s2) {
  vm.rng_s0 = s1;
  // 第二条 lane 全 0 会让 xorshift 从此停在 0（只剩 splitmix 那条动），
  // 掺一个非零常数：`randomseed(n)` 只给一个种子时参考也是把 0 当第二种子，
  // 但参考那台是 4 个字的状态，没这个退化问题。
  vm.rng_s1 = s2 == 0 ? 0x9E3779B97F4A7C15ull : s2;
  for (int i = 0; i < 4; i++) rng_next(vm);  // 预热：避免相邻种子强相关
}

/// math.random([m [, n]])（lmathlib.c:582）。**先取随机数再检查参数**是参考
/// 的顺序（nextrand 在 switch 之前），照抄——错误路径也会消耗一个随机数。
inline int c_random(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.random";
  const std::uint64_t rv = rng_next(vm);
  if (narg > 2) {  // default 支：luaL_error "wrong number of arguments"
    vm.error("wrong number of arguments", /*skip=*/1);
    return 0;
  }
  if (narg == 0) {
    vm.ensure(base + 1);
    set_flt(&vm.s(base), rng_unit(rv));
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  std::int64_t low = 1;
  std::int64_t up = check_int_at(vm, base, narg, 1, f);
  if (narg == 1) {
    if (up == 0) {  // 单个 0 ⇒ 整个值域的随机整数
      emit_int(vm, base, static_cast<std::int64_t>(rv));
      return 1;
    }
  } else {
    low = up;
    up = check_int_at(vm, base, narg, 2, f);
  }
  if (low > up) argerr(vm, f, 1, "interval is empty");
  const std::uint64_t p = rng_project(
      vm, rv, static_cast<std::uint64_t>(up) - static_cast<std::uint64_t>(low));
  emit_int(vm, base, static_cast<std::int64_t>(p + static_cast<std::uint64_t>(low)));
  return 1;
}

/// math.randomseed([u, v])（lmathlib.c:634）：**返回本次用到的两个种子**
/// （不是旧状态），所以官方"取回再重播"那段能过。无参时参考掺
/// luaL_makeseed（时间与地址）；本侧推进一步状态当熵——初值本身掺了 ASLR。
inline int c_randomseed(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.randomseed";
  std::uint64_t n1 = 0, n2 = 0;
  if (narg < 1) {
    n1 = rng_next(vm);
    n2 = rng_next(vm);
  } else {
    n1 = static_cast<std::uint64_t>(check_int_at(vm, base, narg, 1, f));
    n2 = static_cast<std::uint64_t>(
        opt_int(vm, &vm.s(base + 1), narg >= 2, f, 2, 0));
  }
  rng_set_seed(vm, n1, n2);
  emit_int(vm, base, static_cast<std::int64_t>(n1));
  emit_int(vm, base + 1, static_cast<std::int64_t>(n2));
  return 2;
}

// ---------- 一元 libm 包装（sin/cos/tan/asin/acos/exp/sqrt 全同形） ----------
// 形状：模板体收"函数指针 + 名字"，**注册处再各写一行薄包装**（c_sin 等）。
// 不用 `template <..., const char* Name>` 把名字塞进模板实参——字符串字面量的
// 地址没有外部链接，不是合法的 NTTP（clang 的报错还特别误导人：它说
// "no overload of 'c_mathop1' matching 'CFn'"，看不出根因在模板实参上）。
// 也不直接拿 std::sin 当实参：libstdc++ 的它是"函数模板 + float/long double
// 重载"的一整组，包一层 d_sin 顺便把"只用 double 路径"写进类型。
inline double d_sin(double x) { return std::sin(x); }
inline double d_cos(double x) { return std::cos(x); }
inline double d_tan(double x) { return std::tan(x); }
inline double d_asin(double x) { return std::asin(x); }
inline double d_acos(double x) { return std::acos(x); }
inline double d_exp(double x) { return std::exp(x); }
inline double d_sqrt(double x) { return std::sqrt(x); }
inline double d_ceil(double x) { return std::ceil(x); }
inline double d_floor(double x) { return std::floor(x); }

template <double (*Fn)(double)>
inline int mathop1(VM& vm, int base, int narg, std::string_view name) {
  const double x = check_num(vm, base, narg, 1, name);
  vm.ensure(base + 1);
  set_flt(&vm.s(base), Fn(x));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// math.abs（lmathlib.c:27）：整数走**无符号取负**（所以 abs(mininteger)
/// 还是 mininteger，不是错误也不是 inf）；其余 checknumber → fabs（**串会
/// 被强转成浮点**，所以 abs("3") 是 3.0 不是 3）。
inline int c_abs(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.abs";
  // 参考这里**没有 checkany**：缺席直接落到 luaL_checknumber，报
  // "number expected, got no value"（不是 "value expected"，实测）。
  const Value& v = vm.s(base);
  if (narg >= 1 && is_integer(&v)) {
    const std::uint64_t u = static_cast<std::uint64_t>(v.payload.i);
    // 参考：`if (n < 0) n = (lua_Integer)(0u - (lua_Unsigned)n);` —— 无符号
    // 取负，所以 abs(mininteger) 还是 mininteger（不是错误、不是 inf）
    emit_int(vm, base, static_cast<std::int64_t>(
               v.payload.i < 0 ? 0ull - u : u));
    return 1;
  }
  vm.ensure(base + 1);
  set_flt(&vm.s(base), std::fabs(check_num(vm, base, narg, 1, f)));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.ceil / math.floor：整数是自身（参考 lua_settop 直接返回原值），
/// 浮点取整后**能整进整数就变整数**（pushnumint）。
template <double (*Fn)(double)>
inline int round1(VM& vm, int base, int narg, std::string_view name) {
  // 同 abs：无 checkany，缺席由 checknumber 报 "got no value"
  const Value& v = vm.s(base);
  if (narg >= 1 && is_integer(&v)) return 1;  // 原值就在 base，什么都不做
  const double x = check_num(vm, base, narg, 1, name);
  push_numint(vm, base, Fn(x));
  return 1;
}
/// math.fmod（lmathlib.c:130）：两整数走整数 %，其中 **d 为 0 报错 "zero"、
/// d 为 -1 直接给 0**（避开 mininteger % -1 的溢出）；否则 fmod(浮点,浮点)。
///
/// **浮点路径先查第 2 参再查第 1 参**——这不是风格，是参考的未定义行为被编成
/// 了二进制事实：源文件里那一行是
/// `lua_pushnumber(L, fmod(luaL_checknumber(L,1), luaL_checknumber(L,2)))`，
/// 两个 checknumber 在**同一个表达式**里，C++ 不规定求值顺序，而参考那个构建
/// 从右往左。实测（`math.fmod()` / `fmod({})` / `fmod("x","y")` 全报 **#2**，
/// 而 `fmod({},2)` 报 #1）。同族的 ult/ldexp/atan/log 是分开两条语句，左到右，
/// 本侧照它们写就行——**只有 fmod 要反着来**。
inline int c_fmod(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.fmod";
  if (narg >= 2 && is_integer(&vm.s(base)) && is_integer(&vm.s(base + 1))) {
    const std::int64_t a = vm.s(base).payload.i;
    const std::int64_t d = vm.s(base + 1).payload.i;
    if (static_cast<std::uint64_t>(d) + 1 <= 1) {  // d == 0 或 d == -1
      if (d == 0) argerr(vm, f, 2, "zero");
      emit_int(vm, base, 0);
      return 1;
    }
    emit_int(vm, base, a % d);
    return 1;
  }
  const double y = check_num(vm, base, narg, 2, f);  // 先 2 后 1，见上面注释
  const double x = check_num(vm, base, narg, 1, f);
  vm.ensure(base + 1);
  set_flt(&vm.s(base), std::fmod(x, y));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.modf（lmathlib.c:245）：整数 → (自身, 0.0)；浮点 → 向零取整的整数部分
/// + 小数部分（**inf 的那一格要特判**，否则 inf-inf 出 NaN）。
inline int c_modf(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.modf";
  // 同 abs：无 checkany，缺席由 checknumber 报 "got no value"
  const Value v = narg >= 1 ? vm.s(base) : Value{};
  if (narg >= 1 && is_integer(&v)) {
    // 参考：lua_settop(L,1) 让整数部分就是原值（已在 base），再 push **浮点** 0
    vm.ensure(base + 2);
    set_flt(&vm.s(base + 1), 0.0);
    if (vm.top() < base + 2) vm.top() = base + 2;
    return 2;
  }
  const double n = check_num(vm, base, narg, 1, f);
  const double ip = n < 0 ? std::ceil(n) : std::floor(n);
  push_numint(vm, base, ip);
  const double frac = (n == ip) ? 0.0 : n - ip;
  vm.ensure(base + 2);
  set_flt(&vm.s(base + 1), frac);
  if (vm.top() < base + 2) vm.top() = base + 2;
  return 2;
}
/// math.frexp（lmathlib.c:237）：两个返回值（浮点尾数 + 整数指数）
inline int c_frexp(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.frexp";
  const double x = check_num(vm, base, narg, 1, f);
  int e = 0;
  const double m = std::frexp(x, &e);
  vm.ensure(base + 2);
  set_flt(&vm.s(base), m);
  emit_int(vm, base + 1, e);
  if (vm.top() < base + 2) vm.top() = base + 2;
  return 2;
}
/// math.ldexp（lmathlib.c:262）：指数是 `(int)luaL_checkinteger`——**截断到
/// int**，所以 ldexp(1, 2^32) 的指数变成 0（实测形状，别自作聪明改成 64 位）
inline int c_ldexp(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.ldexp";
  const double x = check_num(vm, base, narg, 1, f);
  const int e = static_cast<int>(check_int_at(vm, base, narg, 2, f));
  vm.ensure(base + 1);
  set_flt(&vm.s(base), std::ldexp(x, e));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.max / math.min（lmathlib.c:196/210）：**返回的是实参本身**（不转浮点、
/// 不检查类型），所以 max(3,3.0) 给整数 3、min({}) 原样返回那个表；单参数时
/// 循环不跑，连比较都不做。零参数报 "value expected"（argcheck n>=1）。
/// 比较走 lua_compare ⇒ **会跑 __lt，也会为"数字 vs 串"报错**（实测
/// max(1,"2") → attempt to compare number with string）。
template <bool IsMax>
inline int extreme(VM& vm, int base, int narg, std::string_view name) {
  if (narg < 1) err_expected(vm, name, 1);
  int best = 1;
  for (int i = 2; i <= narg; i++) {
    const Value* a = &vm.s(base + (IsMax ? best - 1 : i - 1));
    const Value* b = &vm.s(base + (IsMax ? i - 1 : best - 1));
    if (vm::lessthan(vm, a, b)) best = i;
  }
  const Value v = vm.s(base + best - 1);  // 先读后写：base 同时是实参槽
  vm.s(base) = v;
  return 1;
}
/// math.ult（lmathlib.c:276）：两个整数按无符号比
inline int c_ult(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.ult";
  const std::int64_t a = check_int_at(vm, base, narg, 1, f);
  const std::int64_t b = check_int_at(vm, base, narg, 2, f);
  vm.ensure(base + 1);
  set_bool(&vm.s(base), static_cast<std::uint64_t>(a) < static_cast<std::uint64_t>(b));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.log（lmathlib.c:158）：单参 log；两参时底数 2 走 log2、10 走 log10
/// （**这两个分支的结果与 log(x)/log(base) 逐位不同**，不是优化，是规格），
/// 其余换底。
inline int c_log(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.log";
  const double x = check_num(vm, base, narg, 1, f);
  double res;
  if (narg < 2 || is_nil(&vm.s(base + 1))) {
    res = std::log(x);
  } else {
    const double b = check_num(vm, base, narg, 2, f);
    res = b == 2.0     ? std::log2(x)
          : b == 10.0  ? std::log10(x)
                       : std::log(x) / std::log(b);
  }
  vm.ensure(base + 1);
  set_flt(&vm.s(base), res);
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.atan（lmathlib.c:88）：两参是 atan2(y, x)
inline int c_atan(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.atan";
  const double y = check_num(vm, base, narg, 1, f);
  const double r =
      (narg >= 2 && !is_nil(&vm.s(base + 1)))
          ? std::atan2(y, check_num(vm, base, narg, 2, f))
          : std::atan(y);
  vm.ensure(base + 1);
  set_flt(&vm.s(base), r);
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.deg / math.rad：乘 180/PI 与 PI/180（PI 是那个 39 位十进制字面量的
/// double 值，**不是** M_PI——两者在本平台同值，但字面量是参考写的）
template <bool ToDeg>
inline int convert(VM& vm, int base, int narg, std::string_view name) {
  const double x = check_num(vm, base, narg, 1, name);
  constexpr double kPi = 3.141592653589793238462643383279502884;
  vm.ensure(base + 1);
  set_flt(&vm.s(base),
          ToDeg ? x * (180.0 / kPi) : x * (kPi / 180.0));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.type（lmathlib.c:283）：数字 → "integer"/"float"；**非数字要过
/// luaL_checkany**（缺席报 value expected，nil 报 nil）然后压 fail。
inline int c_math_type(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.type";
  if (narg < 1) err_expected(vm, f, 1);
  const Value& v = vm.s(base);
  if (is_number(&v)) {
    emit_str(vm, base, is_integer(&v) ? "integer" : "float");
    return 1;
  }
  set_nil(&vm.s(base));
  return 1;
}
/// math.tointeger（lmathlib.c:294）：lua_tointegerx ⇒ **含串强转**（实测
/// tointeger("3") == 3），转不了时先 checkany 再压 fail。
inline int c_tointeger(VM& vm, int base, int narg) {
  constexpr std::string_view f = "math.tointeger";
  if (narg < 1) err_expected(vm, f, 1);
  std::int64_t i = 0;
  if (vm::to_integer_coerce(vm, &vm.s(base), &i, vm::kF2Ieq)) {
    emit_int(vm, base, i);
    return 1;
  }
  set_nil(&vm.s(base));
  return 1;
}

// 注册用的薄包装：每个一行，代价是 13 行样板，换来的是"报错文案里的限定名
// 就写在注册处旁边"——上一批 string.char 的文案凭记忆写错被差分抓住（PLAN M6
// 第四批），名字集中在这里正好让 eyeball 一遍。
inline int c_sin(VM& v, int b, int n) { return mathop1<d_sin>(v, b, n, "math.sin"); }
inline int c_cos(VM& v, int b, int n) { return mathop1<d_cos>(v, b, n, "math.cos"); }
inline int c_tan(VM& v, int b, int n) { return mathop1<d_tan>(v, b, n, "math.tan"); }
inline int c_asin(VM& v, int b, int n) { return mathop1<d_asin>(v, b, n, "math.asin"); }
inline int c_acos(VM& v, int b, int n) { return mathop1<d_acos>(v, b, n, "math.acos"); }
inline int c_exp(VM& v, int b, int n) { return mathop1<d_exp>(v, b, n, "math.exp"); }
inline int c_sqrt(VM& v, int b, int n) { return mathop1<d_sqrt>(v, b, n, "math.sqrt"); }
inline int c_ceil(VM& v, int b, int n) { return round1<d_ceil>(v, b, n, "math.ceil"); }
inline int c_floor(VM& v, int b, int n) { return round1<d_floor>(v, b, n, "math.floor"); }
inline int c_deg(VM& v, int b, int n) { return convert<true>(v, b, n, "math.deg"); }
inline int c_rad(VM& v, int b, int n) { return convert<false>(v, b, n, "math.rad"); }
inline int c_max(VM& v, int b, int n) { return extreme<true>(v, b, n, "math.max"); }
inline int c_min(VM& v, int b, int n) { return extreme<false>(v, b, n, "math.min"); }

inline void set_field(VM& vm, obj::Table* lib, std::string_view k, CFn f) {
  Value key, v;
  set_str(vm, &key, k);
  state::set_cfunction(&v, f);
  vm.gc_.t_set(lib, key, v);
  vm.gc_.stress_only_point();  // 证明 lib 那条锚承重
}
inline void set_const(VM& vm, obj::Table* lib, std::string_view k,
                      const Value& v) {
  Value key;
  set_str(vm, &key, k);
  vm.gc_.t_set(lib, key, v);
  vm.gc_.stress_only_point();
}

}  // namespace mathlib

/// luaopen_math（lmathlib.c:660 末尾）：注册表 + 四个常量。
/// 常量是**值不是函数**：pi 是浮点、huge 是 HUGE_VAL、max/mininteger 是整数。
inline void open_math(VM& vm) {
  using namespace mathlib;
  obj::Table* lib = vm.gc_.new_table(0, 30);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  set_field(vm, lib, "sin", &c_sin);
  set_field(vm, lib, "cos", &c_cos);
  set_field(vm, lib, "tan", &c_tan);
  set_field(vm, lib, "asin", &c_asin);
  set_field(vm, lib, "acos", &c_acos);
  set_field(vm, lib, "exp", &c_exp);
  set_field(vm, lib, "sqrt", &c_sqrt);
  set_field(vm, lib, "ceil", &c_ceil);
  set_field(vm, lib, "floor", &c_floor);
  set_field(vm, lib, "deg", &c_deg);
  set_field(vm, lib, "rad", &c_rad);
  set_field(vm, lib, "log", &c_log);
  set_field(vm, lib, "atan", &c_atan);
  set_field(vm, lib, "abs", &c_abs);
  set_field(vm, lib, "fmod", &c_fmod);
  set_field(vm, lib, "modf", &c_modf);
  set_field(vm, lib, "frexp", &c_frexp);
  set_field(vm, lib, "ldexp", &c_ldexp);
  set_field(vm, lib, "max", &c_max);
  set_field(vm, lib, "min", &c_min);
  set_field(vm, lib, "ult", &c_ult);
  set_field(vm, lib, "type", &c_math_type);
  set_field(vm, lib, "tointeger", &c_tointeger);
  set_field(vm, lib, "random", &c_random);
  set_field(vm, lib, "randomseed", &c_randomseed);
  {
    Value v;
    set_flt(&v, 3.141592653589793238462643383279502884);
    set_const(vm, lib, "pi", v);
    set_flt(&v, std::numeric_limits<double>::infinity());
    set_const(vm, lib, "huge", v);
    set_int(&v, std::numeric_limits<std::int64_t>::max());
    set_const(vm, lib, "maxinteger", v);
    set_int(&v, std::numeric_limits<std::int64_t>::min());
    set_const(vm, lib, "mininteger", v);
  }
  Value gk, gv;
  vm.set_str(&gk, "math");
  set_gc(&gv, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, gk, gv);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

/// 注册本批 base 函数到 globals。
/// TODO(M6 后段)：① yield 穿过 __pairs / xpcall 的 msgh——要往 CallInfo 上挂
/// 续延（参考是 lua_callk/lua_pcallk + 续延），本侧 C 函数目前会让 yield 直接
/// 解退过它们；② msgh 自身报错要纳入保护；③ ipairsaux 走 __index（参考用
/// lua_geti，本侧 C 函数够不到 VM 的 GETI 元表路径）；④ tonumber / warn /
/// rawlen 的 __len / lua_getmetatable 的 __metatable 保护语义。
inline void open(VM& vm) {
  auto reg = [&](std::string_view n, CFn f) {
    Value k, v;
    set_str(vm, &k, n);
    state::set_cfunction(&v, f);
    vm.gc_.t_set(vm.globals, k, v);
  };
  reg("assert", &c_assert);
  reg("type", &c_type);
  reg("next", &c_next);
  reg("pairs", &c_pairs);
  reg("ipairs", &c_ipairs);
  reg("select", &c_select);
  reg("rawget", &c_rawget);
  reg("rawset", &c_rawset);
  reg("rawequal", &c_rawequal);
  reg("rawlen", &c_rawlen);
  reg("getmetatable", &c_getmetatable);
  reg("setmetatable", &c_setmetatable);
  reg("tostring", &c_tostring);
  reg("print", &c_print);
  reg("xpcall", &c_xpcall);
  open_string(vm);  // M6 第四批：string 库（不依赖匹配器的那八个）
  open_math(vm);    // M6 第六批：math 库（+ 本侧自己的随机数引擎，见 AGENTS §7）
  // luaopen_base 末尾的两个占位：_G 指向全局表本身，_VERSION 是版本串。
  // 官方套件里 _G 用得不少（coroutine.lua 第 31 行就撞它）。
  {
    Value k, v;
    set_str(vm, &k, "_G");
    set_gc(&v, reinterpret_cast<GCObject*>(vm.globals));
    vm.gc_.t_set(vm.globals, k, v);
    set_str(vm, &k, "_VERSION");
    set_str(vm, &v, "Lua 5.5");
    vm.gc_.t_set(vm.globals, k, v);
  }
}

}  // namespace lua::libs

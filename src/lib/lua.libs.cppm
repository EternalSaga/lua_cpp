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
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

export module lua.libs;

import lua.core;
import lua.err;
import lua.obj;
import lua.num;
import lua.gc;
import lua.state;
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
/// luaL_checkinteger。5.5 的浮点→整数是**截断**（不再要求恰好是整数值）。
inline std::int64_t check_int(VM& vm, const Value& v, std::string_view f,
                              int arg) {
  if (is_integer(&v)) return v.payload.i;
  if (is_float(&v)) return static_cast<std::int64_t>(v.payload.n);
  argerr(vm, f, arg, "number expected, got " + std::string(VM::typename_of(v.tt)));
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

// ---------- pairs / ipairs（DIALECT.md §1：ipairs 迭代 0,1,…） ----------

/// pairs(t)（luaB_pairs）。**返回 4 个值**：迭代器、状态、初值、待关对象
/// （参考第 4 个恒 nil，是给 `<close>` 用的）。__pairs 元方法本批未接，
/// 见文件头。
inline int c_pairs(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "pairs", 1);
  const Value t = vm.s(base);
  vm.ensure(base + 4);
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

// ---------- tostring / print（本批：无 __tostring） ----------
/// 值的字符串形式（luaL_tolstring 的无元方法分支）。数字走 M2c 钉过的
/// num::int_tostr/float_tostr——**不许另写一套**，否则 vmdiff 逐字节比会假
/// 失败（PLAN §4 M6 红线）。其余类型是 "tname: 0xADDR"，地址由 harness 归一化。
inline std::string tostring_of(VM& vm, const Value& v) {
  char buf[num::kN2SBuf];
  switch (tt::novariant(v.tt)) {
    case tt::TNIL: return "nil";
    case tt::TBOOLEAN: return is_false(&v) ? "false" : "true";
    case tt::TNUMBER:
      if (is_integer(&v))
        return std::string(buf, num::int_tostr(v.payload.i, buf, sizeof(buf)));
      return std::string(buf, num::float_tostr(v.payload.n, buf, sizeof(buf)));
    case tt::TSTRING: return std::string(obj::gco2ts(gc_value(&v))->view());
    default: {
      // 参考用 "%s: %p"；glibc 的 %p 自带 0x 前缀，与 vmdiff 的归一化正则同形
      char a[64];
      std::snprintf(a, sizeof(a), "%s: %p", std::string(VM::typename_of(v.tt)).c_str(),
                    v.payload.p);
      return std::string(a);
    }
  }
}

inline int c_tostring(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, "tostring", 1);
  set_str(vm, &vm.s(base), tostring_of(vm, vm.s(base)));
  return 1;  // 多余实参忽略（参考 return 1）
}

/// print(...)（luaB_print）：每个参数转串，tab 分隔，结尾换行。
inline int c_print(VM& vm, int base, int narg) {
  for (int i = 0; i < narg; i++) {
    if (i > 0) std::fputs("\t", stdout);
    const std::string s = tostring_of(vm, vm.s(base + i));
    std::fwrite(s.data(), 1, s.size(), stdout);
  }
  std::fputc('\n', stdout);
  std::fflush(stdout);  // 差分 harness 靠管道读，块缓冲会把顺序打乱
  return 0;
}

// ---------- 装配 ----------
/// 注册本批 base 函数到 globals。
/// TODO(M6)：__tostring（tostring/print）、__pairs（pairs）、xpcall 的 msgh、
/// tonumber、warn、rawlen 的 __len、ipairsaux 的 __index 路径——都要先在
/// lua.ltm 补"按名字查元方法"的入口（参考的 __tostring/__pairs 不是 fast
/// event，走 luaL_getmetafield，见文件头）。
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
}

}  // namespace lua::libs

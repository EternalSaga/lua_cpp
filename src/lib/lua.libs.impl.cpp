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
#include <clocale>
#include <cmath>
#include <cfloat>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <optional>
#include <new>
#include <stdexcept>
#include <span>
#include <vector>
// loslib.c 在 LUA_USE_POSIX 下走的是 gmtime_r / localtime_r / mkstemp，
// 以及 execl 状态的 WIFEXITED/WEXITSTATUS。**必须照那条分支**：ISO C 的
// gmtime/localtime 返回静态缓冲区，而 os.date 会同时要 UTC 与本地两种
// （`!` 前缀），共用一块静态缓冲会互相覆盖。
// Windows 移植：POSIX 名字（WIFEXITED / mkstemp / popen / gmtime_r / fseeko）
// 在 MSVC CRT 里没有对应声明，MSVC 侧只给 _popen / _fseeki64 / gmtime_s /
// tmpnam。语义照参考的非 POSIX 分支（lauxlib.c 的 l_inspectstat 是空宏、
// loslib.c 的 lua_tmpnam 走 tmpnam）。
#ifdef _WIN32
#include <io.h>
// MSVC CRT 没有 POSIX 的 getc_unlocked；_getc_nolock 是同一语义（不加锁）。
#define getc_unlocked _getc_nolock
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

module lua.libs;

import lua.core;
import lua.err;
import lua.obj;
import lua.num;
import lua.str;
import lua.gc;
import lua.state;
import lua.proto;
import lua.ltm;
import lua.vm;

namespace lua::libs {

using state::CFn;
using state::VM;
// argerr / err_expected 住在 lua.vm（见那里面的注释），这里只借名字。
// arg_at / got_text 是它俩的近邻工具（缺席实参的读法与文案），一起搬过去了。
using lua::vm::arg_at;
using lua::vm::argerr;
using lua::vm::err_expected;
using lua::vm::got_text;

// ---------- luaL_check* 族（lauxlib.c） ----------

/// luaL_checktype："<T> expected, got <U>"。
/// **缺席实参不是 "value expected"**：只有参考用 `luaL_checkany` 的地方才给那句
/// （实测矩阵在 namegen.py 的缺席档），`luaL_checktype`/`checklstring`/
/// `checkinteger` 对缺席报的是 "<类型> expected, got no value"。
inline void check_type(VM& vm, const Value& v, std::uint8_t want, int arg,
                       bool present = true) {
  if (present && tt::novariant(v.tt) == want) return;
  argerr(vm, arg,
         std::string(VM::typename_of(want)) + " expected, got " +
             got_text(vm, v, present));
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
inline std::int64_t check_int(VM& vm, const Value& v,
                              int arg, bool present = true) {
  std::int64_t r = 0;
  if (lua::vm::to_integer_coerce(vm, &v, &r, lua::vm::kF2Ieq)) return r;
  // 参考 `interror`（lauxlib.c）判的是 **`lua_isnumber`**，而它对数字串也真：
  // 所以 "3.5" 走的是 "number has no integer representation"，只有压根不是数
  // （"x" / nil / 表）才是 "number expected, got <类型>"。本侧此前拿
  // `is_number(&v)`（看的是**存储类型**）判，数字串就分错到了后者——实测
  // `string.rep("x","3.5")` 参考报前者、本侧曾报后者（mathdiff 抓到）。
  double ignored = 0;
  if (present && lua::vm::to_number_coerce(&v, &ignored))
    argerr(vm, arg, "number has no integer representation");
  argerr(vm, arg, "number expected, got " + got_text(vm, v, present));
}
/// luaL_checkinteger 的"按槽位 + 缺席即 no value"版（check_int 只管值）
inline std::int64_t check_int_at(VM& vm, int base, int narg, int k) {
  return check_int(vm, arg_at(vm, base, narg, k), k, k <= narg);
}
/// luaL_checknumber（**含串强转**）。缺席实参报 "got no value"：参考
/// luaL_typeerror 走 lua_type 的 LUA_TNONE 分支（实测 `math.fmod(1)` →
/// "bad argument #2 to 'math.fmod' (number expected, got no value)"）。
/// **住在顶层而不是 mathlib**：它与 check_int_at 是同一族（按槽位的 luaL_check*），
/// 而 string.format 也要用它——C++ 的命名空间只能向后引用，放在 mathlib 里
/// 排在前面的 fmtlib 就够不到（第八批把 open_* 拆开后顺序就固定了）。
inline double check_num(VM& vm, int base, int narg, int k) {
  if (k > narg) argerr(vm, k, "number expected, got no value");
  const Value* v = &vm.s(base + k - 1);
  double d = 0;
  if (vm::to_number_coerce(v, &d)) return d;
  // 参考 luaL_checknumber 走 luaL_typeerror → **luaT_objtypename**（元表
  // `__name` 优先），不是 luaO_typename。拿 typename_of 会让
  // `math.sin(io.input())` 报 "userdata" 而不是 "FILE*"
  // （errors.lua:272 的 "named objects" 块）。
  argerr(vm, k, "number expected, got " + got_text(vm, *v, true));
}
/// luaL_optinteger：nil 与**缺席**都取默认值（luaL_opt 的判据）
inline std::int64_t opt_int(VM& vm, const Value* v, bool present, int arg, std::int64_t def) {
  if (!present || is_nil(v)) return def;
  return check_int(vm, *v, arg);
}
/// 按槽位的 opt_int。**为什么还要单独一个**：调用方写
/// `opt_int(vm, &vm.s(base + k - 1), k <= narg, ...)` 时，那个取地址表达式在
/// 实参缺席时**已经算出来了**——栈短就是越界引用（第七批"绝不读 base+narg 之上
/// 的槽"那条规矩的同一族，只是这里踩在指针而不是踩在值上）。
inline std::int64_t opt_int_at(VM& vm, int base, int narg, int k,
                               std::int64_t def) {
  if (k > narg) return def;
  const Value& v = vm.s(base + k - 1);
  if (is_nil(&v)) return def;
  return check_int(vm, v, k);
}

inline void set_str(VM& vm, Value* o, std::string_view s) {
  vm.set_str(o, s);
}

// ---------- type / next / 长度 ----------

/// type(v)（luaB_type）：**零实参是错误**（luaL_checkany → "value expected"），
/// 不是"取到 nil"。
inline int c_type(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
  set_str(vm, &vm.s(base), vm.typename_of(vm.s(base)));
  return 1;
}

/// next(t [, k])（luaB_next）。键是**值**不是位置，所以 0-based 不改动它。
inline int c_next(VM& vm, int base, int narg) {
  check_type(vm, arg_at(vm, base, narg, 1), tt::TTABLE, 1, narg >= 1);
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
  const Value& v = arg_at(vm, base, narg, 1);
  std::int64_t n;
  if (tt::novariant(v.tt) == tt::TTABLE)
    n = static_cast<std::int64_t>(vm.gc_.t_len(obj::gco2t(gc_value(&v))));
  else if (tt::novariant(v.tt) == tt::TSTRING)
    n = static_cast<std::int64_t>(obj::gco2ts(gc_value(&v))->len());
  else
    argerr(vm, 1, "table or string expected, got " + got_text(vm, v, narg >= 1));
  set_int(&vm.s(base), n);
  return 1;
}

// ---------- rawget / rawset / rawequal / getmetatable / setmetatable ----------

inline int c_rawget(VM& vm, int base, int narg) {
  check_type(vm, arg_at(vm, base, narg, 1), tt::TTABLE, 1, narg >= 1);
  if (narg < 2) err_expected(vm, 2);
  const Value* p = vm.gc_.t_get(obj::gco2t(gc_value(&vm.s(base))), vm.s(base + 1));
  if (p != nullptr)
    vm.s(base) = *p;
  else
    set_nil(&vm.s(base));
  return 1;
}

/// rawset(t, k, v) → t（luaB_rawset：settop(3) + rawset 后返回栈顶，即 t）
inline int c_rawset(VM& vm, int base, int narg) {
  check_type(vm, arg_at(vm, base, narg, 1), tt::TTABLE, 1, narg >= 1);
  if (narg < 2) err_expected(vm, 2);
  if (narg < 3) err_expected(vm, 3);
  vm.gc_.t_set(obj::gco2t(gc_value(&vm.s(base))), vm.s(base + 1), vm.s(base + 2));
  return 1;  // base 槽仍是 t
}

inline int c_rawequal(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
  if (narg < 2) err_expected(vm, 2);
  // equalobj 的 raw 形：不走 __eq，但保留 int/float 数值相等。
  // 写全 lua::vm::——形参名 vm 遮蔽了同名命名空间。
  set_bool(&vm.s(base), lua::vm::equalobj(vm, &vm.s(base), &vm.s(base + 1), true));
  return 1;
}

inline int c_getmetatable(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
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
  check_type(vm, arg_at(vm, base, narg, 1), tt::TTABLE, 1, narg >= 1);
  const Value mtv = arg_at(vm, base, narg, 2);
  if (narg < 2 || (!is_nil(&mtv) && tt::novariant(mtv.tt) != tt::TTABLE))
    argerr(vm, 2, "nil or table expected, got " + got_text(vm, mtv, narg >= 2));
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
///
/// `k`（可选）是本 C 帧的续延（参考 lua_callk 的 `k`）。**必须在这里 arm，
/// 不能在返回后补**：yield 一旦抛出，本函数的 C++ 栈就解退了，只有 CI 上
/// 已经挂好的续延能在 resume 后把剩下的活干完。`out` 是 C++ 局部数组，跨
/// yield 活不下来——所以续延要自己从栈上取结果（见 c_pairs_cont）。
/// 错误展开时**撤掉**：那不是"挂起的保护帧"，留着会让 n_cont 记错账。
inline bool call_metafield(VM& vm, const Value& o, std::string_view name,
                           int nres, Value* out, state::CCont k = nullptr) {
  const Value* f = metafield(vm, o, name);
  if (f == nullptr || is_nil(f)) return false;
  const int func = vm.top();
  vm.ensure(func + 2);
  vm.s(func) = *f;
  vm.s(func + 1) = o;
  vm.top() = func + 2;
  state::CallInfo* self = k != nullptr ? &vm.cis().back() : nullptr;
  if (k != nullptr) vm.arm_cont(*self, k);
  try {
    // 带续延 ⇒ 可让出（参考 lua_callk）；否则是不可让出的 lua_call。
    if (k != nullptr)
      vm.callk(func, 1, nres);
    else
      vm.call(func, 1, nres);
  } catch (const Raise& e) {
    if (k != nullptr && !raw_unwind(e.reason)) vm.disarm_cont(*self);
    throw;
  }
  if (k != nullptr) vm.disarm_cont(*self);  // 正常返回：续延作废
  for (int i = 0; i < nres; i++) out[i] = vm.s(func + i);
  vm.top() = func;
  return true;
}
inline bool call_metafield(VM& vm, const Value& o, std::string_view name,
                           Value& one) {
  return call_metafield(vm, o, name, 1, &one);
}

/// 上锚的 RAII：中途 Raise（OOM 展开）也不把对象永久钉在锚点表里。
///
/// **只对带 collectable 位的值生效**：轻 C 函数（`VLCF`）与轻 userdata 的
/// payload 是**宿主指针**，不是 `GCObject*`（`set_cfunction` 刻意不加 `ctb`）。
/// 无条件 `gc_value(&v)` 会把一段代码的地址当对象钉进锚点表，之后遍历该表
/// 就是在读假的 `GCObject` 头。
///
/// **这一条现在没有负对照，是登记过的例外**：唯一可能传进非 collectable 值的
/// 站点只剩 `load_fail_value`（reader 里 `error(print)` 那种"错误对象是轻 C
/// 函数"），而它锚住的窗口里没有任何分配/GC 步，假对象在下次遍历之前就被
/// 摘掉了——因此摘掉这个判断在 asan 下也**观测不到**（实测）。原来的探针
/// `msgh-lightc` 走的是 `xpcall` 的锚，那条路在波 18 改成"msgh 留在栈上、
/// 不上锚"之后已经不存在了。判断本身保留：它是 `ScopedAnchor` 的前置条件，
/// 将来谁在这个窗口里加一次分配，没有它就是一条静默的 UAF（git:AGENTS.md §5 的
/// "等价变异"登记方式，不是"测过了"）。
class ScopedAnchor {
 public:
  ScopedAnchor(gc::Collector& c, const Value& v)
      : c_(c), o_(v.is_collectable() ? gc_value(&v) : nullptr) {
    if (o_ != nullptr) c_.anchor_obj(o_);
  }
  ScopedAnchor(const ScopedAnchor&) = delete;
  ScopedAnchor& operator=(const ScopedAnchor&) = delete;
  ~ScopedAnchor() {
    if (o_ != nullptr) c_.unanchor_obj(o_);
  }

 private:
  gc::Collector& c_;
  GCObject* o_;
};

// ---------- pairs / ipairs（DIALECT.md §1：ipairs 迭代 0,1,…） ----------

/// pairscont（lbaselib.c:280）：`__pairs` 已经算完，四个结果就是栈顶那 4 个
/// （`vm.call(..., 4)` 的落点）。参考的 `return 4` 是"结果在栈顶"，本侧的
/// C 函数契约是"结果写回 base"，所以要自己搬一格。
inline int c_pairs_cont(VM& vm, int base, int, bool) {
  const int src = vm.top() - 4;
  for (int i = 0; i < 4; i++) vm.s(base + i) = vm.s(src + i);
  return 4;
}

/// pairs(t)（luaB_pairs）。**返回 4 个值**：迭代器、状态、初值、待关对象
/// （参考第 4 个恒 nil，是给 `<close>` 用的）。有 `__pairs` 则调它拿 4 个值。
///
/// `__pairs` 里可以 yield（nextvar.lua 的 "testing yield inside __pairs" 专测
/// 这一格，参考用 `lua_callk(..., pairscont)`）。续延必须由**本帧**挂：
/// 不挂的话 resume 后控制流回到本 C 帧，`run_c` 只会把 `ci.cf` 从头再跑一遍
/// ⇒ `__pairs` 被**第二次**调用（实测：每次都从 `coroutine.yield()` 重新开始，
/// 循环一次也跑不到）。
inline int c_pairs(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
  const Value t = vm.s(base);
  Value r[4];
  vm.ensure(base + 4);
  if (call_metafield(vm, t, "__pairs", 4, r, &c_pairs_cont)) {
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
  // **先把表拷出来**：CFn 的契约是结果写回 base，而 base 正是第一个实参
  // （表）所在的槽。先写回下标再回头读 base，读到的是刚写进去的整数
  // （实测 ipairs 循环里 v 恒 nil）。
  const Value t = arg_at(vm, base, narg, 1);
  const std::int64_t i = check_int_at(vm, base, narg, 2) + 1;
  // lua_geti 的等价物：表先走 raw，落空或压根不是表就交给 finishget（它管
  // __index 链，也对不可索引的值报 "attempt to index a <类型> value"，所以
  // `ipairs(3)` 是**报错**而不是"零次循环"）。第七批这里手抄了一份，第八批
  // 收口成 vm::geti——手抄两份的代价是"改一处漏一处"，而 negctl 的变异只能
  // 钉住其中一份。
  vm.ensure(base + 2);
  if (vm.top() < base + 2) vm.top() = base + 2;
  vm::geti(vm, t, i, base + 1);
  if (!is_nil(&vm.s(base + 1))) {
    set_int(&vm.s(base), i);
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
  if (narg < 1) err_expected(vm, 1);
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
  const Value v0 = arg_at(vm, base, narg, 1);
  const int n_va = narg - 1;  // 去掉选择子本身
  if (is_string(&v0) && !obj::gco2ts(gc_value(&v0))->view().empty() &&
      *obj::gco2ts(gc_value(&v0))->view().data() == '#') {
    set_int(&vm.s(base), n_va);
    return 1;
  }
  const std::int64_t k = check_int(vm, v0, 1, narg >= 1);
  const std::int64_t start = k < 0 ? n_va + k : k;
  if (start < 0) argerr(vm, 1, "index out of range");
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
  if (narg < 1) err_expected(vm, 1);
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
    case tt::TEXTERN:
    case tt::TEXTERN_OWNED:
    case tt::TEXTERN_SHARED: {
      // 稳定、不带地址（ADR-0015 开放项 2）。标量：`entity:1024`。
      // 聚合体：`Vec3:cdcc2c40...`——**字段访问那一刀之前只能打字节**，
      // 因为没有字段表就不知道 `float x` 在哪、是什么类型。这不是最终形态，
      // 但它稳定、可对拍、且不含地址。
      const std::string n(vm.typename_of(v));
      if (v.tt == tt::VEXTERN_BORROW) {
        // 不打地址（地址进输出就不可对拍），也不打 epoch（跨运行不稳定）。
        // 借用值目前没有可读字段（字段访问那一刀之后才有），所以只能说
        // "这是一个借来的 Transform"。
        s = n + "(borrowed)";
      } else if (v.tt == tt::VEXTERN_OWNED) {
        // 不打地址；VM 拥有的对象与借用在脚本侧的区别只有生命周期。
        s = n + "(owned)";
      } else if (v.tt == tt::VEXTERN_SHARED) {
        s = n + "(shared)";
      } else if (v.tt == tt::VEXTERN_AGG || v.tt == tt::VEXTERN_BOX) {
        static constexpr char kHex[] = "0123456789abcdef";
        const auto* p =
            v.tt == tt::VEXTERN_AGG
                ? reinterpret_cast<const unsigned char*>(&v.payload)
                : reinterpret_cast<const unsigned char*>(
                      obj::getudatamem(obj::gco2u(v.payload.gc)));
        const std::size_t bytes = vm.extern_type_size(v.type_id);
        s = n + ":";
        for (std::size_t i = 0; i < bytes; i++) {
          s += kHex[p[i] >> 4];
          s += kHex[p[i] & 0xF];
        }
      } else {
        s = n + ":" + std::to_string(v.payload.i);
      }
      break;
    }
    default: {
      // "%s: %p"：glibc 的 %p 自带 0x 前缀，与 vmdiff 的归一化正则同形
      const Value* nm = metafield(vm, v, "__name");
      std::string kind =
          (nm != nullptr && is_string(nm))
              ? std::string(obj::gco2ts(gc_value(nm))->view())
              : std::string(vm.typename_of(v));
      s = kind + ": " + hex_ptr(v.payload.p);
      break;
    }
  }
  Value out;
  set_str(vm, &out, s);
  return out;
}

inline int c_tostring(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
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
/// xpcall 的收尾（参考 finishpcall，lbaselib.c:470 的 luaB_xpcall 走
/// `lua_pcallk(... finishpcall)`）。
///
/// 栈布局是**参考的 lua_rotate 形状**：`<f | msgh | f | args...>` ——
/// `msgh` 留在 base+1 不动，被保护的调用放在 base+2。为什么不能像以前那样
/// 把实参下移盖掉 msgh：yield 之后本帧的 C++ 栈已经解退，续延只剩 CI 上的
/// 函数指针，`msgh` 必须**还能从栈上找到**（参考把它当 errfunc 索引存在帧里，
/// 同一个理由）。以前下移之后 msgh 只活在 C++ 局部里 ⇒ 续延根本没法实现。
/// `msgh` 按**值**收：续延那条路会传 `vm.s(base+1)`，而 `call1` 里的
/// `vm.ensure` 可能让栈 vector 重新分配——按引用收就是一条悬垂引用。
/// 值拷贝本身不需要锚：`call1` 在**任何 GC 之前**就把它写进了 `s(func)`，
/// 之后它就是栈上的活值（参考侧 msgh 是 errfunc 索引，同一个道理）。
inline int c_xpcall_finish(VM& vm, int base, bool err) {
  const int func = base + 3;  // 见 c_xpcall 的布局注释
  if (err) {
    // 错误对象在 base（`close_at_boundary` 的约定：续延的结果位）。
    // **msgh 已经跑过了**（raise 时由 `Thread::errfunc` 调），这里只摆结果。
    const Value e = vm.s(base);
    // 续延那条路也要拦预算（`c_xpcall` 的 inline 路在 try_call 之后另有一处）。
    // **漏一处的后果不是崩，是"预算能被 yield 过期的 xpcall 接住"**——
    // 只有"脚本里 pcall 包着 yield"这种形状才走到这里，正交得刚好躲过其它判据。
    lua::vm::retrip_if_budget(vm, base);
    vm.ensure(base + 2);
    set_bool(&vm.s(base), false);
    vm.s(base + 1) = e;
    return 2;
  }
  // 成功：结果在 [base+2, top)，先压回 base 再按 pcall 的规矩插 ok 位
  const int n = vm.top() - func;
  for (int i = 0; i < n; i++) vm.s(base + i) = vm.s(func + i);
  vm.top() = base + n;
  return lua::vm::base::c_pcall_cont(vm, base, 0, false);
}

/// 被 yield 打断后的续延。errfunc 由 run_c 在进续延前从 `old_errfunc` 还原。
inline int c_xpcall_cont(VM& vm, int base, int, bool err) {
  return c_xpcall_finish(vm, base, err);
}

/// xpcall(f, msgh, ...)（luaB_xpcall）：出错时把错误值交给 msgh，返回
/// (false, msgh 的返回值)；成功时和 pcall 一样在结果前插 true。
///
/// **msgh 不在 catch 侧跑**：参考把 msgh 的栈槽号存进 `L->errfunc`，
/// `luaG_errormsg` 在**抛出那一刻**调它（所以它看得到还没展开的栈——
/// locals.lua 的 "in metamethod 'close'"、errors.lua 的深递归 traceback 都
/// 靠这个）。本侧通过 `Thread::errfunc` 对齐：这里只把 `base+1` 交下去。
/// msgh 自己报错会重新进 `raise_value`（errfunc 仍设着），递归到 C 栈上限
/// 转成 "error in error handling"（errors.lua:591 与 cstack.lua）。
inline int c_xpcall(VM& vm, int base, int narg) {
  const Value msgh = arg_at(vm, base, narg, 2);
  check_type(vm, msgh, tt::TFUNCTION, 2, narg >= 2);
  const int nargs = narg - 2;
  // **不锚 msgh**：新布局让它一直待在 base+1（栈上，`traverse_thread` 会标），
  // 被保护的调用从 base+2 起，永远不会盖到它。旧布局把实参下移盖掉 base+1，
  // 才需要「只活在 C++ 局部里 ⇒ 必须上锚」那条补丁；布局改掉之后补丁成了
  // 死机制，按 git:AGENTS.md §5「没有判据的机制不留」删掉（连带它的负对照）。
  // 布局照抄参考 luaB_xpcall 的 rotate 结果：
  //   [F: xpcall][base+0: f][base+1: msgh][base+2: true 占位][base+3: f][args…]
  // base+2 那个 `true` 在参考里是"第一个结果"的预置位（finishpcall 之后
  // 被 ok 位取代），**它是可观测的**：被保护函数从 base+3 起（不是 base+2），
  // 每帧 4 槽，于是栈溢出发生在哪个层级会差一格——cstack.lua 的
  // `final count: 250044` 就是靠这个对齐的（本侧少这一格时实测 250045）。
  const int func = base + 3;
  vm.ensure(base + 4 + nargs);
  // arg i 从 base+2+i 搬到 base+4+i（**从高往低**拷，避免自己盖自己），
  // 再把 f 放在 base+3、占位放 base+2。注意别用 `std::copy` 的 memmove
  // 语义——这里要的正是反向遍历。
  for (int i = nargs - 1; i >= 0; i--) vm.s(func + 1 + i) = vm.s(base + 2 + i);
  set_bool(&vm.s(base + 2), true);
  vm.s(func) = vm.s(base);
  state::CallInfo* self = &vm.cis().back();
  try {
    // errfunc = base+1：msgh 就在这个槽里（参考 lua_pcallk 的 errfunc 索引 2）。
    auto r = vm.try_call(func, nargs, state::kMultRet, self, base + 1);
    if (!r) {
      // 错误对象已经过 msgh（含 nil → "<no error object>" 的替换）。
      const Value e = vm.s(static_cast<int>(r.error().value.raw()));
      // 预算耗尽的错误不许交回脚本（与 c_pcall 同一处道理、同一个判据）。
      lua::vm::retrip_if_budget(vm, static_cast<int>(r.error().value.raw()));
      vm.ensure(base + 2);
      set_bool(&vm.s(base), false);
      vm.s(base + 1) = e;
      return 2;
    }
  } catch (const Raise& e) {
    // **只有 Yield 该走这条路**（与 `c_pcall` 同一个坑、同一个修法）：
    // 上一版写的是 `if (!raw_unwind(e.reason)) throw;`，而 `raw_unwind` 含
    // **CoClose**（`coroutine.close()` 关自己）。关自己已经把整条 CI 链连同
    // deque 节点一起 free 了，这里写 `self->` 就是释放后使用（asan 实测），
    // 且 `arm_cont` 会往 `c_close` 刚归零的 `n_cont` 上加一。CoClose 要原样
    // 穿到 `resume_into` 的 CoClose 分支（参考：luaD_throwbaselevel 直接跳到
    // base level，中间那些 luaD_pcall 的帧状态一个都不读）。
    if (e.reason != DeoptReason::Yield) throw;
    if (vm.cis().empty()) state::ci_chain_lost("xpcall");
    // yield 穿过 xpcall：本帧的 C++ 栈就要解退了，保护点交给 CI 上的续延
    // （参考 lua_pcallk 的 finishpcall）。**不接管这一条**的后果（实测
    // coroutine.lua:367）：resume 回到本帧时 run_c 只看到 cont == nullptr，
    // 于是把 c_xpcall **从头再跑一遍**——此时栈槽已被复用，第二个实参
    // 变成了 table，报 "function expected, got table"。
    self->cont_err = false;
    vm.arm_cont(*self, &c_xpcall_cont);
    throw;
  }
  return c_xpcall_finish(vm, base, false);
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

inline void check_str(VM& vm, const Value& v, int arg, bool present = true) {
  if (present && is_string(&v)) return;
  argerr(vm, arg, "string expected, got " + got_text(vm, v, present));
}
/// 需要**稳定字节指针**的场合用这个：数字情形先 intern 成真串。
inline std::string_view to_str_keep(VM& vm, const Value& v,
                                    int arg, bool present = true) {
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
  argerr(vm, arg, "string expected, got " + got_text(vm, v, present));
}
/// **按槽位**取字符串实参（luaL_checklstring 的对应物）：缺席报
/// "string expected, got no value"，且绝不读 base+narg 之上的槽。
/// 本批之前这里是 `if (narg < k) err_expected(...)`，于是
/// `string.find("abc")` 报 "value expected"（参考报 "string expected, got no
/// value"），而 `string.find({})` 更是连参数号都错（参考先查第 1 参的类型）。
inline std::string_view str_at(VM& vm, int base, int narg, int k) {
  return to_str_keep(vm, arg_at(vm, base, narg, k), k, k <= narg);
}

// ---------- 简单函数 ----------

/// string.len（str_len:88）
inline int c_len(VM& vm, int base, int narg) {
  const std::string_view s = str_at(vm, base, narg, 1);
  set_int(&vm.s(base), static_cast<std::int64_t>(s.size()));
  return 1;
}

/// string.reverse（str_reverse:112）：逐字节交换，NUL 安全（显式长度）。
inline int c_reverse(VM& vm, int base, int narg) {
  const std::string_view s = str_at(vm, base, narg, 1);
  std::string r(s.rbegin(), s.rend());
  set_str(vm, &vm.s(base), r);
  return 1;
}

/// string.upper / string.lower（str_upper/lower:124-133）：**ASCII-only**。
/// 参考用 `ltolower/ltoupper`（lctype.h），那只对 A-Z/a-z 起作用；
/// 换成 std::toupper 会吃 locale，换成 Unicode 会改 `#s`——都不许。
template <bool upper>
inline int c_case(VM& vm, int base, int narg) {
  const std::string_view s = str_at(vm, base, narg, 1);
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
  return c_case<true>(vm, base, narg);
}
inline int c_lower(VM& vm, int base, int narg) {
  return c_case<false>(vm, base, narg);
}

/// string.rep(s, n [, sep])（str_rep:136）。参考的两条规格都容易漏：
///   * **n <= 0 直接返回空串**（5.4 起是 `if (l_unlikely(n <= 0))`，
///     不是"循环 0 次"——差别在 sep：n==0 时连分隔符都不出现）；
///   * 溢出检查 `n > (MAX_SIZE - l) / l` → "resulting string too large"。
inline int c_rep(VM& vm, int base, int narg) {
  const std::string_view s = str_at(vm, base, narg, 1);
  // 参考 str_rep：第 2 参是 **luaL_checkinteger（必需）**，缺席报
  // "number expected, got no value"（本侧此前当可选，`string.rep("x")` 于是
  // 静默返回空串）；第 3 参才是 optlstring。
  const std::int64_t n = check_int_at(vm, base, narg, 2);
  std::string_view sep;
  if (narg >= 3)
    sep = to_str_keep(vm, vm.s(base + 2), 3);
  // **上界判据照参考逐字**（lstrlib.c str_rep）：
  //   if (n <= 0 || (len | lsep) == 0)  → ""
  //   else if (len > MAX_SIZE - lsep ||
  //            (lua_Integer)(len + lsep) > (lua_Integer)MAX_SIZE / n)
  //        → "resulting string too large"
  //   totallen = n * (len + lsep) - lsep
  //
  // 这条以前写成 `n > (SIZE_MAX - l) / (l + sl)`，两处都不对（实测
  // `string.rep('a', maxinteger, ',')` 直接抛穿 `std::length_error` ⇒ abort）：
  // ① `MAX_SIZE` 不是 `SIZE_MAX`，而是 **（size_t 不比 lua_Integer 宽时）MAX_INTEGER**
  //    ——即 2^63-1；
  // ② 除法要**用 n 去除 MAX_SIZE**，不是反过来。l=1、sl=1、n=2^63-1 时参考算出
  //    `2 > MAX_SIZE/n == 1` ⇒ 报错，而旧式 `n > (SIZE_MAX-1)/2` 恰好等号放行。
  // 于是 `reserve(l*n)` 里的乘法溢出成一个合法的巨大值，`std::string` 抛
  // `length_error`；那是 C++ 异常，穿过 C 函数边界就是 `std::terminate`。
  const std::size_t l = s.size(), sl = sep.size();
  if (n <= 0 || (l | sl) == 0) {
    set_str(vm, &vm.s(base), "");
    return 1;
  }
  constexpr std::int64_t kMaxSize =
      std::numeric_limits<std::int64_t>::max();  // MAX_SIZE（64 位口径）
  if (l > static_cast<std::size_t>(kMaxSize) - sl ||
      static_cast<std::int64_t>(l + sl) > kMaxSize / n)
    vm.error("resulting string too large", /*skip=*/1);
  const std::size_t total =
      static_cast<std::size_t>(n) * (l + sl) - sl;  // 上面的判据保证不溢出
  // **第二条判据不在 str_rep 里，在 luaL 的缓冲区增长上**（lauxlib.c:556
  // `newbuffsize`）：`if (sz >= MAX_SIZE - B->n) → "resulting string too large"`。
  // 新缓冲的 B->n == 0，所以这里就是 `total >= MAX_SIZE`。
  // 实测它承重：`rep("a", maxinteger)` 走这一条（消息是 too large），
  // 而 `rep("a", maxinteger - 1)` 走**分配失败**（消息是 not enough memory）——
  // 两格差一，消息不同。
  if (total >= static_cast<std::size_t>(kMaxSize))
    vm.error("resulting string too large", /*skip=*/1);
  std::string r;
  // **先按 total 一次性留够**：不 reserve 的话下面的循环要跑 n 次（`rep("a", 1<<41)`
  // 那是 2 万亿次 append，asan 档实测直接卡死），而 reserve 让分配失败在**第一次**
  // 就发生——参考的 `luaL_buffinitsize(buf, totallen)` 也是同一个次序。
  // 分配异常**不在这里接**：`run_c` 的边界统一把 bad_alloc/length_error 转成
  // memerrmsg（无位置前缀，与参考的 luaD_throw 同形）。rep/pack/concat/gsub
  // 全都靠那一处，逐个库函数接会漏。
  r.reserve(total);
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
    const std::int64_t c = check_int(vm, vm.s(base + i), i + 1);
    if (c < 0 || c > 255)
      argerr(vm, i + 1, "value out of range");
    r += static_cast<char>(c);
  }
  set_str(vm, &vm.s(base), r);
  return 1;
}

/// string.byte(s [, i [, j]])（str_byte:170）：0-based 闭区间，
/// 空区间 = **0 个返回值**（不是返回 nil！）。换算器与 sub 共用。
inline int c_strbyte(VM& vm, int base, int narg) {
  const std::string_view s = str_at(vm, base, narg, 1);
  const std::int64_t i =
      narg >= 2 ? check_int(vm, vm.s(base + 1), 2) : 0;
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end =
      getendpos0(narg >= 3 ? check_int(vm, vm.s(base + 2), 3) : i,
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
  const std::string_view s = str_at(vm, base, narg, 1);
  const std::int64_t i =
      narg >= 2 ? check_int(vm, vm.s(base + 1), 2) : 0;
  const std::int64_t j =
      narg >= 3 ? check_int(vm, vm.s(base + 2), 3) : -1;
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
inline std::string arg_str(VM& vm, const Value& v, int arg,
                           bool present = true) {
  if (is_string(&v)) return std::string(obj::gco2ts(gc_value(&v))->view());
  if (is_number(&v)) return num_as_text(v);
  argerr(vm, arg, "string expected, got " + got_text(vm, v, present));
}

/// 按槽位的 luaL_checklstring（拥有副本版），缺席 ⇒ "string expected, got no value"
inline std::string arg_str_at(VM& vm, int base, int narg, int k) {
  return arg_str(vm, arg_at(vm, base, narg, k), k, k <= narg);
}
/// luaL_optlstring 的按槽位版：缺席或 nil 取默认串，其余走 checklstring
/// （数字按 lua_tolstring 转串，实测 `table.concat({1,2}, 5)` 得 "152"）。
inline std::string opt_str_at(VM& vm, int base, int narg, int k,
                              std::string_view def) {
  if (k > narg) return std::string(def);
  const Value& v = vm.s(base + k - 1);
  if (is_nil(&v)) return std::string(def);
  return arg_str(vm, v, k);
}

/// luaL_checklstring 但返回**串值**（数字参数转成真串）。gmatch 要的是值
/// 而不是视图：那两个参数得存进闭包上值，迭代期靠它们当根。
inline Value str_arg_value(VM& vm, const Value& v, int arg,
                           bool present = true) {
  if (is_string(&v)) return v;
  if (is_number(&v)) {
    const std::string t = num_as_text(v);
    Value out;
    set_str(vm, &out, t);
    return out;
  }
  argerr(vm, arg, "string expected, got " + got_text(vm, v, present));
}

/// 按槽位的 str_arg_value（缺席 ⇒ "string expected, got no value"）
inline Value str_arg_value_at(VM& vm, int base, int narg, int k) {
  return str_arg_value(vm, arg_at(vm, base, narg, k), k, k <= narg);
}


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
/// lua_pushnumber 的对应物：**永远是浮点**（不像 mathlib 的 push_numint 那样
/// "能整进整数就压整数"）。string.unpack 的 'f'/'d'/'n' 用的就是它，
/// 所以 `string.unpack("d", string.pack("d", 3))` 拿到的是 3.0 而不是 3。
inline void emit_num(VM& vm, int slot, double d) {
  vm.ensure(slot + 1);
  set_flt(&vm.s(slot), d);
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

/// string.dump(f [, strip])（lstrlib.c:227 str_dump）。
/// 判据是 `lua_type(L,1)==LUA_TFUNCTION && !lua_iscfunction(L,1)` ⇒ **轻 C 函数
/// 与 C 闭包都算"不是"**，消息统一是 "Lua function expected"（实测
/// `string.dump(print)` 与 `string.dump(1)` 同一句）。
/// dumper 本身（含 strip）是 dumpdiff/codediff 两张网早就钉过的，这里只是入口；
/// 走 vm.dump_fn 是因为 dumper 在 lua.dump，不把编译链拖进 lua.libs（同 load 家族）。
/// 定义放在 emit_str 之后是编译顺序所迫（它要用 emit_str）。
inline int c_dump(VM& vm, int base, int narg) {
  const Value v = arg_at(vm, base, narg, 1);
  if (!state::is_lclosure(&v)) argerr(vm, 1, "Lua function expected");
  if (vm.dump_fn == nullptr) vm.error_plain("no dumper (HOST)");
  const Value s = arg_at(vm, base, narg, 2);
  const bool strip = !(is_nil(&s) || is_false(&s));  // lua_toboolean(L, 2)
  const std::string bytes = vm.dump_fn(vm, v, strip);
  emit_str(vm, base, bytes);
  return 1;
}

/// str_find_aux（lstrlib.c:807）：find=true 是 string.find（返回
/// start, end, captures...），false 是 string.match（只返回捕获）。
/// 方言：区间**半开** [start, end)（DIALECT §2）、init 0-based、位置捕获 0-based。
template <bool find>
inline int c_find_aux(VM& vm, int base, int narg) {
  const std::string s = arg_str_at(vm, base, narg, 1);
  const std::string p = arg_str_at(vm, base, narg, 2);
  const std::int64_t init = str::posrelat0(
      opt_int(vm, &vm.s(base + 2), narg >= 3, 3, 0), s.size());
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
inline int c_gmatch_aux(VM& vm, int base, int /*narg*/) {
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
  // 顺序照参考：先 checklstring(1) 再 checklstring(2)。`string.gmatch("a")`
  // 报 #2 "string expected, got no value"，`string.gmatch({})` 报 #1。
  // 参数转成**真串值**存进上值：参考靠 `lua_settop(L, 2)` 让那两个参数留在
  // 闭包里，迭代期它们就是根。
  const Value s = str_arg_value_at(vm, base, narg, 1);
  const ScopedAnchor a_s(vm.gc_, s);  // **立刻**上锚：下面 str_arg_value(p)
  const std::int64_t ls =             // 又是一次可失败分配
      static_cast<std::int64_t>(obj::gco2ts(gc_value(&s))->len());
  const std::int64_t init =
      str::posrelat0(opt_int(vm, &vm.s(base + 2), narg >= 3, 3, 0), ls);
  const Value p = str_arg_value_at(vm, base, narg, 2);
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
  const std::string s = arg_str_at(vm, base, narg, 1);
  const std::string p = arg_str_at(vm, base, narg, 2);
  // 替换者：string / number / function / table，其余报错。
  // **注意第 3 参缺席不是 "value expected"**：参考取 `tr = lua_type(L, 3)`
  // 再 luaL_argexpected，报的是 "(string/function/table expected, got no value)"。
  const Value repl = narg >= 3 ? vm.s(base + 2) : Value{};
  const std::uint8_t tr = tt::novariant(repl.tt);
  const bool is_str = tr == tt::TSTRING, is_num = tr == tt::TNUMBER;
  const bool is_fn = tr == tt::TFUNCTION, is_tab = tr == tt::TTABLE;
  if (!is_str && !is_num && !is_fn && !is_tab)
    argerr(vm, 3,
           "string/function/table expected, got " +
               std::string(narg >= 3 ? vm.typename_of(repl)
                                     : std::string_view("no value")));
  const std::int64_t max_s =
      opt_int(vm, &vm.s(base + 3), narg >= 4, 4,
              static_cast<std::int64_t>(s.size()) + 1);
  const std::string repl_str =
      (is_str || is_num) ? arg_str(vm, repl, 3) : std::string();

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
                   std::string(vm.typename_of(rep)) + ")",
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
// 库表注册的公共两笔：写一个函数 / 写一个常量。三个 open_* 共用（此前住在
// mathlib 里，于是 open_table 想复用就得"为了一个 helper 依赖 math 库"——与
// ADR-0008 的逐库可裁剪正好相反）。
/// 写一个 C 函数字段。
inline void set_field(VM& vm, obj::Table* lib, std::string_view k, CFn f) {
  Value key, v;
  set_str(vm, &key, k);
  state::set_cfunction(&v, f);
  vm.gc_.t_set(lib, key, v);
  vm.gc_.stress_only_point();  // 证明 lib 那条锚承重
}
/// 把库表挂成全局，并登记进 loaded（参考 luaL_requiref 的形状）。
///
/// **刻意不用 `vm.set_str(&k, "名字")` + t_set 的裸形状**：libsurface.py 认
/// `set_xxx(vm, 表, "名字")` 与 `vm.set_str(&k, "名字")` 这两种写法为"注册了一
/// 个库函数"，而这里做的是**给库表本身起名字**——两者混在一起，记分板就会把
/// 全局名当成库函数（实测：debug 库的 REPL 口子 `debug.debug` 被报成"已存在"，
/// gapcheck 反过来判台账腐烂）。名字进函数体而不是散在调用点，也顺手少了三行。
inline void set_lib_global(VM& vm, std::string_view name, obj::Table* lib) {
  Value k, v;
  vm.set_str(&k, name);  // 这一处是"起名字"，不是"注册函数"：见上面的注释
  set_gc(&v, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, k, v);
  vm.gc_.t_set(vm.loaded, k, v);
}

/// 写一个常量字段（math.pi 那一族）。
inline void set_const(VM& vm, obj::Table* lib, std::string_view k,
                      const Value& v) {
  Value key;
  set_str(vm, &key, k);
  vm.gc_.t_set(lib, key, v);
  vm.gc_.stress_only_point();
}

/// 测试驱动专用：把某个库表的字段**复制**成扁平全局名。
/// 存在的唯一理由：vmdiff 的语料（vmgen 生成）与参考侧 runner（vmref.lua 里
/// `create = coroutine.create` 那几行）都用扁平名，两侧靠它对齐。
/// **VM 自己不提供扁平名**——参考没有，塞进 VM 只会让"官方文件能不能跑"失真。
void alias_flat(VM& vm, std::string_view libname,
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
// ============================================================
// string.format（lstrlib.c 的 STRING FORMAT 段逐字照抄）
// ============================================================
//
// **数字出码走 libc**：参考的 `l_sprintf` 就是 `snprintf`（luaconf.h:570），
// `%f/%e/%g` 的长度修饰符是 `LUA_NUMBER_FRMLEN`（double 档为空串）、整数是
// `LUA_INTEGER_FRMLEN`（"ll"）。本侧**不许**换用自己的 `num::float_tostr` 走
// 这条路——那是另一条出码路径（最短可回读），第 17 位就会分叉。
// 唯一用得上本侧数字 I/O 的地方是 `%q` 的整数分支之外的 `LUA_NUMBER_FMT`
// （inf/NaN 走 `%g`），那里复用 `num::kNumberFmt`（M2c 钉过的常量）。
//
// 三条容易抄丢的东西：
//   1. **宽度/精度各只吃两位**（`get2digits`），而 `getformat` 的 strspn 吃
//      任意多位 ⇒ `%1000d` 会被 `checkformat` 判成
//      "invalid conversion specification"（不是"宽度太大"）。
//   2. **`%s` 无修饰符时原样拼接**（`luaL_addvalue`），有修饰符但**无精度且
//      长度 ≥100** 时也原样拼接——这两条是"结果不被截到 MAX_ITEM"的逃生门，
//      少了它 `string.format("%s", 一万字的串)` 会被截断。
//   3. `MAX_ITEM` 是 120，但 `%f` 之前要把缓冲换成 `MAX_ITEMF`
//      （= 110 + DBL_MAX_10_EXP = 418），否则 `%.99f` 的大数被截。
namespace fmtlib {

// emit/取参那对工具住在 strlib（根纪律，见文件头），check_num/check_int_at/
// arg_at/tostring_value/hex_ptr 都在文件顶层。这里只借名字，不复制实现。
using strlib::arg_str_at;
using strlib::emit_str;
using strlib::num_as_text;

inline constexpr std::size_t kMaxItem = 120;
inline constexpr std::size_t kMaxItemF = 110 + DBL_MAX_10_EXP;  // MAX_ITEMF
inline constexpr std::size_t kMaxFormat = 32;
inline constexpr std::string_view kFlagsF = "-+#0 ";  // a A e E f F g G
inline constexpr std::string_view kFlagsX = "-#0";    // o x X
inline constexpr std::string_view kFlagsI = "-+0 ";   // d i
inline constexpr std::string_view kFlagsU = "-0";     // u
inline constexpr std::string_view kFlagsC = "-";      // c s
inline constexpr std::string_view kScanSet = "-+#0 123456789.";  // getformat 的 strspn
inline constexpr std::string_view kIntLenMod = "ll";  // LUA_INTEGER_FRMLEN
inline constexpr std::string_view kNumLenMod = "";    // LUA_NUMBER_FRMLEN（double 档）

inline bool c_isalpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
inline bool c_isdigit(char c) { return c >= '0' && c <= '9'; }
inline bool c_iscntrl(unsigned char c) {
  return c < 0x20 || c == 0x7F;  // C locale 的 iscntrl
}

/// getformat（lstrlib.c:1255）：把 `i` 处的规格（flags/宽度/精度 + 转换字符）
/// 连 `%` 一起抄进 form，返回**转换字符的下一个位置**。
inline std::string get_format(VM& vm, std::string_view f, std::size_t& i,
                              char& spec) {
  std::size_t k = i;
  while (k < f.size() && kScanSet.find(f[k]) != std::string_view::npos) ++k;
  const std::size_t len = (k - i) + 1;  // 加上后面那个转换字符
  if (len >= kMaxFormat - 10) vm.error("invalid format (too long)", /*skip=*/1);
  std::string form = "%" + std::string(f.substr(i, std::min(len, f.size() - i)));
  spec = i + len <= f.size() ? f[i + len - 1] : '\0';
  i += len;
  return form;
}

/// get2digits：最多吃两位数字。
inline std::size_t get2digits(const std::string& form, std::size_t p) {
  if (p < form.size() && c_isdigit(form[p])) {
    ++p;
    if (p < form.size() && c_isdigit(form[p])) ++p;
  }
  return p;
}

/// checkformat（lstrlib.c:1235）：跳过 flags 之后**宽度不许以 '0' 开头**，
/// 且必须一路走到转换字符（`isalpha`）才算合法。
inline void check_format(VM& vm, const std::string& form,
                         std::string_view flags, bool precision) {
  std::size_t p = 1;  // 跳过 '%'
  const auto fat = [&](std::size_t k) { return k < form.size() ? form[k] : '\0'; };
  while (p < form.size() && flags.find(form[p]) != std::string_view::npos) ++p;
  if (fat(p) != '0') {  // 宽度不能以 '0' 开头
    p = get2digits(form, p);
    if (fat(p) == '.' && precision) {
      ++p;
      p = get2digits(form, p);
    }
  }
  if (!c_isalpha(fat(p)))
    vm.error("invalid conversion specification: '" + form + "'", /*skip=*/1);
}

/// addlenmod（lstrlib.c:1273）：把长度修饰符插在转换字符**之前**。
inline void add_len_mod(std::string& form, std::string_view lenmod) {
  if (form.empty()) return;
  const char sp = form.back();
  form.pop_back();
  form += lenmod;
  form.push_back(sp);
}

/// lua_number2strx（lstrlib.c:1081）：**参考在 C99 档下就是 libc 的 `%a`/`%A`**。
/// luaconf.h:600 的 `#if !defined(LUA_USE_C89)` 把那个宏定义成
/// `l_sprintf(b, sz, f, (LUAI_UACNUMBER)n)`，而 lstrlib.c:1013 那套手写十六进制
/// （num2straux/adddigit/L_NBFD）只在 C89 档编译进去——**我们的参考不是 C89**。
/// 现场证据（参考实测）：`%+a` → `+0x1p+0`、`%15a` → 右对齐补空格、`%.3a` →
/// `0x1.555p-2`、`%a` 的 inf/NaN → `inf`/`-nan`（注意那个负号，是 glibc 的）。
/// 手写的版本**这些全给不出**（它把 flags/宽度一律丢掉，inf 走 `%.15g`）。
/// ⇒ 本侧同样交给 libc：见 c_format 的 'a'/'A' 分支与 quote_float。
/// **别照着 lstrlib.c 那段"参考自己的实现"去抄**——它是死代码。

/// addquoted（lstrlib.c）：`%q` 的串分支。
inline void add_quoted(std::string& out, std::string_view s) {
  out.push_back('"');
  for (std::size_t k = 0; k < s.size(); ++k) {
    const unsigned char c = static_cast<unsigned char>(s[k]);
    if (c == '"' || c == '\\' || c == '\n') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c_iscntrl(c)) {
      // 下一个字符是数字时必须写满三位，否则 "\\1" 与 "\\12" 会读歧义
      const bool next_digit =
          k + 1 < s.size() && c_isdigit(s[k + 1]);  // 参考读 NUL ⇒ false
      char b[16];
      const int n = num::sfmt(b, sizeof(b), next_digit ? "\\%03d" : "\\%d",
                                  static_cast<int>(c));
      out.append(b, static_cast<std::size_t>(n));
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  out.push_back('"');
}

/// quotefloat（lstrlib.c）：`%q` 的浮点分支。inf/NaN/-inf 有专门的**可读字面量**
/// （`1e9999`/`-1e9999`/`(0/0)`——它们必须是 Lua 能读回去的常量，而 `inf` 不是），
/// 其余走 `%a`（= libc，见上面 lua_number2strx 那条注释）。
/// 参考还有一步"把 locale 小数点换成 '.'"，方言恒 C locale（DIALECT §2）⇒ 恒等操作。
inline std::string quote_float(double x) {
  if (x == HUGE_VAL) return "1e9999";
  if (x == -HUGE_VAL) return "-1e9999";
  if (std::isnan(x)) return "(0/0)";
  char b[kMaxItem + 1];
  const int n = num::sfmt(b, sizeof(b), "%a", x);
  return n > 0 ? std::string(b, static_cast<std::size_t>(n)) : std::string();
}

/// addliteral（lstrlib.c）：`%q` 的全部形状。
inline void add_literal(VM& vm, int base, int narg, int arg, std::string& out) {
  const Value& v = arg_at(vm, base, narg, arg);
  switch (tt::novariant(v.tt)) {
    case tt::TSTRING:
      add_quoted(out, vm.string_view_of(v));
      return;
    case tt::TNUMBER: {
      if (is_integer(&v)) {
        char b[kMaxItem + 1];
        // **mininteger 走十六进制**："%-9223372036854775808" 会被读成
        // 一元负号 + 无符号字面量，参考因此换 0x 形式（经典坑）
        if (v.payload.i == INT64_MIN)
          num::sfmt(b, sizeof(b), "0x%llx",
                        static_cast<unsigned long long>(v.payload.i));
        else
          num::sfmt(b, sizeof(b), "%lld",
                        static_cast<long long>(v.payload.i));
        out += b;
      } else {
        out += quote_float(v.payload.n);
      }
      return;
    }
    case tt::TNIL:
      out += "nil";
      return;
    case tt::TBOOLEAN:
      out += is_false(&v) ? "false" : "true";
      return;
    default:
      argerr(vm, arg, "value has no literal form");
  }
}

/// 结果累加器 = 参考的 luaL_Buffer。
///
/// **为什么不能"先 snprintf 进固定栈缓冲、再按返回值 append"**（我第一版就是这么写的）：
/// `snprintf` 的返回值是"**本来要写多少**"，被 n 截断时它大于实际写入量 ⇒ 按它 append
/// 会读到未初始化字节。实测 `string.format("%.99f", 1e308)`（要 311 字节 > MAX_ITEM=120）：
/// 参考走 `luaL_prepbuffsize(&b, maxitem)`，**luaL_Buffer 会按需扩容**，snprintf 直接
/// 写在缓冲尾部，所以它拿到的是完整的 311 字节；本侧照抄这个形状才同形。
/// 参考末尾那句 `lua_assert(nb < maxitem)` 在 -DNDEBUG 下不存在（git:AGENTS.md §2），
/// 它本来就靠"缓冲够大"而不是靠断言。
struct Out {
  std::string buf;
  std::size_t maxitem = kMaxItem;  // 提示值，**不是硬上限**（参考同义）
  std::size_t start = 0;           // 本次 prep() 的起点
  std::size_t room = 0;            // 本次 prep() 给的空间

  /// 腾出的空间 = maxitem **+ 1**（snprintf 要写结尾的 NUL），与参考
  /// `luaL_prepbuffsize(&b, maxitem)` 同一个口径（它也额外留 1 字节）。
  ///
  /// **这里曾经加过一截“防返回值超出缓冲”的余量，实测是多余的，已删**：合法规格里
  /// 唯一能超过 MAX_ITEM=120 的是 `%f`（`%.99f` 配 1e308 要 **409** 字节，实测参考就给
  /// 409：309 位整数部分 + '.' + 99），而它拿到的正是 MAX_ITEMF=418 —— 那个常量的来历
  /// 就是这件事；checkformat 保证宽度/精度**各只吃两位**（`%1000d` 整条作废），把其余
  /// 规格的输出全压在 120 以内。
  /// 留余量的理由是我**推**出来的（“snprintf 的返回值可能大于缓冲”），量出来发现在可达
  /// 范围内不成立 ⇒ 按 git:AGENTS.md §5 的规矩，**没有判据的机制不留**（把余量改成 0，
  /// 342 格 basediff 一格都不翻脸，这就是它不该存在的证据）。

  /// luaL_prepbuffsize：把尾部腾出 room 个字节并返回起点。
  /// **必须"腾 + 写 + add"连着做**：腾出来的那截是 0 填充的，若在它前面插入
  /// 别的 append，那串 0 就留在结果里（第一版就在 switch 之前统一 prep，于是
  /// `%q` 与"无修饰符的 `%s`"这两条**只 append 不 add** 的路径前面多出一段 0，
  /// 而 `%f` 因为自己还要再 prep 一次，中间同样夹了一段 0）。
  char* prep() {
    start = buf.size();
    room = maxitem + 1;
    buf.resize(start + room);
    return buf.data() + start;
  }
  /// luaL_addsize：把尾部收拢成“**从 start 起**写了 n 个字节”。
  /// 方向写反（`buf.size() - n`：从尾部丢掉 n 个，而不是收到 start + n）是本批真实
  /// 犯过的错：每个规格后面拖一串 resize 补出来的 0，`[%s]` 配 "abc" 出来是
  /// `abc\0\0…`。值比对一眼就看见，但**只截前 40 字节的探针看不见** ⇒ 语料要测
  /// 整条相等/长度，不能只测前缀（变异 format-add-shrinks-by-n 盯这条，实测翻 10 格）。
  void add(int n) {
    if (n < 0) n = 0;  // 编码失败：参考的 lua_assert 在 NDEBUG 下不拦，本侧也不响
    buf.resize(start + static_cast<std::size_t>(n));
  }
  /// luaL_addvalue / luaL_addstring：整段原样拼（%s 的两道逃生门、%q 都走这里）
  void append(std::string_view t) { buf.append(t); }
};

/// string.format（str_format，lstrlib.c:1283）。
inline int c_format(VM& vm, int base, int narg) {
  const std::string fmt = arg_str_at(vm, base, narg, 1);  // luaL_checklstring
  const std::size_t fend = fmt.size();
  const auto at = [&](std::size_t k) { return k < fend ? fmt[k] : '\0'; };
  Out out;
  std::size_t i = 0;
  int arg = 1;  // 参考：格式串是第 1 参，循环里先 ++arg 再用
  while (i < fend) {
    if (fmt[i] != '%') {
      out.buf.push_back(fmt[i++]);
      continue;
    }
    ++i;
    if (at(i) == '%') {  // %%
      out.buf.push_back('%');
      ++i;
      continue;
    }
    std::string form;
    char spec = '\0';
    if (++arg > narg) argerr(vm, arg, "no value");
    form = get_format(vm, fmt, i, spec);
    out.maxitem = kMaxItem;
    char* buf = nullptr;
    int nb = 0;
    const auto emit_buf = [&]() { out.add(nb); };
    switch (spec) {
      case 'c': {
        check_format(vm, form, kFlagsC, false);
        buf = out.prep();
        const std::int64_t n = check_int_at(vm, base, narg, arg);
        nb = num::sfmt(buf, out.maxitem, form.c_str(), static_cast<int>(n));
        emit_buf();
        break;
      }
      case 'd':
      case 'i':
      case 'u':
      case 'o':
      case 'x':
      case 'X': {
        std::string_view flags = spec == 'u'        ? kFlagsU
                                 : (spec == 'o' || spec == 'x' || spec == 'X')
                                     ? kFlagsX
                                     : kFlagsI;
        const std::int64_t n = check_int_at(vm, base, narg, arg);
        check_format(vm, form, flags, true);
        add_len_mod(form, kIntLenMod);
        buf = out.prep();
        nb = num::sfmt(buf, out.maxitem, form.c_str(),
                           static_cast<unsigned long long>(n));
        emit_buf();
        break;
      }
      case 'a':
      case 'A': {
        // 参考：checkformat → addlenmod(LUA_NUMBER_FRMLEN="") → lua_number2strx。
        // 后者在 C99 档就是 l_sprintf("%a")（见上面的注释）⇒ flags/宽度/精度**全部
        // 由 libc 生效**（实测 %+a → "+0x1p+0"、%15a 右对齐、%.3a → "0x1.555p-2"）。
        // 那个 "modifiers ... not implemented" 的分支属于手写实现，我们的参考不走它。
        check_format(vm, form, kFlagsF, true);
        add_len_mod(form, kNumLenMod);
        buf = out.prep();
        const double x = check_num(vm, base, narg, arg);
        nb = num::sfmt(buf, out.maxitem, form.c_str(), x);
        emit_buf();
        break;
      }
      case 'f':
        // %f 要更大的缓冲（MAX_ITEMF = 110 + DBL_MAX_10_EXP）。**顺序照参考**：
        // 先改 maxitem 再重开缓冲，所以这一档的 prep 给的是 MAX_ITEMF 的空间。
        out.maxitem = kMaxItemF;  // 参考同位：先换 maxitem，再由下面的分支 prep
        [[fallthrough]];
      case 'e':
      case 'E':
      case 'g':
      case 'G': {
        const double x = check_num(vm, base, narg, arg);
        check_format(vm, form, kFlagsF, true);
        add_len_mod(form, kNumLenMod);
        buf = out.prep();
        nb = num::sfmt(buf, out.maxitem, form.c_str(), x);
        emit_buf();
        break;
      }
      case 'p': {
        // lua_topointer 只对 table/function/thread/userdata/lightuserdata 给指针，
        // 其余（含**串**）返回 NULL ⇒ 参考把转换字符换成 's' 再喂 "(null)"
        // lua_topointer（lapi.c）：轻 C 函数返回**函数指针本身**，其余
        // 可回收对象（表/串/闭包/线程/userdata/轻 userdata）返回 gcvalue，
        // 剩下（nil/数/布尔）返回 NULL。**串也算可回收**——实测
        // `string.format("%p", "s")` 在参考给的就是地址，不是 "(null)"。
        check_format(vm, form, kFlagsC, false);
        buf = out.prep();
        const Value& pv = arg_at(vm, base, narg, arg);
        const bool is_lcf = tt::novariant(pv.tt) == tt::TFUNCTION &&
                            tt::withvariant(pv.tt) == tt::VLCF;
        const bool has_ptr = is_lcf || pv.is_collectable();
        // 参考：`form[strlen(form)-1] = 's'` 后 `l_sprintf(buff, maxitem, form, p)`
        // ⇒ 宽度/左对齐这些修饰符作用在**字符串**上，与 %p 自己的出码无关。
        // 本侧指针串用 hex_ptr（glibc "%p" 的形状，vmdiff 的归一化正则按它写）。
        std::string s = form;
        s.back() = 's';
        const std::string text =
            has_ptr ? hex_ptr(is_lcf ? pv.payload.p : pv.payload.gc)
                    : std::string("(null)");
        nb = num::sfmt(buf, out.maxitem, s.c_str(), text.c_str());
        emit_buf();
        break;
      }
      case 'q': {
        if (form.size() != 2)
          vm.error("specifier '%q' cannot have modifiers", /*skip=*/1);
        add_literal(vm, base, narg, arg, out.buf);
        break;
      }
      case 's': {
        // luaL_tolstring：**会调 __tostring**，数字走本侧那条出码路（M2c 钉过）
        const Value& v = arg_at(vm, base, narg, arg);
        const Value t = tostring_value(vm, v);
        const std::string s = is_string(&t)
                                  ? std::string(obj::gco2ts(gc_value(&t))->view())
                                  : num_as_text(t);
        if (form.size() == 2) {  // 无修饰符 ⇒ 原样（**含内嵌 NUL 的全长**）
          out.append(s);
          break;
        }
        if (s.find('\0') != std::string::npos)
          argerr(vm, arg, "string contains zeros");
        check_format(vm, form, kFlagsC, true);
        if (form.find('.') == std::string::npos && s.size() >= 100) {
          out.append(s);  // 无精度又够长 ⇒ 不经过 sprintf（否则被截到 MAX_ITEM）
          break;
        }
        buf = out.prep();  // **在两道逃生门之后**：先腾缓冲再走 append 会留下一段 0
        nb = num::sfmt(buf, out.maxitem, form.c_str(), s.c_str());
        emit_buf();
        break;
      }
      default:
        vm.error("invalid conversion '" + form + "' to 'format'", /*skip=*/1);
    }
  }
  // 结果串在这里一次性 intern：out 是 std::string（不是 GC 对象），中间没有
  // "新对象只活在 C++ 局部里"的窗口，所以不需要锚点（与 gsub 的收尾同形）。
  emit_str(vm, base, out.buf);
  return 1;
}

}  // namespace fmtlib

// 波 5：pack 三件套的**定义**在文件末尾的 packlib（它要用 strlib 的 check 族，
// 而 C++ 的命名空间只能向后引用），这里先声明，下面的注册处才够得到。
namespace packlib {
inline int c_pack(VM& vm, int base, int narg);
inline int c_packsize(VM& vm, int base, int narg);
inline int c_unpack(VM& vm, int base, int narg);
}  // namespace packlib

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
  reg("format", &fmtlib::c_format);
  // 波 3：参考的 strlib 表里 dump 排在 find 之前，本表整体与参考不同序
  // （git:docs/长程计划-M6收尾与M8.md §7 债-10），先挂在末尾不动既有格。
  reg("dump", &strlib::c_dump);
  // 波 5：二进制打包三件套。同样挂末尾（参考把它们排在 upper 之后、表尾）。
  reg("pack", &packlib::c_pack);
  reg("packsize", &packlib::c_packsize);
  reg("unpack", &packlib::c_unpack);
  Value gk, gv;
  vm.set_str(&gk, "string");
  set_gc(&gv, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, gk, gv);
  // loaded 登记（参考 luaL_requiref 的 `lua_setfield(L, LUA_LOADED_TABLE, "string")`）：
  // pushglobalfuncname 靠它把 `pcall(string.rep, ...)` 的报错名拼成 'string.rep'。
  vm.gc_.t_set(vm.loaded, gk, gv);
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
// 唯一刻意偏离参考的地方是**随机数引擎**（git:AGENTS.md §7 已把后果钉到官方
// math.lua 的 853-877 行）：`nextrand`/`setseed` 换成本侧的，而 `I2d`（高位
// 取小数）与 `project`（梅森数掩码 + 拒绝）**逐字照抄参考**——它们决定分布
// 性质，官方那组逐位统计检验吃的就是这两支。
// ============================================================
namespace mathlib {

// 写结果进槽位并抬 top 的那对工具在 strlib（根纪律，见本文件头的注释），
// math 库同样需要：每个 emit_* 都是一次"新对象挂上根之前"的窗口。
using strlib::emit_int;
using strlib::emit_str;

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
  std::int64_t up = check_int_at(vm, base, narg, 1);
  if (narg == 1) {
    if (up == 0) {  // 单个 0 ⇒ 整个值域的随机整数
      emit_int(vm, base, static_cast<std::int64_t>(rv));
      return 1;
    }
  } else {
    low = up;
    up = check_int_at(vm, base, narg, 2);
  }
  if (low > up) argerr(vm, 1, "interval is empty");
  const std::uint64_t p = rng_project(
      vm, rv, static_cast<std::uint64_t>(up) - static_cast<std::uint64_t>(low));
  emit_int(vm, base, static_cast<std::int64_t>(p + static_cast<std::uint64_t>(low)));
  return 1;
}

/// math.randomseed([u, v])（lmathlib.c:634）：**返回本次用到的两个种子**
/// （不是旧状态），所以官方"取回再重播"那段能过。无参时参考掺
/// luaL_makeseed（时间与地址）；本侧推进一步状态当熵——初值本身掺了 ASLR。
inline int c_randomseed(VM& vm, int base, int narg) {
  std::uint64_t n1 = 0, n2 = 0;
  if (narg < 1) {
    n1 = rng_next(vm);
    n2 = rng_next(vm);
  } else {
    n1 = static_cast<std::uint64_t>(check_int_at(vm, base, narg, 1));
    n2 = static_cast<std::uint64_t>(
        opt_int(vm, &vm.s(base + 1), narg >= 2, 2, 0));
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
inline int mathop1(VM& vm, int base, int narg) {
  const double x = check_num(vm, base, narg, 1);
  vm.ensure(base + 1);
  set_flt(&vm.s(base), Fn(x));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// math.abs（lmathlib.c:27）：整数走**无符号取负**（所以 abs(mininteger)
/// 还是 mininteger，不是错误也不是 inf）；其余 checknumber → fabs（**串会
/// 被强转成浮点**，所以 abs("3") 是 3.0 不是 3）。
inline int c_abs(VM& vm, int base, int narg) {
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
  set_flt(&vm.s(base), std::fabs(check_num(vm, base, narg, 1)));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.ceil / math.floor：整数是自身（参考 lua_settop 直接返回原值），
/// 浮点取整后**能整进整数就变整数**（pushnumint）。
template <double (*Fn)(double)>
inline int round1(VM& vm, int base, int narg) {
  // 同 abs：无 checkany，缺席由 checknumber 报 "got no value"
  const Value& v = vm.s(base);
  if (narg >= 1 && is_integer(&v)) return 1;  // 原值就在 base，什么都不做
  const double x = check_num(vm, base, narg, 1);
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
  if (narg >= 2 && is_integer(&vm.s(base)) && is_integer(&vm.s(base + 1))) {
    const std::int64_t a = vm.s(base).payload.i;
    const std::int64_t d = vm.s(base + 1).payload.i;
    if (static_cast<std::uint64_t>(d) + 1 <= 1) {  // d == 0 或 d == -1
      if (d == 0) argerr(vm, 2, "zero");
      emit_int(vm, base, 0);
      return 1;
    }
    emit_int(vm, base, a % d);
    return 1;
  }
  const double y = check_num(vm, base, narg, 2);  // 先 2 后 1，见上面注释
  const double x = check_num(vm, base, narg, 1);
  vm.ensure(base + 1);
  set_flt(&vm.s(base), std::fmod(x, y));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.modf（lmathlib.c:245）：整数 → (自身, 0.0)；浮点 → 向零取整的整数部分
/// + 小数部分（**inf 的那一格要特判**，否则 inf-inf 出 NaN）。
inline int c_modf(VM& vm, int base, int narg) {
  // 同 abs：无 checkany，缺席由 checknumber 报 "got no value"
  const Value v = narg >= 1 ? vm.s(base) : Value{};
  if (narg >= 1 && is_integer(&v)) {
    // 参考：lua_settop(L,1) 让整数部分就是原值（已在 base），再 push **浮点** 0
    vm.ensure(base + 2);
    set_flt(&vm.s(base + 1), 0.0);
    if (vm.top() < base + 2) vm.top() = base + 2;
    return 2;
  }
  const double n = check_num(vm, base, narg, 1);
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
  const double x = check_num(vm, base, narg, 1);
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
  const double x = check_num(vm, base, narg, 1);
  const int e = static_cast<int>(check_int_at(vm, base, narg, 2));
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
inline int extreme(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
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
  const std::int64_t a = check_int_at(vm, base, narg, 1);
  const std::int64_t b = check_int_at(vm, base, narg, 2);
  vm.ensure(base + 1);
  set_bool(&vm.s(base), static_cast<std::uint64_t>(a) < static_cast<std::uint64_t>(b));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.log（lmathlib.c:158）：单参 log；两参时底数 2 走 log2、10 走 log10
/// （**这两个分支的结果与 log(x)/log(base) 逐位不同**，不是优化，是规格），
/// 其余换底。
inline int c_log(VM& vm, int base, int narg) {
  const double x = check_num(vm, base, narg, 1);
  double res;
  if (narg < 2 || is_nil(&vm.s(base + 1))) {
    res = std::log(x);
  } else {
    const double b = check_num(vm, base, narg, 2);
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
  const double y = check_num(vm, base, narg, 1);
  const double r =
      (narg >= 2 && !is_nil(&vm.s(base + 1)))
          ? std::atan2(y, check_num(vm, base, narg, 2))
          : std::atan(y);
  vm.ensure(base + 1);
  set_flt(&vm.s(base), r);
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}
/// math.deg / math.rad：乘 180/PI 与 PI/180（PI 是那个 39 位十进制字面量的
/// double 值，**不是** M_PI——两者在本平台同值，但字面量是参考写的）
template <bool ToDeg>
inline int convert(VM& vm, int base, int narg) {
  const double x = check_num(vm, base, narg, 1);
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
  if (narg < 1) err_expected(vm, 1);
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
  if (narg < 1) err_expected(vm, 1);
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
inline int c_sin(VM& v, int b, int n) { return mathop1<d_sin>(v, b, n); }
inline int c_cos(VM& v, int b, int n) { return mathop1<d_cos>(v, b, n); }
inline int c_tan(VM& v, int b, int n) { return mathop1<d_tan>(v, b, n); }
inline int c_asin(VM& v, int b, int n) { return mathop1<d_asin>(v, b, n); }
inline int c_acos(VM& v, int b, int n) { return mathop1<d_acos>(v, b, n); }
inline int c_exp(VM& v, int b, int n) { return mathop1<d_exp>(v, b, n); }
inline int c_sqrt(VM& v, int b, int n) { return mathop1<d_sqrt>(v, b, n); }
inline int c_ceil(VM& v, int b, int n) { return round1<d_ceil>(v, b, n); }
inline int c_floor(VM& v, int b, int n) { return round1<d_floor>(v, b, n); }
inline int c_deg(VM& v, int b, int n) { return convert<true>(v, b, n); }
inline int c_rad(VM& v, int b, int n) { return convert<false>(v, b, n); }
inline int c_max(VM& v, int b, int n) { return extreme<true>(v, b, n); }
inline int c_min(VM& v, int b, int n) { return extreme<false>(v, b, n); }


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
  vm.gc_.t_set(vm.loaded, gk, gv);  // loaded 登记，见 open_string
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

// ============================================================
// ---- table 库（M6 第八批：ltablib.c 照抄）----
//
// **站点清单与实测依据在 ADR-0012**（§2 那张 23 行的表）。这里只写读代码时
// 必须提醒的三件事：
//   1. `#t` 是**计数**，两侧同值；参考把它当"末元素下标"用的 5 处（insert /
//      remove / concat / unpack / sort）全部 −1。而 `pack.n`、`create` 的容量、
//      `sort` 的 `n > 1` 门是计数，**不平移**。
//   2. 表键平移对**全体整数**成立（含负数与 0），所以参考里那几处"无符号减一"
//      的界检查要连技巧一起抄（`in_range`），否则负数那一半会漏。
//   3. `sort` 是**算法逐位规格**：比较器被调的次数、顺序、每次收到的两个值都是
//      可观察行为。不许换实现、不许"换个更稳的再对拍结果"。
//
// 元方法是规格的一部分：本库所有读写都走 vm::geti/vm::seti（lua_geti/lua_seti
// 的等价物），实测 `insert` 的移位会把 `__index` 的值物化进表、`concat` 会读
// `__index`、`remove` 收尾的写 nil 会撞 `__newindex`。
// ============================================================
namespace tablilib {

using strlib::emit_str;
using strlib::num_as_text;
using strlib::opt_str_at;

enum : int { kTabR = 1, kTabW = 2, kTabL = 4 };  // ltablib.c:28 TAB_R/TAB_W/TAB_L

/// 临时槽窗口：把 [from, from+n) 划给本函数当栈用。两件事都必须做：
///   * **抬 top** —— 本侧的挂根方式就是"在 [0, top) 里"（git:AGENTS.md §4.3），窗口里
///     常常是刚 intern 出来的新对象，而下面任何一次调用都可能推进 GC；
///     **诚实记录（第八批负对照）**：这条目前**没有任何探针能验证**。本侧 GC 不挂
///     分配点（gc.cppm:289），C 函数体内也没有 VM 指令边界 ⇒ 窗口内唯一可能推进
///     GC 的是"分配失败后的紧急回收"，而 `--gc-stress` 推的是指令边界、
///     `--max-mem` 的八档帽实测要么压不到那次 rehash、要么紧到整程序 OOM。
///     机制**保留**（它保证局部不变式，且紧急回收这条路确实存在），
///     缺的那件工具记在 git:docs/长程计划-M6收尾与M8.md §7 债-6b。
///   * **先清成 nil** —— 这些槽位是上一个调用留下的**旧 GC 指针**，抬了 top
///     却不清，等于让 GC 去扫已释放的对象。
/// **析构刻意不还原 top**：`vm.error` 是把错误对象压在当前 top 上再抛的，展开
/// 途中还原 top 会把错误对象甩出根集合（值比对看不出来，判据是 asan——第七批
/// 那条 xpcall 的 msgh 锚就是同一类）。正常返回时 run_c 自己把 top 收成
/// base + nres，错误路径由 pcall 边界收。
class Scratch {
 public:
  Scratch(VM& vm, int from, int n) : vm_(vm) {
    vm_.ensure(from + n);
    for (int i = from; i < from + n; i++) set_nil(&vm_.s(i));
    if (vm_.top() < from + n) vm_.top() = from + n;
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;

 private:
  VM& vm_;
};

/// 参考那套"无符号减一"的区间判定：`pos - lo <= hi - lo`（无符号）。
/// 一个比较同时覆盖上下界——负数会变成巨大值。写成 `u(pos - lo)` 是**有符号
/// 溢出 UB**，必须先转无符号再减（照抄 ltablib.c 的 cast）。
inline bool in_range(std::int64_t pos, std::int64_t lo, std::int64_t hi) {
  const auto u = [](std::int64_t x) { return static_cast<std::uint64_t>(x); };
  return u(pos) - u(lo) <= u(hi) - u(lo);
}

/// checkfield（ltablib.c:37）：元表里 rawget 一个字段，**存 nil 等于没有**。
inline bool has_field(VM& vm, obj::Table* mt, std::string_view key) {
  Value k;
  set_str(vm, &k, key);
  const Value* p = vm.gc_.t_get(mt, k);
  return p != nullptr && !is_nil(p);
}

/// checktab（ltablib.c:47）。**表无条件通过**：那圈元方法检查整个包在
/// `if (tp != LUA_TTABLE)` 里（实测 ADR-0012 站点 #22——给只带 `__index` 的表
/// 调 insert 不报错）。非表要"表现得像表"才放行：有元表，且按 what 带齐
/// `__index` / `__newindex` / `__len`（串免 `__len`，串本来就有长度）。
inline void check_tab(VM& vm, int base, int narg, int k, int what) {
  const Value& v = arg_at(vm, base, narg, k);
  const std::uint8_t tp = tt::novariant(v.tt);
  if (tp == tt::TTABLE) return;
  obj::Table* mt = vm.metatable_of(v);
  const bool like_table =
      mt != nullptr &&
      ((what & kTabR) == 0 || has_field(vm, mt, "__index")) &&
      ((what & kTabW) == 0 || has_field(vm, mt, "__newindex")) &&
      ((what & kTabL) == 0 || tp == tt::TSTRING ||
       has_field(vm, mt, "__len"));
  if (!like_table)
    check_type(vm, v, tt::TTABLE, k, k <= narg);  // 参考：luaL_checktype 强制报错
}

/// luaL_len（lauxlib.c）：`lua_len` 之后 `lua_tointegerx`，失败报
/// "object length is not an integer"。
///
/// **这里做的是"带串强转"的那一支**（lvm.h:61 的注释原话是 "including string
/// coercion"；不转的是 `tointegerns`）。我第一版按字面把 tointeger 当成"只认
/// 整数与整值浮点"，用错了 to_integer_ns，是 tablediff 的 `__len` 返回 "3"
/// 那一格把它打出来的。实测（`__len` 的返回值 → 长度）：
///   "3" → 3      " 3" → 3       "1e1" → 10     "0x10" → 16
///   "3.5" / "3x" / "" / 2.5 / nil / true → object length is not an integer
///   2.0 → 2（整值浮点合法，实测 C18）
inline std::int64_t obj_len(VM& vm, const Value& v, int scratch) {
  vm.ensure(scratch + 1);
  set_nil(&vm.s(scratch));
  if (vm.top() < scratch + 1) vm.top() = scratch + 1;  // __len 的结果要挂在根上
  vm::objlen(vm, scratch, &v);
  std::int64_t r = 0;
  if (!vm::to_integer_coerce(vm, &vm.s(scratch), &r, vm::kF2Ieq))
    vm.error("object length is not an integer", /*skip=*/1);
  return r;
}

/// addfield（ltablib.c:160）：取元素，**串或数字才要**（lua_isstring 含数字），
/// 其余报错。站点 #10：文案里的下标是**方言下标**（参考 C9 的 "index 2" ↔
/// 方言 "index 1"），所以这里直接打 `i`，不额外 +1。
inline void add_field(VM& vm, const Value& t, std::int64_t i, int scratch,
                      std::string& out) {
  vm::geti(vm, t, i, scratch);
  const Value v = vm.s(scratch);  // 拷一份：下面报错要 intern 消息串，栈可能重排
  if (is_string(&v)) {
    out.append(obj::gco2ts(gc_value(&v))->view());
    return;
  }
  if (is_number(&v)) {
    out.append(num_as_text(v));
    return;
  }
  vm.error("invalid value (" + std::string(vm.typename_of(v)) +
               ") at index " + std::to_string(i) + " in table for 'concat'",
           /*skip=*/1);
}

/// table.concat(t [, sep [, i [, j]]])（tconcat:169）
inline int c_concat(VM& vm, int base, int narg) {
  check_tab(vm, base, narg, 1, kTabR | kTabL);
  const Value t = arg_at(vm, base, narg, 1);
  const int scratch = base + narg;
  Scratch win(vm, scratch, 1);
  // 检查次序照抄：len → sep(2) → i(3) → j(4)。次序错了参数号就错（C19/C20）。
  std::int64_t last = obj_len(vm, t, scratch) - 1;  // 站点 #9：末下标 = #t - 1
  const std::string sep = opt_str_at(vm, base, narg, 2, "");
  const std::int64_t i = opt_int_at(vm, base, narg, 3, 0);  // 站点 #9：默认 0
  last = opt_int_at(vm, base, narg, 4, last);
  // 缓冲用 std::string：语义与 luaL_Buffer 等价（结果只有一个串），差别只在
  // 内存记账口径——那条本来就是已知不可对拍面（git:AGENTS.md §7 的 count 那行）。
  std::string out;
  // 参考写的是 `for (; i < last; i++) …` 然后 `if (i == last) addfield(i)`——
  // **判据用的是循环变量本身**。区间为空（i > last）时循环一步不走、i 还是初值，
  // 于是 `i == last` 为假，什么都不取（实测 C5/C6 返回空串）。用**原始** i 判就
  // 变成"永远不取最后一个"（实测：`__len` 给 3 而表里只有两格时，参考报
  // "invalid value (nil) at index 3"，错版安静地返回了 "0,0,"）。
  std::int64_t k = i;
  for (; k < last; k++) {
    add_field(vm, t, k, scratch, out);
    out.append(sep);
  }
  if (k == last) add_field(vm, t, k, scratch, out);  // 站点 #11：空区间不取
  emit_str(vm, base, out);
  return 1;
}

/// table.create(count [, ec])（tcreate:64，5.5 新增）。**两个参数都是容量不是
/// 下标 ⇒ 完全不平移**（站点 #21）。参考用**无符号**比较，所以负数直接算超界。
inline int c_create(VM& vm, int base, int narg) {
  const std::int64_t seq = check_int_at(vm, base, narg, 1);
  const std::int64_t rest = opt_int_at(vm, base, narg, 2, 0);
  constexpr std::uint64_t kIntMax = 0x7FFFFFFFull;  // cast_uint(INT_MAX)
  if (static_cast<std::uint64_t>(seq) > kIntMax) argerr(vm, 1, "out of range");
  if (static_cast<std::uint64_t>(rest) > kIntMax) argerr(vm, 2, "out of range");
  // 容量闸门（"table overflow"）在 Collector 里：参考把它放在 luaH_resize /
  // setnodevector，**在分配之前**，本侧同位（gc.cppm 的 check_array_size /
  // checked_hash_size）。
  // 已知内存口径差异（不影响可观测行为，官方套件最大只 create(10000)）：参考
  // 的数组部分把 tag 与值分开存、清空新切片只写 tag 字节，本侧 Value[] 每槽
  // 16B 全写，所以 create(2^31-1) 这种"申请 34GB"的量级上本侧更吃内存。
  obj::Table* t = vm.gc_.new_table(static_cast<std::uint32_t>(seq),
                                   static_cast<std::uint32_t>(rest));
  vm.ensure(base + 1);
  set_gc(&vm.s(base), reinterpret_cast<GCObject*>(t));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// table.insert(t, v) / table.insert(t, pos, v)（tinsert:74）
inline int c_insert(VM& vm, int base, int narg) {
  check_tab(vm, base, narg, 1, kTabW | kTabR | kTabL);
  const Value t = arg_at(vm, base, narg, 1);
  const int scratch = base + narg;
  Scratch win(vm, scratch, 1);
  // 站点 #2：参考的 e = #t + 1 是"首个空位下标"，方言里首个空位就是 #t。
  const std::int64_t e = obj_len(vm, t, scratch);
  std::int64_t pos;
  if (narg == 2) {
    pos = e;  // 站点 #3：追加到 t[#t]
  } else if (narg == 3) {
    pos = check_int_at(vm, base, narg, 2);
    // 站点 #4：合法区间 [0, e]（参考 [1, e]，它的 e 已经含那个 +1）
    if (!in_range(pos, 0, e)) argerr(vm, 2, "position out of bounds");
    for (std::int64_t i = e; i > pos; i--) {  // 站点 #5：形状不变，下标全体 −1
      vm::geti(vm, t, i - 1, scratch);
      vm::seti(vm, t, i, vm.s(scratch));
    }
  } else {
    // 参考按 lua_gettop 判 2/3，**显式写的 nil 也计数**（实测 A10b：
    // `insert(t,1,2,nil)` 报的是"参数个数"而不是越界）。
    vm.error("wrong number of arguments to 'insert'", /*skip=*/1);
  }
  // 参考从栈顶取值：2 参时值是第 2 个实参、3 参时是第 3 个 ⇒ 永远是最后一个
  vm::seti(vm, t, pos, arg_at(vm, base, narg, narg));
  return 0;
}

/// table.remove(t [, pos])（tremove:104）
inline int c_remove(VM& vm, int base, int narg) {
  check_tab(vm, base, narg, 1, kTabW | kTabR | kTabL);
  const Value t = arg_at(vm, base, narg, 1);
  const int scratch = base + narg;
  Scratch win(vm, scratch, 2);
  // 站点 #7：参考的 size = #t 就是末元素下标；方言末下标 = #t - 1
  const std::int64_t last = obj_len(vm, t, scratch) - 1;
  std::int64_t pos = opt_int_at(vm, base, narg, 2, last);
  // 站点 #8：只有"显式给了 pos 且不等于默认"才校验，合法区间 [0, last+1]
  if (pos != last && !in_range(pos, 0, last + 1))
    argerr(vm, 2, "position out of bounds");
  vm::geti(vm, t, pos, scratch);  // 参考先取结果，再移位（顺序可观察）
  for (; pos < last; pos++) {
    vm::geti(vm, t, pos + 1, scratch + 1);
    vm::seti(vm, t, pos, vm.s(scratch + 1));
  }
  Value nil;
  set_nil(&nil);
  vm::seti(vm, t, pos, nil);  // 循环退出时 pos == last（或那个"多一格"的合法值）
  vm.s(base) = vm.s(scratch);  // 结果落 base（参考靠调用机制把栈顶那个值搬下去）
  return 1;
}

/// table.move(a1, f, e, t [, a2])（tmove:128）
inline int c_move(VM& vm, int base, int narg) {
  // 次序照抄：f/e/t 三个 checkinteger **先于** checktab（实测 E13：
  // `move(nil, "a", 1, 1)` 报的是 #2 number expected，不是 #1 table expected）。
  const std::int64_t f = check_int_at(vm, base, narg, 2);
  const std::int64_t e = check_int_at(vm, base, narg, 3);
  const std::int64_t t = check_int_at(vm, base, narg, 4);
  const int dstarg = (narg >= 5 && !is_nil(&arg_at(vm, base, narg, 5))) ? 5 : 1;
  check_tab(vm, base, narg, 1, kTabR);
  check_tab(vm, base, narg, dstarg, kTabW);
  const Value src = arg_at(vm, base, narg, 1);
  const Value dst = arg_at(vm, base, narg, dstarg);
  const int scratch = base + narg;
  Scratch win(vm, scratch, 1);
  if (e >= f) {  // 站点 #15：三个位置参数各 −1；站点 #16/#17：判据同形
    const std::int64_t kMaxInt = std::numeric_limits<std::int64_t>::max();
    // **判据按方言坐标写**：参考里合法起点从 1 开始，方言从 0 开始；
    // 参考的"目的区间末端不越过 maxinteger"对应方言末端不越过 maxinteger−1
    // （ADR-0012：参考键 k ↔ 方言 k−1）。靠前那道 `f > 0` 在两套坐标下
    // **逐输入等价**（f_ref = f+1 ⇒ f_ref>0 ⟺ f>=0；f_d=0 时旧写法靠第二项
    // `e < MAX+f` 也是同一个结论），所以保持参考写法不动——它顺带把
    // `f=0,e=maxI`（参考侧不存在的输入）挡在 n 溢出之前。
    if (!(f > 0 || e < kMaxInt + f))
      argerr(vm, 3, "too many elements to move");
    const std::int64_t n = e - f + 1;
    // 这一道**必须按方言坐标改**：照抄参考的 `t <= MAX - n + 1` 会让
    // `move({}, 0, maxI-1, 1)` 通过检查后跑 maxI 次（sort.lua:229 期望的是
    // "destination wrap around"，2026-11-01 实测直接挂住）。
    if (!(t <= kMaxInt - n)) argerr(vm, 4, "destination wrap around");
    // 升序条件：目标在原区间右侧、或严格在左侧、或跨表且 `==` 不成立。
    // **`lua_compare(LUA_OPEQ)` 走 __eq**，而它是这一族里唯一可观察的面
    // （实测 E15：同表 0 次、异表恰好 1 次；方向本身在两表不同时看不出来）。
    const bool ascending =
        t > e || t <= f ||
        (dstarg != 1 && !vm::equalobj(vm, &src, &dst, /*raw=*/false));
    for (std::int64_t i = 0; i < n; i++) {
      const std::int64_t k = ascending ? i : n - 1 - i;
      vm::geti(vm, src, f + k, scratch);
      vm::seti(vm, dst, t + k, vm.s(scratch));
    }
  }
  vm.s(base) = dst;  // 参考 lua_pushvalue(L, tt); return 1
  return 1;
}

/// table.pack(...)（tpack:194）
inline int c_pack(VM& vm, int base, int narg) {
  // 站点 #14：元素下标全体 −1（写进 t[0..n-1]），但 **n 字段是计数，不平移**。
  obj::Table* t = vm.gc_.new_table(static_cast<std::uint32_t>(narg), 1);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(t));  // 每个 t_set 都可能 rehash
  for (std::int64_t i = narg - 1; i >= 0; i--) {
    Value k;
    set_int(&k, i);
    vm.gc_.t_set(t, k, vm.s(base + i));  // 新表无元表 ⇒ lua_seti 等价 rawset
  }
  Value nk, nv;
  set_str(vm, &nk, "n");
  set_int(&nv, narg);
  vm.gc_.t_set(t, nk, nv);
  vm.ensure(base + 1);
  set_gc(&vm.s(base), reinterpret_cast<GCObject*>(t));
  if (vm.top() < base + 1) vm.top() = base + 1;
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(t));
  return 1;
}

/// table.unpack(t [, i [, j]])（tunpack:207）
inline int c_unpack(VM& vm, int base, int narg) {
  check_tab(vm, base, narg, 1, kTabR | kTabL);
  const Value t = arg_at(vm, base, narg, 1);
  const int scratch = base + narg;
  Scratch win(vm, scratch, 1);
  const std::int64_t last = obj_len(vm, t, scratch) - 1;  // 站点 #12
  const std::int64_t i = opt_int_at(vm, base, narg, 2, 0);
  const std::int64_t e = opt_int_at(vm, base, narg, 3, last);
  if (i > e) return 0;  // 空区间：0 个值（实测 D9/D10/D13）
  const std::uint64_t n =
      static_cast<std::uint64_t>(e) - static_cast<std::uint64_t>(i);  // 个数−1
  // 参考：`n >= (unsigned)INT_MAX || !lua_checkstack(L, ++n)`。本侧的栈上限
  // kMaxStack 与参考的 MAXSTACK(1000000) 本来就差着一截（既有偏差，不是这批
  // 引入），这里只保证**报的是同一句话**。
  if (n >= static_cast<std::uint64_t>(std::numeric_limits<int>::max()) ||
      n + 1 > static_cast<std::uint64_t>(state::kMaxStack - base))
    vm.error("too many results to unpack", /*skip=*/1);
  // 结果直接落在 base..，会**盖掉表所在的槽** ⇒ 先把表锚住。参考把结果压在
  // 参数之上、表始终留在索引 1，所以它不需要这一步；本侧的等价物就是这一枚锚。
  const ScopedAnchor keep(vm.gc_, t);
  std::int64_t k = i;
  int slot = base;
  for (; k < e; k++) {  // 参考那句 "to avoid overflows"：最后一次单独取
    vm::geti(vm, t, k, slot);
    slot++;
    vm.ensure(slot + 1);
    if (vm.top() < slot + 1) vm.top() = slot + 1;
  }
  vm::geti(vm, t, e, slot);
  if (vm.top() < slot + 1) vm.top() = slot + 1;
  return static_cast<int>(slot - base + 1);  // 站点 #13：个数，不平移
}

// ---------- sort（Quicksort，ltablib.c:297-407 逐字照抄） ----------

/// auxsort/partition 的驱动。**为什么必须逐字照抄**：比较器是 Lua 函数，它被
/// 调用的次数、顺序、每次收到的两个值都是可观察行为（ADR-0012 §3；官方
/// sort.lua 与真实代码都靠这个诊断比较器）。
///
/// 栈纪律也照抄：参考用 Lua 栈当临时区（"P 在栈顶"是 partition 的前提），本侧
/// 用 base+2 之上的槽位区间，`sp` 就是参考的 `L->top`。用栈槽而不是 C++ 局部，
/// 是为了让"临时值挂在根上"这件事由 top 自动保证（git:AGENTS.md §4.3）——比较器一调用
/// 就可能推进 GC，而那时 pivot 与两个待比较值必须都是根。
struct Sorter {
  VM& vm;
  const int base;  // base+0 = 表，base+1 = 比较器（nil = 用默认 <）
  int sp;          // 下一个可用槽（参考的 L->top）

  static constexpr std::int64_t kRanLimit = 100;  // RANLIMIT

  explicit Sorter(VM& vm, int base) : vm(vm), base(base), sp(base + 2) {
    vm.ensure(base + 3);
    if (vm.top() < base + 3) vm.top() = base + 3;
  }
  void sync() {
    vm.ensure(sp + 1);
    if (vm.top() < sp + 1) vm.top() = sp + 1;
  }
  /// lua_geti(L, 1, idx) 压栈
  void push_geti(std::int64_t idx) {
    sync();
    vm::geti(vm, vm.s(base), idx, sp);
    sp++;
    sync();
  }
  /// lua_pushvalue(L, -1)
  void push_top() {
    sync();
    vm.s(sp) = vm.s(sp - 1);
    sp++;
    sync();
  }
  void pop(int n = 1) { sp -= n; }
  /// set2（ltablib.c:264）：两次 lua_seti，每次弹栈顶
  void set2(std::int64_t i, std::int64_t j) {
    vm::seti(vm, vm.s(base), i, vm.s(sp - 1));
    sp--;
    vm::seti(vm, vm.s(base), j, vm.s(sp - 1));
    sp--;
    sync();
  }
  /// sort_comp（ltablib.c:274）：sa 处的值 < sb 处的值？（比较器存在时调它）
  bool sort_comp(int sa, int sb) {
    const Value comp = vm.s(base + 1);  // 先拷：ensure 可能重排栈
    if (is_nil(&comp)) return vm::lessthan(vm, &vm.s(sa), &vm.s(sb));
    const Value a = vm.s(sa), b = vm.s(sb);
    vm.ensure(sp + 3);
    vm.s(sp) = comp;
    vm.s(sp + 1) = a;
    vm.s(sp + 2) = b;
    vm.top() = sp + 3;
    vm.call(sp, 2, 1);
    const Value r = vm.s(sp);
    vm.top() = sp;  // 参考 lua_pop(L, 1)：净消耗 0
    return !is_false(&r);  // lua_toboolean
  }
  /// choosePivot（ltablib.c:333）：在 [lo,up] 的中段（2nd–3rd 四分位）挑一个
  static std::int64_t choose_pivot(std::int64_t lo, std::int64_t up,
                                   std::uint32_t rnd) {
    const std::int64_t r4 = (up - lo) / 4;
    const auto u = [](std::int64_t x) {
      return static_cast<std::uint32_t>(static_cast<std::uint64_t>(x));
    };
    return static_cast<std::int64_t>(
               (rnd ^ u(lo) ^ u(up)) % static_cast<std::uint32_t>(r4 * 2)) +
           (lo + r4);
  }
  /// partition（ltablib.c:297）。前提：a[lo] <= P == a[up-1] <= a[up]，P 在栈顶。
  std::int64_t partition(std::int64_t lo, std::int64_t up) {
    std::int64_t i = lo;  // 先用后加
    std::int64_t j = up - 1;
    for (;;) {
      for (;;) {  // repeat ++i while a[i] < P
        i++;
        push_geti(i);
        if (!sort_comp(sp - 1, sp - 2)) break;
        if (i == up - 1)  // a[up-1] < P == a[up-1]：比较器自相矛盾
          vm.error("invalid order function for sorting", /*skip=*/1);
        pop();
      }
      for (;;) {  // repeat --j while P < a[j]
        j--;
        push_geti(j);
        if (!sort_comp(sp - 3, sp - 1)) break;
        if (j < i) vm.error("invalid order function for sorting", /*skip=*/1);
        pop();
      }
      if (j < i) {
        pop();            // 弹掉 a[j]
        set2(up - 1, i);  // 交换 pivot（a[up-1]）与 a[i]，顺带消耗掉栈顶的 P
        return i;
      }
      set2(i, j);  // 交换 a[i] 与 a[j]，P 留在栈顶
    }
  }
  /// auxsort（ltablib.c:344）
  void auxsort(std::int64_t lo, std::int64_t up, std::uint32_t rnd) {
    while (lo < up) {  // 尾递归改循环
      std::int64_t p;
      std::int64_t n;
      push_geti(lo);
      push_geti(up);
      if (sort_comp(sp - 1, sp - 2))  // a[up] < a[lo]?
        set2(lo, up);
      else
        pop(2);
      if (up - lo == 1) return;  // 只有 2 个元素，已排好
      if (up - lo < kRanLimit || rnd == 0)
        p = (lo + up) / 2;  // 小区间或没有随机源：中间元素当主元
      else
        p = choose_pivot(lo, up, rnd);
      push_geti(p);
      push_geti(lo);
      if (sort_comp(sp - 2, sp - 1)) {  // a[p] < a[lo]?
        set2(p, lo);
      } else {
        pop();
        push_geti(up);
        if (sort_comp(sp - 1, sp - 2))  // a[up] < a[p]?
          set2(p, up);
        else
          pop(2);
      }
      if (up - lo == 2) return;  // 只有 3 个元素，已排好
      push_geti(p);              // 取主元
      push_top();                // 再压一份：一份当比较用的 P，一份归位
      push_geti(up - 1);
      set2(p, up - 1);  // 主元换到 up-1
      p = partition(lo, up);
      if (p - lo < up - p) {  // 下半区更小
        auxsort(lo, p - 1, rnd);
        n = p - lo;
        lo = p + 1;
      } else {
        auxsort(p + 1, up, rnd);
        n = up - p;
        up = p - 1;
      }
      if ((up - lo) / 128 > n) rnd = randomize_pivot();  // 分区太失衡，换个随机源
    }
  }
  /// l_randomizePivot = luaL_makeseed：**参考是每进程随机的**，所以 n > 128 的
  /// 排序连参考自己都不复现（git:AGENTS.md §7 的不可对拍面）。本侧接自己的引擎
  /// （mathlib 那台，见 git:AGENTS.md §7 的随机数条目）——反正这一档两侧都不复现。
  std::uint32_t randomize_pivot() {
    return static_cast<std::uint32_t>(mathlib::rng_next(vm));
  }
};

/// table.sort(t [, comp])（sort:397）
inline int c_sort(VM& vm, int base, int narg) {
  check_tab(vm, base, narg, 1, kTabW | kTabR | kTabL);
  const Value t = arg_at(vm, base, narg, 1);
  const std::int64_t n = obj_len(vm, t, base + 2);
  if (n > 1) {  // 站点 #19：这道门在**类型检查之前**（实测 F1/F2：
                // `table.sort({1}, 3)` 与 `table.sort({}, 3)` 都不报错）
    if (n >= static_cast<std::int64_t>(0x7FFFFFFF))
      argerr(vm, 1, "array too big");
    // 参考：`if (!lua_isnoneornil(L, 2)) luaL_checktype(L, 2, LUA_TFUNCTION)`
    // ——**缺席与 nil 都跳过检查**（判据是"给没给"，不是"对不对"）。写成
    // `if (!(present && is_nil))` 会把缺席也送去检查，于是 `table.sort(t)`
    // 直接报 "function expected, got no value"（tablediff 用例 69 抓到）。
    if (narg >= 2 && !is_nil(&arg_at(vm, base, narg, 2)))
      check_type(vm, arg_at(vm, base, narg, 2), tt::TFUNCTION, 2, true);
    // 参考 lua_settop(L, 2)：把第二参规整成"存在，缺席就是 nil"（5.4 起
    // settop 会把新槽位清成 nil，实测确认）
    vm.ensure(base + 2);
    if (narg < 2) set_nil(&vm.s(base + 1));
    Sorter(vm, base).auxsort(0, n - 1, 0);  // 站点 #18：区间 [0, n-1]
  }
  return 0;
}

}  // namespace tablilib

// ============================================================
// package 库与 require（loadlib.c 逐字照抄；**dlopen 的两处登记成 HOST 口子**）
// ============================================================
//
// 用户 2026-10-30 明确"require/package 不许夹带 dlopen"，所以 searcher_C、
// searcher_Croot、package.loadlib 三处只做到"找文件"为止：
// **没找到时的错误消息与参考逐字节同形**（那才是 require 报错文案的判据面，
// 官方 attrib.lua 第 53-67 行钉的就是它），找到文件则报一条可 grep 的口子消息。
// 台账见 tools/reftable/gaps.json。
//
// 三条容易抄丢的东西，都在 loadlib.c 里：
//   1. **通篇是 C 串语义**。luaL_checkstring 拿到的指针后面还有没有字节都不管，
//      strchr/strstr/fopen/lua_pushfstring("%s")/luaS_new 全在第一个 NUL 处停。
//      所以 `package.path = "??\0?"`（官方 attrib.lua:230 就这么写）在参考里是
//      "??"，而 `require("a\0b")` 查的是 loaded["a"]。
//   2. **findloader 的前缀簿记**：进循环前先加一条 "\n\t"，每条错误消息后面再
//      加一条，循环结束时 `luaL_buffsub(&msg, 2)` 把**最后**那条撤掉。少这一步
//      消息尾部就多一个空行；多退一步就少一个换行。
//   3. `lua_isstring` 是 `ttisstring(o) || cvt2str(o)`（lapi.c:314）⇒ searcher
//      返回**数字**也算"错误消息"，会被拼进 not found 的文案里。
namespace packagelib {

// 与 tablilib/base 那两段同一对 using（helpers 住在 strlib，见那里的注释）。
using strlib::arg_str_at;
using strlib::check_str;
using strlib::emit_str;
using strlib::num_as_text;
using strlib::opt_str_at;

/// 参考的常量（luaconf.h / loadlib.c，POSIX 档）：LUA_DIRSEP="/"，
/// LUA_LSUBSEP = LUA_CSUBSEP = LUA_DIRSEP，LUA_IGMARK="-"。
inline constexpr std::string_view kDirSep = "/";
inline constexpr std::string_view kConfig = "/\n;\n?\n!\n-\n";
inline constexpr std::string_view kPathDefault =
    "/usr/local/share/lua/5.5/?.lua;/usr/local/share/lua/5.5/?/init.lua;"
    "/usr/local/lib/lua/5.5/?.lua;/usr/local/lib/lua/5.5/?/init.lua;"
    "./?.lua;./?/init.lua";
inline constexpr std::string_view kCPathDefault =
    "/usr/local/lib/lua/5.5/?.so;/usr/local/lib/lua/5.5/loadall.so;./?.so";
/// HOST 口子的消息：可 grep，且**形状**照参考的 checkload 文案
/// （"error loading module '%s' from file '%s':\n\t%s"），只有最后一截是自家的。
inline constexpr std::string_view kHostMsg =
    "dynamic libraries are not supported by this build (HOST gap)";

/// C 串截断（见上面第 1 条）。
inline std::string cstr(std::string_view s) {
  const std::size_t n = s.find('\0');
  return n == std::string_view::npos ? std::string(s)
                                     : std::string(s.substr(0, n));
}
/// lua_tostring 的判据：串与数可以（数字**强转**），其余 false。
inline bool to_str(VM& vm, const Value& v, std::string& out) {
  if (is_string(&v)) { out = cstr(vm.string_view_of(v)); return true; }
  if (is_number(&v)) { out = num_as_text(v); return true; }
  return false;
}

/// luaL_gsub / luaL_addgsub：from 的每处出现换成 to（from 为空则原样返回）。
inline std::string gsub(std::string_view s, std::string_view from,
                        std::string_view to) {
  std::string out;
  if (from.empty()) return std::string(s);
  std::size_t i = 0;
  while (i < s.size()) {
    if (i + from.size() <= s.size() && s.compare(i, from.size(), from) == 0) {
      out.append(to);
      i += from.size();
    } else {
      out.push_back(s[i++]);
    }
  }
  return out;
}

/// readable（loadlib.c:437）：fopen("r") 成功就算可读。**目录也算**（glibc 对
/// 目录的 fopen 会成功），参考同形——它随后交给 loadfilex 才失败。
inline bool readable(const std::string& fn) {
  std::FILE* f = std::fopen(fn.c_str(), "r");
  if (f == nullptr) return false;
  std::fclose(f);
  return true;
}

/// searchpath（loadlib.c:475）。返回找到的文件名；没找到时把整段
/// "no file '…'\n\tno file '…'" 写进 err。
///
/// 切分照 getnextfilename 的语义：**结尾的 ';' 不产生空条目**（"a;" 只有一个
/// 条目 "a"），中间的 ';' 才产生空条目（"a;;b" → "a"、""、"b"）。
/// 而错误消息是对**整条替换后的路径**做 addgsub(";", "'\n\tno file '")，
/// 不是逐条目拼——两者对空条目的渲染因此天然一致。
inline bool search_path(const std::string& name, const std::string& path,
                        std::string_view sep, std::string_view dirsep,
                        std::string& filename, std::string& err) {
  std::string n = name;
  if (!sep.empty() && n.find(sep[0]) != std::string::npos)
    n = gsub(n, sep, dirsep);  // "a.b" → "a/b"
  const std::string sub = gsub(path, "?", n);
  std::size_t i = 0;
  for (;;) {
    if (i >= sub.size()) break;
    const std::size_t j = sub.find(';', i);
    const std::string entry = j == std::string::npos ? sub.substr(i)
                                                     : sub.substr(i, j - i);
    if (readable(entry)) {
      filename = entry;
      return true;
    }
    if (j == std::string::npos) break;
    i = j + 1;
  }
  err = "no file '" + gsub(sub, ";", "'\n\tno file '") + "'";
  return false;
}

/// findfile（loadlib.c:518）：读 package[pname]（**必须可转串**，数字算），
/// 否则报 "'package.path' must be a string"（官方 attrib.lua:44 钉这条）。
inline bool find_file(VM& vm, const std::string& name, std::string_view pname,
                      std::string_view dirsep, std::string& filename,
                      std::string& err) {
  std::string path;
  bool ok = false;
  if (vm.package != nullptr) {
    Value key;
    set_str(vm, &key, pname);
    if (const Value* pv = vm.gc_.t_get(vm.package, key); pv != nullptr)
      ok = to_str(vm, *pv, path);
  }
  if (!ok)
    vm.error("'package." + std::string(pname) + "' must be a string",
             /*skip=*/1);
  return search_path(name, path, ".", dirsep, filename, err);
}

/// 模块名：luaL_checkstring + C 串截断（**查表用的键也是截断后的**，
/// 因为参考走 lua_getfield → luaS_new(k) → strlen）。
inline std::string mod_name(VM& vm, int base, int narg) {
  return cstr(arg_str_at(vm, base, narg, 1));
}

/// searcher_preload（loadlib.c:603）。
inline int c_searcher_preload(VM& vm, int base, int narg) {
  const std::string name = mod_name(vm, base, narg);
  Value key;
  set_str(vm, &key, name);
  const Value* p = vm.preload == nullptr ? nullptr
                                         : vm.gc_.t_get(vm.preload, key);
  if (p == nullptr || is_nil(p)) {
    emit_str(vm, base, "no field package.preload['" + name + "']");
    return 1;
  }
  const Value loader = *p;  // 先拷：下面 intern ":preload:" 是一次可失败分配
  emit_str(vm, base + 1, ":preload:");
  vm.s(base) = loader;
  return 2;
}

/// checkload 失败那半条（loadlib.c:557）。
[[noreturn]] inline void load_error(VM& vm, const std::string& name,
                                    const std::string& file,
                                    const std::string& why) {
  vm.error("error loading module '" + name + "' from file '" + file +
               "':\n\t" + why,
           /*skip=*/1);
}

/// searcher_Lua（loadlib.c:539）：findfile(path) 命中就 luaL_loadfilex(..., "bt")。
inline int c_searcher_lua(VM& vm, int base, int narg) {
  const std::string name = mod_name(vm, base, narg);
  std::string file, err;
  if (!find_file(vm, name, "path", kDirSep, file, err)) {
    emit_str(vm, base, err);
    return 1;
  }
  if (vm.load_file_fn == nullptr) load_error(vm, name, file, "no loader (HOST)");
  std::string load_err;
  const int slot = vm.load_file_fn(vm, file, load_err, nullptr);
  if (slot < 0) load_error(vm, name, file, load_err);
  // 顺序是承重的：**先把闭包写进 base（在 [0,top) 里挂上根），再 intern 文件名**。
  // 反过来做的话，intern 那次分配触发 GC 时闭包只活在 C++ 局部里（git:AGENTS.md §4.3）。
  const Value cl = vm.s(slot);
  vm.top() = slot;
  vm.ensure(base + 1);
  if (vm.top() < base + 1) vm.top() = base + 1;
  vm.s(base) = cl;
  emit_str(vm, base + 1, file);
  return 2;
}

/// searcher_C（loadlib.c:574）：找文件是真的，dlopen 不做（HOST 口子）。
inline int c_searcher_c(VM& vm, int base, int narg) {
  const std::string name = mod_name(vm, base, narg);
  std::string file, err;
  if (!find_file(vm, name, "cpath", kDirSep, file, err)) {
    emit_str(vm, base, err);
    return 1;
  }
  load_error(vm, name, file, std::string(kHostMsg));
}

/// searcher_Croot（loadlib.c:582）。**名字里没有 '.' 时返回 0 个值**（"is root"），
/// findloader 因此把这一格当"没找到、也没有错误消息"跳过。
inline int c_searcher_croot(VM& vm, int base, int narg) {
  const std::string name = mod_name(vm, base, narg);
  const std::size_t dot = name.find('.');
  if (dot == std::string::npos) return 0;
  std::string file, err;
  if (!find_file(vm, name.substr(0, dot), "cpath", kDirSep, file, err)) {
    emit_str(vm, base, err);
    return 1;
  }
  load_error(vm, name, file, std::string(kHostMsg));
}

/// findloader（loadlib.c:618）。成功时把 [loader, data] 放在 base/base+1。
inline void find_loader(VM& vm, int base, const std::string& name) {
  Value sk;
  set_str(vm, &sk, "searchers");
  const Value* sv =
      vm.package == nullptr ? nullptr : vm.gc_.t_get(vm.package, sk);
  if (sv == nullptr || tt::novariant(sv->tt) != tt::TTABLE)
    vm.error("'package.searchers' must be a table", /*skip=*/1);
  obj::Table* searchers = obj::gco2t(gc_value(sv));
  Value name_key;
  set_str(vm, &name_key, name);
  std::string msg = "\n\t";  // 参考：进循环前先加一条前缀
  for (std::int64_t i = 0;; i++) {
    Value s;
    set_nil(&s);
    {
      Value idx;
      set_int(&idx, i);  // Dialect: lua_rawgeti 的下标（参考从 1 起，本侧从 0）
      if (const Value* p = vm.gc_.t_get(searchers, idx); p != nullptr) s = *p;
    }
    if (is_nil(&s)) {  // 没有更多 searcher
      msg.erase(msg.size() - 2);  // luaL_buffsub(&msg, 2)
      vm.error("module '" + name + "' not found:" + msg, /*skip=*/1);
    }
    const int sp = vm.top();
    vm.ensure(sp + 3);
    vm.s(sp) = s;
    vm.s(sp + 1) = name_key;
    vm.top() = sp + 2;
    vm.call(sp, 1, 2);  // lua_call(L, 1, 2)：**强制**两个返回值
    const Value r1 = vm.s(sp), r2 = vm.s(sp + 1);
    vm.top() = sp;
    if (tt::novariant(r1.tt) == tt::TFUNCTION) {  // 找到 loader
      vm.ensure(base + 2);
      vm.s(base) = r1;
      vm.s(base + 1) = r2;
      vm.top() = base + 2;
      return;
    }
    if (is_string(&r1) || is_number(&r1))  // lua_isstring 含数字（见上）
      msg += (is_string(&r1) ? cstr(vm.string_view_of(r1)) : num_as_text(r1)) +
             "\n\t";
    // 否则两个返回值都丢掉（参考 lua_pop(L, 2)）
  }
}

/// require（ll_require，loadlib.c:650）。
inline int c_require(VM& vm, int base, int narg) {
  const std::string name = mod_name(vm, base, narg);  // 先拷：下面要覆写 base 槽
  vm.top() = base + 1;  // lua_settop(L, 1)：多余实参丢掉
  Value key;
  set_str(vm, &key, name);
  if (const Value* p = vm.gc_.t_get(vm.loaded, key);
      p != nullptr && !is_nil(p) && !is_false(p)) {  // lua_toboolean
    const Value v = *p;
    vm.s(base) = v;
    return 1;
  }
  find_loader(vm, base, name);
  // 参考的栈序是 [data, func, name, data] → call(2,1) → [data, result]：
  // data 在整个调用期间**留在栈上**（它是 loader 的第二个实参，也是文件名串
  // 唯一的根），所以我照抄这个布局而不是攥在 C++ 局部里（git:AGENTS.md §4.3）。
  const Value loader = vm.s(base), data = vm.s(base + 1);
  const int sp = vm.top();
  vm.ensure(sp + 4);
  vm.s(sp) = data;
  vm.s(sp + 1) = loader;
  vm.s(sp + 2) = key;
  vm.s(sp + 3) = data;
  vm.top() = sp + 4;
  vm.call(sp + 1, 2, 1);
  Value result = vm.s(sp + 1);
  if (!is_nil(&result)) vm.gc_.t_set(vm.loaded, key, result);  // LOADED[name]
  {
    // 参考是 `if (lua_getfield(L, 2, name) == LUA_TNIL)`：**读回来的那个值**
    // 才是最终结果（loader 自己往 loaded 里塞东西、然后返回 nil 的形状，
    // 参考交回的是塞进去的值，不是 nil）。实测
    //   package.preload.pp6 = function() package.loaded.pp6 = "setinit" end
    //   require "pp6"  ⇒  "setinit"
    const Value* q = vm.gc_.t_get(vm.loaded, key);
    if (q == nullptr || is_nil(q)) {  // loader 没留下值 ⇒ 用 true 当结果
      set_bool(&result, true);
      vm.gc_.t_set(vm.loaded, key, result);
    } else {
      result = *q;
    }
  }
  vm.ensure(base + 2);
  vm.s(base) = result;
  vm.s(base + 1) = data;
  vm.top() = base + 2;
  return 2;  // 参考返回 (module, loader data)
}

/// package.searchpath（ll_searchpath，loadlib.c:504）：找到返回文件名，
/// 没找到返回 (nil, 消息)。
inline int c_searchpath(VM& vm, int base, int narg) {
  // **实参检查顺序是 4 → 3 → 2 → 1**。参考把四个取值写在同一次调用里：
  //   searchpath(L, luaL_checkstring(L,1), luaL_checkstring(L,2),
  //              luaL_optstring(L,3,"."), luaL_optstring(L,4,LUA_DIRSEP))
  // C++ **不规定**实参求值顺序，参考那套构建实测从右往左（实测：
  // `package.searchpath()` 报 #2 而不是 #1；`("a","b",{},{})` 报 #4）。
  // 顺序未定义的东西本来不该抄，但"与参考逐字节一致"是验收标准，
  // 而官方语料会钉住它——所以这里照抄**观测到的**顺序，并写明它是编译器产物。
  const std::string rep = opt_str_at(vm, base, narg, 4, kDirSep);
  const std::string sep = opt_str_at(vm, base, narg, 3, ".");
  const std::string path = cstr(arg_str_at(vm, base, narg, 2));
  const std::string name = cstr(arg_str_at(vm, base, narg, 1));
  std::string file, err;
  if (search_path(name, path, sep, rep, file, err)) {
    emit_str(vm, base, file);
    return 1;
  }
  set_nil(&vm.s(base));
  emit_str(vm, base + 1, err);
  return 2;
}

/// package.loadlib（ll_loadlib，loadlib.c:575）：**HOST 口子**。参考失败时返回
/// (fail, 消息, "open")，本侧保持同样的**形状**（三个值、第三个是 "open"），
/// 只有消息是自家的——这样 `local f, e, m = package.loadlib(...)` 的调用方
/// 至少还能按形状判。
inline int c_loadlib(VM& vm, int base, int narg) {
  arg_str_at(vm, base, narg, 1);  // 两个实参都要先查（参考先 checkstring）
  arg_str_at(vm, base, narg, 2);
  vm.ensure(base + 3);
  vm.top() = base + 1;
  set_nil(&vm.s(base));
  emit_str(vm, base + 1, kHostMsg);
  emit_str(vm, base + 2, "open");
  return 3;
}

/// registry 里有没有 `LUA_NOENV`（参考 `-E` 的实现位：loadlib.c 的 `getenv`
/// 先看这个标记，非零就**完全不查环境**，直接给默认路径）。
/// 注意范围：参考只有 loadlib 的取路径这一处看它，`os.getenv` **不受影响**
/// （`-E` 之后 `os.getenv("LUA_PATH")` 仍返回真值）。所以这里也只拦这一处。
inline bool noenv(VM& vm) {
  if (vm.registry == nullptr) return false;
  Value k;
  set_str(vm, &k, "LUA_NOENV");
  const Value* v = vm.gc_.t_get(vm.registry, k);
  return v != nullptr && !(is_false(v) || is_nil(v));
}

/// setpath（loadlib.c:274）：环境变量 LUA_PATH_5_5 → LUA_PATH → 默认值，
/// 其中 ";;" 处换成默认路径。**POSIX 下 setprogdir 是空操作**（'!' 不替换）。
/// `-E` 的 `LUA_NOENV` 在 M7 之前"两个驱动都不设，因此不实现"；CLI 的运行模式
/// 要支持 `-E`，所以这一条现在实现了（官方 main.lua:180 那格钉它）。
inline void set_path(VM& vm, obj::Table* pkg, std::string_view field,
                     std::string_view envname, std::string_view dft) {
  const std::string ver = std::string(envname) + "_5_5";  // LUA_VERSUFFIX
  const char* e = nullptr;
  if (!noenv(vm)) {  // ← 参考：lua_getfield(REGISTRY, LUA_NOENV) 非零则不查环境
    e = std::getenv(ver.c_str());
    if (e == nullptr) e = std::getenv(std::string(envname).c_str());
  }
  std::string val;
  if (e == nullptr) {
    val = std::string(dft);
  } else {
    const std::string path(e);
    const std::size_t mark = path.find(";;");
    if (mark == std::string::npos) {
      val = path;
    } else {
      if (mark > 0) {
        val.assign(path, 0, mark);
        val += ';';
      }
      val.append(dft);
      if (mark + 2 < path.size()) {
        val += ';';
        val.append(path, mark + 2, std::string::npos);
      }
    }
  }
  Value v;
  set_str(vm, &v, val);
  set_const(vm, pkg, field, v);
}

}  // namespace packagelib

/// luaopen_package（loadlib.c:722）。**字段顺序照参考**：luaL_newlib(pk_funcs)
/// 先写 loadlib/searchpath，再写五个 NULL 占位（占位被填成 **false**，见
/// lauxlib.c 的 setfuncs），随后 createsearcherstable/setpath/config/loaded/
/// preload 逐个覆盖。顺序进版本库的理由：它决定 package 与 loaded 的哈希插入
/// 历史，而 pairs 顺序在 ADR-0009 里是可观测面。

// registry 的 luaL_getsubtable（lauxlib.c:1016）：取 registry[key]，不是表
/// 就建一张新的塞回去。**registry 是唯一入口**：`debug.getregistry()` 交回的
/// 就是这张表，所以 package.loaded/preload 必须从这里取，另建一张就会
/// 出现"package.loaded.x = v 喂不进 require 的缓存"那种错（波 1-B 实测过）。
inline obj::Table* registry_sub(VM& vm, std::string_view key,
                                bool* created = nullptr) {
  if (vm.registry == nullptr) {
    obj::Table* r = vm.gc_.new_table(0, 4);
    vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(r));
    vm.registry = r;  // **先挂根再解锚**：下面每次 intern 都可能触发 GC
    vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(r));
  }
  Value k;
  set_str(vm, &k, key);  // 到 registry 已挂根之间没有第二次可失败分配
  if (const Value* v = vm.gc_.t_get(vm.registry, k);
      v != nullptr && is_table(v)) {
    if (created != nullptr) *created = false;
    return obj::gco2t(gc_value(v));
  }
  if (created != nullptr) *created = true;
  obj::Table* t = vm.gc_.new_table(0, 1);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(t));
  Value vv;
  set_gc(&vv, reinterpret_cast<GCObject*>(t));
  vm.gc_.t_set(vm.registry, k, vv);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(t));
  return t;
}

inline void open_package(VM& vm) {
  using namespace packagelib;
  // luaopen_package 的**第一行**就是 luaL_getsubtable(L, LUA_REGISTRYINDEX,
  // CLIBS)：本侧没有 dlopen，那张表永远是空的，但参考也是空的 ⇒
  // `type(debug.getregistry()._CLIBS) == "table"` 这一格照样进 basediff。
  registry_sub(vm, "_CLIBS");
  obj::Table* pkg = vm.gc_.new_table(0, 8);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(pkg));
  set_field(vm, pkg, "loadlib", &c_loadlib);
  set_field(vm, pkg, "searchpath", &c_searchpath);
  for (std::string_view n : {"preload", "cpath", "path", "searchers", "loaded"}) {
    Value f;
    set_bool(&f, false);
    set_const(vm, pkg, n, f);
  }
  // createsearcherstable（loadlib.c:703）：四个 searcher。参考把 package 表塞进
  // 每个 searcher 的上值；本侧 CFn 没有上值，改挂 vm.package/vm.preload（两者
  // 都在 roots 里 mark，见 lua.state）。
  obj::Table* se = vm.gc_.new_table(4, 0);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(se));
  {
    const CFn fns[] = {&c_searcher_preload, &c_searcher_lua, &c_searcher_c,
                       &c_searcher_croot};
    for (std::size_t i = 0; i < std::size(fns); i++) {
      Value k, v;
      set_int(&k, static_cast<std::int64_t>(i));  // Dialect: rawseti 从 0 起
      state::set_cfunction(&v, fns[i]);
      vm.gc_.t_set(se, k, v);
    }
  }
  {
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(se));
    set_const(vm, pkg, "searchers", v);
  }
  set_path(vm, pkg, "path", "LUA_PATH", kPathDefault);
  set_path(vm, pkg, "cpath", "LUA_CPATH", kCPathDefault);
  {
    Value v;
    set_str(vm, &v, kConfig);
    set_const(vm, pkg, "config", v);
  }
  // loaded/preload 都从 registry 取（参考的两个 getsubtable）。
  // **loaded 沿用 vm::setup 已经建好的那一张**：它比 package 更早（要当装配期
  // 的根），这里把它挂进 registry._LOADED，而不是反过来新建。
  {
    Value k, v;
    set_str(vm, &k, "_LOADED");
    set_gc(&v, reinterpret_cast<GCObject*>(vm.loaded));
    vm.gc_.t_set(vm.registry, k, v);
    set_const(vm, pkg, "loaded", v);  // package.loaded **就是**那张表（不是副本）
  }
  obj::Table* pre = registry_sub(vm, "_PRELOAD");
  {
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(pre));
    set_const(vm, pkg, "preload", v);
  }
  // 全局 package + loaded["package"] + require（参考 luaL_setfuncs(ll_funcs, 1)
  // 把 require 装进**全局表**，上值是 package）
  Value gk, gv;
  vm.set_str(&gk, "package");
  set_gc(&gv, reinterpret_cast<GCObject*>(pkg));
  vm.gc_.t_set(vm.globals, gk, gv);
  vm.gc_.t_set(vm.loaded, gk, gv);
  {
    Value rk, rv;
    vm.set_str(&rk, "require");
    state::set_cfunction(&rv, &c_require);
    vm.gc_.t_set(vm.globals, rk, rv);
  }
  vm.preload = pre;
  vm.package = pkg;
  // pre **不需要解锚**：它由 registry_sub 建好时就解了，此后靠
  // registry（根）活着。这里再解一次会把锚表搞乱。
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(se));
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(pkg));
}

using strlib::arg_str_at;  // 与 tablilib 那一段同一对 using（模块内跨 namespace）
using strlib::check_str;

// ---------- tonumber（luaB_tonumber，lbaselib.c:83） ----------

/// b_str2int（lbaselib.c:64）：带进位**回绕**的手写解析器。
/// 三条实测出来的可观察面（都不是"合理实现"会自然给的东西）：
///   * **回绕不报错**：`tonumber("99999999999999999999", 10)` = 7766279631452241919、
///     `tonumber("9223372036854775808", 10)` = -9223372036854775808、
///     `tonumber("-9223372036854775809", 10)` = 9223372036854775807
///     （参考是 `lua_Unsigned n; n = n*base + digit;` 然后 `0u - n`）。
///   * **空格只在两端**：`" 10 "` 合法、`" - 10 "` 失败（strspn 在中间那个空格处停）。
///   * **显式 base 不认 0x 前缀**：`tonumber("0x10", 16)` 是 **nil**，
///     而 `tonumber("0x10")`（标准档，走 l_str2d）是 16。
/// 返回"是否整串吃完"：参考是返回尾指针、调用方比 `== s + l`，等价。
inline bool b_str2int(const std::string& str, unsigned base, std::int64_t* pn) {
  static constexpr std::string_view kSpaces = " \f\n\r\t\v";  // SPACECHARS
  const std::size_t n = str.size();
  const auto at = [&](std::size_t k) { return k < n ? str[k] : '\0'; };
  std::size_t i = 0;
  const auto isspace_ = [&](char c) { return c != '\0' && kSpaces.find(c) != std::string_view::npos; };
  const auto isalnum_ = [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  while (isspace_(at(i))) i++;  // strspn(s, SPACECHARS)
  bool neg = false;
  if (at(i) == '-') { i++; neg = true; } else if (at(i) == '+') i++;
  if (!isalnum_(at(i))) return false;  // 一个数字都没有
  std::uint64_t v = 0;
  for (;;) {
    const char c = at(i);
    if (!isalnum_(c)) break;
    const unsigned digit = (c >= '0' && c <= '9')
                               ? static_cast<unsigned>(c - '0')
                               : static_cast<unsigned>((c >= 'a' ? c - 32 : c) - 'A') + 10u;
    if (digit >= base) return false;  // 非法数字
    v = v * base + digit;             // **刻意回绕**，与参考同
    i++;
  }
  while (isspace_(at(i))) i++;
  if (i != n) return false;  // 参考：调用方比 b_str2int(...) == s + l
  *pn = neg ? static_cast<std::int64_t>(0ULL - v) : static_cast<std::int64_t>(v);
  return true;
}

/// tonumber(v [, base])（luaB_tonumber）。
/// **失败返回 nil，不是返回 0 个值**（参考尾部是 `luaL_pushfail(L); return 1;`）——
/// 实测 `select('#', tonumber(nil)) == 1`，写成 return 0 会改变 `f(g())` 的展开。
/// 两档的检查顺序照抄：带 base 时是 **checkinteger(2) → checktype(1,STRING) →
/// 范围检查**，所以 `tonumber(1, 2)` 报的是"string expected, got number"
/// （数字**不**当串用），而 `tonumber("x", "y")` 报的是 #2 的类型。
inline int c_tonumber(VM& vm, int base, int narg) {
  if (narg < 2 || is_nil(&arg_at(vm, base, narg, 2))) {  // lua_isnoneornil(L, 2)
    const Value& v = arg_at(vm, base, narg, 1);
    if (is_number(&v)) {  // 已是数字：lua_settop(L, 1) ⇒ 原样返回
      vm.s(base) = v;
      return 1;
    }
    if (is_string(&v)) {
      // lua_stringtonumber：**判据是整串吃完**（`== l + 1`），与 vm::str_to_num
      // 同一条理由（"3\0" 不是数字，实测）。
      const obj::TString* ts = obj::gco2ts(gc_value(&v));
      const char* const s = ts->data();
      const char* const end = s + ts->len();
      std::int64_t i = 0;
      double d = 0;
      if (const char* e = num::l_str2int(s, &i); e != nullptr && e == end) {
        set_int(&vm.s(base), i);
        return 1;
      }
      if (const char* e = num::l_str2d(s, &d); e != nullptr && e == end) {
        set_flt(&vm.s(base), d);
        return 1;
      }
    }
    // lua_tolstring 对非串非数返回 NULL ⇒ 什么都不做；然后 checkany：
    // **只有"压根没给实参"才报 value expected**，给了 nil 是正常失败。
    if (narg < 1) err_expected(vm, 1);
  } else {
    const std::int64_t b = check_int_at(vm, base, narg, 2);
    check_str(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);  // 数字不当串用
    if (!(2 <= b && b <= 36)) argerr(vm, 2, "base out of range");
    std::int64_t n = 0;
    if (b_str2int(arg_str_at(vm, base, narg, 1), static_cast<unsigned>(b), &n)) {
      set_int(&vm.s(base), n);
      return 1;
    }
  }
  set_nil(&vm.s(base));  // luaL_pushfail
  return 1;
}

// ---------- warn（luaB_warn，lbaselib.c:46） ----------

/// warn(...)：**先把全部实参查完，再合成**。参考的注释写着理由——
/// 边查边发的话，中途一个类型错误会留下**半条警告**（没有收尾换行，
/// 后续输出会被粘上去）。
/// 本函数只负责按序发 `lua_warning`；前缀、换行、`@on`/`@off` 控制消息
/// 全在宿主侧的状态机里（lauxlib.c 的 warnfon/warnfcont/checkcontrol）。
/// **5.5 没有 `__warn` 这个东西**（实测 grep 参考 src 与官方 34 个测试文件都是
/// 零命中）——官方测试里的 `_WARN`/`warn("@store")` 是 ltests.c 测试版解释器的
/// 宿主行为，属 ASSET 口子（git:docs/长程计划-M6收尾与M8.md §1）。
inline int c_warn(VM& vm, int base, int narg) {
  // **用 arg_str_at（= luaL_checklstring），不是 check_str（= checktype STRING）**：
  // 参考这里是 checkstring ⇒ **数字可以**（`warn(1)` 不报错，实测），
  // 而 nil/布尔/表报 "string expected, got X"。第一版抄成了 check_str，
  // basediff 三格当场翻脸（w-num-ok / w-mixed-ok / w-extra）。
  std::vector<std::string> parts;
  parts.reserve(static_cast<std::size_t>(narg > 0 ? narg : 1));
  for (int i = 1; i <= narg; i++) parts.push_back(arg_str_at(vm, base, narg, i));
  if (narg < 1)  // 零实参：luaL_checkstring(L, 1) ⇒ "string expected, got no value"
    arg_str_at(vm, base, narg, 1);
  for (int i = 0; i + 1 < static_cast<int>(parts.size()); i++)
    if (vm.warn_fn != nullptr) vm.warn_fn(vm, parts[static_cast<std::size_t>(i)], true);
  if (!parts.empty() && vm.warn_fn != nullptr)
    vm.warn_fn(vm, parts.back(), false);  // 收尾那一段（宿主据此补换行）
  return 0;
}

// ============================================================
// load / loadfile / dofile（M6 波 3）
//
// 参考 lbaselib.c:343-425（getMode / load_aux / generic_reader / luaB_load /
// luaB_loadfile / luaB_dofile）。这一族的坑几乎全是"5.5 改了 API 语义"型的，
// 逐条实测过（下面每条都注了实测来源），别照 5.4 的记忆抄：
//   * **`lua_isstring` 在 5.5 把数字也算串**（lapi.c:314 `ttisstring(o) ||
//     cvt2str(o)`）⇒ reader 返回 42 **不报错**，内容拼成 "4242…"；实测
//     `load(function() return 42 end)` 会无限喂输入进去（不返回、不报错）。
//   * reader 返回**空串等于 EOF**：luaZ_fill 判的是 `buff == NULL || size == 0`。
//   * reader 自己报错（包括在里面 `coroutine.yield`）**不是抛出**：lua_load 把
//     解析整个放在保护里，于是它变成 load 的失败消息——实测
//     `load(function() error({code=1}) end)` 得 (nil, 那个表)，
//     `load(function() coroutine.yield() end)` 得
//     (nil, "attempt to yield across a C-call boundary")。
//   * `load` 失败返回的是 **nil** 不是 false（5.5 的 luaL_pushfail 在未定义
//     LUA_FAILISFALSE 时就是 pushnil，lauxlib.h:171-175）。
//   * env 实参**按在场判、不按非 nil 判**（`!lua_isnone(L, 3)`）：
//     `loadfile(f,'t',nil)` 把 _ENV 设成 nil，官方 files.lua:617 断言 `f() == nil`。
// 这三个函数要写 chunk 的 _ENV 上值，用的是 debug 段的 aux_upvalue，所以**定义
// 在本文件末尾**，open_base 那边只留前置声明。
// ============================================================

inline int c_load(VM& vm, int base, int narg);
inline int c_loadfile(VM& vm, int base, int narg);
inline int c_dofile(VM& vm, int base, int narg);

// ============================================================
// utf8 库（lutf8lib.c 的标量移植；M6 波 5）
//
// **标量版是刻意的**（git:AGENTS.md 的"M6 开工前的定位" + 债-5）：SIMD（simdutf）属 M7
// 的性能项，不是正确性项。换实现时这一段的判据（utf8diff）不许动。
//
// 方言位置（DIALECT §2 的 utf8 行）：**所有位置 0-based**，映射规则与 strdiff
// 同一条——正数 p → p-1，**0 与负数不变**（参考的 -k 是"倒数第 k 字节"，本侧同义）。
// 区间**保持闭**（与 sub/byte 同族；find 的半开区间是刻意例外，不扩散到 utf8）。
// 于是 utf8.offset 返回的 (起, 止) 仍是闭区间，只是两端各减一；codes 让出的字节
// 位置、len 失败时让出的位置同理各减一。
// ============================================================
namespace utf8lib {

// emit/取参那族工具住在 strlib（根纪律，见文件头），这里只借名字。
using strlib::arg_str_at;
using strlib::emit_str;
using strlib::str_arg_value_at;
using strlib::str_at;

inline constexpr std::uint32_t kMaxUnicode = 0x0010FFFFu;
inline constexpr std::uint32_t kMaxUtf = 0x7FFFFFFFu;
inline constexpr std::string_view kInvalid = "invalid UTF-8 code";

/// UTF8PATT = "[\0-\x7F\xC2-\xFD][\x80-\xBF]*"。**逐字节 push** 而不是写一个字面量：
/// 里面既有真 NUL，又有六个十六进制转义（C++ 的 \x 会一路吃到下一个非十六进制字符）。
inline std::string char_pattern() {
  std::string p;
  p.push_back('[');
  p.push_back('\0');
  p.append("-\x7F");
  p.append("\xC2-\xFD][");
  p.append("\x80-\xBF");
  p.append("]*");
  return p;
}

inline bool is_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

/// u_posrelat 的方言版（参考 lutf8lib.c:38）。参考返回**1-based 位置**再统一
/// 减一；本侧直接给 0-based 索引。越界的负数返回 -1，让调用点的界检查去报错
/// （参考是返回 0 让 `1 <= posi` 失败，同一件事）。
inline std::int64_t posrelat(std::int64_t pos, std::size_t len) {
  if (pos >= 0) return pos;
  if (static_cast<std::uint64_t>(-(pos + 1)) >= len) return -1;  // 0-pos > len
  return static_cast<std::int64_t>(len) + pos;
}

/// utf8_decode（lutf8lib.c:52）：返回下一字节的地址，非法序列返回 nullptr。
/// limits[] 存"该长度序列的最小值"以拒**过长编码**；首项 ~0 让"非 ASCII 且无
/// 续字节"（count==0）直接失败。strict（= 参考的 !lax）额外拒 >MAXUNICODE 与代理对。
inline const char* decode(const char* s, std::uint32_t* val, bool strict) {
  static constexpr std::uint32_t limits[] = {
      ~std::uint32_t{0}, 0x80u, 0x800u, 0x10000u, 0x200000u, 0x4000000u};
  const unsigned char c0 = *reinterpret_cast<const unsigned char*>(s);
  std::uint32_t res = 0;
  unsigned c = c0;
  int count = 0;
  if (c < 0x80)
    res = c;
  else if (c >= 0xFE)
    return nullptr;  // 需要六个以上续字节
  else {
    for (; c & 0x40; c <<= 1) {
      const unsigned cc = static_cast<unsigned char>(s[++count]);
      if (!is_cont(static_cast<unsigned char>(cc))) return nullptr;
      res = (res << 6) | (cc & 0x3F);
    }
    res |= static_cast<std::uint32_t>(c & 0x7F) << (count * 5);
    if (res > kMaxUtf || res < limits[count]) return nullptr;
  }
  if (strict && (res > kMaxUnicode || (0xD800u <= res && res <= 0xDFFFu)))
    return nullptr;
  if (val != nullptr) *val = res;
  return s + 1 + count;
}

/// utf8.char(n1, n2, ...)：每个实参 ≤ MAXUTF（**不是** MAXUNICODE ⇒ 代理对与
/// 0x110000 都合法，实测 `utf8.char(0xD800)` 与 `utf8.char(0x110000)` 都不报错），
/// 编码用参考的 `lua_pushfstring("%U")` 那套（最多 6 字节）。
inline void push_code(std::string& out, std::uint32_t code) {
  if (code < 0x80) {  // ASCII?
    out.push_back(static_cast<char>(code));
    return;
  }
  // **逐字照抄 luaO_utf8esc（lobject.c）**：`mfb` 每轮右移一位，退出条件是
  // "剩下的位塞得进首字节"。上一版写成 `while (v > 0x3F)`（阈值不随轮次收缩）
  // 且首字节用 `0xFF >> (8-n)`（那是**低位**掩码，要的是高位掩码），两处都错：
  // 实测 `utf8.char(0x80)` 造出 "\x03\x80" 而不是 "\xC2\x80"。
  std::string cont;  // 续字节，从最低 6 位往上进（输出时要倒过来）
  std::uint32_t x = code;
  std::uint32_t mfb = 0x3f;  // 首字节还能装下的最大值
  do {
    cont.push_back(static_cast<char>(0x80 | (x & 0x3f)));
    x >>= 6;
    mfb >>= 1;
  } while (x > mfb);
  out.push_back(static_cast<char>((~mfb << 1) | x));  // 首字节
  for (std::size_t i = cont.size(); i-- > 0;) out.push_back(cont[i]);
}

inline int c_char(VM& vm, int base, int narg) {
  std::string out;
  for (int i = 1; i <= narg; i++) {
    const std::int64_t code = check_int_at(vm, base, narg, i);
    if (static_cast<std::uint64_t>(code) > kMaxUtf)
      argerr(vm, i, "value out of range");
    push_code(out, static_cast<std::uint32_t>(code));
  }
  emit_str(vm, base, out);
  return 1;
}

/// utf8.len(s [,i [,j [,lax]]]) → 字符数，或 (nil, 出错位置)。
inline int c_len(VM& vm, int base, int narg) {
  const std::string s = arg_str_at(vm, base, narg, 1);
  const std::size_t len = s.size();
  const std::int64_t i0 = posrelat(opt_int_at(vm, base, narg, 2, 0), len);
  const std::int64_t j0 = posrelat(opt_int_at(vm, base, narg, 3, -1), len);
  const bool lax = narg >= 4 && !is_nil(&vm.s(base + 3)) && !is_false(&vm.s(base + 3));
  if (!(i0 >= 0 && i0 <= static_cast<std::int64_t>(len)))
    argerr(vm, 2, "initial position out of bounds");
  if (!(j0 < static_cast<std::int64_t>(len)))
    argerr(vm, 3, "final position out of bounds");
  std::int64_t pos = i0;
  std::int64_t n = 0;
  while (pos <= j0) {
    std::uint32_t ignored = 0;
    const char* next = decode(s.data() + pos, &ignored, !lax);
    if (next == nullptr) {
      // 失败：(nil, 位置)。位置是**方言 0-based**（参考交回 posi+1，实测 1）
      vm.ensure(base + 2);
      if (vm.top() < base + 2) vm.top() = base + 2;
      set_nil(&vm.s(base));
      set_int(&vm.s(base + 1), pos);
      return 2;
    }
    pos = next - s.data();
    n++;
  }
  vm.ensure(base);
  if (vm.top() < base + 1) vm.top() = base + 1;
  set_int(&vm.s(base), n);
  return 1;
}

/// utf8.codepoint(s [,i [,j [,lax]]]) → 区间内每个字符的码位（**闭区间**）。
inline int c_codepoint(VM& vm, int base, int narg) {
  const std::string s = arg_str_at(vm, base, narg, 1);
  const std::size_t len = s.size();
  const std::int64_t i0 = posrelat(opt_int_at(vm, base, narg, 2, 0), len);
  // j 的默认是**换算后的 i**（参考 `luaL_optinteger(L, 3, posi)`），不是 -1
  const std::int64_t j0 =
      narg >= 3 ? posrelat(check_int_at(vm, base, narg, 3), len) : i0;
  const bool lax = narg >= 4 && !is_nil(&vm.s(base + 3)) && !is_false(&vm.s(base + 3));
  if (!(i0 >= 0)) argerr(vm, 2, "out of bounds");
  if (!(j0 < static_cast<std::int64_t>(len))) argerr(vm, 3, "out of bounds");
  if (i0 > j0) return 0;  // 空区间：**零个值**（不是 nil）
  if (j0 - i0 >= 2147483647) vm.error("string slice too long", 1);
  std::vector<std::int64_t> codes;
  const char* p = s.data() + i0;
  // j0 是 0-based **闭**区间右端 ⇒ 开区间右端要 +1。参考写 `se = s + pose`
  // 是因为它的 pose 还是 1-based（`for (s += posi - 1; s < se;)`）——照抄那个
  // 表达式会**吞掉最后一个字符**（实测 utf8.codepoint("ab", 0, 1) 只回一个码位）。
  const char* const se = s.data() + j0 + 1;
  while (p < se) {
    std::uint32_t code = 0;
    const char* next = decode(p, &code, !lax);
    if (next == nullptr) vm.error(std::string(kInvalid), 1);
    codes.push_back(static_cast<std::int64_t>(code));
    p = next;
  }
  vm.ensure(base + static_cast<int>(codes.size()));
  for (std::size_t i = 0; i < codes.size(); i++) set_int(&vm.s(base + static_cast<int>(i)), codes[i]);
  if (vm.top() < base + static_cast<int>(codes.size()))
    vm.top() = base + static_cast<int>(codes.size());
  return static_cast<int>(codes.size());
}

/// utf8.offset(s, n [,i]) → (起, 止) 两个**闭区间**位置（方言 0-based），
/// 找不到返回 nil。n==0 是"找 i 所在字符的起点"。
/// 与参考 byteoffset **逐行同构**：n 的计数直接跟着走。第一版想改用"是否走到
/// 边界"反推"没找到"，实测 `offset(S, -9)` 就判错（参考交回 fail）。
inline int c_offset(VM& vm, int base, int narg) {
  const std::string s = arg_str_at(vm, base, narg, 1);
  const std::size_t len = s.size();
  std::int64_t n = check_int_at(vm, base, narg, 2);
  const std::int64_t dflt = (n >= 0) ? 0 : static_cast<std::int64_t>(len);
  std::int64_t pos = posrelat(opt_int_at(vm, base, narg, 3, dflt), len);
  if (!(pos >= 0 && pos <= static_cast<std::int64_t>(len)))
    argerr(vm, 3, "position out of bounds");
  const char* const d = s.data();
  if (n == 0) {
    while (pos > 0 && is_cont(static_cast<unsigned char>(d[pos]))) pos--;
  } else if (is_cont(static_cast<unsigned char>(d[pos]))) {
    vm.error("initial position is a continuation byte", 1);
  } else if (n < 0) {
    while (n < 0 && pos > 0) {
      do { pos--; } while (pos > 0 && is_cont(static_cast<unsigned char>(d[pos])));
      n++;
    }
  } else {
    n--;  // 第一个字符不移动
    while (n > 0 && pos < static_cast<std::int64_t>(len)) {
      do { pos++; } while (is_cont(static_cast<unsigned char>(d[pos])));
      n--;
    }
  }
  if (n != 0) {  // 没找到第 n 个字符
    set_nil(&vm.s(base));
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  // 返回 (起, 止)：参考是 posi+1 两次（1-based 闭区间），方言各减一 ⇒ posi 与
  // "最后一个续字节的位置"。单字节字符两者相同。
  std::int64_t last = pos;
  if ((static_cast<unsigned char>(d[last]) & 0x80) != 0) {
    if (is_cont(static_cast<unsigned char>(d[last])))
      vm.error("initial position is a continuation byte", 1);
    while (last + 1 <= static_cast<std::int64_t>(len) &&
           is_cont(static_cast<unsigned char>(d[last + 1])))
      last++;
  }
  vm.ensure(base + 2);
  if (vm.top() < base + 2) vm.top() = base + 2;
  set_int(&vm.s(base), pos);
  set_int(&vm.s(base + 1), last);
  return 2;
}

/// utf8.codes 的迭代器（参考 iter_aux + iter_auxstrict/iter_auxlax）。
/// **状态是第一个实参（串）、游标是第二个实参（控制变量）**，与参考一致——官方
/// utf8.lua:140 就是手工调它：`local f = utf8.codes("") assert(f("", 2) == nil)`。
/// 游标的方言换算值得说一句：参考让出的是"本字符的 1-based 起点"，下一轮把它
/// **当 0-based 下标**用（靠 `while iscontp` 跳过剩下的续字节）。于是
/// 参考的"让出值"与"下轮读的下标"是同一个数；本侧让出的是 0-based 起点，
/// 直接当下标用会**停在原地无限循环**，必须 +1 再走。换算写成
/// `下标 = 控制变量 + 1`，初值就是 −1（= 参考的 0 减一，与"位置一律 −1"自洽）。
template <bool strict>
inline int c_codes_aux(VM& vm, int base, int narg) {
  const std::string_view s = strlib::str_at(vm, base, narg, 1);
  const std::size_t len = s.size();
  // 参考 `lua_tointeger(L, 2)`：不是整数就当 0（**不报错**，数字串会转），再转
  // unsigned 让负数变成"大于任何长度"的大数（参考那句注释 "also handles
  // original 'n' being negative"）。用 unsigned 加一，避开 maxinteger 的有符号溢出。
  std::int64_t ctl = 0;
  if (narg >= 2)
    lua::vm::to_integer_coerce(vm, &vm.s(base + 1), &ctl, lua::vm::kF2Ieq);
  std::uint64_t i = static_cast<std::uint64_t>(ctl) + 1;
  if (i < len) {
    while (is_cont(static_cast<unsigned char>(s[static_cast<std::size_t>(i)]))) i++;
  }
  if (i >= len) return 0;  // 没有更多码位（也接住了"控制变量是负数"）
  std::uint32_t code = 0;
  const char* next = decode(s.data() + i, &code, strict);
  if (next == nullptr || is_cont(static_cast<unsigned char>(*next)))
    vm.error(std::string(kInvalid), 1);
  vm.ensure(base + 2);
  if (vm.top() < base + 2) vm.top() = base + 2;
  set_int(&vm.s(base), static_cast<std::int64_t>(i));  // 本字符的 0-based 起点
  set_int(&vm.s(base + 1), static_cast<std::int64_t>(code));
  return 2;
}

/// utf8.codes(s [,lax])（iter_codes）：返回 <迭代器, 串, 初值 −1>。
inline int c_codes(VM& vm, int base, int narg) {
  const Value s = str_arg_value_at(vm, base, narg, 1);
  const bool lax =
      narg >= 2 && !is_nil(&vm.s(base + 1)) && !is_false(&vm.s(base + 1));
  const std::string_view sv = obj::gco2ts(gc_value(&s))->view();
  // 参考 iter_codes：先 checkstring(1) 再查首字节，且那是**参数错**（带 #1）。
  // 顺序要紧：`utf8.codes(3, 5)` 要先过 checkstring 把数字转成串。
  if (!sv.empty() && is_cont(static_cast<unsigned char>(sv[0])))
    argerr(vm, 1, std::string(kInvalid));
  vm.ensure(base + 3);
  if (vm.top() < base + 3) vm.top() = base + 3;
  // 与参考同：**轻量 C 函数**（不是闭包），strict/lax 是两个不同的函数指针
  state::set_cfunction(&vm.s(base),
                       lax ? &c_codes_aux<false> : &c_codes_aux<true>);
  vm.s(base + 1) = s;
  set_int(&vm.s(base + 2), -1);  // 方言初值（参考是 0）
  return 3;
}

}  // namespace utf8lib

// ============================================================
// string.pack / string.unpack / string.packsize（lstrlib.c:1406-1830 的移植）
//
// 字节序/对齐/尺寸全部照参考的表（'i'/'I' 的默认是 sizeof(int)=4，'j'/'J' 是
// sizeof(lua_Integer)=8，'T'/'s' 是 sizeof(size_t)=8，'n' 是 sizeof(lua_Number)=8）。
// 唯一的方言面是 **string.unpack 的第三个实参与它返回的"下一位置"**：
// DIALECT §2 定成 0-based 偏移（= 已消费字节数，与 find 的半开区间同构），
// 也就是参考的两个位置各减一；参考的 `posrelatI(...)-1` 那步"0 当 1"的特例
// 在方言里自然消失（0 就是首字节）。
// ============================================================
namespace packlib {

// 同 utf8lib：emit/取参那族工具住在 strlib，这里只借名字。
using strlib::arg_str_at;
using strlib::emit_int;
using strlib::emit_num;
using strlib::emit_str;

enum class Kind : std::uint8_t {
  Int, Uint, Float, Number, Double, Char, String, Zstr, Padding, PaddAlign, Noop
};

inline constexpr std::size_t kMaxIntSize = 16;  // MAXINTSIZE
/// MAX_SIZE（llimits.h:59）：**不是** `~(size_t)0`，而是
/// `sizeof(size_t) < sizeof(lua_Integer) ? MAX_SIZET : cast_sizet(LUA_MAXINTEGER)`
/// ⇒ 64 位平台上是 **2^63 − 1**。它决定 `getnum` 在哪一位停住不吃数字，
/// 抄错就会让 "integral size (N)" 里的 N 差一整轮（实测
/// `string.packsize("i999999999999999999")` 参考报 -1486618625，
/// 用 `~0` 算出来是 -2074054201）。
inline constexpr std::size_t kMaxSize = 0x7FFFFFFFFFFFFFFFull;

struct Header {
  VM* vm;
  bool islittle;
  std::uint32_t maxalign;
};

inline bool is_digit(char c) { return '0' <= c && c <= '9'; }

/// getnum：可选的十进制宽度（没有数字就取默认值）。溢出上限照参考
/// （`a <= (MAX_SIZE-9)/10`，实际到不了）。
inline std::size_t get_num(const char** fmt, std::size_t df) {
  if (!is_digit(**fmt)) return df;
  std::size_t a = 0;
  do {
    a = a * 10 + static_cast<std::size_t>((*(*fmt)++) - '0');
  } while (is_digit(**fmt) && a <= (kMaxSize - 9) / 10);
  return a;
}

/// getnumlimit：越界报 "integral size (N) out of limits [1,16]"。
/// **N 是"截到 32 位有符号"的那个数**，不是 sz 本身：参考那句是
/// `luaL_error(h->L, "integral size (%d) out of limits [1,%d]", sz, MAXINTSIZE)`
/// 而 `sz` 是 `size_t` —— `%d` 只吃低 32 位（x86-64 的 vararg 约定），于是
/// `string.packsize("i1i18446744073709551614")` 在参考里报
/// "integral size (-1717986919) ..."（0x1999999999999999 的低 32 位）。
/// 这是参考自己的格式串事故，但它是**可观测行为**，照抄（git:AGENTS.md §1.2）。
inline std::uint32_t get_num_limit(Header& h, const char** fmt, std::size_t df) {
  const std::size_t sz = get_num(fmt, df);
  if (sz - 1u >= kMaxIntSize) {
    const auto shown = static_cast<std::int32_t>(static_cast<std::uint32_t>(sz));
    h.vm->error("integral size (" + std::to_string(shown) +
                ") out of limits [1," + std::to_string(kMaxIntSize) + "]", 1);
  }
  return static_cast<std::uint32_t>(sz);
}

inline void init_header(VM& vm, Header& h) {
  h.vm = &vm;
  h.islittle = true;  // nativeendian：本仓只支持小端目标（与参考同判据的取值）
  h.maxalign = 1;
}

/// getoption：读下一个选项，填尺寸。
inline Kind get_option(Header& h, const char** fmt, std::size_t* size) {
  struct AlignProbe {
    char c;
    union {
      std::max_align_t u;
    } u2;
  };
  const char opt = *((*fmt)++);
  *size = 0;
  switch (opt) {
    case 'b': *size = sizeof(char); return Kind::Int;
    case 'B': *size = sizeof(char); return Kind::Uint;
    case 'h': *size = sizeof(short); return Kind::Int;
    case 'H': *size = sizeof(short); return Kind::Uint;
    case 'l': *size = sizeof(long); return Kind::Int;
    case 'L': *size = sizeof(long); return Kind::Uint;
    case 'j': *size = sizeof(std::int64_t); return Kind::Int;
    case 'J': *size = sizeof(std::int64_t); return Kind::Uint;
    case 'T': *size = sizeof(std::size_t); return Kind::Uint;
    case 'f': *size = sizeof(float); return Kind::Float;
    case 'n': *size = sizeof(double); return Kind::Number;
    case 'd': *size = sizeof(double); return Kind::Double;
    case 'i': *size = get_num_limit(h, fmt, sizeof(int)); return Kind::Int;
    case 'I': *size = get_num_limit(h, fmt, sizeof(int)); return Kind::Uint;
    case 's': *size = get_num_limit(h, fmt, sizeof(std::size_t)); return Kind::String;
    case 'c':
      *size = get_num(fmt, ~std::size_t{0});
      if (*size == ~std::size_t{0})
        h.vm->error("missing size for format option 'c'", 1);
      return Kind::Char;
    case 'z': return Kind::Zstr;
    case 'x': *size = 1; return Kind::Padding;
    case 'X': return Kind::PaddAlign;
    case ' ': break;
    case '<': h.islittle = true; break;
    case '>': h.islittle = false; break;
    case '=': h.islittle = true; break;
    case '!': h.maxalign = get_num_limit(h, fmt, offsetof(AlignProbe, u2.u)); break;
    default: h.vm->error(std::string("invalid format option '") + opt + "'", 1);
  }
  return Kind::Noop;
}

/// getdetails：选项 + 对齐到边界需要补几字节。
inline Kind get_details(Header& h, std::size_t totalsize, const char** fmt,
                        std::size_t* psize, std::uint32_t* ntoalign) {
  const Kind opt = get_option(h, fmt, psize);
  std::size_t align = *psize;  // 通常对齐就是尺寸
  if (opt == Kind::PaddAlign) {  // 'X' 的对齐来自下一个选项
    if (**fmt == '\0' || get_option(h, fmt, &align) == Kind::Char || align == 0)
      argerr(*h.vm, 1, "invalid next option for option 'X'");
  }
  if (align <= 1 || opt == Kind::Char) {
    *ntoalign = 0;
  } else {
    if (align > h.maxalign) align = h.maxalign;
    if ((align & (align - 1)) != 0) {  // 不是 2 的幂
      *ntoalign = 0;
      argerr(*h.vm, 1, "format asks for alignment not power of 2");
    }
    const std::uint32_t szmoda =
        static_cast<std::uint32_t>(totalsize & (align - 1));
    *ntoalign = static_cast<std::uint32_t>((align - szmoda) & (align - 1));
  }
  return opt;
}

inline constexpr std::uint32_t kNb = 8;         // NB = CHAR_BIT
inline constexpr std::uint32_t kSzInt = 8;      // SZINT = sizeof(lua_Integer)

/// packint（lstrlib.c:1583）：把 n 的低 size 字节按端序接进 out。
/// `neg && size > SZINT` 那支是**符号扩展**：要 16 字节的负数，多出来的高位
/// 字节必须填 0xFF（不填就成了"负数打包成正数"）。
inline void pack_int(std::string& out, std::uint64_t n, bool islittle,
                     std::uint32_t size, bool neg) {
  const std::size_t at = out.size();
  out.append(size, '\0');
  char* buff = out.data() + at;
  buff[islittle ? 0 : size - 1] = static_cast<char>(n & 0xFF);
  for (std::uint32_t i = 1; i < size; i++) {
    n >>= kNb;
    buff[islittle ? i : size - 1 - i] = static_cast<char>(n & 0xFF);
  }
  if (neg && size > kSzInt) {
    for (std::uint32_t i = kSzInt; i < size; i++)
      buff[islittle ? i : size - 1 - i] = static_cast<char>(0xFF);
  }
}

/// copywithendian（:1600）：本侧 native 是小端，所以 islittle 为真时直接 memcpy。
inline void copy_with_endian(char* dest, const char* src, std::uint32_t size,
                             bool islittle) {
  if (islittle) {
    std::memcpy(dest, src, size);
    return;
  }
  dest += size - 1;
  while (size-- != 0) *(dest--) = *(src++);
}

/// 把 T 的表示按端序接进 out（Kfloat/Knumber/Kdouble 三处同构，只差 T）。
template <class T>
inline void append_number(std::string& out, T v, bool islittle) {
  const std::size_t at = out.size();
  out.append(sizeof(T), '\0');
  copy_with_endian(out.data() + at, reinterpret_cast<const char*>(&v),
                   static_cast<std::uint32_t>(sizeof(T)), islittle);
}

/// 参考的 str_pack 在进循环**之前**压了一枚 nil（lstrlib.c:1624 那句
/// "mark to separate arguments from string buffer"，给 luaL_buffinit/addvalue
/// 用的），它正好落在索引 **narg + 1**。于是"少给实参"在参考里读到的是那枚
/// nil，报错文案是 "got nil" 而不是 "got no value"（实测
/// `string.pack("i4")` → "bad argument #2 to 'string.pack' (number expected,
/// got nil)"）。本侧没有那个标记，就用"永远当它存在"的读法复现同一句话——
/// 而且**永远到不了 narg+2**：先撞上 narg+1 的 nil 就报错了。
inline std::int64_t pk_int(VM& vm, int base, int narg, int k) {
  return check_int(vm, arg_at(vm, base, narg, k), k, /*present=*/true);
}
inline double pk_num(VM& vm, int base, int narg, int k) {
  const Value v = arg_at(vm, base, narg, k);
  double d = 0;
  if (vm::to_number_coerce(&v, &d)) return d;
  argerr(vm, k, "number expected, got " + got_text(vm, v, true));
}
inline std::string pk_str(VM& vm, int base, int narg, int k) {
  return strlib::arg_str(vm, arg_at(vm, base, narg, k), k, /*present=*/true);
}

/// str_pack（lstrlib.c:1617）。实参编号照参考：fmt 是 #1，第 k 个选项吃 #(k+1)。
inline int c_pack(VM& vm, int base, int narg) {
  const std::string fmt = arg_str_at(vm, base, narg, 1);
  Header h;
  init_header(vm, h);
  std::string out;
  std::size_t totalsize = 0;
  const char* f = fmt.data();
  int arg = 1;
  while (*f != '\0') {
    std::size_t size = 0;
    std::uint32_t ntoalign = 0;
    const Kind opt = get_details(h, totalsize, &f, &size, &ntoalign);
    if (!(size + ntoalign <= kMaxSize - totalsize))
      argerr(vm, arg, "result too long");  // 注意：报的是**递增前**的编号
    totalsize += ntoalign + size;
    out.append(ntoalign, '\0');  // LUAL_PACKPADBYTE = 0x00
    arg++;
    switch (opt) {
      case Kind::Int: {
        const std::int64_t n = pk_int(vm, base, narg, arg);
        if (size < kSzInt) {
          const std::int64_t lim =
              static_cast<std::int64_t>(1) << ((size * kNb) - 1);
          if (!(-lim <= n && n < lim)) argerr(vm, arg, "integer overflow");
        }
        pack_int(out, static_cast<std::uint64_t>(n), h.islittle,
                 static_cast<std::uint32_t>(size), n < 0);
        break;
      }
      case Kind::Uint: {
        const std::int64_t n = pk_int(vm, base, narg, arg);
        if (size < kSzInt) {
          const std::uint64_t u = static_cast<std::uint64_t>(n);
          if (!(u < (std::uint64_t{1} << (size * kNb))))
            argerr(vm, arg, "unsigned overflow");
        }
        pack_int(out, static_cast<std::uint64_t>(n), h.islittle,
                 static_cast<std::uint32_t>(size), false);
        break;
      }
      case Kind::Float:
        append_number(out, static_cast<float>(pk_num(vm, base, narg, arg)),
                      h.islittle);
        break;
      case Kind::Number:
      case Kind::Double:
        append_number(out, pk_num(vm, base, narg, arg), h.islittle);
        break;
      case Kind::Char: {
        const std::string s = pk_str(vm, base, narg, arg);
        if (!(s.size() <= size))
          argerr(vm, arg, "string longer than given size");
        out += s;
        out.append(size - s.size(), '\0');
        break;
      }
      case Kind::String: {
        const std::string s = pk_str(vm, base, narg, arg);
        if (!(size >= sizeof(std::uint64_t) ||
              s.size() < (std::uint64_t{1} << (size * kNb))))
          argerr(vm, arg, "string length does not fit in given size");
        pack_int(out, static_cast<std::uint64_t>(s.size()), h.islittle,
                 static_cast<std::uint32_t>(size), false);
        out += s;
        totalsize += s.size();
        break;
      }
      case Kind::Zstr: {
        const std::string s = pk_str(vm, base, narg, arg);
        // 参考查的是 strlen(s) == len，即"串里不许有 NUL"
        if (std::strlen(s.c_str()) != s.size())
          argerr(vm, arg, "string contains zeros");
        out += s;
        out.push_back('\0');
        totalsize += s.size() + 1;
        break;
      }
      case Kind::Padding:
        out.push_back('\0');
        [[fallthrough]];  // 参考的 FALLTHROUGH：padding 也走下面那条 arg--
      case Kind::PaddAlign:
      case Kind::Noop:
        arg--;  // 这些选项**不吃实参**，把刚才的递增撤回来
        break;
    }
  }
  emit_str(vm, base, out);
  return 1;
}

/// str_packsize（lstrlib.c:1724）：定长格式的字节数；变长格式报错。
inline int c_packsize(VM& vm, int base, int narg) {
  const std::string fmt = arg_str_at(vm, base, narg, 1);
  Header h;
  init_header(vm, h);
  std::size_t totalsize = 0;
  const char* f = fmt.data();
  while (*f != '\0') {
    std::size_t size = 0;
    std::uint32_t ntoalign = 0;
    const Kind opt = get_details(h, totalsize, &f, &size, &ntoalign);
    if (opt == Kind::String || opt == Kind::Zstr)
      argerr(vm, 1, "variable-length format");
    size += ntoalign;
    if (!(totalsize <= kMaxSize - size))
      argerr(vm, 1, "format result too large");
    totalsize += size;
  }
  emit_int(vm, base, static_cast<std::int64_t>(totalsize));
  return 1;
}

/// unpackint（lstrlib.c:1757）：size 与 SZINT 不等时有两套补偿——
/// 小了做**符号扩展**，大了要**查多读的那些字节**是不是纯符号扩展，否则报
/// "N-byte integer does not fit into Lua Integer"。
inline std::int64_t unpack_int(VM& vm, const char* str, bool islittle,
                               std::uint32_t size, bool issigned) {
  std::uint64_t res = 0;
  const std::uint32_t limit = (size <= kSzInt) ? size : static_cast<std::uint32_t>(kSzInt);
  for (std::uint32_t i = limit; i-- > 0;) {
    res <<= kNb;
    res |= static_cast<unsigned char>(str[islittle ? i : size - 1 - i]);
  }
  if (size < kSzInt) {
    if (issigned) {  // 符号扩展：把第 size*8-1 位往上传
      const std::uint64_t mask = std::uint64_t{1} << ((size * kNb) - 1);
      res = (res ^ mask) - mask;
    }
  } else if (size > kSzInt) {
    const int mask = (!issigned || static_cast<std::int64_t>(res) >= 0) ? 0 : 0xFF;
    for (std::uint32_t i = limit; i < size; i++) {
      if (static_cast<unsigned char>(str[islittle ? i : size - 1 - i]) != mask)
        vm.error(std::to_string(size) +
                     "-byte integer does not fit into Lua Integer",
                 /*skip=*/1);
    }
  }
  return static_cast<std::int64_t>(res);
}

/// str_unpack（lstrlib.c:1778）。**唯一的方言面**是第三个实参与它返回的
/// "下一位置"：两边都是 0-based 偏移（= 已消费字节数），各比参考少一。
/// 参考那句 `posrelatI(..., ld) - 1` 换算完就是本侧的 `str::posrelat0`，
/// 而末尾的 `pos + 1` 直接不写。
inline int c_unpack(VM& vm, int base, int narg) {
  const std::string fmt = arg_str_at(vm, base, narg, 1);
  const std::string data = arg_str_at(vm, base, narg, 2);
  const std::size_t ld = data.size();
  std::int64_t pos =
      str::posrelat0(opt_int_at(vm, base, narg, 3, 0), ld);
  int n = 0;  // 已产出的结果个数
  if (!(pos <= static_cast<std::int64_t>(ld)))
    argerr(vm, 3, "initial position out of string");
  Header h;
  init_header(vm, h);
  const char* f = fmt.data();
  while (*f != '\0') {
    std::size_t size = 0;
    std::uint32_t ntoalign = 0;
    const Kind opt = get_details(h, static_cast<std::size_t>(pos), &f, &size,
                                 &ntoalign);
    if (!(ntoalign + size <= ld - static_cast<std::size_t>(pos)))
      argerr(vm, 2, "data string too short");
    pos += static_cast<std::int64_t>(ntoalign);  // 跳过对齐填充
    // 参考 luaL_checkstack(L, 2, "too many results")：本侧栈上限与参考的
    // MAXSTACK 本来就差一截（既有偏差），这里只保证报同一句话。
    if (n + 2 > state::kMaxStack - base) vm.error("too many results", 1);
    n++;
    const char* p = data.data() + pos;
    switch (opt) {
      case Kind::Int:
      case Kind::Uint:
        emit_int(vm, base + n - 1,
                 unpack_int(vm, p, h.islittle, static_cast<std::uint32_t>(size),
                            opt == Kind::Int));
        break;
      case Kind::Float: {
        float v = 0;
        copy_with_endian(reinterpret_cast<char*>(&v), p, sizeof(float),
                         h.islittle);
        emit_num(vm, base + n - 1, static_cast<double>(v));
        break;
      }
      case Kind::Number: {
        double v = 0;
        copy_with_endian(reinterpret_cast<char*>(&v), p, sizeof(double),
                         h.islittle);
        emit_num(vm, base + n - 1, v);
        break;
      }
      case Kind::Double: {
        double v = 0;
        copy_with_endian(reinterpret_cast<char*>(&v), p, sizeof(double),
                         h.islittle);
        emit_num(vm, base + n - 1, v);
        break;
      }
      case Kind::Char:
        emit_str(vm, base + n - 1,
                 std::string_view(p, static_cast<std::size_t>(size)));
        break;
      case Kind::String: {
        const std::uint64_t len = static_cast<std::uint64_t>(
            unpack_int(vm, p, h.islittle, static_cast<std::uint32_t>(size),
                       /*issigned=*/false));
        if (!(len <= ld - static_cast<std::size_t>(pos) - size))
          argerr(vm, 2, "data string too short");
        emit_str(vm, base + n - 1,
                 std::string_view(p + size, static_cast<std::size_t>(len)));
        pos += static_cast<std::int64_t>(len);  // 跳过串本身
        break;
      }
      case Kind::Zstr: {
        const std::size_t len = std::strlen(p);
        if (!(static_cast<std::size_t>(pos) + len < ld))
          argerr(vm, 2, "unfinished string for format 'z'");
        emit_str(vm, base + n - 1, std::string_view(p, len));
        pos += static_cast<std::int64_t>(len) + 1;  // 跳过串与结尾的 '\0'
        break;
      }
      case Kind::Padding:
      case Kind::PaddAlign:
      case Kind::Noop:
        n--;  // 这些不产出值
        break;
    }
    pos += static_cast<std::int64_t>(size);
  }
  // 参考 `lua_pushinteger(L, pos + 1)`；方言的"下一位置"就是 pos（0-based）
  emit_int(vm, base + n, pos);
  return n + 1;
}

}  // namespace packlib

/// luaopen_utf8（lutf8lib.c:288）。**字段顺序照参考的 funcs 表**：
/// offset, codepoint, char, len, codes, charpattern。参考那张表里
/// `{"charpattern", NULL}` 是个占位（luaL_setfuncs 给它塞 `false`），随后
/// luaopen_utf8 再 setfield 覆盖成真串——覆盖**不挪哈希位置**，所以 pairs(utf8)
/// 的顺序里 charpattern 仍排在 codes 之后。本侧直接按那个顺序建表。
inline void open_utf8(VM& vm) {
  obj::Table* lib = vm.gc_.new_table(0, 6);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  set_field(vm, lib, "offset", &utf8lib::c_offset);
  set_field(vm, lib, "codepoint", &utf8lib::c_codepoint);
  set_field(vm, lib, "char", &utf8lib::c_char);
  set_field(vm, lib, "len", &utf8lib::c_len);
  set_field(vm, lib, "codes", &utf8lib::c_codes);
  {
    Value key, v;
    set_str(vm, &key, "charpattern");
    set_str(vm, &v, utf8lib::char_pattern());
    vm.gc_.t_set(lib, key, v);
    vm.gc_.stress_only_point();
  }
  set_lib_global(vm, "utf8", lib);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}


/// TODO(M6 后段)：① yield 穿过 __pairs / xpcall 的 msgh——要往 CallInfo 上挂
/// 续延（参考是 lua_callk/lua_pcallk + 续延），本侧 C 函数目前会让 yield 直接
/// 解退过它们；② msgh 自身报错要纳入保护；④ tonumber / warn /
/// lua_getmetatable 的 __metatable 保护语义。
/// （③ ipairsaux 走 __index 已在第七批收口；第八批再把它手抄的那段换成 vm::geti，
/// 于是 rawlen 的 __len 与 ipairsaux 的 geti 都归到那一条 TODO 之外了。）
inline void open_base(VM& vm, bool with_load) {
  auto reg = [&](std::string_view n, CFn f) {
    Value k, v;
    set_str(vm, &k, n);
    state::set_cfunction(&v, f);
    vm.gc_.t_set(vm.globals, k, v);
  };
  reg("assert", &c_assert);
  // 波 3 的三个入口。参考的 base_funcs 顺序是 …dofile…loadfile, load…，本表整体
  // 与参考不同序（那是 git:docs/长程计划-M6收尾与M8.md §7 债-10：各库 pairs 顺序未对拍，先不单独动 base），
  // 这里只保证**这三者之间**的相对顺序照参考。
  // `Load` 位缺席（外部档）时一个都不注册：它们是绕过宿主白名单的读盘/执行入口。
  if (with_load) reg("dofile", &c_dofile);
  reg("type", &c_type);
  reg("next", &c_next);
  reg("pairs", &c_pairs);
  reg("ipairs", &c_ipairs);
  if (with_load) {
    reg("loadfile", &c_loadfile);
    reg("load", &c_load);
  }
  reg("select", &c_select);
  reg("rawget", &c_rawget);
  reg("rawset", &c_rawset);
  reg("rawequal", &c_rawequal);
  reg("rawlen", &c_rawlen);
  reg("getmetatable", &c_getmetatable);
  reg("setmetatable", &c_setmetatable);
  reg("tonumber", &c_tonumber);
  reg("tostring", &c_tostring);
  reg("warn", &c_warn);
  reg("print", &c_print);
  reg("xpcall", &c_xpcall);
  // luaopen_base 末尾的两个占位：_G 指向全局表本身，_VERSION 是版本串。
  // 官方套件里 _G 用得不少（coroutine.lua 第 31 行就撞它）。
  {
    Value k, v;
    set_str(vm, &k, "_G");
    set_gc(&v, reinterpret_cast<GCObject*>(vm.globals));
    vm.gc_.t_set(vm.globals, k, v);
    // loaded["_G"] = 全局表本身（参考的 luaopen_base 返回 _G，requiref 顺手
    // 登记）。**这条决定 `pcall(print, ...)` 报 'print' 而不是 '_G.print'**：
    // pushglobalfuncname 搜到 loaded["_G"]["print"] 拼出 "_G.print"，再剥前缀。
    vm.gc_.t_set(vm.loaded, k, v);
    set_str(vm, &k, "_VERSION");
    set_str(vm, &v, "Lua 5.5");
    vm.gc_.t_set(vm.globals, k, v);
  }
}

/// luaopen_table（ltablib.c:425）：八个函数一张表，**没有常量**。
/// 注册形状与 open_string/open_math 一致：globals["table"] 与 loaded["table"]
/// 都写（后者是 pushglobalfuncname 的搜索面，见 vm::argerr）。
inline void open_table(VM& vm) {
  using namespace tablilib;
  obj::Table* lib = vm.gc_.new_table(0, 8);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  set_field(vm, lib, "concat", &c_concat);
  set_field(vm, lib, "create", &c_create);
  set_field(vm, lib, "insert", &c_insert);
  set_field(vm, lib, "pack", &c_pack);
  set_field(vm, lib, "unpack", &c_unpack);
  set_field(vm, lib, "remove", &c_remove);
  set_field(vm, lib, "move", &c_move);
  set_field(vm, lib, "sort", &c_sort);
  Value gk, gv;
  vm.set_str(&gk, "table");
  set_gc(&gv, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, gk, gv);
  vm.gc_.t_set(vm.loaded, gk, gv);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

/// 装配全部标准库。**逐库一个入口**是 ADR-0008 的可裁剪要求：宿主只要
/// base + table 就调 open_base() + open_table()，不必整包吞下（io/os 那两批
/// 之后这条才真正值钱，但现在拆最便宜）。base 必须最先（它建 _G 与
/// loaded["_G"]），其余之间没有依赖。
// ============================================================
// debug 库（ldblib.c + ldebug.c 的**内省面**）—— M6 波 2a
// ============================================================
//
// 范围：参考的 16 个里**不需要往 VM 里加新机制的 13 个**。sethook/gethook
// 要的是 CALL/LINE/RET/RETURN 事件与 CIST_HOOKED（git:AGENTS.md §7 namediff 欠的
// 那两格就是它），debug（REPL）是 HOST 口子，三条排在波 2c。
//
// **跨线程（`debug.getinfo(co, ...)`）的做法**值得单独说明：参考是"把结果压到
// L1 的栈上，再 lua_xmove 搬回 L"。本侧**直接读目标线程的槽**再写进自己的栈。
// 两条路逐字节同形（xmove 只是搬一个 TValue），但少一次跨线程压栈就
//   ① 不用为挂起的协程动它的 top（那会让"atomic 阶段清 top 之上"看到不同的边界），
//   ② 不用给 foreign 栈做根窗口纪律。
// 判据：basediff 的 dbg-* 格（含带 co 的形状）+ V131 单测。
//
// **`luaL_pushfail` 交回的是 nil，不是 false**（lauxlib.h 的宏就是
// lua_pushnil）。这一条我第一反应写成了 false，实测三处（getinfo 越界、
// getuservalue、upvalueid 无效索引）全是 nil。
namespace dbglib {

using state::CallInfo;
using state::Thread;
using state::UpVal;
namespace P = proto;

constexpr std::size_t kNoFrame = static_cast<std::size_t>(-1);

// ---------- 线程与帧（ldebug.c 的 lua_getstack / currentpc） ----------

/// getthread（ldblib.c:96）：第一参是**线程**就拿它当操作对象，并把后续实参的
/// 槽位号 +1（`arg`）。本侧的线程值是协程对象——main 也是（ADR-0002），所以
/// `debug.getinfo(coroutine.running())` 那条路走得通。
/// 要"线程值本身"的场合（钩子表拿它当键）用下面的 get_co。
inline state::Coroutine* get_co(VM& vm, int base, int narg, int& arg) {
  if (narg >= 1 && state::is_thread(&vm.s(base))) {
    arg = 1;
    return state::co_value(&vm.s(base));
  }
  arg = 0;
  return vm.cur;
}
inline Thread* get_thread(VM& vm, int base, int narg, int& arg) {
  return &get_co(vm, base, narg, arg)->thread;
}

/// lua_getstack（ldebug.c:162）。**level 从本 C 函数自己的帧数起**：level 0 =
/// debug.getinfo 的 C 帧，level 1 = 它的调用者。参考的循环停在 base_ci（哨兵，
/// 不算一层），本侧 cis 没有哨兵 ⇒ 直接按长度判。对**别的线程**同样成立：
/// 挂起协程的 cis 停在它 yield 处那一帧，level 0 就是那一帧。
inline std::size_t frame_at(const Thread& th, int level) {
  if (level < 0 || level >= static_cast<int>(th.cis.size())) return kNoFrame;
  return th.cis.size() - 1 - static_cast<std::size_t>(level);
}

inline bool frame_is_lua(const CallInfo& ci) { return !ci.is_c && ci.p != nullptr; }

/// currentpc（ldebug.c:43）：本侧 ci.pc 是**下一条**指令 ⇒ 正在执行的是 pc-1。
/// 与 pos_prefix、funcname_fromcall 同一口径（namediff 的 386 行钉着它）。
inline int current_pc(const CallInfo& ci) { return static_cast<int>(ci.pc) - 1; }

/// getcurrentline（ldebug.c:100）
inline int current_line(const CallInfo& ci) {
  if (!frame_is_lua(ci)) return -1;
  return P::get_func_line(*ci.p->src, current_pc(ci));
}

// ---------- 局部变量（luaF_getlocalname + luaG_findlocal） ----------

/// luaF_getlocalname：第 n 个（**1 起**）在 pc 处活跃的局部变量名。
/// 返回 nullptr 的两种情况要分清：压根没有第 n 个，以及**有槽位但名字被剥了**
/// （strip 过的 Proto，varname 是 nullopt）——参考两种都给 NULL，于是
/// luaG_findlocal 接着往下走"通用名"那一档。
inline const std::string* local_var_name(const P::Proto& p, int n, int pc) {
  for (std::size_t i = 0;
       i < p.locvars.size() && p.locvars[i].startpc <= pc; i++) {
    if (pc < p.locvars[i].endpc) {
      --n;
      if (n == 0) return p.locvars[i].varname ? &*p.locvars[i].varname : nullptr;
    }
  }
  return nullptr;
}

/// **方言平移（DIALECT §3"debug.getlocal/setlocal 变量索引 0-based"）**：
/// 库入口收到的是 0-based 的 n，而 luaG_findlocal 那套内部算术（`limit - base
/// >= n`、`base + (n - 1)`）是参考的 1-based。所以**只在边界平移一次**，
/// 内部逐字照抄。负数不动：`-1` 仍是"第一个变长实参"，与 `select` 的
/// "负数与越界语义不变"同一条规矩。上值索引（getupvalue/setupvalue/upvalueid/
/// upvaluejoin）是同一族，同样只在入口平移。
inline int to_ref_index(std::int64_t n) { return n >= 0 ? int(n + 1) : int(n); }

/// luaG_findlocal（ldebug.c:199）：第 n 个局部变量的名字与**值所在槽**。
/// 名字有四档，从"真名"到"通用名"：
///   1. locvars 里活跃的变量；
///   2. n < 0 且函数带 PF_VAHID ⇒ "(vararg)"。**这条路失败就直接交回"没有名字"**
///      （参考的 `return findvararg(...)` 在 if 里面，不会再试第 3 档）；
///   3. n 落在帧的槽范围内但那里不是命名局部 ⇒ "(temporary)"（Lua 帧）或
///      "(C temporary)"（C 帧）。第 3 档不是装饰：`debug.getlocal(0, 1)` 在 C
///      帧上就靠它拿到"那个槽的值"（实测交回 "(C temporary)" 与 0），
///      官方 locals.lua 专测；
///   4. 都不满足 ⇒ 没有这个名字（调用方交回 nil）。
struct Local_ref {
  std::string name;  // 空 = 没有名字
  int slot = -1;     // 值所在槽（**目标线程**的栈）
};

inline Local_ref find_local(const Thread& th, std::size_t idx, int n) {
  Local_ref out;
  const CallInfo& ci = th.cis[idx];
  const bool lua = frame_is_lua(ci);
  const int base = ci.func + 1;
  if (lua) {
    if (n < 0) {  // findvararg（ldebug.c:186）
      const P::Proto* p = ci.p->src;
      if ((p->flag & P::kPfVaHid) != 0) {
        const int nextra = ci.nextraargs;
        if (n >= -nextra) {  // n 是负数
          out.slot = ci.func - nextra - (n + 1);
          out.name = "(vararg)";
        }
      }
      return out;  // **成不成都在此为止**
    }
    if (const std::string* nm = local_var_name(*ci.p->src, n, current_pc(ci)))
      out.name = *nm;
  }
  if (out.name.empty()) {
    // limit：最内层帧到 top，否则到**被调函数的 func**（参考 ci->next->func.p）。
    // 必须按下标取 next：本侧 cis 是 deque，`&ci + 1` 不是下一个元素。
    const int limit = idx + 1 < th.cis.size()
                          ? static_cast<int>(th.cis[idx + 1].func)
                          : th.top;
    if (limit - base >= n && n > 0)
      out.name = lua ? "(temporary)" : "(C temporary)";
    else
      return out;
  }
  out.slot = base + (n - 1);
  return out;
}

// ---------- getinfo（funcinfo / auxgetinfo / collectvalidlines） ----------

/// lua_Debug 的对应物。`ftransfer`/`ntransfer` 在参考里也只有 CIST_HOOKED
/// （钩子里）才非 0，其余场合恒 0——**字段照样给**，因为官方 db.lua 读它。
struct Info {
  std::string source = "=[C]", short_src, what = "C";
  int linedefined = -1, lastlinedefined = -1;
  int currentline = -1;
  int nups = 0, nparams = 0, isvararg = 1;
  int istailcall = 0, extraargs = 0;
  int ftransfer = 0, ntransfer = 0;
  std::string namewhat;  // 空 = 没找到（参考此时把 name 置 NULL ⇒ 字段是 nil）
  std::string name;
  bool has_name = false;
};

/// funcinfo（ldebug.c:266）。**轻 C 函数不是 closure**（参考 ttisclosure 只对
/// LCL/CCL 为真），所以它和 C 闭包一样走 "=[C]"/"C" 那一支。
inline void func_info(const Value* func, Info& ar) {
  if (func == nullptr || !state::is_lclosure(func)) {
    ar.source = "=[C]";
    ar.linedefined = -1;
    ar.lastlinedefined = -1;
    ar.what = "C";
  } else {
    const P::Proto& p = *state::cl_value(func)->p->src;
    ar.source = std::string(state::proto_source(p));
    ar.linedefined = p.linedefined;
    ar.lastlinedefined = p.lastlinedefined;
    // 方言：主 chunk 的 linedefined 哨兵是 **-1**（参考是 0），所以判 "main"
    // **不能照抄 `== 0`**——那会把写在第 1 行的函数（本侧 linedefined 恰为 0）
    // 误判成 main。
    ar.what = (p.linedefined == -1) ? "main" : "Lua";
  }
  ar.short_src = chunk_id(ar.source);
}

/// nextline（ldebug.c:284）
inline int next_line(const P::Proto& p, int currentline, int pc) {
  if (p.lineinfo[static_cast<std::size_t>(pc)] != P::kAbsLineInfo)
    return currentline + p.lineinfo[static_cast<std::size_t>(pc)];
  return P::get_func_line(p, pc);
}

/// collectvalidlines（ldebug.c:290）：行号 → true 的表，直接写进 dst 的
/// `activelines` 字段。C 函数/轻 C 函数**不写这个字段**（参考压 nil，
/// 而 setfield(nil) 等于不建键）。
/// 建表、填表、入库全在一个锚点窗口里——中途每次 intern 都可能触发 GC，
/// 而这张表此刻只活在 C++ 局部里。
inline void collect_valid_lines(VM& vm, const Value* func, obj::Table* dst) {
  if (func == nullptr || !state::is_lclosure(func)) return;
  const P::Proto& p = *state::cl_value(func)->p->src;
  obj::Table* t = vm.gc_.new_table(0, 8);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(t));
  int currentline = p.linedefined;
  if (!p.lineinfo.empty()) {
    std::size_t i = 0;
    if (P::is_vararg(p)) {  // 第一条是 VARARGPREP：跳过它，并先走一步行号
      currentline = next_line(p, currentline, 0);
      i = 1;
    }
    for (; i < p.lineinfo.size(); i++) {
      currentline = next_line(p, currentline, static_cast<int>(i));
      Value k, v;
      set_int(&k, currentline);
      set_bool(&v, true);
      vm.gc_.t_set(t, k, v);
    }
  }
  Value kk, vv;
  set_str(vm, &kk, "activelines");
  set_gc(&vv, reinterpret_cast<GCObject*>(t));
  vm.gc_.t_set(dst, kk, vv);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(t));
}

/// auxgetinfo（ldebug.c:331）+ lua_getinfo 的"取字段"部分。返回 false ⇔
/// 选项里有认不出的字母（参考 status = 0 ⇒ db_getinfo 报 "invalid option"）。
/// `func` 与 `frame` 是一对：'>' 形式（关于函数）frame = kNoFrame，
/// 层级形式的 func 取该帧的函数值。
inline bool aux_get_info(VM& vm, std::string_view what, const Value* func,
                         const Thread* th, std::size_t frame, Info& ar) {
  const CallInfo* ci = frame == kNoFrame ? nullptr : &th->cis[frame];
  for (const char c : what) {
    switch (c) {
      case 'S':
        func_info(func, ar);
        break;
      case 'l':
        ar.currentline =
            ci != nullptr && frame_is_lua(*ci) ? current_line(*ci) : -1;
        break;
      case 'u': {
        // 参考：cl = ttisclosure(func) ? clvalue(func) : NULL ⇒ 轻 C 函数
        // **nups 是 0**（不是"读不到"，是它压根没有上值数组）
        const bool is_cl =
            func != nullptr &&
            (state::is_lclosure(func) || state::is_cclosure(func));
        ar.nups = is_cl ? state::cl_value(func)->nup : 0;
        if (is_cl && state::is_lclosure(func)) {
          const P::Proto& p = *state::cl_value(func)->p->src;
          ar.isvararg = P::is_vararg(p) ? 1 : 0;
          ar.nparams = p.numparams;
        } else {
          ar.isvararg = 1;  // 实测 debug.getinfo(print).isvararg == true
          ar.nparams = 0;
        }
        break;
      }
      case 't':
        if (ci != nullptr) {
          ar.istailcall = ci->tail ? 1 : 0;
          ar.extraargs = ci->nccmt;  // 参考 (callstatus & MAX_CCMT) >> CIST_CCMT
        } else {
          ar.istailcall = 0;
          ar.extraargs = 0;
        }
        break;
      case 'n': {
        // getfuncname（ldebug.c:323）：尾调用帧**不给名字**（推名字要靠调用者
        // 的字节码，而尾调用已经把那一帧跨过去了），其余从调用者帧推。参考的
        // ci->previous 在最外层是 base_ci（不是 Lua 帧 ⇒ 无名），本侧是"没有
        // 第 -1 帧"。
        ar.namewhat.clear();
        ar.has_name = false;
        if (ci != nullptr && !ci->tail && frame > 0) {
          const std::string* nm = nullptr;
          if (const char* kind = ltm::funcname_fromcall(th->cis[frame - 1], &nm);
              kind != nullptr && nm != nullptr) {
            ar.namewhat = kind;
            ar.name = *nm;
            ar.has_name = true;
          }
        }
        break;
      }
      case 'r': {
        // 参考 ldebug.c:377：只有**正被钩子占着**的帧才给值，其余恒 0。
        // 细节：参考读的是 `L->transferinfo`，而 L 是**调用 debug.getinfo 的
        // 那个线程**（不是 ci 所属的线程）。跨线程查一个"停在钩子里"的协程时
        // 两者会分家——照抄参考，别"顺手改成 th"。
        if (ci == nullptr || !ci->hooked) ar.ftransfer = ar.ntransfer = 0;
        else {
          ar.ftransfer = vm.cur->thread.ftransfer;
          ar.ntransfer = vm.cur->thread.ntransfer;
        }
        break;
      }
      case 'L':
      case 'f':  // 要往栈/表上放东西，由调用方处理
        break;
      default:
        return false;  // 认不出的选项
    }
  }
  return true;
}

// ---------- 上值（lapi.c 的 aux_upvalue / getupvalref） ----------

/// aux_upvalue（lapi.c）：第 n 个上值（**1 起**）的名字与值引用。
/// C 闭包的名字恒为**空串**（不是 nil！`debug.getupvalue(c, 1)` 交回 ""），
/// Lua 闭包剥了名字则是 "(no name)"。
struct Upvalue_ref {
  std::string name;
  Value* val = nullptr;
  GCObject* owner = nullptr;  // 写屏障的对象（C 闭包 / 那个 UpVal）
};

inline bool aux_upvalue(const Value* fi, int n, Upvalue_ref& out) {
  if (n < 1) return false;  // **参考系**的 1-based（方言平移在库入口）
  const std::size_t k = static_cast<std::size_t>(n) - 1;
  if (state::is_cclosure(fi)) {
    state::Closure* f = state::cl_value(fi);
    if (k >= f->upvalues.size()) return false;
    out.val = &f->upvalues[k];
    out.owner = reinterpret_cast<GCObject*>(f);
    out.name.clear();  // ""
    return true;
  }
  if (state::is_lclosure(fi)) {
    state::Closure* f = state::cl_value(fi);
    const P::Proto& p = *f->p->src;
    if (k >= p.upvalues.size()) return false;
    UpVal* uv = f->upvals[k];
    out.val = &state::uv_ref(uv);
    out.owner = reinterpret_cast<GCObject*>(uv);
    const std::optional<std::string>& nm = p.upvalues[k].name;
    out.name = nm ? *nm : std::string("(no name)");
    return true;
  }
  return false;  // 不是闭包（轻 C 函数也算不是）
}

/// lua_upvalueid（lapi.c）：Lua 闭包给 **UpVal\***，C 闭包给值槽的地址，
/// 轻 C 函数给 nullptr。它是"两个闭包共享同一个上值"的判据（upvaluejoin 之后
/// 两个 id 必须相等，而**拷值**的实现给不出这个性质），所以本侧不能换成序号。
inline void* upvalue_id(const Value* fi, int n) {
  if (n < 1) return nullptr;
  const std::size_t k = static_cast<std::size_t>(n) - 1;
  if (state::is_lclosure(fi)) {
    state::Closure* f = state::cl_value(fi);
    if (k < f->p->src->upvalues.size()) return f->upvals[k];
    return nullptr;
  }
  if (state::is_cclosure(fi)) {
    state::Closure* f = state::cl_value(fi);
    if (k < f->upvalues.size()) return &f->upvalues[k];
  }
  return nullptr;  // 轻 C 函数没有上值；其余调用方已 checktype 拦住
}

// ---------- 13 个库函数（ldblib.c） ----------

/// debug.getregistry()（db_getregistry）：交回 registry **本表**。
inline int c_getregistry(VM& vm, int base, int narg) {
  vm.ensure(base + 1);
  set_gc(&vm.s(base), reinterpret_cast<GCObject*>(vm.registry));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// debug.getmetatable(v)（db_getmetatable）：luaL_checkany + lua_getmetatable。
/// **不看 `__metatable`**——那是 Lua 层 getmetatable 自己加的拦截，
/// lua_getmetatable 直接读表头/类型元表。所以"绕过 __metatable 拿真元表"
/// 是 debug 库的正确行为，不是特权后门。
inline int c_getmetatable(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
  obj::Table* mt = vm.metatable_of(vm.s(base));
  vm.ensure(base + 1);
  if (mt != nullptr)
    set_gc(&vm.s(base), reinterpret_cast<GCObject*>(mt));
  else
    set_nil(&vm.s(base));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// debug.setmetatable(obj, nil|table)（db_setmetatable）：同上不拦 `__metatable`。
/// 交回的是**第一个实参**（不是元表）。非表对象走 `vm.mt[type]`（这就是
/// `debug.setmetatable(1, mt)` 能给"所有数字"装元表的机制）；表对象走
/// gc_.set_metatable（**屏障 + checkfinalizer 都在那里**，git:AGENTS.md §6 的
/// 元表屏障负对照盯的就是它）。
inline int c_setmetatable(VM& vm, int base, int narg) {
  const Value mtv = arg_at(vm, base, narg, 2);
  const bool present = narg >= 2;
  const std::uint8_t kind = tt::novariant(mtv.tt);
  // **缺席不是 nil**：参考判的是 `lua_type(L, 2)`，缺席给 LUA_TNONE ⇒ 报错；
  // 显式传 nil 才是"摘掉元表"。用 arg_at 把缺席读成 nil 就漏掉了这一档
  // （实测 `debug.setmetatable({})` 参考报 "nil or table expected, got no value"）。
  if (!present || (kind != tt::TNIL && kind != tt::TTABLE))
    argerr(vm, 2, "nil or table expected, got " + got_text(vm, mtv, present));
  // **先拷 obj**：CFn 契约里 base 既是结果槽也是第一个实参槽
  const Value obj = vm.s(base);
  obj::Table* m = kind == tt::TTABLE ? obj::gco2t(gc_value(&mtv)) : nullptr;
  const std::uint8_t objkind = tt::novariant(obj.tt);
  if (objkind == tt::TTABLE)
    vm.gc_.set_metatable(obj::gco2t(gc_value(&obj)), m);
  else if (objkind == tt::TUSERDATA)
    // **全 userdata 有自己的元表**（lua_setmetatable 的 LUA_TUSERDATA 分支）。
    // 落到下面的 `vm.mt[type]` 是"按类型共享"那张，那是字符串/数字的机制——
    // 后果是 `debug.setmetatable(io.tmpfile(), mt)` 给**所有** userdata 换表，
    // 而 file 句柄自己的 `__index`/`__gc` 一起消失。
    vm.gc_.set_metatable(obj::gco2u(gc_value(&obj)), m);
  else
    vm.mt[objkind] = m;
  vm.ensure(base + 1);
  vm.s(base) = obj;
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// debug.getuservalue(u [, n]) / debug.setuservalue(u, v [, n])。
/// Udata 落地之后接上真身（gaps.json 的 udata 行）。**索引 0-based**
/// （DIALECT §3 的索引族：getlocal/上值索引已经平移，uservalue 同族）。
/// n 越界时参考的 lua_getiuservalue/lua_setiuservalue 交回"没有" ⇒ 调用方给 nil。
/// 闸门顺序照参考：`luaL_optinteger` 写在第一行，所以它先于类型检查报错。
inline int c_getuservalue(VM& vm, int base, int narg) {
  const std::int64_t n = opt_int_at(vm, base, narg, 2, 0);
  vm.ensure(base + 2);
  if (tt::novariant(arg_at(vm, base, narg, 1).tt) != tt::TUSERDATA) {
    set_nil(&vm.s(base));
    return 1;
  }
  const Value* uv = vm.gc_.get_uservalue(
      obj::gco2u(gc_value(&vm.s(base))),
      n < 0 ? std::numeric_limits<std::uint32_t>::max()
            : static_cast<std::uint32_t>(n));
  if (uv == nullptr) {
    set_nil(&vm.s(base));
    return 1;
  }
  vm.s(base) = *uv;
  set_bool(&vm.s(base + 1), true);
  return 2;
}

inline int c_setuservalue(VM& vm, int base, int narg) {
  const std::int64_t n = opt_int_at(vm, base, narg, 3, 0);
  check_type(vm, arg_at(vm, base, narg, 1), tt::TUSERDATA, 1, narg >= 1);
  if (narg < 2) err_expected(vm, 2);  // luaL_checkany(L, 2)
  // 参考的 settop(2)：多的实参丢掉，缺席的那个补 nil。成功时 1 个返回值是
  // **栈顶那个值**（ldblib.c 的 `return 1`，不是 udata）。
  const Value v = arg_at(vm, base, narg, 2);
  const bool ok = vm.gc_.set_uservalue(
      obj::gco2u(gc_value(&vm.s(base))),
      n < 0 ? std::numeric_limits<std::uint32_t>::max()
            : static_cast<std::uint32_t>(n),
      v);
  vm.ensure(base + 2);
  if (!ok) set_nil(&vm.s(base));
  else vm.s(base) = v;
  return 1;
}

/// getupvalue(f, n) → (name, value) | **零个值**；setupvalue(f, n, v) → name |
/// **零个值**。"零个值"不是 nil：`select('#', debug.getupvalue(print, 99)) == 0`
/// （实测），所以这里要**把 top 收回去**而不是写个 nil 进槽。
inline int c_getupvalue(VM& vm, int base, int narg) {
  const std::int64_t n = to_ref_index(check_int_at(vm, base, narg, 2));
  check_type(vm, arg_at(vm, base, narg, 1), tt::TFUNCTION, 1, narg >= 1);
  const Value f = vm.s(base);  // 先拷：下面要写 base
  Upvalue_ref ur;
  if (!aux_upvalue(&f, static_cast<int>(n), ur)) {
    vm.top() = base;
    return 0;
  }
  // 值先落 base+1、名字再落 base：参考是压值 → 压名 → lua_insert(-(get+1))
  // 把名字**插到值前面** ⇒ 交回 (name, value)
  vm.ensure(base + 2);
  vm.s(base + 1) = *ur.val;
  set_str(vm, &vm.s(base), ur.name);
  if (vm.top() < base + 2) vm.top() = base + 2;
  return 2;
}
inline int c_setupvalue(VM& vm, int base, int narg) {
  // 参考 db_setupvalue 的**第一行**是 luaL_checkany(L, 3)，早于 auxupvalue 里
  // 的 checkinteger/checktype ⇒ `debug.setupvalue()` 报的是 "value expected"
  // 而不是 "number expected, got no value"（实测）。
  if (narg < 3) err_expected(vm, 3);
  const std::int64_t n = to_ref_index(check_int_at(vm, base, narg, 2));
  check_type(vm, arg_at(vm, base, narg, 1), tt::TFUNCTION, 1, narg >= 1);
  const Value f = vm.s(base);
  const Value v = vm.s(base + 2);
  Upvalue_ref ur;
  if (!aux_upvalue(&f, static_cast<int>(n), ur)) {
    vm.top() = base;
    return 0;
  }
  *ur.val = v;
  if (ur.owner != nullptr) vm.gc_.barrier(ur.owner, ur.val);  // luaC_barrier
  vm.ensure(base + 1);
  set_str(vm, &vm.s(base), ur.name);
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// checkupval（ldblib.c:301）：upvalueid/upvaluejoin 共用的闸门。
inline void* check_upval(VM& vm, int base, int narg, int argf, int argnup,
                         int* pnup) {
  const std::int64_t n = to_ref_index(check_int_at(vm, base, narg, argnup));
  check_type(vm, arg_at(vm, base, narg, argf), tt::TFUNCTION, argf,
             argf <= narg);
  const Value f = arg_at(vm, base, narg, argf);
  void* id = upvalue_id(&f, static_cast<int>(n));
  if (pnup != nullptr) {
    if (id == nullptr) argerr(vm, argnup, "invalid upvalue index");
    *pnup = static_cast<int>(n);
  }
  return id;
}

/// debug.upvalueid(f, n) → lightuserdata | nil（无效索引）
inline int c_upvalueid(VM& vm, int base, int narg) {
  void* id = check_upval(vm, base, narg, 1, 2, nullptr);
  vm.ensure(base + 1);
  if (id != nullptr)
    set_lightuserdata(&vm.s(base), id);
  else
    set_nil(&vm.s(base));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// debug.upvaluejoin(f1, n1, f2, n2)：让 f1 的第 n1 个上值**与 f2 的第 n2 个
/// 共享同一个 UpVal**（不是拷值！之后一方改另一方跟着变，且两个 id 相等）。
/// 闸门顺序照参考：先查两个索引有效，**再**查"不是 C 函数"。
inline int c_upvaluejoin(VM& vm, int base, int narg) {
  int n1 = 0, n2 = 0;
  check_upval(vm, base, narg, 1, 2, &n1);
  check_upval(vm, base, narg, 3, 4, &n2);
  const Value& a1 = vm.s(base);
  const Value a3 = arg_at(vm, base, narg, 3);
  const bool c1 = state::is_cclosure(&a1) || state::is_lcfunction(&a1);
  const bool c3 = state::is_cclosure(&a3) || state::is_lcfunction(&a3);
  if (c1) argerr(vm, 1, "Lua function expected");
  if (c3) argerr(vm, 3, "Lua function expected");
  state::Closure* f1 = state::cl_value(&a1);
  state::Closure* f2 = state::cl_value(&a3);
  UpVal* up2 = f2->upvals[static_cast<std::size_t>(n2) - 1];
  f1->upvals[static_cast<std::size_t>(n1) - 1] = up2;
  vm.gc_.barrier_gc(reinterpret_cast<GCObject*>(f1),
                    reinterpret_cast<GCObject*>(up2));  // luaC_objbarrier
  vm.top() = base;
  return 0;
}

/// debug.getinfo([thread,] level|func [, options])（db_getinfo）
inline int c_getinfo(VM& vm, int base, int narg) {
  int arg = 0;
  Thread* th = get_thread(vm, base, narg, arg);
  // options = luaL_optstring(L, arg+2, "flnSrtu")
  std::string options("flnSrtu");
  {
    const Value& v = arg_at(vm, base, narg, arg + 2);
    if (tt::novariant(v.tt) != tt::TNIL) {
      const Value s = strlib::str_arg_value(vm, v, arg + 2, arg + 2 <= narg);
      options = std::string(obj::gco2ts(gc_value(&s))->view());
    }
  }
  // 参考：`luaL_argcheck(L, options[0] != '>', arg+2, "invalid option '>'")`
  // ——'>' 是 lua_getinfo 的内部记号，不许调用方自己写
  if (!options.empty() && options[0] == '>')
    argerr(vm, arg + 2, "invalid option '>'");
  // 参考 lua_getinfo 见 '>' 就 `what++` **跳过它**再进 auxgetinfo ⇒
  // '>' 只是"关于函数"的内部记号，auxgetinfo 永远看不到它（把它当选项
  // 会报 invalid option——本批第一版就栽在这）。
  const std::string_view opts = options;

  Info ar;
  Value func{};
  const Value* fp = nullptr;
  std::size_t frame = kNoFrame;
  if (arg + 1 <= narg && state::is_function(&vm.s(base + arg))) {
    func = vm.s(base + arg);
    fp = &func;
    // 参考 lua_pushfstring(">%s", options) 前插 '>'，lua_getinfo 于是走
    // "关于函数"那一支（ci = NULL ⇒ currentline 是 -1、name 无、istailcall
    // false）。本侧用 frame = kNoFrame 表达同一件事，不必改串。
  } else {
    const std::int64_t level = check_int_at(vm, base, narg, arg + 1);
    frame = frame_at(*th, static_cast<int>(level));
    if (frame == kNoFrame) {  // 层级越界 ⇒ nil（不是报错）
      vm.ensure(base + 1);
      set_nil(&vm.s(base));
      if (vm.top() < base + 1) vm.top() = base + 1;
      return 1;
    }
    // **目标线程的栈**：ci.func 是那个线程的槽号，用 vm.s() 会读到我们自己
    // 栈上的同序号槽（协程那格实测读出 what="main"，因为读到的根本不是闭包）
    func = th->stack[static_cast<std::size_t>(th->cis[frame].func)];
    fp = &func;
  }
  if (!aux_get_info(vm, opts, fp, th, frame, ar))
    argerr(vm, arg + 2, "invalid option");

  obj::Table* t = vm.gc_.new_table(0, 16);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(t));
  const auto has = [&](char c) { return options.find(c) != std::string::npos; };
  auto put = [&](std::string_view k, const Value& v) {
    Value kk;
    set_str(vm, &kk, k);
    vm.gc_.t_set(t, kk, v);
  };
  auto put_s = [&](std::string_view k, std::string_view v) {
    Value vv;
    set_str(vm, &vv, v);
    put(k, vv);
  };
  auto put_i = [&](std::string_view k, std::int64_t v) {
    Value vv;
    set_int(&vv, v);
    put(k, vv);
  };
  auto put_b = [&](std::string_view k, bool v) {
    Value vv;
    set_bool(&vv, v);
    put(k, vv);
  };
  if (has('S')) {
    put_s("source", ar.source);
    put_s("short_src", ar.short_src);
    put_i("linedefined", ar.linedefined);
    put_i("lastlinedefined", ar.lastlinedefined);
    put_s("what", ar.what);
  }
  if (has('l')) put_i("currentline", ar.currentline);
  if (has('u')) {
    put_i("nups", ar.nups);
    put_i("nparams", ar.nparams);
    put_b("isvararg", ar.isvararg != 0);
  }
  if (has('n')) {
    // 参考 settabss(L,"name",NULL) ⇒ lua_pushstring(NULL) ⇒ nil；
    // namewhat 恒有值（没找到是空串）
    if (ar.has_name)
      put_s("name", ar.name);
    else
      put("name", Value{});  // nil ⇒ 键压根不存在（t.name 读出来是 nil）
    put_s("namewhat", ar.namewhat);
  }
  if (has('r')) {
    put_i("ftransfer", ar.ftransfer);
    put_i("ntransfer", ar.ntransfer);
  }
  if (has('t')) {
    put_b("istailcall", ar.istailcall != 0);
    put_i("extraargs", ar.extraargs);
  }
  if (has('L')) collect_valid_lines(vm, fp, t);
  if (has('f') && fp != nullptr) put("func", *fp);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(t));
  vm.ensure(base + 1);
  set_gc(&vm.s(base), reinterpret_cast<GCObject*>(t));
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

/// debug.getlocal([thread,] level|func, n)（db_getlocal）
inline int c_getlocal(VM& vm, int base, int narg) {
  int arg = 0;
  Thread* th = get_thread(vm, base, narg, arg);
  const std::int64_t nvar = check_int_at(vm, base, narg, arg + 2);
  vm.ensure(base + 2);
  if (arg + 1 <= narg && state::is_function(&vm.s(base + arg))) {
    // 关于**函数原型**：只交回名字（没有值）。参考走 lua_getlocal(L, NULL, n)
    // ⇒ luaF_getlocalname(p, n, **0**)，也就是"函数入口活跃的局部"= 形参那一族。
    const Value f = vm.s(base + arg);
    const P::Proto* p =
        state::is_lclosure(&f) ? state::cl_value(&f)->p->src : nullptr;
    const std::string* nm =
        p != nullptr && nvar >= 0 ? local_var_name(*p, to_ref_index(nvar), 0)
                                  : nullptr;
    if (nm != nullptr)
      set_str(vm, &vm.s(base), *nm);
    else
      set_nil(&vm.s(base));
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  const std::int64_t level = check_int_at(vm, base, narg, arg + 1);
  const std::size_t frame = frame_at(*th, static_cast<int>(level));
  if (frame == kNoFrame) argerr(vm, arg + 1, "level out of range");
  const Local_ref lr = find_local(*th, frame, to_ref_index(nvar));
  if (lr.name.empty()) {
    set_nil(&vm.s(base));
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  // 交回 (name, value)：参考是 xmove 值进来再 rotate 把名字插到前面
  vm.s(base + 1) = th->stack[static_cast<std::size_t>(lr.slot)];
  set_str(vm, &vm.s(base), lr.name);
  if (vm.top() < base + 2) vm.top() = base + 2;
  return 2;
}

/// debug.setlocal([thread,] level|func, n, v)（db_setlocal）：交回名字或 nil。
inline int c_setlocal(VM& vm, int base, int narg) {
  int arg = 0;
  Thread* th = get_thread(vm, base, narg, arg);
  if (arg + 3 > narg) err_expected(vm, arg + 3);  // luaL_checkany(L, arg+3)
  const std::int64_t level = check_int_at(vm, base, narg, arg + 1);
  const std::int64_t nvar = check_int_at(vm, base, narg, arg + 2);
  const std::size_t frame = frame_at(*th, static_cast<int>(level));
  if (frame == kNoFrame) argerr(vm, arg + 1, "level out of range");
  const Local_ref lr = find_local(*th, frame, to_ref_index(nvar));
  vm.ensure(base + 1);
  if (lr.name.empty()) {
    set_nil(&vm.s(base));
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  // 写进目标帧的槽。那是该线程栈上 top **之下**的槽 ⇒ 恒在根集里
  // （traverse_thread 标 [0, top)），所以这次写不需要额外锚点；
  // 值此刻活着的理由是它在**我们**的栈上（实参）。
  th->stack[static_cast<std::size_t>(lr.slot)] = vm.s(base + arg + 2);
  set_str(vm, &vm.s(base), lr.name);
  if (vm.top() < base + 1) vm.top() = base + 1;
  return 1;
}

// ---------- traceback（lauxlib.c 的 luaL_traceback） ----------

constexpr int kLevels1 = 10;  // LEVELS1/LEVELS2：栈太长时"显示头 10 层 +
constexpr int kLevels2 = 11;  // 尾 11 层，中间折成一行 (skipping N levels)"

/// lastlevel（lauxlib.c:124）：参考"倍增找上界再二分"是因为 lua_State 没有
/// 帧数**字段**（只有链表）；本侧 cis 有 size()，两者交回的数相同。**照抄语义
/// 不照抄算法**在这里成立的前提就是这条，而那个数会进 "(skipping N levels)"
/// 的文案，所以它必须相同——不是"反正没人看"。
inline int last_level(const Thread& th) {
  // 参考返回**最高的合法 level**（倍增+二分找到的那个），而合法 level 是
  // 0..size-1 ⇒ 这里必须是 size - 1。写成 size 会让 "(skipping N levels)"
  // 多算 1、尾部少显示 2 帧（实测：参考 23 行 / 本侧 21 行）。
  return static_cast<int>(th.cis.size()) - 1;
}

/// `luaL_traceback`（lauxlib.c）里"走帧拼串"那一半，从 `c_traceback` 抽出来。
///
/// **为什么要能被不推帧地调用**：CLI 的 msghandler 要产出与参考同形的回溯，
/// 而参考的 `msghandler` 是 C 函数、里面直接调 `luaL_traceback`（也是 C，**不
/// 经过 lua_call**）⇒ 回溯里**没有处理器自己的帧**。本侧若改成"从处理器里经
/// try_call 调 `debug.traceback`"，栈上就多一层 C 帧，回溯顶部多一行
/// `[C]: in ?`（实测踩过）。参考自己也没复用 `db_traceback`：lua.c 用的是
/// lauxlib 那一个。所以导出的是 lauxlib 的形状，不是 debug 库那个。
inline void build_traceback(VM& vm, Thread* th, int from, std::string& out) {
  const int last = last_level(*th);
  int limit2show = (last - from > kLevels1 + kLevels2) ? kLevels1 : -1;
  char b[512];
  // **循环形状照抄参考**：`while (lua_getstack(L1, level++, &ar))` 的 level++
  // 发生在**进循环体之前**，所以折叠分支里算 n 用的 level 已经是"下一层"。
  // 本侧第一版把自增放在 for 的尾部，n 就少算 1、尾部少显示一帧
  // （实测：参考 "(skipping 21 levels)" + 23 行，本侧 22 + 22 行）。
  for (int level = static_cast<int>(from);;) {
    const std::size_t frame = frame_at(*th, level);
    ++level;
    if (frame == kNoFrame) break;
    if (limit2show-- == 0) {
      const int n = last - level - kLevels2 + 1;
      const int len =
          num::sfmt(b, sizeof(b), "\n\t...\t(skipping %d levels)", n);
      if (len > 0) out.append(b, static_cast<std::size_t>(len));
      level += n;
      continue;
    }
    Info ar;
    const CallInfo& ci = th->cis[frame];
    // 同上：帧的函数值在**目标线程**的栈上
    const Value func = th->stack[static_cast<std::size_t>(ci.func)];
    aux_get_info(vm, "Slnt", &func, th, frame, ar);
    // **`< 0` 不是 `<= 0`**（参考 lauxlib.c 的 addinfo 写 `<= 0`，因为它
    // 1-based，行号 0 永不出现，那个测试同时兼着"没有行信息"与"第 0 行"两件事）。
    // 本方言行号 0-based、哨兵是 -1（DIALECT §3），于是第 0 行是**真行**：
    // 用 `<= 0` 会把 `t.lua:0: in main chunk` 打成 `t.lua: in main chunk`。
    // 判据：dbgprobe 的 tb-line0 格（`load(src, "TB0LINE")` 让出错落在第 0 行）。
    if (ar.currentline < 0)
      num::sfmt(b, sizeof(b), "\n\t%s: in ", ar.short_src.c_str());
    else
      num::sfmt(b, sizeof(b), "\n\t%s:%d: in ", ar.short_src.c_str(),
                ar.currentline);
    out += b;
    // pushfuncname（lauxlib.c:112）的四档，顺序不许改
    if (!ar.namewhat.empty()) {
      out += ar.namewhat + " '" + ar.name + "'";
    } else if (!ar.what.empty() && ar.what[0] == 'm') {
      out += "main chunk";
    } else {
      std::string gname;
      if (lua::vm::pushglobalfuncname(vm, func, gname)) {
        out += "function '" + gname + "'";
      } else if (ar.what.empty() || ar.what[0] != 'C') {
        num::sfmt(b, sizeof(b), "function <%s:%d>", ar.short_src.c_str(),
                  ar.linedefined);
        out += b;
      } else {
        out += "?";
      }
    }
    if (ar.istailcall) out += "\n\t(...tail calls...)";
  }
}

inline int c_traceback(VM& vm, int base, int narg) {
  int arg = 0;
  Thread* th = get_thread(vm, base, narg, arg);
  // msg = lua_tostring(L, arg+1)：**数字会强转**成串（cvt2str），其余非串给 NULL
  const Value mv = arg_at(vm, base, narg, arg + 1);
  double coerced = 0;
  const bool is_msg =
      is_string(&mv) || lua::vm::to_number_coerce(&mv, &coerced);
  if (!is_msg && tt::novariant(mv.tt) != tt::TNIL) {
    // 非串非 nil 的 msg ⇒ **原样交回**（参考：让错误处理器能透传错误对象）
    vm.ensure(base + 1);
    vm.s(base) = mv;
    if (vm.top() < base + 1) vm.top() = base + 1;
    return 1;
  }
  std::string msg;
  if (is_msg) {
    if (is_string(&mv))
      msg = std::string(obj::gco2ts(gc_value(&mv))->view());
    else
      msg = strlib::num_as_text(mv);  // 数字：最短可回读那一族（实测
                                      // debug.traceback(1/3) 的前缀是 17 位）
  }
  const bool self = (th == &vm.cur->thread);
  const std::int64_t from = opt_int_at(vm, base, narg, arg + 2, self ? 1 : 0);
  std::string out;
  if (!msg.empty()) {
    out += msg;
    out += '\n';
  }
  out += "stack traceback:";
  build_traceback(vm, th, static_cast<int>(from), out);
  strlib::emit_str(vm, base, out);
  return 1;
}

// ---------- 钩子（ldblib.c 的 db_sethook/db_gethook + registry._HOOKKEY）----------

/// registry._HOOKKEY（db_sethook 里那次 luaL_getsubtable）。首次创建时初始化成
/// **弱键表，且元表就是自己**：官方 db.lua:328 钉着这个自指形状
/// （`getmetatable(registry._HOOKKEY).__mode == "k"`）。
/// 这张表是钩子函数的**唯一存储**：参考的 `L->hook` 只是指向固定桩 hookf，
/// 真函数同样存在这张表里，所以"钩子函数被谁引用"两侧一致——线程活着就强引用
/// （`__mode` 是 "k"，只弱键不弱值），线程被回收则整项消失。
inline obj::Table* hook_table(VM& vm, bool* created = nullptr) {
  bool fresh = false;
  obj::Table* t = registry_sub(vm, "_HOOKKEY", &fresh);
  if (created != nullptr) *created = fresh;
  if (fresh) {
    // 两个 intern 之间可能撞紧急回收（见 Collector::reallocate），而这两个串
    // 此刻只活在 C++ 局部里 ⇒ 各自上锚。表本身已经挂在 registry 上，不用锚。
    obj::TString* mk = vm.intern("__mode");
    vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(mk));
    obj::TString* mv = vm.intern("k");
    vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(mv));
    Value k, v;
    set_gc(&k, reinterpret_cast<GCObject*>(mk));
    set_gc(&v, reinterpret_cast<GCObject*>(mv));
    vm.gc_.t_set(t, k, v);                    // hooktable.__mode = "k"
    vm.gc_.set_metatable(t, t);               // metatable(hooktable) = hooktable
    vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(mv));
    vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(mk));
  }
  return t;
}

/// debug.sethook([co,] f[, mask[, count]])（ldblib.c:356）。
/// f 是 nil 或压根没给 ⇒ 关钩子（参考还顺手 lua_settop 把栈截到 arg+1，
/// 本侧用"func 保持 nil"表达同一件事）。
inline int c_sethook(VM& vm, int base, int narg) {
  int arg = 0;
  state::Coroutine* co = get_co(vm, base, narg, arg);
  Thread& th = co->thread;
  Value func{};  // nil = 关钩子
  int mask = 0, count = 0;
  if (arg + 1 <= narg && !is_nil(&vm.s(base + arg))) {  // lua_isnoneornil
    // **判序照参考**：先 checkstring(mask)，再 checktype(function)，最后
    // optinteger(count)。于是 `debug.sethook(5)` 报的是 #2（串）而不是 #1。
    const Value m = strlib::str_arg_value_at(vm, base, narg, arg + 2);
    check_type(vm, vm.s(base + arg), tt::TFUNCTION, arg + 1);
    // 参考是 `(int)luaL_optinteger(L, arg+3, 0)`：**缺席取 0**（不是报错），
    // 且**截成 int**。db.lua:612 拿 2^24-1 试上界，而 gethook 交回时也按 int
    // 读回，两侧同形。
    count = static_cast<int>(opt_int_at(vm, base, narg, arg + 3, 0));
    mask = lua::vm::hook::make_mask(vm.string_view_of(m), count);
    func = vm.s(base + arg);
  }
  obj::Table* ht = hook_table(vm);
  Value key;
  state::set_thread(&key, co);
  vm.gc_.t_set(ht, key, func);  // hooktable[L1] = 新钩子（nil 即移除）
  lua::vm::hook::set_hooks(vm, th, mask, count);
  return 0;
}

/// debug.gethook([co]) → 函数, 掩码串, count（ldblib.c:386）。
/// **三个返回值**：只给一个的写法在这里必挂——掩码是"顺序固定的串"
/// （c,r,l），count 是当初那个原始计数而不是剩余计数。
inline int c_gethook(VM& vm, int base, int narg) {
  int arg = 0;
  state::Coroutine* co = get_co(vm, base, narg, arg);
  Thread& th = co->thread;
  vm.ensure(base + 3);
  if (th.hookmask == 0) {  // 参考：hook == NULL ⇒ luaL_pushfail，交回单个 nil
    set_nil(&vm.s(base));
    return 1;
  }
  // 参考这里还有一支 `hook != hookf` → 交回 "external hook"（宿主注册的 C
  // 钩子）。本侧没有宿主钩子 API ⇒ 那条**不可达**，不做（git:AGENTS.md §5：没有
  // 判据的机制不留；登记见 PLAN 波 2c 段）。
  obj::Table* ht = hook_table(vm);  // 参考注释："hook table must exist"
  Value key;
  state::set_thread(&key, co);
  // 先拷走再分配：下面 intern 掩码串可能触发紧急回收，而弱表项在那一刻之前
  // 是这张表里唯一引用着钩子函数的地方。
  if (const Value* f = vm.gc_.t_get(ht, key); f != nullptr)
    vm.s(base) = *f;
  else
    set_nil(&vm.s(base));
  set_str(vm, &vm.s(base + 1), lua::vm::hook::mask_string(th.hookmask));
  set_int(&vm.s(base + 2), th.basehookcount);
  return 3;
}

}  // namespace dbglib

// ---------- lauxlib 的两个宿主侧入口（ADR-0013：驱动真要用才进接口）----------

/// `luaL_traceback(L, L, lua_tostring(L, 1), level)` 的对应物（lua.c:152 的形状）。
/// `msg` 走参考 `lua_tostring` 的语义：**串直接用、数字强转成串、其余不出消息行**
/// （参考给 NULL 时只打 "stack traceback:"）。结果**追加**到 out，调用方决定放哪。
void traceback(state::VM& vm, std::string& out, const Value& msg, int level) {
  double coerced = 0;
  if (is_string(&msg)) {
    out += std::string(obj::gco2ts(gc_value(&msg))->view());
    out += "\nstack traceback:";
  } else if (lua::vm::to_number_coerce(&msg, &coerced)) {
    out += strlib::num_as_text(msg);
    out += "\nstack traceback:";
  } else {
    out += "stack traceback:";
  }
  dbglib::build_traceback(vm, &vm.cur->thread, level, out);
}

/// `luaL_callmeta(L, idx, name)` 的对应物：有该元方法就调它（实参是那个值），
/// 结果放进 `out`，返回"调了没有"。**不判结果类型**——参考的 msghandler 自己判
/// `lua_type(L, -1) == LUA_TSTRING`（实测：`__tostring` 返回 99 时参考退回
/// `(error object is a table value)`，用的是**原对象**的类型名）。
/// 元方法自己报错 ⇒ 照常 Raise（实测：`__tostring` 里 error() 会让那个错成为
/// 顶层错误，参考的 CLI 就报它，不是 "error in error handling"）。
bool callmeta(state::VM& vm, const Value& v, std::string_view name,
              Value& out) {
  return call_metafield(vm, v, name, out);
}

Value tostring(state::VM& vm, const Value& v) { return tostring_value(vm, v); }

/// debug 库（ldblib.c 的 dblib，去掉 `debug` 那一格 REPL——HOST 口子）。
/// **注册面 15/16**（波 2c 补上 sethook/gethook）。
/// 注册顺序照参考的 `dblib` 数组：它决定这张表的哈希插入历史，而 `pairs(debug)`
/// 的顺序按 ADR-0009 是可观测面（各库的这条统一记进 git:docs/长程计划-M6收尾与M8.md §7 债-9）。
inline void open_debug(VM& vm) {
  obj::Table* lib = vm.gc_.new_table(0, 16);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  set_field(vm, lib, "getuservalue", &dbglib::c_getuservalue);
  set_field(vm, lib, "gethook", &dbglib::c_gethook);
  set_field(vm, lib, "getinfo", &dbglib::c_getinfo);
  set_field(vm, lib, "getlocal", &dbglib::c_getlocal);
  set_field(vm, lib, "getregistry", &dbglib::c_getregistry);
  set_field(vm, lib, "getmetatable", &dbglib::c_getmetatable);
  set_field(vm, lib, "getupvalue", &dbglib::c_getupvalue);
  set_field(vm, lib, "upvaluejoin", &dbglib::c_upvaluejoin);
  set_field(vm, lib, "upvalueid", &dbglib::c_upvalueid);
  set_field(vm, lib, "setuservalue", &dbglib::c_setuservalue);
  set_field(vm, lib, "sethook", &dbglib::c_sethook);
  set_field(vm, lib, "setlocal", &dbglib::c_setlocal);
  set_field(vm, lib, "setmetatable", &dbglib::c_setmetatable);
  set_field(vm, lib, "setupvalue", &dbglib::c_setupvalue);
  set_field(vm, lib, "traceback", &dbglib::c_traceback);
  // 全局 debug + loaded["debug"]（loaded 就是 registry._LOADED，所以
  // require"debug" 之后两边是同一张表）
  set_lib_global(vm, "debug", lib);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

// ============================================================
// load 家族的定义（声明在 open_base 之前，那里写了为什么定义要放到这里）
// ============================================================

// 这一段在 lua::libs 顶层，而要用的一堆工具各自住在子命名空间里（strlib 的
// luaL_checklstring 族、dbglib 的上值工具），借名字而不是再抄一套。
using strlib::arg_str;
using strlib::opt_str_at;
using dbglib::Upvalue_ref;
using dbglib::aux_upvalue;

/// getMode（lbaselib.c:343）：`luaL_optstring(L, k, NULL)`，但含大写 'B' 就
/// bad argument（参考注释 "Lua code cannot use fixed buffers"）。'B' 是
/// luaU_undump 的 fixed-buffer 开关，**Lua 侧到不了那一支** ⇒ load_chunk 里没有
/// 'B' 分支不是漏抄。**空串与缺席必须分开**："" 是用户显式给的 mode，参考拿它去
/// strchr ⇒ "attempt to load a text chunk (mode is '')"（实测），缺席才是 NULL="bt"。
inline std::optional<std::string> get_mode(VM& vm, int base, int narg, int k) {
  if (k > narg) return std::nullopt;
  const Value& v = vm.s(base + k - 1);
  if (is_nil(&v)) return std::nullopt;
  std::string m = arg_str(vm, v, k);  // luaL_optstring：数字转串，其余报类型错
  if (m.find('B') != std::string::npos) argerr(vm, k, "invalid mode");
  return m;
}

/// load_aux 的失败分支（lbaselib.c:336）：(nil, 消息)。
/// 5.5 的 `luaL_pushfail` 在没定义 LUA_FAILISFALSE 时就是 pushnil（lauxlib.h:171），
/// 所以这里必须是 **nil** 而不是 false（实测 `load("return return")` 第一返回值是 nil）。
inline int load_fail(VM& vm, int base, const std::string& msg) {
  Value m;
  set_str(vm, &m, msg);  // 先 intern：此后到写槽之间没有第二次分配
  vm.ensure(base + 2);
  if (vm.top() < base + 2) vm.top() = base + 2;
  set_nil(&vm.s(base));
  vm.s(base + 1) = m;
  return 2;
}

/// 同上，但错误值是**任意类型**（reader 里 `error({code=1})` 实测原样交回那个表）。
/// 错误值住在 top 之上（不是根），而 ensure 会分配 ⇒ 必须先上锚（git:AGENTS.md §4.3）。
inline int load_fail_value(VM& vm, int base, const Value& e) {
  const ScopedAnchor keep(vm.gc_, e);
  vm.ensure(base + 2);
  if (vm.top() < base + 2) vm.top() = base + 2;
  set_nil(&vm.s(base));
  vm.s(base + 1) = e;
  return 2;
}

/// load_aux（lbaselib.c:326）的成功分支：把闭包交回 base，并把 env 装进它的
/// 第 1 个上值（参考 `lua_setupvalue(L, -2, 1)`；方言平移在 aux_upvalue 里面）。
/// **envk 是"实参在场"的槽号，0 = 没有这个实参**——参考判的是 `!lua_isnone`，
/// 所以 `load(f, "c", "bt", nil)` 是"有 env 且它是 nil"，会把 _ENV 设成 nil。
inline int load_aux(VM& vm, int base, int slot, int envk) {
  const Value env = envk != 0 ? vm.s(base + envk - 1) : Value{};
  // 顺序是承重的：先把结果槽备好、把闭包写进 [0,top)，**再**收 top。反过来做，
  // 中间那次 ensure 分配时闭包只活在 C++ 局部里（c_searcher_lua 同一条纪律）。
  vm.ensure(base + 1);
  if (vm.top() < base + 1) vm.top() = base + 1;
  const Value cl = vm.s(slot);
  vm.s(base) = cl;
  if (envk != 0) {
    Upvalue_ref ur;
    if (aux_upvalue(&cl, 1, ur)) {
      *ur.val = env;
      if (ur.owner != nullptr) vm.gc_.barrier(ur.owner, ur.val);
    }
    // 装不上（chunk 没有那个上值）就什么都不做：参考是 lua_pop 把 env 弹掉，
    // 本侧的 env 住在实参区，随 top 收回一起消失。
  }
  vm.top() = base + 1;
  return 1;
}

/// load(chunk [, chunkname [, mode [, env]]])（luaB_load）。
inline int c_load(VM& vm, int base, int narg) {
  // 参考的求值顺序：lua_tolstring(1) → getMode(3) → env(4) → 才 checktype(1)
  // ⇒ **mode 的类型错先于"arg 1 不是函数"**（实测 `load(nil, nil, "B")` 报 #3）。
  const Value a0 = arg_at(vm, base, narg, 1);
  const bool is_source = narg >= 1 && (is_string(&a0) || is_number(&a0));
  const std::optional<std::string> mode = get_mode(vm, base, narg, 3);
  const int envk = narg >= 4 ? 4 : 0;
  const char* const md = mode ? mode->c_str() : nullptr;
  if (vm.load_text_fn == nullptr) vm.error_plain("no loader (HOST)");
  std::string err;
  int slot = -1;
  if (is_source) {
    const std::string text = arg_str(vm, a0, 1);
    // chunkname 的默认值是**源本身**（luaL_optstring(L, 2, s)），不是 "(load)"；
    // 于是错误消息长成 `[string "return error('x')"]:1: x`（实测）。
    const std::string name = opt_str_at(vm, base, narg, 2, text);
    slot = vm.load_text_fn(vm, text, name, md, err);
  } else {
    check_type(vm, a0, tt::TFUNCTION, 1, narg >= 1);
    // 默认 chunkname 是 **"=(load)"**（带 `=` 前缀，实测消息渲染成 `(load):N:`；
    // 少写那个 `=` 会被当普通串渲染成 `[string "(load)"]`）
    const std::string name = opt_str_at(vm, base, narg, 2, "=(load)");
    std::string text;
    bool bad_item = false;
    for (;;) {  // generic_reader：每次先弹掉上一个结果，再调 reader
      const int fs = vm.top();
      vm.ensure(fs + 1);
      vm.s(fs) = a0;
      vm.top() = fs + 1;
      // reader 是**不可让出**的（参考 generic_reader 用 lua_call，且
      // luaD_protectedparser 全程 incnny）。try_call 现在是可让出的
      // （pcall 那条路要用），所以这里自己补回不可让出区。
      state::VM::NoYieldGuard nog{vm};
      auto r = vm.try_call(fs, 0, 1);
      if (!r) {  // reader 里报的错 = load 的失败（实测：错误值原样，可以是表）
        const Value e = vm.s(static_cast<int>(r.error().value.raw()));
        vm.top() = fs;
        return load_fail_value(vm, base, e);
      }
      const Value v = vm.s(fs);
      vm.top() = fs;
      if (is_nil(&v)) break;  // nil ⇒ EOF
      if (!(is_string(&v) || is_number(&v))) {
        bad_item = true;  // 串与数字都算（5.5 的 lua_isstring 含 cvt2str）
        break;
      }
      const std::string piece = arg_str(vm, v, 1);  // 数字按 lua_tolstring 转串
      text += piece;
      if (piece.empty()) break;  // 空串 ⇒ size==0 ⇒ luaZ_fill 当 EOF（实测）
    }
    if (bad_item) {
      // 参考在 generic_reader 里 luaL_error ⇒ 消息带 `luaL_where(1)` 前缀，而
      // level 1 是"reader 的上一格"= **调 load 的那一行**（实测：直接调得到
      // "m1.lua:2: reader function must return a string"；套在 pcall 里则
      // level 1 是 C 帧 ⇒ 无前缀）。本侧 c_load 里 pos_prefix(1) 取的就是
      // "load 的调用点"，同一格；调用点是 C 函数时它也返回空串 ⇒ 两侧同形。
      return load_fail(vm, base,
                       vm.pos_prefix(1) + "reader function must return a string");
    }
    slot = vm.load_text_fn(vm, text, name, md, err);
  }
  if (slot < 0) return load_fail(vm, base, err);
  return load_aux(vm, base, slot, envk);
}

/// loadfile([filename [, mode [, env]]])（luaB_loadfile）。
/// **不传文件名 = 读 stdin**（参考 luaL_loadfilex(L, NULL, mode)，chunkname
/// "=stdin"）。官方套件没有零实参的 loadfile（实测 grep），但那是合法写法。
inline int c_loadfile(VM& vm, int base, int narg) {
  const std::optional<std::string> mode = get_mode(vm, base, narg, 2);
  const int envk = narg >= 3 ? 3 : 0;
  const char* const md = mode ? mode->c_str() : nullptr;
  std::string err;
  int slot = -1;
  if (narg < 1 || is_nil(&vm.s(base))) {
    if (vm.load_stdin_fn == nullptr) vm.error_plain("no loader (HOST)");
    slot = vm.load_stdin_fn(vm, err, md);
  } else {
    if (vm.load_file_fn == nullptr) vm.error_plain("no loader (HOST)");
    // arg_str = luaL_optstring 的判据：数字转串（实测 `loadfile(42)` 去开 "42"）
    const std::string path = arg_str(vm, vm.s(base), 1);
    slot = vm.load_file_fn(vm, path, err, md);
  }
  if (slot < 0) return load_fail(vm, base, err);
  return load_aux(vm, base, slot, envk);
}

/// dofile([filename])（luaB_dofile）：mode 恒 "bt"（参考写死），加载失败**抛出**
/// 而不是返回（`return lua_error(L)`，消息原样、无位置前缀，实测），成功就调用它
/// 并把全部结果交回（参考 dofilecont 的 `gettop - 1`：结果落在实参槽之上，
/// poscall 把它们下移到 base —— 本侧要自己挪）。
/// dofilecont（lbaselib.c:482）：被 yield 穿过时恢复后把结果摆回 base。
/// 参考的 `return lua_gettop(L) - 1` 依赖"函数槽在 1"；本侧把加载出的 chunk
/// 固定在 **base+1**（见 c_dofile 的 settop(1)），所以结果从 base+1 起。
inline int c_dofile_cont(VM& vm, int base, int, bool) {
  const int slot = base + 1;
  const int n = vm.top() - slot;
  for (int i = 0; i < n; i++) vm.s(base + i) = vm.s(slot + i);
  vm.top() = base + n;
  return n;
}

inline int c_dofile(VM& vm, int base, int narg) {
  // 参考 lua_settop(L, 1)：缺席实参补成 nil，多余的实参丢掉——这样加载出的
  // chunk 永远落在 base+1，续延才能在恢复后知道结果从哪开始。
  const Value a1 = arg_at(vm, base, narg, 1);
  vm.ensure(base + 2);
  vm.s(base) = a1;
  vm.top() = base + 1;
  std::string err;
  int slot = -1;
  if (narg < 1 || is_nil(&a1)) {
    if (vm.load_stdin_fn == nullptr) vm.error_plain("no loader (HOST)");
    slot = vm.load_stdin_fn(vm, err, "bt");
  } else {
    if (vm.load_file_fn == nullptr) vm.error_plain("no loader (HOST)");
    const std::string path = arg_str(vm, a1, 1);
    slot = vm.load_file_fn(vm, path, err, "bt");
  }
  if (slot < 0) vm.error_plain(err);  // lua_error：不是 (nil, msg)，是抛
  state::CallInfo* self = &vm.cis().back();
  try {
    // 可让出：调用者马上 arm 续延（参考 lua_callk + dofilecont）
    vm.callk(base + 1, 0, state::kMultRet);  // 结果落在 [base+1, top)
  } catch (const Raise& e) {
    // 只有 yield 能让 dofile 在调用中途恢复（参考 lua_callk + dofilecont）。
    // 错误展开**不能**挂续延：那会把一条正在解退的帧记成"保护帧"。
    if (raw_unwind(e.reason)) {
      vm.arm_cont(*self, &c_dofile_cont);
      throw;
    }
    throw;
  }
  return c_dofile_cont(vm, base, 0, false);
}

// ============================================================
// os 库（loslib.c）—— M6 第七批
// ============================================================
//
// 定位：照 PLAN §4 的"薄壳"，但**语义规格不许将就**。这个库的坑集中在三处，
// 都是"看不出错、只有逐字节比才露"的：
//   ① `os.date` 的格式校验：参考**先校验**每个 `%X` 是否在 LUA_STRFTIMEOPTIONS
//      里，不在就报 `invalid conversion specifier '%X'`。直接把它丢给 strftime
//      的话非法格式会**原样回显**，而参考是抛错。
//   ② `os.time(t)` 会把**规范化后的字段写回那张表**（mktime 会把 13 月变成明年
//      1 月这类），而且 `isdst` 只在 tm_isdst >= 0 时写。漏了写回，`t.month`
//      在调用后还是 13。
//   ③ `os.execute` 的返回值是**三态**：成功 `true, "exit", 0`；失败 `nil,
//      "exit"|"signal", code`；连 shell 都没有时 `nil, msg, errno`。
namespace oslib {

using strlib::opt_str_at;

// 本侧没有全局的 truthy/boolean 判定（lua.libs 里此前没人需要），照参考的
// l_isfalse 就地写两条：**只有 nil 与 false 为假**，0 和 "" 都是真。
inline bool is_false_v(const Value* v) {
  return v->tt == tt::VNIL || v->tt == tt::VFALSE;
}
inline bool truthy(const Value* v) { return !is_false_v(v); }
inline bool is_boolean_v(const Value* v) {
  return v->tt == tt::VFALSE || v->tt == tt::VTRUE;
}

/// luaL_fileresult（lauxlib.c:249）。三个细节照抄，都是实测过的：
/// ① `errno` 要在**调任何 Lua API 之前**取（那些调用会改它）；
/// ② `en == 0` 时消息是 `"(no extra info)"`，不是空串；
/// ③ 带 fname 时是 `"<fname>: <msg>"`，不带时只有 msg。
inline int file_result(VM& vm, int base, bool ok, const char* fname) {
  const int en = errno;
  if (ok) {
    set_bool(&vm.s(base), true);
    return 1;
  }
  set_nil(&vm.s(base));
  const char* msg = (en != 0) ? std::strerror(en) : "(no extra info)";
  std::string text;
  if (fname != nullptr) {
    text = fname;
    text += ": ";
    text += msg;
  } else {
    text = msg;
  }
  Value v;
  set_str(vm, &v, text);
  vm.s(base + 1) = v;
  set_int(&vm.s(base + 2), en);
  return 3;
}

/// l_inspectstat 的 POSIX 分支（lauxlib.c:270）。
/// 非 POSIX 侧参考把它定义成空宏（system 的返回值已经是退出码，没有 wait 状态）。
inline void inspect_stat(int& stat, const char*& what) {
#ifdef _WIN32
  (void)stat;
  (void)what;
#else
  if (WIFEXITED(stat)) {
    stat = WEXITSTATUS(stat);
  } else if (WIFSIGNALED(stat)) {
    stat = WTERMSIG(stat);
    what = "signal";
  }
#endif
}

/// luaL_execresult（lauxlib.c:291）。
inline int exec_result(VM& vm, int base, int stat) {
  if (stat != 0 && errno != 0) return file_result(vm, base, false, nullptr);
  const char* what = "exit";
  inspect_stat(stat, what);
  if (what[0] == 'e' && stat == 0) {
    set_bool(&vm.s(base), true);
  } else {
    set_nil(&vm.s(base));  // luaL_pushfail 就是 push nil
  }
  Value v;
  set_str(vm, &v, what);
  vm.s(base + 1) = v;
  set_int(&vm.s(base + 2), stat);
  return 3;
}

// ---------- 日期表字段（setfield / setboolfield / getfield） ----------

inline const Value* field_of(VM& vm, obj::Table* t, std::string_view key) {
  Value k;
  set_str(vm, &k, key);
  return vm.gc_.t_get(t, k);
}

inline void set_field_int(VM& vm, obj::Table* t, std::string_view key,
                          std::int64_t v, int delta) {
  Value k, val;
  set_str(vm, &k, key);
  set_int(&val, v + delta);
  vm.gc_.t_set(t, k, val);
}

inline void set_field_bool(VM& vm, obj::Table* t, std::string_view key,
                           bool v) {
  Value k, val;
  set_str(vm, &k, key);
  set_bool(&val, v);
  vm.gc_.t_set(t, k, val);
}

/// setallfields（loslib.c:230）：**偏移量是承重的**——year+1900、month+1、
/// yday+1、wday+1，其余 +0。
inline void set_all_fields(VM& vm, obj::Table* t, const std::tm& stm) {
  set_field_int(vm, t, "year", stm.tm_year, 1900);
  set_field_int(vm, t, "month", stm.tm_mon, 1);
  set_field_int(vm, t, "day", stm.tm_mday, 0);
  set_field_int(vm, t, "hour", stm.tm_hour, 0);
  set_field_int(vm, t, "min", stm.tm_min, 0);
  set_field_int(vm, t, "sec", stm.tm_sec, 0);
  set_field_int(vm, t, "yday", stm.tm_yday, 1);
  set_field_int(vm, t, "wday", stm.tm_wday, 1);
  // isdst 只在 tm_isdst >= 0 时写（-1 = 未知）
  if (stm.tm_isdst >= 0) set_field_bool(vm, t, "isdst", stm.tm_isdst != 0);
}

/// getfield（loslib.c:252）。三档：整数就减 delta；非 nil 的非整数报
/// "field '%s' is not an integer"；缺席且默认值为负报
/// "field '%s' missing in date table"。
inline int get_field_int(VM& vm, obj::Table* t, std::string_view key, int deflt,
                         int delta) {
  const Value* p = field_of(vm, t, key);
  const bool absent = (p == nullptr) || is_nil(p);
  // **必须用 lua_tointegerx 的语义**（luaV_tointeger + F2Ieq），不能只看 tag：
  // 浮点只要**精确**等于某个整数就转（`1e18` 转得动 ⇒ 后面报 out-of-bound，
  // 而按 tag 判会错报 "is not an integer"），数字串也转。
  // 实测差异就出在 `os.time{year=1e18}` 这一格。
  std::int64_t res = 0;
  if (!absent && lua::vm::to_integer_coerce(vm, p, &res, lua::vm::kF2Ieq)) {
    // 越界检查照参考（loslib.c:268）：delta 加回去不能溢出 int
    if (!(res >= 0 ? res - delta <= std::numeric_limits<int>::max()
                   : std::numeric_limits<int>::min() + delta <= res)) {
      std::string m = "field '";
      m += key;
      m += "' is out-of-bound";
      vm.error(m);
    }
    return static_cast<int>(res - delta);
  }
  if (!absent) {
    std::string m = "field '";
    m += key;
    m += "' is not an integer";
    vm.error(m);
  }
  if (deflt < 0) {
    std::string m = "field '";
    m += key;
    m += "' missing in date table";
    vm.error(m);
  }
  return deflt;
}

/// getboolfield（loslib.c:245）：缺席/假 → false；真 → true。
inline bool get_bool_field(VM& vm, obj::Table* t, std::string_view key) {
  const Value* p = field_of(vm, t, key);
  return p != nullptr && !is_nil(p) && truthy(p);
}

// ---------- os.date 的格式校验（checkoption） ----------

// LUA_STRFTIMEOPTIONS 的 C99 分支（loslib.c:41）。**"||" 是长度分界**：
// 它的左边全是 1 字符选项，右边全是 2 字符选项。抄错这个分界，`%Ec` 会被
// 当成 `%E` + `c` 放行（而参考认 `%Ec`），`%Ez` 则会被误放行。
constexpr const char* kStrftimeOptions =
    "aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%"
    "||"
    "EcECExEXEyEY"
    "OdOeOHOIOmOMOSOuOUOVOwOWOy";

/// checkoption（loslib.c:279）：返回匹配到的长度；不匹配返回 0。
inline std::size_t match_option(const char* conv, std::size_t convlen) {
  std::size_t oplen = 1;
  for (const char* option = kStrftimeOptions; *option != '\0';
       option += oplen) {
    if (*option == '|') {  // 下一段：选项变长
      oplen++;
      continue;            // 注意：分界符本身不参与比较
    }
    if (oplen <= convlen && std::memcmp(conv, option, oplen) == 0)
      return oplen;
  }
  return 0;
}

// ---------- 十一个函数 ----------

inline int c_clock(VM& vm, int base, int) {
  set_flt(&vm.s(base), static_cast<double>(std::clock()) /
                        static_cast<double>(CLOCKS_PER_SEC));
  return 1;
}

/// l_checktime（loslib.c:291）：取整再验 `(time_t)t == t`。
inline std::time_t check_time_at(VM& vm, int base, int narg, int k) {
  const std::int64_t t = check_int_at(vm, base, narg, k);
  if (static_cast<std::time_t>(t) != t)
    argerr(vm, k, "time out-of-bounds");
  return static_cast<std::time_t>(t);
}

inline int c_difftime(VM& vm, int base, int narg) {
  const std::time_t t1 = check_time_at(vm, base, narg, 1);
  const std::time_t t2 = check_time_at(vm, base, narg, 2);
  set_flt(&vm.s(base), static_cast<double>(std::difftime(t1, t2)));
  return 1;
}

inline int c_getenv(VM& vm, int base, int narg) {
  const std::string name = opt_str_at(vm, base, narg, 1, "");
  const char* v = std::getenv(name.c_str());
  if (v == nullptr) set_nil(&vm.s(base));
  else set_str(vm, &vm.s(base), v);
  return 1;
}

inline int c_remove(VM& vm, int base, int narg) {
  const std::string name = opt_str_at(vm, base, narg, 1, "");
  errno = 0;
  return file_result(vm, base, std::remove(name.c_str()) == 0, name.c_str());
}

inline int c_rename(VM& vm, int base, int narg) {
  const std::string from = opt_str_at(vm, base, narg, 1, "");
  const std::string to = opt_str_at(vm, base, narg, 2, "");
  errno = 0;
  // 参考只把 fromname 带进消息（`luaL_fileresult(L, …, NULL)`），
  // 所以失败消息是 `strerror` 而非 `from: strerror`。
  return file_result(vm, base, std::rename(from.c_str(), to.c_str()) == 0,
                     nullptr);
}

inline int c_tmpname(VM& vm, int base, int) {
#ifdef _WIN32
  // 参考 loslib.c 的非 POSIX 分支就是 tmpnam（只生成名字、不建文件）。
  char buff[L_tmpnam];
  if (std::tmpnam(buff) == nullptr)
    vm.error("unable to generate a unique filename");
#else
  char buff[32];
  std::strcpy(buff, "/tmp/lua_XXXXXX");
  const int fd = mkstemp(buff);
  if (fd != -1) close(fd);
  if (fd == -1) vm.error("unable to generate a unique filename");
#endif
  set_str(vm, &vm.s(base), buff);
  return 1;
}

inline int c_execute(VM& vm, int base, int narg) {
  // optstring 的"缺席"是 nullptr，与"显式传 nil"同义（参考 luaL_optstring）
  const bool have = narg >= 1 && !is_nil(&vm.s(base));
  if (!have) {
    errno = 0;
    const int stat = std::system(nullptr);
    set_bool(&vm.s(base), stat != 0);
    return 1;
  }
  const std::string cmd = opt_str_at(vm, base, narg, 1, "");
  errno = 0;
  const int stat = std::system(cmd.c_str());
  return exec_result(vm, base, stat);
}

inline int c_exit(VM& vm, int base, int narg) {
  int status;
  if (narg >= 1 && is_boolean_v(&vm.s(base)))
    status = truthy(&vm.s(base)) ? EXIT_SUCCESS : EXIT_FAILURE;
  else
    status = static_cast<int>(opt_int_at(vm, base, narg, 1, EXIT_SUCCESS));
  // 参考的第二个参数是 lua_close：本侧没有"从库函数里关掉整个 VM"的入口，
  // 而 exit() 之后进程就没了，close 只影响析构顺序的可观察面（__gc 是否会
  // 跑）。这条缺口登记在 open() 的注释里，不假装支持。
  if (narg >= 2 && truthy(&vm.s(base + 1))) {
    // 照参考语义：先关 VM（跑 __gc），再退出。本侧只能做到"退出"。
  }
  std::exit(status);
  return 0;  // 不可达
}

inline int c_setlocale(VM& vm, int base, int narg) {
  static const int cat[] = {LC_ALL,      LC_COLLATE, LC_CTYPE,
                            LC_MONETARY, LC_NUMERIC, LC_TIME};
  static const char* const catnames[] = {"all",    "collate", "ctype",
                                         "monetary", "numeric", "time",
                                         nullptr};
  const bool have = narg >= 1 && !is_nil(&vm.s(base));
  const char* loc = nullptr;
  std::string locbuf;
  if (have) {
    locbuf = opt_str_at(vm, base, narg, 1, "");
    loc = locbuf.c_str();
  }
  // luaL_checkoption(arg 2, 默认 "all")：不匹配就报 invalid option
  std::string want = (narg >= 2 && !is_nil(&vm.s(base + 1)))
                         ? opt_str_at(vm, base, narg, 2, "all")
                         : std::string("all");
  int op = -1;
  for (int i = 0; catnames[i] != nullptr; i++)
    if (want == catnames[i]) { op = i; break; }
  if (op < 0) {
    std::string m = "invalid option '";
    m += want;
    m += "'";
    argerr(vm, 2, m.c_str());
  }
  const char* r = std::setlocale(cat[op], loc);
  if (r == nullptr) set_nil(&vm.s(base));
  else set_str(vm, &vm.s(base), r);
  return 1;
}

inline int c_date(VM& vm, int base, int narg) {
  // luaL_optlstring 的默认值是 "%c"
  std::string fmt = (narg >= 1 && !is_nil(&vm.s(base)))
                        ? opt_str_at(vm, base, narg, 1, "%c")
                        : std::string("%c");
  const std::time_t t = (narg >= 2 && !is_nil(&vm.s(base + 1)))
                            ? check_time_at(vm, base, narg, 2)
                            : std::time(nullptr);
  bool utc = false;
  if (!fmt.empty() && fmt[0] == '!') {
    utc = true;
    fmt.erase(0, 1);
  }
  std::tm tmr{};
#ifdef _WIN32
  // MSVC 的 gmtime_s/localtime_s 是"出参在前、时间在后"的逆序形态。
  std::tm* stm = (utc ? ::gmtime_s(&tmr, &t) : ::localtime_s(&tmr, &t)) == 0
                     ? &tmr
                     : nullptr;
#else
  std::tm* stm = utc ? ::gmtime_r(&t, &tmr) : ::localtime_r(&t, &tmr);
#endif
  if (stm == nullptr)
    vm.error("date result cannot be represented in this installation");
  if (fmt == "*t") {
    obj::Table* tt = vm.gc_.new_table(0, 9);
    vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(tt));
    set_all_fields(vm, tt, *stm);
    set_gc(&vm.s(base), reinterpret_cast<GCObject*>(tt));
    vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(tt));
    return 1;
  }
  std::string out;
  std::size_t i = 0;
  while (i < fmt.size()) {
    if (fmt[i] != '%') {
      out.push_back(fmt[i++]);
      continue;
    }
    i++;  // 跳过 '%'
    // **越界即非法**：参考 checkoption 的循环条件是 `oplen <= convlen`，
    // 所以末尾孤零零一个 '%' 也会报 invalid conversion specifier '%'
    const std::size_t n = match_option(fmt.data() + i, fmt.size() - i);
    if (n == 0) {
      std::string bad = fmt.substr(i, std::min<std::size_t>(2, fmt.size() - i));
      std::string m = "invalid conversion specifier '%";
      m += bad;
      m += "'";
      argerr(vm, 1, m.c_str());
    }
    char cc[4] = {'%', '\0', '\0', '\0'};
    std::memcpy(cc + 1, fmt.data() + i, n);
    cc[n + 1] = '\0';
    i += n;
    char buff[250];
    const std::size_t len = std::strftime(buff, sizeof(buff), cc, stm);
    out.append(buff, len);
  }
  set_str(vm, &vm.s(base), out);
  return 1;
}

inline int c_time(VM& vm, int base, int narg) {
  std::time_t t;
  const bool have = narg >= 1 && !is_nil(&vm.s(base));
  if (!have) {
    t = std::time(nullptr);
  } else {
    const Value& tv = vm.s(base);
    if (!is_table(&tv)) argerr(vm, 1, "table expected");
    obj::Table* tab = obj::gco2t(gc_value(&tv));
    std::tm ts{};
    ts.tm_year = get_field_int(vm, tab, "year", -1, 1900);
    ts.tm_mon = get_field_int(vm, tab, "month", -1, 1);
    ts.tm_mday = get_field_int(vm, tab, "day", -1, 0);
    ts.tm_hour = get_field_int(vm, tab, "hour", 12, 0);
    ts.tm_min = get_field_int(vm, tab, "min", 0, 0);
    ts.tm_sec = get_field_int(vm, tab, "sec", 0, 0);
    ts.tm_isdst = get_bool_field(vm, tab, "isdst") ? 1 : 0;
    t = std::mktime(&ts);
    // **写回规范化后的字段**（loslib.c:398）：漏了它，`t.month = 13` 调用后
    // 仍是 13，而参考会变成次年的 1。
    set_all_fields(vm, tab, ts);
  }
  if (t != static_cast<std::time_t>(static_cast<std::int64_t>(t)) ||
      t == static_cast<std::time_t>(-1))
    vm.error("time result cannot be represented in this installation");
  set_int(&vm.s(base), static_cast<std::int64_t>(t));
  return 1;
}

}  // namespace oslib

/// luaopen_os（loslib.c:428）。字段顺序照参考的 syslib 表。
inline void open_os(VM& vm) {
  using namespace oslib;
  obj::Table* lib = vm.gc_.new_table(0, 11);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  set_field(vm, lib, "clock", &c_clock);
  set_field(vm, lib, "date", &c_date);
  set_field(vm, lib, "difftime", &c_difftime);
  set_field(vm, lib, "execute", &c_execute);
  set_field(vm, lib, "exit", &c_exit);
  set_field(vm, lib, "getenv", &c_getenv);
  set_field(vm, lib, "remove", &c_remove);
  set_field(vm, lib, "rename", &c_rename);
  set_field(vm, lib, "setlocale", &c_setlocale);
  set_field(vm, lib, "time", &c_time);
  set_field(vm, lib, "tmpname", &c_tmpname);
  Value gk, gv;
  vm.set_str(&gk, "os");
  set_gc(&gv, reinterpret_cast<GCObject*>(lib));
  vm.gc_.t_set(vm.globals, gk, gv);
  vm.gc_.t_set(vm.loaded, gk, gv);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

// ============================================================
// io 库（liolib.c，M6 第八批）—— 全 userdata 的**产品入口**
// ============================================================
//
// 这是 Udata 对象模型落进 master 的那一批（WIP 分支 fc6fe41 的合并没有产品
// 入口，所以按"没有负对照的机制等于没测"压着）。io.open 返回的句柄让四条机制
// 第一次从 Lua 侧可达：`__index`（f:read）、`__gc`（文件描述符不泄漏）、
// `__close`（`local f <close>`）、`__tostring`（"file (0x…)"）。
//
// **为什么照抄 liolib.c 而不是按 C++ 风格重写**：整个库的规格都在边角上——
// `f:read` 的多返回值计数、`read_number` 的 200 字节前缀窗口、`io.write`
// 失败时第四个返回值是"已写字节数"、`io.output`/`input` 的 registry 槽、
// 标准文件关不掉（`io_noclose`）。这些没有一条能靠"重新设计"守住差分。
namespace iolib {

using strlib::arg_str;
using strlib::arg_str_at;
using strlib::num_as_text;
using strlib::opt_str_at;

/// LStream（lauxlib.h:47）：文件句柄的 payload。
/// `closef == nullptr` 就是"已关闭"（参考 isclosed）；`f == nullptr` 是
/// "还没打开完的句柄"——__gc 对这两种都不动手，区别在于前者不再尝试。
struct LStream {
  std::FILE* f;
  CFn closef;
};

inline LStream* stream_of(const Value& v) {
  return reinterpret_cast<LStream*>(
      obj::getudatamem(obj::gco2u(gc_value(&v))));
}

inline const Value* reg_get(VM& vm, std::string_view key) {
  Value k;
  set_str(vm, &k, key);
  return vm.gc_.t_get(vm.registry, k);
}

inline void reg_set(VM& vm, std::string_view key, const Value& v) {
  Value k;
  set_str(vm, &k, key);
  vm.gc_.t_set(vm.registry, k, v);
}

/// registry["FILE*"] → 文件元表（参考 LUA_FILEHANDLE）。
inline obj::Table* file_mt(VM& vm) {
  const Value* p = reg_get(vm, "FILE*");
  return (p != nullptr && tt::novariant(p->tt) == tt::TTABLE)
             ? obj::gco2t(gc_value(p))
             : nullptr;
}

/// luaL_testudata：类型对 + **元表是同一张**才算。判元表不是形式主义：
/// `debug.setmetatable({}, getmetatable(io.stdin))` 造出来的表不能被当成句柄
/// （参考同样比对元表）。
inline LStream* test_stream(VM& vm, const Value& v) {
  if (tt::novariant(v.tt) != tt::TUSERDATA) return nullptr;
  if (vm.metatable_of(v) != file_mt(vm)) return nullptr;
  return stream_of(v);
}

inline LStream* check_stream(VM& vm, const Value& v, int arg, bool present) {
  LStream* p = test_stream(vm, v);
  if (p == nullptr)
    argerr(vm, arg, "FILE* expected, got " + got_text(vm, v, present));
  return p;
}

/// tolstream（liolib.c:151）：只查类型/元表，不查关闭。
/// `present=false` 是给"缺席实参"用的：参考 lua_type 对缺席返回 LUA_TNONE，
/// 文案是 "got no value"（`io.stdin.close` 官方 files.lua 第 34 行钉着）。
inline LStream* tolstream(VM& vm, int base, int narg) {
  return check_stream(vm, arg_at(vm, base, narg, 1), 1, narg >= 1);
}

/// tofile（liolib.c:172）：再查"没关闭"。
inline LStream* tofile(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  if (p->closef == nullptr)
    vm.error("attempt to use a closed file", /*skip=*/1);
  return p;
}

/// newprefile（liolib.c:192）：先建一个**关闭态**的句柄，失败时状态一致。
inline Value new_pre_file(VM& vm) {
  obj::Udata* u = vm.gc_.new_udata(sizeof(LStream), 0);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(u));
  LStream* p = reinterpret_cast<LStream*>(obj::getudatamem(u));
  p->f = nullptr;
  p->closef = nullptr;
  vm.gc_.set_metatable(u, file_mt(vm));
  Value v;
  set_gc(&v, u);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(u));
  return v;
}

/// 建句柄并**立刻写进一个栈槽**当根，再返回 payload。
/// 为什么不在 opencheck 里拿返回值：`new_udata` 之后到写进槽之间不许再有
/// 可失败分配，否则紧帽下新对象会被扫掉（同 strlib 的"根纪律"）。
inline LStream* new_pre_file_at(VM& vm, int slot) {
  vm.ensure(slot + 1);
  obj::Udata* u = vm.gc_.new_udata(sizeof(LStream), 0);
  Value v;
  set_gc(&v, u);
  vm.s(slot) = v;  // 槽即根
  LStream* p = reinterpret_cast<LStream*>(obj::getudatamem(u));
  p->f = nullptr;
  p->closef = nullptr;
  vm.gc_.set_metatable(u, file_mt(vm));
  return p;
}

inline int io_fclose(VM& vm, int base, int);  // 定义在下面（newfile 要先引用）

inline LStream* new_file_at(VM& vm, int slot) {
  LStream* p = new_pre_file_at(vm, slot);
  p->closef = &io_fclose;  // newfile：常规文件
  return p;
}

// ---------- 关闭 ----------

inline int io_fclose(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  errno = 0;
  return oslib::file_result(vm, base, std::fclose(p->f) == 0, nullptr);
}

inline int io_pclose(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  errno = 0;
  return oslib::exec_result(vm, base,
#ifdef _WIN32
                            ::_pclose(p->f)
#else
                            pclose(p->f)
#endif
  );
}

/// 标准文件关不掉：把 closef 留在原地，交回 nil + 理由。
inline int io_noclose(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  p->closef = &io_noclose;
  vm.ensure(base + 2);
  set_nil(&vm.s(base));
  set_str(vm, &vm.s(base + 1), "cannot close standard file");
  return 2;
}

/// aux_close（liolib.c:212）：先把 closef 摘掉再调，closef 自己不许再看它。
inline int aux_close(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  CFn cf = p->closef;
  p->closef = nullptr;
  return cf(vm, base, narg);
}

inline int f_close(VM& vm, int base, int narg) {
  // 关闭过的再关是错误（"attempt to use a closed file"）；缺席实参不是 nil
  tofile(vm, base, narg);
  return aux_close(vm, base, narg);
}

inline int io_close(VM& vm, int base, int narg) {
  if (narg < 1) {  // 没实参 ⇒ 用默认输出
    const Value* p = reg_get(vm, "_IO_output");
    if (p == nullptr) vm.error("default output file is closed", /*skip=*/1);
    vm.s(base) = *p;
    narg = 1;  // 下面 tofile 的"缺席"判据要看**已填好的**这一槽
  }
  return f_close(vm, base, narg);
}

inline int f_gc(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  if (p->closef != nullptr && p->f != nullptr) aux_close(vm, base, narg);
  return 0;
}

// ---------- 查询 / 描述 ----------

inline int io_type(VM& vm, int base, int narg) {
  if (narg < 1) err_expected(vm, 1);
  LStream* p = test_stream(vm, vm.s(base));
  if (p == nullptr) {
    set_nil(&vm.s(base));
  } else if (p->closef == nullptr) {
    set_str(vm, &vm.s(base), "closed file");
  } else {
    set_str(vm, &vm.s(base), "file");
  }
  return 1;
}

inline int f_tostring(VM& vm, int base, int narg) {
  LStream* p = tolstream(vm, base, narg);
  if (p->closef == nullptr) {
    set_str(vm, &vm.s(base), "file (closed)");
  } else {
    set_str(vm, &vm.s(base), "file (" + hex_ptr(p->f) + ")");
  }
  return 1;
}

// ---------- 打开 ----------

/// l_checkmode（liolib.c:36）：`[rwa]%+?b*`，别的一律 invalid mode。
inline bool check_mode(std::string_view m) {
  if (m.empty()) return false;
  std::size_t i = 0;
  if (m[i] != 'r' && m[i] != 'w' && m[i] != 'a') return false;
  i++;
  if (i < m.size() && m[i] == '+') i++;
  for (; i < m.size(); i++)
    if (m[i] != 'b') return false;  // L_MODEEXT == "b"
  return true;
}

/// l_checkmodep（liolib.c:86 的默认分支）：popen 只认 "r" / "w"。
inline bool check_mode_popen(std::string_view m) {
  return m.size() == 1 && (m[0] == 'r' || m[0] == 'w');
}

inline void open_check(VM& vm, int slot, const std::string& fname,
                       const char* mode) {
  LStream* p = new_file_at(vm, slot);
  errno = 0;
  p->f = std::fopen(fname.c_str(), mode);
  if (p->f == nullptr) {
    const int en = errno;
    vm.error("cannot open file '" + fname + "' (" +
                 std::string(std::strerror(en)) + ")",
             /*skip=*/1);
  }
}

inline int io_open(VM& vm, int base, int narg) {
  const std::string filename = arg_str_at(vm, base, narg, 1);
  const std::string mode = opt_str_at(vm, base, narg, 2, "r");
  const int slot = base + narg;  // 句柄先放实参之上（参考压栈一个道理）
  LStream* p = new_file_at(vm, slot);
  if (!check_mode(mode)) argerr(vm, 2, "invalid mode");
  errno = 0;
  p->f = std::fopen(filename.c_str(), mode.c_str());
  // 打开失败：参考交回 nil, msg, errno；上面那个还没打开完的句柄留着被回收，
  // f_gc 看到 f==nullptr 就不动手（"ignore incompletely open files"）。
  if (p->f == nullptr)
    return oslib::file_result(vm, base, false, filename.c_str());
  vm.s(base) = vm.s(slot);
  return 1;
}

inline int io_popen(VM& vm, int base, int narg) {
  const std::string filename = arg_str_at(vm, base, narg, 1);
  const std::string mode = opt_str_at(vm, base, narg, 2, "r");
  const int slot = base + narg;
  LStream* p = new_pre_file_at(vm, slot);
  if (!check_mode_popen(mode)) argerr(vm, 2, "invalid mode");
  errno = 0;
#ifdef _WIN32
  p->f = ::_popen(filename.c_str(), mode.c_str());
#else
  p->f = popen(filename.c_str(), mode.c_str());
#endif
  p->closef = &io_pclose;
  if (p->f == nullptr)
    return oslib::file_result(vm, base, false, filename.c_str());
  vm.s(base) = vm.s(slot);
  return 1;
}

inline int io_tmpfile(VM& vm, int base, int narg) {
  const int slot = base + narg;
  LStream* p = new_file_at(vm, slot);
  errno = 0;
  p->f = std::tmpfile();
  if (p->f == nullptr) return oslib::file_result(vm, base, false, nullptr);
  vm.s(base) = vm.s(slot);
  return 1;
}

// ---------- 默认输入 / 输出 ----------

inline std::FILE* getiofile(VM& vm, std::string_view key,
                            std::string_view what) {
  const Value* v = reg_get(vm, key);
  LStream* p = (v != nullptr) ? test_stream(vm, *v) : nullptr;
  if (p == nullptr || p->closef == nullptr)
    vm.error("default " + std::string(what) + " file is closed", /*skip=*/1);
  return p->f;
}

inline int g_iofile(VM& vm, int base, int narg, std::string_view key,
                    const char* mode) {
  if (narg >= 1 && !is_nil(&vm.s(base))) {
    const Value v = vm.s(base);
    std::optional<std::string> fname;
    if (is_string(&v)) {
      fname = std::string(obj::gco2ts(gc_value(&v))->view());
    } else if (is_number(&v)) {
      fname = num_as_text(v);  // lua_tostring 对数字也压成文件名
    }
    if (fname.has_value()) {
      const int slot = base + narg;
      open_check(vm, slot, *fname, mode);
      reg_set(vm, key, vm.s(slot));
    } else {
      check_stream(vm, v, 1, true);  // tofile：非法句柄在这里报错
      reg_set(vm, key, v);
    }
  }
  const Value* cur = reg_get(vm, key);
  if (cur == nullptr) set_nil(&vm.s(base));
  else vm.s(base) = *cur;
  return 1;
}

inline int io_input(VM& vm, int base, int narg) {
  return g_iofile(vm, base, narg, "_IO_input", "r");
}

inline int io_output(VM& vm, int base, int narg) {
  return g_iofile(vm, base, narg, "_IO_output", "w");
}

// ---------- 读 ----------

inline bool read_line_to(VM& vm, std::FILE* f, bool chop, int slot) {
  std::string s;
  int c = EOF;
  do {
    while ((c = getc_unlocked(f)) != EOF && c != '\n') s.push_back(char(c));
  } while (c != EOF && c != '\n');
  if (!chop && c == '\n') s.push_back('\n');
  vm.ensure(slot + 1);
  set_str(vm, &vm.s(slot), s);
  return c == '\n' || !s.empty();
}

inline void read_all_to(VM& vm, std::FILE* f, int slot) {
  std::string s;
  char buff[8192];
  std::size_t nr;
  do {
    nr = std::fread(buff, 1, sizeof(buff), f);
    s.append(buff, nr);
  } while (nr == sizeof(buff));
  vm.ensure(slot + 1);
  set_str(vm, &vm.s(slot), s);
}

inline bool read_chars_to(VM& vm, std::FILE* f, std::size_t n, int slot) {
  std::string s(n, '\0');
  const std::size_t nr = n == 0 ? 0 : std::fread(s.data(), 1, n, f);
  s.resize(nr);
  vm.ensure(slot + 1);
  set_str(vm, &vm.s(slot), s);
  return nr > 0;
}

inline bool test_eof(std::FILE* f) {
  const int c = getc_unlocked(f);
  ungetc(c, f);  // c == EOF 时是 no-op
  return c != EOF;
}

/// read_number（liolib.c:446）。**200 字节窗口是规格**：超长的合法数字前缀
/// 故意读失败、只消耗掉那个前缀（官方 files.lua 用 1001 位的数字钉这一格）。
inline bool read_number_to(VM& vm, std::FILE* f, int slot) {
  constexpr int kMaxLen = 200;
  char buff[kMaxLen + 1];
  int n = 0;
  int c = 0;
  bool ok = true;

  auto nextc = [&]() -> bool {
    if (n >= kMaxLen) {
      buff[0] = '\0';  // invalidate result
      ok = false;
      return false;
    }
    buff[n++] = char(c);
    c = getc_unlocked(f);
    return true;
  };
  auto test2 = [&](const char* set) {
    if (c == set[0] || c == set[1]) return nextc();
    return false;
  };
  auto readdigits = [&](bool hex) {
    int count = 0;
    while ((hex ? std::isxdigit(c) : std::isdigit(c)) != 0 && nextc()) count++;
    return count;
  };

  do {
    c = getc_unlocked(f);
  } while (std::isspace(c) != 0);
  test2("-+");
  int count = 0;
  bool hex = false;
  if (test2("00")) {
    if (test2("xX")) hex = true;
    else count = 1;  // 开头那个 '0' 是合法数字
  }
  count += readdigits(hex);
  if (test2(".")) count += readdigits(hex);
  if (count > 0 && test2(hex ? "pP" : "eE")) {
    test2("-+");
    readdigits(false);
  }
  ungetc(c, f);
  buff[n] = '\0';
  if (!ok) return false;
  // lua_stringtonumber 的语义：整串吃完才算数（l_str2int / l_str2d 各自跳过
  // 允许的尾随空白；这里的 buffer 只装"被接受的前缀"，所以比到 n）。
  std::int64_t i = 0;
  double d = 0;
  if (const char* e = num::l_str2int(buff, &i); e != nullptr && e == buff + n) {
    vm.ensure(slot + 1);
    set_int(&vm.s(slot), i);
    return true;
  }
  if (const char* e = num::l_str2d(buff, &d); e != nullptr && e == buff + n) {
    vm.ensure(slot + 1);
    set_flt(&vm.s(slot), d);
    return true;
  }
  return false;
}

struct ReadSpec {
  bool numeric;
  std::int64_t n;
  char kind;
};

/// g_read（liolib.c:582）。实参格式先**全部拷成 C++ 表示**，因为结果写回 base
/// 会覆盖格式所在的槽（io.read 的格式就在 base 上）。
/// 返回值个数照参考：每个格式产一个结果；中途失败时**已经读到的结果保留**，
/// 失败的那一个变成 nil；ferror 则整体换成 luaL_fileresult 的三个值。
inline int g_read(VM& vm, int base, std::FILE* f, int fmt_off, int narg,
                  int arg0) {
  const int nfmt = narg - fmt_off;
  clearerr(f);
  errno = 0;
  std::vector<ReadSpec> specs;
  specs.reserve(static_cast<std::size_t>(nfmt));
  for (int i = 0; i < nfmt; i++) {
    const Value v = vm.s(base + fmt_off + i);
    if (is_number(&v)) {
      specs.push_back({true, check_int(vm, v, arg0 + i, true), '\0'});
    } else {
      std::string p = arg_str(vm, v, arg0 + i, true);
      if (!p.empty() && p[0] == '*') p.erase(0, 1);  // 兼容旧式 "*n"
      const char k = p.empty() ? '\0' : p[0];
      if (k != 'n' && k != 'l' && k != 'L' && k != 'a')
        argerr(vm, arg0 + i, "invalid format");
      specs.push_back({false, 0, k});
    }
  }
  if (nfmt == 0) {
    const bool ok = read_line_to(vm, f, true, base);
    if (std::ferror(f) != 0)
      return oslib::file_result(vm, base, false, nullptr);
    if (!ok) set_nil(&vm.s(base));
    return 1;
  }
  // 参考 luaL_checkstack(nargs + LUA_MINSTACK, "too many arguments")
  if (nfmt + 5 > state::kMaxStack - base)
    vm.error("too many arguments", /*skip=*/1);
  vm.ensure(base + (nfmt > 4 ? nfmt : 4));
  int nres = 0;
  bool success = true;
  for (int i = 0; i < nfmt && success; i++) {
    const int slot = base + i;
    const ReadSpec& sp = specs[static_cast<std::size_t>(i)];
    if (sp.numeric) {
      success = (sp.n == 0) ? test_eof(f)
                            : read_chars_to(vm, f, static_cast<std::size_t>(sp.n),
                                            slot);
      if (sp.n == 0) set_str(vm, &vm.s(slot), "");
      if (!success) set_nil(&vm.s(slot));
    } else {
      switch (sp.kind) {
        case 'n': success = read_number_to(vm, f, slot); break;
        case 'l': success = read_line_to(vm, f, true, slot); break;
        case 'L': success = read_line_to(vm, f, false, slot); break;
        case 'a': read_all_to(vm, f, slot); success = true; break;
        default: break;  // 收集阶段已拦
      }
      if (!success) set_nil(&vm.s(slot));
    }
    nres++;
  }
  if (std::ferror(f) != 0)
    return oslib::file_result(vm, base, false, nullptr);
  return nres;
}

inline int io_read(VM& vm, int base, int narg) {
  std::FILE* f = getiofile(vm, "_IO_input", "input");
  return g_read(vm, base, f, 0, narg, 1);
}

inline int f_read(VM& vm, int base, int narg) {
  LStream* p = tofile(vm, base, narg);
  return g_read(vm, base, p->f, 1, narg, 2);
}

// ---------- 写 ----------

/// g_write（liolib.c:713）。数字走 num_as_text（与 tostring 同一份），其余
/// 走 luaL_checklstring。失败时交回 (nil, msg, errno, 已写字节数)。
inline int g_write(VM& vm, int base, std::FILE* f, int first, int narg) {
  std::size_t total = 0;
  errno = 0;
  for (int arg = first; arg <= narg; arg++) {
    const Value v = vm.s(base + arg - 1);
    std::string text = is_number(&v) ? num_as_text(v) : arg_str(vm, v, arg);
    const std::size_t len = text.size();
    const std::size_t got = std::fwrite(text.data(), 1, len, f);
    total += got;
    if (got < len) {
      const int n = oslib::file_result(vm, base, false, nullptr);
      vm.ensure(base + 4);
      set_int(&vm.s(base + 3), static_cast<std::int64_t>(total));
      return n + 1;
    }
  }
  return 1;  // 成功：调用方把 base 摆成"要返回的句柄"
}

inline int io_write(VM& vm, int base, int narg) {
  std::FILE* f = getiofile(vm, "_IO_output", "output");
  const Value* cur = reg_get(vm, "_IO_output");
  if (cur == nullptr) vm.error("default output file is closed", /*skip=*/1);
  const Value out = *cur;
  const int r = g_write(vm, base, f, 1, narg);
  if (r == 1) vm.s(base) = out;  // io.write 成功返回默认输出句柄
  return r;
}

inline int f_write(VM& vm, int base, int narg) {
  LStream* p = tofile(vm, base, narg);
  const Value self = vm.s(base);
  const int r = g_write(vm, base, p->f, 2, narg);
  if (r == 1) vm.s(base) = self;
  return r;
}

// ---------- 杂项 ----------

inline int check_option(VM& vm, int base, int narg, int k,
                        const char* deflt,
                        std::initializer_list<const char*> names) {
  const bool present = k <= narg && !is_nil(&vm.s(base + k - 1));
  // 与 luaL_checkoption 同形：给了值走 checkstring，没给且有默认走默认，
  // 没给也没默认就把 checkstring 的 "string expected, got no value" 抛出去。
  const std::string opt = present
      ? arg_str(vm, vm.s(base + k - 1), k)
      : (deflt != nullptr ? std::string(deflt) : arg_str_at(vm, base, narg, k));
  int idx = 0;
  for (const char* nm : names) {
    if (opt == nm) return idx;
    idx++;
  }
  argerr(vm, k, "invalid option '" + opt + "'");
}

inline int f_seek(VM& vm, int base, int narg) {
  LStream* p = tofile(vm, base, narg);
  static constexpr int kMode[] = {SEEK_SET, SEEK_CUR, SEEK_END};
  const int op = check_option(vm, base, narg, 2, "cur", {"set", "cur", "end"});
  const std::int64_t p3 = opt_int_at(vm, base, narg, 3, 0);
#ifdef _WIN32
  const std::int64_t offset = p3;
  errno = 0;
  if (::_fseeki64(p->f, offset, kMode[op]) != 0)
    return oslib::file_result(vm, base, false, nullptr);
  set_int(&vm.s(base), ::_ftelli64(p->f));
#else
  const off_t offset = static_cast<off_t>(p3);
  if (static_cast<std::int64_t>(offset) != p3)
    argerr(vm, 3, "not an integer in proper range");
  errno = 0;
  if (fseeko(p->f, offset, kMode[op]) != 0)
    return oslib::file_result(vm, base, false, nullptr);
  set_int(&vm.s(base), static_cast<std::int64_t>(ftello(p->f)));
#endif
  return 1;
}

inline int f_setvbuf(VM& vm, int base, int narg) {
  LStream* p = tofile(vm, base, narg);
  static constexpr int kMode[] = {_IONBF, _IOFBF, _IOLBF};
  const int op = check_option(vm, base, narg, 2, nullptr, {"no", "full", "line"});
  const std::int64_t sz = opt_int_at(vm, base, narg, 3, 1024);  // LUAL_BUFFERSIZE
  errno = 0;
  const int res =
      setvbuf(p->f, nullptr, kMode[op], static_cast<std::size_t>(sz));
  return oslib::file_result(vm, base, res == 0, nullptr);
}

inline int f_flush(VM& vm, int base, int narg) {
  LStream* p = tofile(vm, base, narg);
  errno = 0;
  return oslib::file_result(vm, base, std::fflush(p->f) == 0, nullptr);
}

inline int io_flush(VM& vm, int base, int) {
  std::FILE* f = getiofile(vm, "_IO_output", "output");
  errno = 0;
  return oslib::file_result(vm, base, std::fflush(f) == 0, nullptr);
}

// ---------- lines ----------

constexpr int kMaxArgLine = 250;  // MAXARGLINE

inline bool truthy_v(const Value* v) {
  return !(v->tt == tt::VNIL || v->tt == tt::VFALSE);
}

/// io_readline 的上值布局（liolib.c:355 的注释）：
/// [0] 文件，[1] 格式个数，[2] 结束时是否关文件，[3..] 格式。
inline int io_readline(VM& vm, int base, int) {
  state::Closure* cl = state::cl_value(&vm.s(base - 1));
  LStream* p = stream_of(cl->upvalues[0]);
  if (p->closef == nullptr) vm.error("file is already closed", /*skip=*/1);
  const int n = static_cast<int>(cl->upvalues[1].payload.i);
  // 格式从 upvalue[3] 起；结果写回 base（调用约定），格式先拷出来交给 g_read。
  vm.ensure(base + n + 1);
  for (int i = 0; i < n; i++) vm.s(base + i) = cl->upvalues[3 + i];
  const int nres = g_read(vm, base, p->f, 0, n, 2);
  // g_read 至少返一个值（失败时是 nil）。第一个为假 ⇒ EOF 或错误。
  if (nres > 0 && truthy_v(&vm.s(base))) return nres;
  if (nres > 1) {  // 第二个是错误消息
    const std::string msg = arg_str(vm, vm.s(base + 1), 2, true);
    vm.error(msg, /*skip=*/1);
  }
  if (truthy_v(&cl->upvalues[2])) {
    // 这个生成器自己开的文件：EOF 时关掉（参考 aux_close）。
    vm.s(base) = cl->upvalues[0];
    aux_close(vm, base, 1);
  }
  return 0;
}

/// aux_lines（liolib.c:340）。格式实参从 arg 2 起。
inline int aux_lines(VM& vm, int base, int narg, bool toclose) {
  const int n = narg - 1;  // 格式个数
  if (n > kMaxArgLine) argerr(vm, kMaxArgLine + 2, "too many arguments");
  if (n < 0) return 0;
  std::vector<Value> ups;
  ups.reserve(static_cast<std::size_t>(3 + n));
  ups.push_back(vm.s(base));  // 文件（io.lines 已经把它摆到 base）
  {
    Value v;
    set_int(&v, n);
    ups.push_back(v);
    set_bool(&v, toclose);
    ups.push_back(v);
  }
  for (int i = 0; i < n; i++) ups.push_back(vm.s(base + 1 + i));
  // 锚：new_c_closure 是可失败分配，ups 此刻只活在 C++ vector 里。不过它们
  // 都还是原实参/闭包上值的拷贝，真正的对象由栈与文件句柄持有；这里仍按
  // strlib 的根纪律逐个锚住新串可能太贵——它们本来就在栈上（base+1+i），所以
  // 只有在下面写 base 之前需要保证不搬；new_c_closure 内部只分配闭包本体。
  state::Closure* cl = vm.new_c_closure(
      &io_readline, std::span<const Value>(ups.data(), ups.size()));
  vm.ensure(base + 4);
  Value f;
  state::set_closure(&f, cl);
  vm.s(base) = f;  // 闭包挂根
  if (toclose) {
    set_nil(&vm.s(base + 1));
    set_nil(&vm.s(base + 2));
    vm.s(base + 3) = ups[0];
    return 4;
  }
  return 1;
}

inline int f_lines(VM& vm, int base, int narg) {
  tofile(vm, base, narg);
  return aux_lines(vm, base, narg, false);
}

inline int io_lines(VM& vm, int base, int narg) {
  if (narg < 1) set_nil(&vm.s(base));  // 至少一个实参
  narg = narg < 1 ? 1 : narg;         // 上面那次 set_nil 也算了一个实参
  bool toclose;
  if (is_nil(&vm.s(base))) {
    const Value* def = reg_get(vm, "_IO_input");
    if (def == nullptr) vm.error("default input file is closed", /*skip=*/1);
    vm.s(base) = *def;
    check_stream(vm, vm.s(base), 1, true);
    toclose = false;
  } else {
    const std::string filename = arg_str(vm, vm.s(base), 1, true);
    const int slot = base + narg;
    open_check(vm, slot, filename, "r");
    vm.s(base) = vm.s(slot);
    toclose = true;
  }
  return aux_lines(vm, base, narg, toclose);
}

// ---------- 装配 ----------

inline void create_meta(VM& vm) {
  obj::Table* mt = vm.gc_.new_table(0, 4);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(mt));
  {
    Value k, v;
    set_str(vm, &k, "__name");
    set_str(vm, &v, "FILE*");  // luaL_newmetatable 会写这一项
    vm.gc_.t_set(mt, k, v);
  }
  set_field(vm, mt, "__gc", &f_gc);
  set_field(vm, mt, "__close", &f_gc);
  set_field(vm, mt, "__tostring", &f_tostring);
  obj::Table* methods = vm.gc_.new_table(0, 7);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(methods));
  set_field(vm, methods, "read", &f_read);
  set_field(vm, methods, "write", &f_write);
  set_field(vm, methods, "lines", &f_lines);
  set_field(vm, methods, "flush", &f_flush);
  set_field(vm, methods, "seek", &f_seek);
  set_field(vm, methods, "close", &f_close);
  set_field(vm, methods, "setvbuf", &f_setvbuf);
  {
    Value k, v;
    set_str(vm, &k, "__index");
    set_gc(&v, reinterpret_cast<GCObject*>(methods));
    vm.gc_.t_set(mt, k, v);
  }
  {
    Value v;
    set_gc(&v, reinterpret_cast<GCObject*>(mt));
    reg_set(vm, "FILE*", v);
  }
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(methods));
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(mt));
}

inline void set_value_field(VM& vm, obj::Table* lib, std::string_view k,
                            const Value& v) {
  Value key;
  set_str(vm, &key, k);
  vm.gc_.t_set(lib, key, v);
}

inline void create_std_file(VM& vm, obj::Table* lib, std::FILE* f,
                            const char* key, const char* fname) {
  const Value v = new_pre_file(vm);
  ScopedAnchor keep(vm.gc_, v);
  LStream* p = stream_of(v);
  p->f = f;
  p->closef = &io_noclose;
  if (key != nullptr) reg_set(vm, key, v);
  set_value_field(vm, lib, fname, v);
}

/// luaopen_io（liolib.c:817）。**顺序照参考的 iolib/meth/metameth 三张表**：
/// 字段顺序会进表的 hash 插入历史，而 pairs 顺序是可观测面（ADR-0009）。
inline void open_io(VM& vm) {
  obj::Table* lib = vm.gc_.new_table(0, 11);
  vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(lib));
  create_meta(vm);
  set_field(vm, lib, "close", &io_close);
  set_field(vm, lib, "flush", &io_flush);
  set_field(vm, lib, "input", &io_input);
  set_field(vm, lib, "lines", &io_lines);
  set_field(vm, lib, "open", &io_open);
  set_field(vm, lib, "output", &io_output);
  set_field(vm, lib, "popen", &io_popen);
  set_field(vm, lib, "read", &io_read);
  set_field(vm, lib, "tmpfile", &io_tmpfile);
  set_field(vm, lib, "type", &io_type);
  set_field(vm, lib, "write", &io_write);
  create_std_file(vm, lib, stdin, "_IO_input", "stdin");
  create_std_file(vm, lib, stdout, "_IO_output", "stdout");
  create_std_file(vm, lib, stderr, nullptr, "stderr");
  set_lib_global(vm, "io", lib);
  vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(lib));
}

}  // namespace iolib

void open(VM& vm) { open(vm, Lib::All); }

void open(VM& vm, Lib which) {
  // **顺序固定、与 `which` 无关**（理由见接口注释）：base 最先，其余照参考的
  // luaL_openlibs。每个库各自判一次位——漏判一个位就等于那个库永远开不出来，
  // 而"某库缺失"在多数脚本里表现为一个难以定位的 nil。
  if (has(which, Lib::Base)) open_base(vm, has(which, Lib::Load));
  if (has(which, Lib::Package)) open_package(vm);
  if (has(which, Lib::Table)) open_table(vm);
  if (has(which, Lib::Io)) iolib::open_io(vm);  // M6 第八批：io 库（全 userdata 的产品入口）
  if (has(which, Lib::Os)) open_os(vm);     // M6 第七批：os 库（11 个，含 os.date 的格式校验）
  if (has(which, Lib::String)) open_string(vm);  // M6 第四批：string 库（含第五批的匹配器与 pack 三件套）
  if (has(which, Lib::Math)) open_math(vm);  // M6 第六批：math 库（+ 本侧自己的随机数引擎，见 git:AGENTS.md §7）
  if (has(which, Lib::Utf8)) open_utf8(vm);  // M6 波 5：utf8 库（标量版，SIMD 属 M7）
  if (has(which, Lib::Debug)) open_debug(vm);  // M6 波 2a：debug 的内省面 13 个（sethook/gethook 在波 2c）
}

}  // namespace lua::libs
